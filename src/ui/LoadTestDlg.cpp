// LoadTestDlg.cpp - isolated LoadLibrary test (T15): parent-side UI and the child-mode entry point.
// All process / protocol work lives in core\LoadTest.* (shared with the command-line test tool). The dialog runs
// loadtest::Run on a worker thread, so the modal loop keeps both the dialog and the main frame responsive;
// Cancel signals an event that makes Run kill the test process (job object) at once.
#include "LoadTestDlg.h"
#include "Wtl.h"
#include "resource.h"
#include "loadtest_ids.h"
#include "core/LoadTest.h"
#include "Clipboard.h"
#include "MonoFont.h"
#include "util/Path.h"
#include "util/Str.h"
#include <commdlg.h>
#include <new>
#include <vector>

namespace {

const wchar_t kCaption[] = L"Dependencies - Load Test";
constexpr UINT WM_LT_DONE = WM_APP + 0x315;   // worker -> dialog: loadtest::Run returned
constexpr UINT WM_LT_PROGRESS = WM_APP + 0x316;   // T29c: worker -> dialog: a new BreakProgress snapshot is stored
constexpr UINT_PTR kTimerId = 1;

// T29c/T30a: initial value of the confirmation's "Wait up to [n] seconds" field (how long the test process waits for a
// debugger on break on entry). Debug builds only: the environment variable DW32_TEST_LT_WAITDBG_SEC
// (1..kMaxWaitDebuggerSec) replaces the default, so the GUI tests need not wait 120 s. Release ignores it.
DWORD InitialWaitDebuggerSec()
{
#ifdef _DEBUG
    wchar_t v[16] = L"";
    const DWORD n = ::GetEnvironmentVariableW(L"DW32_TEST_LT_WAITDBG_SEC", v, _countof(v));
    if (n > 0 && n < _countof(v)) {
        wchar_t* end = nullptr;
        const unsigned long s = wcstoul(v, &end, 10);
        if (end && *end == 0 && end != v && s >= 1 && s <= loadtest::kMaxWaitDebuggerSec) return static_cast<DWORD>(s);
    }
#endif
    return loadtest::kDefaultWaitDebuggerSec;
}

std::wstring Hex(uint64_t v)
{
    return util::Format(L"0x%llX", static_cast<unsigned long long>(v));
}

// T29c (DECISIONS Q1/Q2/Q4): the confirmation shown before the test - the former MessageBox text plus the
// "break at the DLL's entry point" option (unchecked every time, not stored). Cancel is the default button; Esc, [x]
// and WM_CLOSE (also the one the frame posts to owned dialogs when the app closes, FrameHost.h CLOSE CONTRACT) are
// Cancel. For an EXE the option is disabled (its entry point is never called by Load Test).
// T30a: the "Wait up to [n] seconds (1-3600)" row sets how long the test process waits for a debugger; it starts at
// the initial value every time (not stored) and is enabled only while the option is checked for a DLL. OK with the
// option on and an invalid value shows a message and keeps the dialog open.
class CLoadTestConfirmDlg : public ATL::CDialogImpl<CLoadTestConfirmDlg>
{
public:
    enum { IDD = IDD_LOADTEST_CONFIRM };

    CLoadTestConfirmDlg(const std::wstring& text, bool isDll, DWORD waitSec)
        : m_text(text), m_isDll(isDll), m_waitSec(waitSec) {}

    bool breakOnEntry = false;   // valid after DoModal returned IDOK
    DWORD waitSec = 0;           // valid after DoModal returned IDOK with breakOnEntry (1..kMaxWaitDebuggerSec)

    BEGIN_MSG_MAP(CLoadTestConfirmDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        COMMAND_HANDLER(IDC_LTC_BREAK, BN_CLICKED, OnBreakClicked)
        COMMAND_ID_HANDLER(IDOK, OnOk)
        COMMAND_ID_HANDLER(IDCANCEL, OnCancel)
    END_MSG_MAP()

private:
    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        if (HICON icon = ::LoadIconW(nullptr, IDI_WARNING))
            this->SendDlgItemMessage(IDC_LTC_ICON, STM_SETICON, reinterpret_cast<WPARAM>(icon), 0);
        this->SetDlgItemText(IDC_LTC_TEXT, m_text.c_str());
        this->SetDlgItemText(IDC_LTC_BREAK, L"&Break at the DLL's entry point (int3) and wait for a debugger to attach");
        this->SendDlgItemMessage(IDC_LTC_WAIT, EM_SETLIMITTEXT, 4, 0);
        this->SendDlgItemMessage(IDC_LTC_WAIT_SPIN, UDM_SETRANGE32, 1, loadtest::kMaxWaitDebuggerSec);
        this->SendDlgItemMessage(IDC_LTC_WAIT_SPIN, UDM_SETPOS32, 0, static_cast<LPARAM>(m_waitSec));
        this->SetDlgItemInt(IDC_LTC_WAIT, m_waitSec, FALSE);
        if (m_isDll) {
            this->SetDlgItemText(IDC_LTC_BREAK_NOTE,
                                 util::Format(L"The break comes after the TLS callbacks and before DllMain: when the "
                                              L"debugger continues, it is at the real entry point. If no debugger "
                                              L"attaches within the time set above, the file loads normally without a "
                                              L"break. The %lu s limit does not count the wait and is off once a "
                                              L"debugger is attached. WinDbg first stops at its own attach breakpoint: "
                                              L"continue with g to reach the int3.",
                                              static_cast<unsigned long>(loadtest::kDefaultTimeoutMs / 1000)).c_str());
        } else {
            this->SetDlgItemText(IDC_LTC_BREAK_NOTE,
                                 L"Not applicable to an EXE: Load Test never calls the entry point of an EXE.");
            this->GetDlgItem(IDC_LTC_BREAK).EnableWindow(FALSE);
        }
        this->CheckDlgButton(IDC_LTC_BREAK, BST_UNCHECKED);   // Q2: unchecked every time
        UpdateWaitEnable();
        FitStatic(IDC_LTC_TEXT);
        FitStatic(IDC_LTC_BREAK_NOTE);
        this->CenterWindow(this->GetParent());
        ::MessageBeep(MB_ICONWARNING);   // as the former MessageBox(MB_ICONWARNING)
        this->GotoDlgCtrl(this->GetDlgItem(IDCANCEL));   // MB_DEFBUTTON2: Cancel has the focus and is the default
        return FALSE;
    }

    // Sizes a word-wrapped static to its text (a long path makes the warning longer) and moves everything below it
    // (and the dialog's bottom edge) by the difference. The dialog never grows beyond its monitor's work area.
    void FitStatic(int id)
    {
        ATL::CWindow ctl = this->GetDlgItem(id);
        if (!ctl) return;
        RECT rc = {};
        ctl.GetWindowRect(&rc);
        this->ScreenToClient(&rc);
        const int width = rc.right - rc.left;
        wchar_t buf[8192];
        const int len = ctl.GetWindowText(buf, _countof(buf));
        HDC dc = ctl.GetDC();
        if (!dc) return;
        HGDIOBJ old = ::SelectObject(dc, reinterpret_cast<HGDIOBJ>(ctl.SendMessage(WM_GETFONT)));
        RECT calc = { 0, 0, width, 0 };
        ::DrawTextW(dc, buf, len, &calc, DT_CALCRECT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
        ::SelectObject(dc, old);
        ctl.ReleaseDC(dc);
        int delta = (calc.bottom - calc.top) - (rc.bottom - rc.top);
        RECT wr = {};
        this->GetWindowRect(&wr);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (delta > 0 && ::GetMonitorInfoW(::MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), &mi)) {
            const int room = (mi.rcWork.bottom - mi.rcWork.top) - (wr.bottom - wr.top);
            if (delta > room) delta = room > 0 ? room : 0;
        }
        if (delta == 0) return;
        ctl.SetWindowPos(nullptr, 0, 0, width, (rc.bottom - rc.top) + delta, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        for (HWND h = ::GetWindow(m_hWnd, GW_CHILD); h; h = ::GetWindow(h, GW_HWNDNEXT)) {
            if (h == ctl.m_hWnd) continue;
            RECT r = {};
            ::GetWindowRect(h, &r);
            this->ScreenToClient(&r);
            if (r.top >= rc.bottom)
                ::SetWindowPos(h, nullptr, r.left, r.top + delta, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        this->SetWindowPos(nullptr, 0, 0, wr.right - wr.left, (wr.bottom - wr.top) + delta,
                           SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    bool BreakChecked() { return m_isDll && this->IsDlgButtonChecked(IDC_LTC_BREAK) == BST_CHECKED; }

    // T30a: the wait row is usable only while the option is on (never for an EXE)
    void UpdateWaitEnable()
    {
        const BOOL on = BreakChecked() ? TRUE : FALSE;
        for (int id : { IDC_LTC_WAIT_LABEL, IDC_LTC_WAIT, IDC_LTC_WAIT_SPIN, IDC_LTC_WAIT_RANGE })
            this->GetDlgItem(id).EnableWindow(on);
    }

    LRESULT OnBreakClicked(WORD, WORD, HWND, BOOL&)
    {
        UpdateWaitEnable();
        return 0;
    }

    LRESULT OnOk(WORD, WORD, HWND, BOOL&)
    {
        breakOnEntry = BreakChecked();
        if (breakOnEntry) {
            // read only with the option on; off ignores whatever the field holds
            BOOL ok = FALSE;
            const UINT v = this->GetDlgItemInt(IDC_LTC_WAIT, &ok, FALSE);
            if (!ok || v < 1 || v > loadtest::kMaxWaitDebuggerSec) {
                this->MessageBox(util::Format(L"Enter the time to wait for a debugger in seconds: a whole number from "
                                              L"1 to %lu.",
                                              static_cast<unsigned long>(loadtest::kMaxWaitDebuggerSec)).c_str(),
                                 kCaption, MB_OK | MB_ICONWARNING);
                ATL::CWindow edit = this->GetDlgItem(IDC_LTC_WAIT);
                this->GotoDlgCtrl(edit);
                edit.SendMessage(EM_SETSEL, 0, -1);
                return 0;
            }
            waitSec = static_cast<DWORD>(v);
        }
        this->EndDialog(IDOK);
        return 0;
    }

    LRESULT OnCancel(WORD, WORD, HWND, BOOL&)
    {
        this->EndDialog(IDCANCEL);
        return 0;
    }

    std::wstring m_text;
    bool m_isDll;
    DWORD m_waitSec;
};

std::wstring ToCrLf(const std::wstring& s)
{
    std::wstring o;
    o.reserve(s.size() + s.size() / 16);
    for (wchar_t c : s) {
        if (c == L'\n') o += L'\r';
        o += c;
    }
    return o;
}

std::wstring SelfExePath()
{
    std::vector<wchar_t> buf(1024);
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return std::wstring();
        if (n < buf.size()) return std::wstring(buf.data(), n);
        if (buf.size() >= 32768) return std::wstring();
        buf.resize(buf.size() * 2);
    }
}

bool BrowseTarget(HWND owner, std::wstring* file)
{
    wchar_t buf[MAX_PATH * 4] = L"";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"PE images (*.exe;*.dll;*.ocx;*.cpl;*.ax;*.drv)\0*.exe;*.dll;*.ocx;*.cpl;*.ax;*.drv\0"
                      L"All files (*.*)\0*.*\0\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = _countof(buf);
    ofn.lpstrTitle = L"Select the file to load-test";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER | OFN_DONTADDTORECENT |
                OFN_NOCHANGEDIR;
    if (!::GetOpenFileNameW(&ofn)) return false;
    *file = buf;
    return true;
}

class CLoadTestDlg : public ATL::CDialogImpl<CLoadTestDlg>, public WTL::CDialogResize<CLoadTestDlg>
{
public:
    enum { IDD = IDD_LOADTEST };

    // T29c: breakOnEntry = the confirmation's option (then loadtest::Run gets RunOptions with waitSec and the progress
    // callback); off = exactly the dialog and the run as before.
    CLoadTestDlg(const std::wstring& target, const std::wstring& child, bool breakOnEntry, DWORD waitSec)
        : m_target(target), m_child(child), m_break(breakOnEntry), m_waitSec(waitSec)
    {
        m_cancel = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~CLoadTestDlg()
    {
        Join();
        if (m_cancel) ::CloseHandle(m_cancel);
        if (m_font) ::DeleteObject(m_font);
    }
    CLoadTestDlg(const CLoadTestDlg&) = delete;
    CLoadTestDlg& operator=(const CLoadTestDlg&) = delete;

    // Cancels a still running test (e.g. the dialog was destroyed together with its owner) and waits for the
    // worker; loadtest::Run returns within ~5 s of the cancel even if the child does not die at once.
    void Join()
    {
        if (!m_thread) return;
        if (m_cancel) ::SetEvent(m_cancel);
        ::WaitForSingleObject(m_thread, INFINITE);
        ::CloseHandle(m_thread);
        m_thread = nullptr;
    }

    BEGIN_MSG_MAP(CLoadTestDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        MESSAGE_HANDLER(WM_TIMER, OnTimer)
        MESSAGE_HANDLER(WM_LT_DONE, OnDone)
        MESSAGE_HANDLER(WM_LT_PROGRESS, OnProgress)
        COMMAND_ID_HANDLER(IDCANCEL, OnCancel)
        COMMAND_ID_HANDLER(IDOK, OnCancel)
        COMMAND_ID_HANDLER(IDC_LT_COPY, OnCopy)
        COMMAND_ID_HANDLER(IDC_LT_COPYPID, OnCopyPid)
        CHAIN_MSG_MAP(WTL::CDialogResize<CLoadTestDlg>)
    END_MSG_MAP()

    BEGIN_DLGRESIZE_MAP(CLoadTestDlg)
        DLGRESIZE_CONTROL(IDC_LT_TARGET, DLSZ_SIZE_X)
        DLGRESIZE_CONTROL(IDC_LT_CHILD, DLSZ_SIZE_X)
        DLGRESIZE_CONTROL(IDC_LT_STATUS, DLSZ_SIZE_X)
        DLGRESIZE_CONTROL(IDC_LT_BREAK, DLSZ_SIZE_X)
        DLGRESIZE_CONTROL(IDC_LT_REPORT, DLSZ_SIZE_X | DLSZ_SIZE_Y)
        DLGRESIZE_CONTROL(IDC_LT_COPYPID, DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDC_LT_COPY, DLSZ_MOVE_X | DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDCANCEL, DLSZ_MOVE_X | DLSZ_MOVE_Y)
    END_DLGRESIZE_MAP()

private:
    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        this->CenterWindow(this->GetParent());
        this->SetDlgItemText(IDC_LT_TARGET, m_target.c_str());
        this->SetDlgItemText(IDC_LT_CHILD, m_child.c_str());
        // fixed-pitch report, same height as the dialog font (T33l: a CJK fixed-pitch font on CJK systems, MonoFont.h)
        m_font = ui::CreateReportFont(this->GetFont());
        if (m_font) this->GetDlgItem(IDC_LT_REPORT).SetFont(m_font);
        this->SetDlgItemText(IDC_LT_REPORT,
                             L"The file is being loaded in a separate test process. Its module list and the result "
                             L"appear here when the test process reports back.");
        this->GetDlgItem(IDC_LT_COPY).EnableWindow(FALSE);
        if (m_break) {
            // T29c: the break info line goes between the status line and the report (the report gets shorter by one
            // line); Copy PID appears bottom left. Without the option both stay hidden and nothing moves.
            RECT line = { 0, 0, 0, 13 };
            this->MapDialogRect(&line);
            ATL::CWindow rep = this->GetDlgItem(IDC_LT_REPORT);
            RECT rr = {};
            rep.GetWindowRect(&rr);
            this->ScreenToClient(&rr);
            rep.SetWindowPos(nullptr, rr.left, rr.top + line.bottom, rr.right - rr.left,
                             (rr.bottom - rr.top) - line.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
            // T29f (t29d issues 1/2): a file whose PE headers rule the break out gets no wait (loadtest::Run does the
            // same check), so the line says why at once instead of announcing a wait
            std::wstring code, why;
            if (!loadtest::BreakPrecheck(m_target, &code, &why))
                this->SetDlgItemText(IDC_LT_BREAK, (L"No break (" + code + L"): " + why).c_str());
            else
                this->SetDlgItemText(IDC_LT_BREAK,
                                     util::Format(L"Break on entry: starting the test process; it waits up to %lu s "
                                                  L"for a debugger.", static_cast<unsigned long>(m_waitSec)).c_str());
            this->GetDlgItem(IDC_LT_BREAK).ShowWindow(SW_SHOWNA);
            this->GetDlgItem(IDC_LT_COPYPID).EnableWindow(FALSE);
            this->GetDlgItem(IDC_LT_COPYPID).ShowWindow(SW_SHOWNA);
        }
        this->DlgResize_Init();

        m_start = ::GetTickCount();
        m_hwndNotify = m_hWnd;
        m_thread = ::CreateThread(nullptr, 0, &CLoadTestDlg::Worker, this, 0, nullptr);
        if (!m_thread) {
            m_result.outcome = loadtest::Outcome::LaunchFailed;
            m_result.target = m_target;
            m_result.launchStep = L"CreateThread";
            m_result.launchError = ::GetLastError();
            this->PostMessage(WM_LT_DONE);
        } else {
            m_running = true;
            this->SetTimer(kTimerId, 200);
            UpdateStatus();
        }
        return TRUE;
    }

    // M2: whatever happens in Run (std::bad_alloc from a huge child output, any other C++ exception), the dialog is
    // always told that the worker is done; Run's RAII guards close the job (kill-on-close) while unwinding. If the
    // post itself fails (queue full), OnTimer notices the finished thread (S11).
    static DWORD WINAPI Worker(void* p)
    {
        CLoadTestDlg* d = static_cast<CLoadTestDlg*>(p);
        const wchar_t* failure = nullptr;
        try {
            if (d->m_break) {
                loadtest::RunOptions opt;
                opt.breakOnEntry = true;
                opt.waitDebuggerSec = d->m_waitSec;
                opt.onProgress = &CLoadTestDlg::OnBreakProgress;
                opt.progressCtx = d;
                d->m_result = loadtest::Run(d->m_child, d->m_target, loadtest::kDefaultTimeoutMs, d->m_cancel, opt);
            } else {
                d->m_result = loadtest::Run(d->m_child, d->m_target, loadtest::kDefaultTimeoutMs, d->m_cancel);
            }
        } catch (const std::bad_alloc&) {
            failure = L"internal error: out of memory while running the load test";
        } catch (...) {
            failure = L"internal error: unexpected exception while running the load test";
        }
        if (failure) {
            d->m_workerFailure = failure;   // static text: no allocation needed to report it
            try {
                d->m_result = loadtest::Result();
                d->m_result.outcome = loadtest::Outcome::NoResult;
                d->m_result.target = d->m_target;
                d->m_result.protocolError = failure;
            } catch (...) {
            }
        }
        ::PostMessageW(static_cast<HWND>(::InterlockedCompareExchangePointer(
                           reinterpret_cast<PVOID*>(&d->m_hwndNotify), nullptr, nullptr)),
                       WM_LT_DONE, 0, 0);
        return 0;
    }

    // T29c progress callback (LoadTest.h "Progress callback contract"): runs on the worker thread inside Run. It only
    // stores the snapshot under the lock and posts WM_LT_PROGRESS (never SendMessage); nothing escapes (a failed copy
    // is simply skipped, the next snapshot / the 200 ms timer catch up). After WM_DESTROY m_hwndNotify is NULL: nothing
    // is posted then (the dialog object itself lives until Join() returned).
    static void OnBreakProgress(void* ctx, const loadtest::BreakProgress& p)
    {
        CLoadTestDlg* d = static_cast<CLoadTestDlg*>(ctx);
        ::AcquireSRWLockExclusive(&d->m_lock);
        try {
            d->m_shared = p;
            ++d->m_sharedSeq;
        } catch (...) {
        }
        ::ReleaseSRWLockExclusive(&d->m_lock);
        HWND h = static_cast<HWND>(::InterlockedCompareExchangePointer(reinterpret_cast<PVOID*>(&d->m_hwndNotify),
                                                                        nullptr, nullptr));
        if (h) ::PostMessageW(h, WM_LT_PROGRESS, 0, 0);
    }

    // UI thread: takes the newest snapshot (if any) into m_prog.
    void PullProgress()
    {
        ::AcquireSRWLockShared(&m_lock);
        try {
            if (m_sharedSeq != m_progSeq) {
                m_prog = m_shared;
                m_progSeq = m_sharedSeq;
            }
        } catch (...) {
        }
        ::ReleaseSRWLockShared(&m_lock);
        if (m_prog.waitEnded && !m_prog.debuggerAttached && !m_waitEndSeen) {
            m_waitEndSeen = true;   // the parent's timeout runs again from here (LoadTest.h)
            m_waitEndTick = ::GetTickCount();
        }
        if (m_prog.childPid) this->GetDlgItem(IDC_LT_COPYPID).EnableWindow(TRUE);
    }

    LRESULT OnProgress(UINT, WPARAM, LPARAM, BOOL&)
    {
        if (m_running) UpdateStatus();
        return 0;
    }

    void UpdateStatus()
    {
        const DWORD now = ::GetTickCount();
        const DWORD el = now - m_start;
        if (m_break && !m_cancelling) {
            try {
                PullProgress();
                const std::wstring s = BreakStatus(now);
                if (!s.empty()) {
                    this->SetDlgItemText(IDC_LT_STATUS, s.c_str());
                    this->SetDlgItemText(IDC_LT_BREAK,
                                         BreakLine(m_prog.childPid, m_prog.armed, m_prog.int3Address,
                                                   m_prog.originalEntry, m_prog.skipCode, m_prog.skipText, false)
                                             .c_str());
                    return;
                }
            } catch (...) {   // out of memory: the plain line below
            }
        }
        this->SetDlgItemText(IDC_LT_STATUS,
                             util::Format(m_cancelling ? L"Cancelling... %lu.%lu s"
                                                       : L"Running... %lu.%lu s (the test process is killed after %lu s)",
                                          static_cast<unsigned long>(el / 1000),
                                          static_cast<unsigned long>((el % 1000) / 100),
                                          static_cast<unsigned long>(loadtest::kDefaultTimeoutMs / 1000)).c_str());
    }

    // T29c (DECISIONS Q3): the status line of a break-on-entry run; "" = before the test process exists (the plain
    // "Running..." line then).
    std::wstring BreakStatus(DWORD now) const
    {
        const loadtest::BreakProgress& p = m_prog;
        if (!p.childPid) return std::wstring();
        const auto ul = [](DWORD v) { return static_cast<unsigned long>(v); };
        // T29f (review_T29 S7): both lines kept short (one line, SS_ENDELLIPSIS); PID and seconds come first
        if (p.debuggerAttached) {
            const DWORD el = now - m_start;
            return util::Format(L"Debugger attached to PID %lu: %lu.%lu s, no timeout (Cancel ends it).",
                                ul(p.childPid), ul(el / 1000), ul((el % 1000) / 100));
        }
        if (p.waitingForDebugger && !p.waitEnded) {
            const DWORD waited = now - p.waitStartTick;
            const DWORD total = p.waitSeconds * 1000;
            const DWORD left = waited >= total ? 0 : (total - waited + 999) / 1000;
            return util::Format(L"Waiting for a debugger: attach to PID %lu (%lu s left), else it loads normally.",
                                ul(p.childPid), ul(left));
        }
        // before the wait (the normal timeout runs from the start) or after it ended without a debugger (it runs
        // again from the end of the wait): the former "Running..." line
        const DWORD el = now - (m_waitEndSeen ? m_waitEndTick : m_start);
        return util::Format(L"Running... %lu.%lu s (the test process is killed after %lu s)%s", ul(el / 1000),
                            ul((el % 1000) / 100), ul(loadtest::kDefaultTimeoutMs / 1000),
                            m_waitEndSeen ? L"  No debugger attached." : L"");
    }

    // T29c: the break info line (IDC_LT_BREAK): PID, the int3 / original entry addresses to compare in the debugger,
    // or why no break was armed.
    static std::wstring BreakLine(DWORD pid, bool armed, uint64_t int3, uint64_t entry, const std::wstring& skipCode,
                                  const std::wstring& skipText, bool finished)
    {
        std::wstring s = util::Format(L"PID %lu  |  ", static_cast<unsigned long>(pid));
        if (armed)
            s += L"Break armed: int3 at " + Hex(int3) + L", original entry point " + Hex(entry);
        else if (!skipCode.empty())
            s += L"No break (" + skipCode + L"): " + skipText;
        else if (finished)
            s += L"No break was armed.";
        else
            s += L"The break is armed when the loader maps the DLL (WinDbg: after attaching, continue with g).";
        return s;
    }

    LRESULT OnTimer(UINT, WPARAM wParam, LPARAM, BOOL& handled)
    {
        if (wParam != kTimerId) {
            handled = FALSE;
            return 0;
        }
        if (!m_running) return 0;
        // S11: the worker has finished but WM_LT_DONE did not arrive (PostMessage failed): finish here.
        if (m_thread && ::WaitForSingleObject(m_thread, 0) == WAIT_OBJECT_0) {
            BOOL h = TRUE;
            OnDone(WM_LT_DONE, 0, 0, h);
            return 0;
        }
        UpdateStatus();
        return 0;
    }

    LRESULT OnDone(UINT, WPARAM, LPARAM, BOOL&)
    {
        if (m_done) return 0;   // the timer fallback (S11) and the posted message may both arrive
        m_done = true;
        if (m_thread) {
            ::WaitForSingleObject(m_thread, INFINITE);   // already past Run(): returns at once
            ::CloseHandle(m_thread);
            m_thread = nullptr;
        }
        m_running = false;
        this->KillTimer(kTimerId);
        const loadtest::Result& r = m_result;
        std::wstring status;
        std::wstring hint;
        switch (r.outcome) {
        case loadtest::Outcome::Loaded:     status = L"SUCCESS: the file loaded."; break;
        case loadtest::Outcome::LoadFailed:
            // T28b: decimal + hex; a one-sentence hint for the common codes. "FAILED: error <dec> " stays the prefix
            // (t15_tester.ps1 matches it).
            status = util::Format(L"FAILED: error %lu (0x%lX) - %s", static_cast<unsigned long>(r.loadError),
                                  static_cast<unsigned long>(r.loadError), loadtest::ErrorText(r.loadError).c_str());
            hint = loadtest::ErrorHintShort(r.loadError, r.mode == L"exe");
            break;
        case loadtest::Outcome::Timeout:
            status = util::Format(L"TIMEOUT: no result within %lu s, the test process was terminated.",
                                  static_cast<unsigned long>(loadtest::kDefaultTimeoutMs / 1000));
            break;
        case loadtest::Outcome::Cancelled:  status = L"CANCELLED: the test process was terminated."; break;
        case loadtest::Outcome::NoResult:   status = L"NO RESULT: the test process ended without reporting."; break;
        case loadtest::Outcome::LaunchFailed: status = L"The test process could not be started."; break;
        case loadtest::Outcome::NotRun:     status = L"Not run."; break;
        }
        if (r.outcome == loadtest::Outcome::NoResult && r.outputOverflow)
            status = L"NO RESULT: the test process sent too much output and was terminated.";
        if (m_workerFailure) { status = m_workerFailure; hint.clear(); }
        // T33a: an API-set forwarder the test process had loaded from the system directory is only a note in the report
        if (loadtest::HasInaccurateShadow(r)) status += L"  " + loadtest::ShadowWarning();
        // T28e (review_T28 G2): the status is one line with SS_ENDELLIPSIS, so the (optional) hint goes LAST: the shadow
        // warning and a "Copy failed" note (OnCopy) stay in front of it. m_statusText holds the line without the hint.
        try { m_statusText = status; m_statusHint = hint; } catch (...) { m_statusText.clear(); m_statusHint.clear(); }
        this->SetDlgItemText(IDC_LT_STATUS, hint.empty() ? status.c_str() : (status + L"  " + hint).c_str());
        try {
            m_report = ToCrLf(loadtest::FormatReport(r));
        } catch (...) {
            m_report = m_workerFailure ? m_workerFailure : L"internal error: the report could not be built.";
        }
        this->SetDlgItemText(IDC_LT_REPORT, m_report.c_str());
        if (m_break) {
            try {
                std::wstring b = BreakLine(r.childPid, r.breakArmed, r.breakInt3, r.breakEntry, r.breakSkipCode,
                                           r.breakSkipText, true);
                // S5: with a debugger attached a VEH skip means the debugger passed the int3 on (WinDbg gn)
                const bool dbg = r.debuggerSeenByParent || (r.debuggerAttached && !r.debuggerUnconfirmed);
                if (r.sawBreakHit)
                    b += util::Format(L"; hit %lu time(s)%s", static_cast<unsigned long>(r.breakHits),
                                      !r.breakVehHits ? L""
                                      : dbg           ? L" (the debugger passed it on: skipped)"
                                                      : L" (no debugger took it: skipped)");
                this->SetDlgItemText(IDC_LT_BREAK, b.c_str());
            } catch (...) {
            }
            this->GetDlgItem(IDC_LT_COPYPID).EnableWindow(r.childPid != 0);
        }
        // The frame's close logic (MainFrm.cpp CloseBlocked, FrameHost.h CLOSE CONTRACT) relies on this caption
        // change: a different Cancel caption counts as a new state and earns this dialog one more WM_CLOSE.
        this->SetDlgItemText(IDCANCEL, L"Close");
        this->GetDlgItem(IDCANCEL).EnableWindow(TRUE);
        this->GetDlgItem(IDC_LT_COPY).EnableWindow(TRUE);
        this->GetDlgItem(IDCANCEL).SetFocus();
        return 0;
    }

    LRESULT OnCancel(WORD, WORD, HWND, BOOL&)
    {
        if (m_running) {   // first Cancel / Esc / [x]: stop the test, keep the dialog for the result
            if (!m_cancelling) {
                m_cancelling = true;
                ::SetEvent(m_cancel);
                this->GetDlgItem(IDCANCEL).EnableWindow(FALSE);
                UpdateStatus();
            }
            return 0;
        }
        this->EndDialog(IDCANCEL);
        return 0;
    }

    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled)
    {
        // T17b1 (review_T15 re-review 2): a worker that finishes after the window is gone must not post to an
        // HWND value that may have been reused. A NULL hwnd posts to the worker's own (never read) queue.
        ::InterlockedExchangePointer(reinterpret_cast<PVOID*>(&m_hwndNotify), nullptr);
        bHandled = FALSE;   // CDialogResize / default processing continue
        return 0;
    }

    LRESULT OnCopy(WORD, WORD, HWND, BOOL&)
    {
        if (m_report.empty()) return 0;   // T17: no copy of the report here (a bad_alloc would escape the handler)
        // T17b1-fix1: shared helper (Clipboard.h): allocates before it touches the clipboard and retries a busy one.
        // A failure is shown in the status line (no message box: the frame's close logic watches this dialog).
        const wchar_t* note = nullptr;
        switch (ui::CopyTextToClipboardEx(m_hWnd, m_report)) {
        case ui::ClipResult::Ok: break;
        case ui::ClipResult::NoMemory: note = L"Copy failed: not enough memory."; break;
        case ui::ClipResult::Busy: note = L"Copy failed: the clipboard is in use by another program."; break;
        default: note = L"Copy failed."; break;
        }
        // T17 (review_T17b1 optional 1): a successful copy only rewrites the status line when an earlier failure note
        // is showing, and never with an empty m_statusText (cleared by an OOM in OnDone), so it cannot wipe the result.
        if (!note && (!m_noteShown || m_statusText.empty()))
            return 0;
        try {
            // T28e: the note before the error hint (the hint is the part that SS_ENDELLIPSIS may cut off)
            std::wstring s = m_statusText;
            if (note) s += std::wstring(L"  ") + note;
            if (!m_statusHint.empty()) s += L"  " + m_statusHint;
            this->SetDlgItemText(IDC_LT_STATUS, s.c_str());
        } catch (const std::bad_alloc&) {
            this->SetDlgItemText(IDC_LT_STATUS, note ? note : L"");
        }
        m_noteShown = (note != nullptr);
        return 0;
    }

    LRESULT OnCopyPid(WORD, WORD, HWND, BOOL&)
    {
        const DWORD pid = m_done ? m_result.childPid : m_prog.childPid;
        if (!pid) return 0;
        try {
            if (ui::CopyTextToClipboardEx(m_hWnd, util::Format(L"%lu", static_cast<unsigned long>(pid))) !=
                ui::ClipResult::Ok)
                ::MessageBeep(MB_ICONWARNING);   // no box: the frame's close logic watches this dialog
        } catch (...) {
            ::MessageBeep(MB_ICONWARNING);
        }
        return 0;
    }

    bool m_noteShown = false;   // the status line currently carries a "Copy failed" note
    std::wstring m_target;
    std::wstring m_child;
    HANDLE m_cancel = nullptr;
    HANDLE m_thread = nullptr;
    HWND m_hwndNotify = nullptr;
    HFONT m_font = nullptr;
    DWORD m_start = 0;
    bool m_running = false;
    bool m_cancelling = false;
    bool m_done = false;                         // OnDone ran (idempotence guard)
    const wchar_t* m_workerFailure = nullptr;   // set by the worker when Run threw (M2)
    loadtest::Result m_result;   // written by the worker; read only after WM_LT_DONE (thread joined)
    std::wstring m_report;
    std::wstring m_statusText;   // the result line shown in IDC_LT_STATUS after OnDone (without m_statusHint)
    std::wstring m_statusHint;   // T28e: ErrorHintShort, always appended last (it is the part that may be cut off)
    // T29c break on entry
    bool m_break = false;
    DWORD m_waitSec = 0;
    SRWLOCK m_lock = SRWLOCK_INIT;           // guards m_shared / m_sharedSeq (worker writes, UI reads)
    loadtest::BreakProgress m_shared;        // newest snapshot from OnBreakProgress
    unsigned m_sharedSeq = 0;
    loadtest::BreakProgress m_prog;          // UI thread copy (PullProgress)
    unsigned m_progSeq = 0;
    bool m_waitEndSeen = false;              // the wait ended without a debugger (UI's view)
    DWORD m_waitEndTick = 0;
};

} // namespace

namespace LoadTestDlg {

bool Run(HWND hWndOwner, const std::wstring& targetFile, const bool* closePending)
{
    std::wstring target = targetFile;
    if (target.empty() && !BrowseTarget(hWndOwner, &target)) return true;   // user cancelled: handled
    if (closePending && *closePending) return true;   // the frame is closing: the picked file is not tested (T-EXIT)
    const std::wstring full = util::FullPath(target);
    if (!full.empty()) target = full;

    WORD machine = 0;
    bool isDll = false;
    std::wstring err;
    if (!loadtest::ReadTargetInfo(target, &machine, &isDll, &err)) {
        ::MessageBoxW(hWndOwner, (L"Cannot load-test\n" + target + L"\n\n" + err).c_str(), kCaption,
                      MB_OK | MB_ICONERROR);
        return true;
    }
    const std::wstring child = loadtest::LocateChildExe(machine, SelfExePath(), nullptr, &err);
    if (child.empty()) {
        ::MessageBoxW(hWndOwner, (L"Cannot load-test\n" + target + L"\n\n" + err).c_str(), kCaption,
                      MB_OK | MB_ICONERROR);
        return true;
    }

    std::wstring warn = L"Load Test really loads this file with LoadLibraryEx in a separate test process:\n\n" + target +
                        L"\n\nThe DllMain (and TLS callbacks) of the file and of every DLL it depends on WILL RUN in "
                        L"that process";
    warn += isDll ? L"." : L" (for an EXE the imports are loaded; its entry point is not called).";
    // S10: system error boxes are suppressed in the test process, but code of the file can still show its own
    // message boxes or windows (no UI restrictions are put on the test process).
    warn += L"\nCode of the file may show its own message boxes or windows.";
    warn += util::Format(L"\nOnly continue if you trust the file and its dependencies.\n\nTest process (%s): %s\n"
                         L"It is terminated after %lu s or when you press Cancel.\n\nContinue?",
                         machine == IMAGE_FILE_MACHINE_AMD64 ? L"x64" : L"x86", child.c_str(),
                         static_cast<unsigned long>(loadtest::kDefaultTimeoutMs / 1000));
    // T29c (DECISIONS Q1): a dialog with the same caption and text plus the break-on-entry option (Cancel = default)
    // T30a: the wait for a debugger is set in the dialog (up-down control: make sure its class is registered)
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_UPDOWN_CLASS };
    ::InitCommonControlsEx(&icc);
    CLoadTestConfirmDlg confirm(warn, isDll, InitialWaitDebuggerSec());
    if (confirm.DoModal(hWndOwner) != IDOK) return true;
    if (closePending && *closePending) return true;   // the frame started closing meanwhile: nothing is started

    CLoadTestDlg dlg(target, child, confirm.breakOnEntry,
                     confirm.breakOnEntry ? confirm.waitSec : loadtest::kDefaultWaitDebuggerSec);
    dlg.DoModal(hWndOwner);
    dlg.Join();
    return true;
}

}  // namespace LoadTestDlg

int RunLoadTestMode(const std::wstring& file, const std::wstring& pipeName)
{
    return loadtest::ChildMain(file, pipeName);
}
