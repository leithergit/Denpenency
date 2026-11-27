// MainFrm.cpp - the main frame (T8; multi-tab since T18b3). See MainFrm.h for the design notes and
// internal design notes for the multi-document contract (sections referenced as "md x.y").
#include "MainFrm.h"
#include "resource.h"
#include "Dpi.h"
#include "Icons.h"
#include "Settings.h"
#include "Dialogs.h"
#include "Extras.h"
#include "LoadTestDlg.h"
#include "CopyDepsDlg.h"
#include "Clipboard.h"
#include "util/Path.h"
#include "util/Str.h"
#include <shellapi.h>
#include <commdlg.h>
#include <algorithm>
#include <cstdio>
#include <cwchar>

namespace {

IFrameHost* g_frameHost = nullptr;   // GetFrameHost(): set while the frame window exists (UI thread only)

std::wstring LoadStr(UINT id)
{
    wchar_t buf[512] = L"";
    int n = ::LoadStringW(ATL::_AtlBaseModule.GetResourceInstance(), id, buf, 512);
    return std::wstring(buf, n > 0 ? static_cast<size_t>(n) : 0);
}

// Tree / list font from Settings (FrameHost.h 3.): empty face = the UI font; otherwise face at size pt.
HFONT CreateListFont(UINT dpi)
{
    const Settings::Data& s = Settings::Get();
    if (!s.listFontFace.empty() && s.listFontFace.size() < LF_FACESIZE) {
        LOGFONTW lf = {};
        lf.lfHeight = -::MulDiv(s.listFontSize > 0 ? s.listFontSize : 9, static_cast<int>(dpi), 72);
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfOutPrecision = OUT_DEFAULT_PRECIS;
        lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
        lf.lfQuality = DEFAULT_QUALITY;
        lf.lfPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
        ::wcsncpy_s(lf.lfFaceName, s.listFontFace.c_str(), _TRUNCATE);
        if (HFONT h = ::CreateFontIndirectW(&lf))
            return h;
    }
    return Dpi::CreateUiFont(dpi);
}

// Let WM_DROPFILES through when the process runs elevated (UIPI): explorer.exe (medium integrity) drags
// into an elevated window only with this filter. WM_COPYDATA is deliberately NOT allowed: the frame has no
// handler for it and must not accept data from lower-integrity processes. ChangeWindowMessageFilterEx
// (per window) exists since Win7 RTM and is preferred; the process-wide ChangeWindowMessageFilter (Vista+)
// is only a fallback. Both are resolved dynamically (no static import).
void AllowDropMessages(HWND hWnd)
{
    static const UINT kMsgs[] = { WM_DROPFILES, 0x0049 /* WM_COPYGLOBALDATA */ };
    HMODULE hUser = ::GetModuleHandleW(L"user32.dll");
    if (!hUser)
        return;
    typedef BOOL (WINAPI *PfnEx)(HWND, UINT, DWORD, void*);
    typedef BOOL (WINAPI *PfnOld)(UINT, DWORD);
    PfnEx pEx = reinterpret_cast<PfnEx>(reinterpret_cast<void*>(::GetProcAddress(hUser, "ChangeWindowMessageFilterEx")));
    if (pEx) {
        for (UINT m : kMsgs)
            pEx(hWnd, m, 1 /* MSGFLT_ALLOW */, nullptr);
        return;
    }
    PfnOld pOld = reinterpret_cast<PfnOld>(reinterpret_cast<void*>(::GetProcAddress(hUser, "ChangeWindowMessageFilter")));
    if (pOld) {
        for (UINT m : kMsgs)
            pOld(m, 1 /* MSGFLT_ADD */);
    }
}

TBBUTTON MakeButton(int image, int command, BYTE style)
{
    TBBUTTON b;
    ::ZeroMemory(&b, sizeof(b));
    b.iBitmap = image;
    b.idCommand = command;
    b.fsState = TBSTATE_ENABLED;
    b.fsStyle = style;
    return b;
}

TBBUTTON MakeSeparator()
{
    TBBUTTON b;
    ::ZeroMemory(&b, sizeof(b));
    b.fsStyle = BTNS_SEP;
    return b;
}

// ---- T-EXIT: modal-dialog aware WM_CLOSE (see CMainFrame::OnClose and internal design notes)
const UINT_PTR kCloseRetryTimer = 0x7E17;
const UINT kCloseRetryMs = 100;
// ---- T18b3 (md 5.1): the idle executor's retry timer. Its WM_TIMER does nothing: it only produces an idle message,
// so that OnIdle (the executor's only caller) runs again once a nested pump has ended.
const UINT_PTR kIdleWorkTimer = 0x7E18;
const UINT kIdleWorkMs = 100;

// Marks a frame command that runs a modal UI (GetOpenFileNameW, Load Test, settings ...): a WM_CLOSE in between
// is deferred even before / after the dialog window exists.
struct ModalScope {
    int& depth;
    explicit ModalScope(int& d) : depth(d) { ++depth; }
    ~ModalScope() { --depth; }
    ModalScope(const ModalScope&) = delete;
    ModalScope& operator=(const ModalScope&) = delete;
};

// T18b3: m_executing for the duration of one RunPendingWork (reset on every exit path).
struct ExecScope {
    bool& flag;
    explicit ExecScope(bool& f) noexcept : flag(f) { flag = true; }
    ~ExecScope() { flag = false; }
    ExecScope(const ExecScope&) = delete;
    ExecScope& operator=(const ExecScope&) = delete;
};

// T17b1 (review_T9 R1-1): the depth counter is released on every exit path (an exception from a recipient or from
// the snapshot copy would otherwise leave m_broadcasting > 0 for good: every later DONE / FAILED would be deferred
// and never flushed).
struct BroadcastDepth {
    int& depth;
    explicit BroadcastDepth(int& d) : depth(d) { ++depth; }
    ~BroadcastDepth() { --depth; }
    BroadcastDepth(const BroadcastDepth&) = delete;
    BroadcastDepth& operator=(const BroadcastDepth&) = delete;
};

struct OwnedDialogs {
    HWND frame;
    const std::vector<HWND>* modeless;
    std::vector<HWND> found;
};

// Dialog-class (#32770: DialogBox, MessageBox, the common file dialog, SHBrowseForFolder) top-level windows of
// the UI thread owned - directly or through other windows - by the frame, registered modeless dialogs excluded.
BOOL CALLBACK CollectOwnedDialog(HWND h, LPARAM lp)
{
    OwnedDialogs* d = reinterpret_cast<OwnedDialogs*>(lp);
    if (std::find(d->modeless->begin(), d->modeless->end(), h) != d->modeless->end())
        return TRUE;
    wchar_t cls[16] = L"";
    if (::GetClassNameW(h, cls, 16) == 0 || ::lstrcmpW(cls, L"#32770") != 0)
        return TRUE;
    int guard = 0;
    for (HWND o = ::GetWindow(h, GW_OWNER); o != nullptr && guard < 64; o = ::GetWindow(o, GW_OWNER), ++guard) {
        if (o == d->frame) {
            d->found.push_back(h);
            break;
        }
    }
    return TRUE;
}

// md 6.4: path keys are compared with CompareStringOrdinal (Vista+ kernel32) ignoring case, so non-ASCII letters
// match too (util::NormalizeKey only lower-cases ASCII).
bool SameKey(const std::wstring& a, const std::wstring& b) noexcept
{
    if (a.empty() || b.empty() || a.size() != b.size())
        return false;
    return ::CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) ==
           CSTR_EQUAL;
}

}  // namespace

// ------------------------------------------------------------------------------------------ CDocTabView (DocTabs.h)

LRESULT CDocTabView::OnSelChanging(int, LPNMHDR, BOOL&)
{
    // md 5.1: a user switch is vetoed here (never in TBVN_PAGEACTIVATED), so the strip and the page always agree.
    if (!m_frame.CanSwitchTab()) {
        if (m_frame.m_status.m_hWnd)
            m_frame.m_status.SetPaneText(ID_DEFAULT_PANE, L"Busy - try again");
        return TRUE;
    }
    if (DocView* v = PageView(m_nActivePage))
        v->RememberFocus();
    return FALSE;
}

LRESULT CDocTabView::OnTabMButtonUp(UINT, WPARAM, LPARAM lParam, BOOL& bHandled)
{
    const POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    if (const DocView* v = PageView(TabHitTest(pt)))   // T23a: the tab whose painted shape is under the mouse
        m_frame.RequestCloseView(v->Id());   // queued (md 1.6)
    bHandled = FALSE;
    return 0;
}

// ------------------------------------------------------------------------------------------ creation

CMainFrame::CMainFrame() : m_tabs(*this)
{
}

HWND CMainFrame::CreateFrame(int nCmdShow, const std::vector<std::wstring>& initialFiles)
{
    Settings::Load();
    m_initialFiles = initialFiles;

    // The window icons (big + small, frames picked for the DPI) are set with WM_SETICON in OnCreate / ApplyDpi (T19b).
    UINT sysDpi = Dpi::ForSystem();

    m_baseTitle = LoadStr(IDS_APP_TITLE);
#ifdef _WIN64
    m_baseTitle += L" (x64)";
#else
    m_baseTitle += L" (x86)";
#endif

    const Settings::Data& s = Settings::Get();
    int w = Dpi::Scale(1100, sysDpi);
    int h = Dpi::Scale(700, sysDpi);
    WINDOWPLACEMENT wp = {};
    bool havePlacement = false;
    if (s.hasPlacement) {
        wp = s.placement;
        wp.length = sizeof(wp);
        Settings::ClampPlacement(wp);
        w = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
        h = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
        havePlacement = (w > 0 && h > 0);
        if (!havePlacement) {
            w = Dpi::Scale(1100, sysDpi);
            h = Dpi::Scale(700, sysDpi);
        }
    }

    // x/y = CW_USEDEFAULT; CreateWindowEx receives (right-left) / (bottom-top) as the size.
    RECT rc = { CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT + w, CW_USEDEFAULT + h };
    HMENU hMenu = ::LoadMenuW(ATL::_AtlBaseModule.GetResourceInstance(), MAKEINTRESOURCEW(IDR_MAINMENU));
    if (!hMenu)
        return nullptr;
    HWND hWnd = Create(nullptr, rc, m_baseTitle.c_str(), 0, 0, hMenu);   // the window owns hMenu on success
    if (!hWnd) {
        if (hMenu && ::IsMenu(hMenu))   // DestroyWindow may already have destroyed it
            ::DestroyMenu(hMenu);
        DetachFromThread();   // do not rely on WM_DESTROY having been delivered for a failed WM_CREATE
        return nullptr;
    }

    if (havePlacement) {
        bool maximized = (wp.showCmd == SW_SHOWMAXIMIZED);
        wp.showCmd = maximized ? SW_SHOWMAXIMIZED : (nCmdShow == SW_SHOWDEFAULT ? SW_SHOWNORMAL : nCmdShow);
        SetWindowPlacement(&wp);
    } else {
        ShowWindow(nCmdShow);
    }
    UpdateWindow();

    if (!m_initialFiles.empty())
        PostMessage(WM_APP_OPENINITIAL);
    return hWnd;
}

IFrameHost* GetFrameHost()
{
    return g_frameHost;
}

BOOL CMainFrame::PreTranslateMessage(MSG* pMsg)
{
    // Modeless dialogs first (Tab / Esc / Enter / mnemonics), then the frame accelerators. Work on a copy: a
    // dialog may destroy itself inside IsDialogMessage (Esc -> IDCANCEL) and call RemoveModeless().
    if (!m_modeless.empty()) {
        const std::vector<HWND> snapshot = m_modeless;
        for (HWND h : snapshot) {
            if (!::IsWindow(h)) {
                RemoveModeless(h);
                continue;
            }
            if (::IsDialogMessage(h, pMsg))
                return TRUE;
        }
    }
    return BaseFrame::PreTranslateMessage(pMsg);   // accelerators (m_hAccel)
}

void CMainFrame::AddModeless(HWND hDlg)
{
    // Only windows of this thread: IsDialogMessage on a foreign window would be meaningless.
    if (!hDlg || !::IsWindow(hDlg) || ::GetWindowThreadProcessId(hDlg, nullptr) != ::GetCurrentThreadId())
        return;
    if (std::find(m_modeless.begin(), m_modeless.end(), hDlg) == m_modeless.end())
        m_modeless.push_back(hDlg);
}

void CMainFrame::RemoveModeless(HWND hDlg)
{
    m_modeless.erase(std::remove(m_modeless.begin(), m_modeless.end(), hDlg), m_modeless.end());
}

LRESULT CMainFrame::OnAddModelessMsg(UINT, WPARAM, LPARAM lParam, BOOL& bHandled)
{
    AddModeless(reinterpret_cast<HWND>(lParam));
    bHandled = TRUE;
    return 0;
}

LRESULT CMainFrame::OnRemoveModelessMsg(UINT, WPARAM, LPARAM lParam, BOOL& bHandled)
{
    RemoveModeless(reinterpret_cast<HWND>(lParam));
    bHandled = TRUE;
    return 0;
}

void CMainFrame::DetachFromThread()
{
    WTL::CMessageLoop* pLoop = _Module.GetMessageLoop();
    if (pLoop) {
        pLoop->RemoveMessageFilter(this);
        pLoop->RemoveIdleHandler(this);
    }
    if (g_frameHost == static_cast<IFrameHost*>(this))
        g_frameHost = nullptr;
    m_modeless.clear();   // the dialogs are owned by the frame and die with it
    m_openQueue.clear();
}

// md 5.1: WTL's CMessageLoop::Run calls idle handlers only from the top-level loop, when the queue is empty - never
// from a nested pump (DialogBox, MessageBox, TrackPopupMenu, file dialogs, ShellExecuteW/COM, PeekMessage). So no
// window procedure of a view / pane / dialog / control is on the stack here: the ONE place where tabs are opened,
// closed and destroyed and the facade is published.
BOOL CMainFrame::OnIdle()
{
    FlushDeferredAnalysis();   // only posts (T9; non-empty when the queue refused a re-post)
    RunPendingWork();          // the executor: its ONLY call site (I11, G1)
    m_reaper.Reap();           // close the handles of retired workers / disposers that have ended
    UpdateCopyUi();            // T21: toolbar state that follows the tree selection (UIEnable only)
    UIUpdateToolBar();
    UIUpdateStatusBar();
    return FALSE;
}

LRESULT CMainFrame::OnCreate(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    m_hAccel = WTL::AtlLoadAccelerators(IDR_MAINACCEL);
    m_maxConcurrent = Settings::GetInt(L"Options", L"MaxConcurrentAnalyses", 4, 1, 16);   // md 4 / D7
    // T17b1 (review_T9 R1-2 / review_TEXIT Q1): the vectors touched by handlers that must not fail get their
    // capacity now (a failed reserve only means that the fallbacks in DeferAnalysisMsg / CloseBlocked / the request
    // functions apply). md 2.1 O4: the deferred list holds up to 2 x MaxConcurrentAnalyses + 8 entries.
    try {
        m_deferredAnalysis.reserve(static_cast<size_t>(2 * m_maxConcurrent + 8));
        m_closeSent.reserve(8);
        m_pendingCloses.reserve(16);
        m_pendingRefresh.reserve(8);
        m_runQueue.reserve(16);
        m_views.reserve(8);
    } catch (const std::bad_alloc&) {
    }
    g_frameHost = this;

    WTL::CMessageLoop* pLoop = _Module.GetMessageLoop();
    if (pLoop) {
        pLoop->AddMessageFilter(this);
        pLoop->AddIdleHandler(this);
    }

    m_dpi = Dpi::ForWindow(m_hWnd);
    UpdateAppIcons();
    m_font = Dpi::CreateUiFont(m_dpi);
    m_listFont = CreateListFont(m_dpi);
    const Settings::Data& s = Settings::Get();

    // ---- status bar: status text | modules | problems | elapsed
    m_status.Create(m_hWnd, L"");
    m_hWndStatusBar = m_status;
    m_status.SetFont(m_font);
    {
        int panes[] = { ID_DEFAULT_PANE, IDS_PANE_MODULES, IDS_PANE_PROBLEMS, IDS_PANE_ELAPSED };
        m_status.SetPanes(panes, 4, false);
    }
    if (!s.statusBar)
        m_status.ShowWindow(SW_HIDE);

    // ---- rebar + toolbar
    CreateSimpleReBar(ATL_SIMPLE_REBAR_NOBORDER_STYLE);
    BuildToolbar();
    UIAddToolBar(m_tb);

    // ---- the tab view (T18b3, md 1.1): hidden until the first tab; its pages are the DocView windows
    if (!m_tabs.Create(m_hWnd, rcDefault, nullptr, WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, kTabsCtrlId))
        return -1;

    // ---- welcome view is the client while no tab is open
    if (!m_welcome.Create(m_hWnd))
        return -1;
#ifdef _DEBUG
    // Test hook (FrameHost.h): fail the creation after Settings were loaded but before the MRU is filled.
    if (::GetEnvironmentVariableW(L"DW32_TEST_FAIL_CREATE", nullptr, 0) != 0)
        return -1;
#endif
    ApplyFonts();   // also the tab strip (md 1.1 S12)
    ShowDocumentView(false);

    // ---- recent files (INI through Settings, never the registry)
    FindRecentMenu();
    for (size_t i = s.mru.size(); i-- > 0;)
        m_mru.AddToList(s.mru[i].c_str());   // oldest first, newest ends up on top

    // ---- drag & drop (also when elevated)
    DragAcceptFiles(TRUE);
    AllowDropMessages(m_hWnd);

    SyncUiState();
    SetStatus(LoadStr(IDS_STATUS_WELCOME));
    UpdatePanes();
    UpdateTitle();
    UpdateDocUi();   // T9-fix (test_T9 D1): File > Cancel Analysis disabled at start-up (UPDUI default: enabled)

    m_created = true;
    bHandled = TRUE;
    return 0;
}

// md 5.4: no DocView / pane frame is on the stack here (CloseBlocked defers WM_CLOSE while one is, I11), and neither
// the executor nor a broadcast runs. One shared join budget for every document, the retired workers and the model
// disposers; a thread that misses it -> WorkersAbandoned() -> ExitProcess path (App.cpp).
LRESULT CMainFrame::OnDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    m_destroying = true;   // OnTabActivated / RequestIdleWork do nothing from now on
    DW32_VERIFY(DocView::TotalDispatchDepth() == 0 && !m_executing && m_broadcasting == 0);
    DetachFromThread();
    KillTimer(kIdleWorkTimer);
    m_idleTimerOn = false;

    // 1. every gate closed and every job cancelled first: all workers stop in parallel
    for (const std::unique_ptr<DocView>& v : m_views)
        v->m_doc.BeginShutdown();
    // 2. one deadline; EVERY document is shut down (S4: no short-circuit - an un-shut document keeps its channel
    //    open and its queued DONE results leak). The DONE results queued for the views go to the reaper's
    //    disposer threads (review_T18b1 suggestion 2), joined below within the same deadline.
    const DWORD deadline = ::GetTickCount() + Document::kExitJoinBudgetMs;
    bool allJoined = true;
    for (const std::unique_ptr<DocView>& v : m_views) {
        const bool ok = v->m_doc.Shutdown(deadline, &m_reaper);
        allJoined = ok && allJoined;
    }
    // T9: results deferred during a broadcast and never re-posted: freed off the UI thread as well.
    for (const DeferredAnalysisMsg& d : m_deferredAnalysis)
        if (d.msg == WM_APP_ANALYSIS_DONE)
            m_reaper.DisposeAsync(std::unique_ptr<DepGraph>(reinterpret_cast<DepGraph*>(d.lParam)));
    m_deferredAnalysis.clear();

    // A failed WM_CREATE also ends up here: the MRU / splitters were never set up, so saving now would wipe
    // the recent-file list (and the placement) in the INI. Before the views are destroyed (splitter ratios).
    if (m_created)
        SaveState();

    // 3. the tab view and every DocView / pane window (the frame and the fonts are still alive). CTabView's
    //    WM_DESTROY removes all pages: TBVN_PAGEACTIVATED(-1) only clears m_active (m_destroying).
    if (m_tabs.m_hWnd)
        m_tabs.DestroyWindow();
    m_hWndClient = m_welcome.m_hWnd;
    // 4. the N models on disposer threads (S4: never synchronously on the UI thread after the window is gone)
    for (const std::unique_ptr<DocView>& v : m_views)
        m_reaper.DisposeAsync(v->m_doc.TakeModel());
    // 5. the same deadline for the retired workers and every disposer
    allJoined = m_reaper.JoinAll(deadline) && allJoined;
    m_workersAbandoned = !allJoined || m_reaper.Abandoned();
    // review_T18a H1: m_published / m_active are cleared here outside the executor - deliberately no
    // "Closing was sent" check (no notification is sent while the frame is being destroyed).
    m_published = nullptr;
    m_active = nullptr;

    if (m_tb.m_hWnd)
        m_tb.SetImageList(nullptr);
    if (m_imgs) {
        ::ImageList_Destroy(m_imgs);
        m_imgs = nullptr;
    }
    if (m_hWnd) {   // the window icons are ours (UpdateAppIcons)
        SendMessage(WM_SETICON, ICON_BIG, 0);
        SendMessage(WM_SETICON, ICON_SMALL, 0);
    }
    if (m_iconBig) {
        ::DestroyIcon(m_iconBig);
        m_iconBig = nullptr;
    }
    if (m_iconSmall) {
        ::DestroyIcon(m_iconSmall);
        m_iconSmall = nullptr;
    }
    // Panes keep a plain reference to the font: they are destroyed above already.
    if (m_font) {
        ::DeleteObject(m_font);
        m_font = nullptr;
    }
    if (m_listFont) {
        ::DeleteObject(m_listFont);
        m_listFont = nullptr;
    }
#ifdef _DEBUG
    if (m_dbgTabFont) {   // test hook 38
        ::DeleteObject(m_dbgTabFont);
        m_dbgTabFont = nullptr;
    }
#endif

    ::PostQuitMessage(0);
    bHandled = TRUE;   // do NOT fall through to WTL's PostQuitMessage(1)
    return 0;
}

// T-EXIT (root cause in internal design notes): the default WM_CLOSE handling is DestroyWindow(frame),
// which first destroys every window the frame owns - including a modal dialog that is running right now. The
// common file dialog runs a nested message loop inside its WM_INITDIALOG (CExplorerBrowser::BrowseObject waits
// for the shell view of the initial folder); a WM_CLOSE posted to the frame is dispatched there, the dialog and
// its CExplorerBrowser are torn down under the still running BrowseObject, which then makes a pure virtual
// call -> ucrtbase abort() -> fail-fast 0xC0000409. So while a modal dialog is up the close is deferred: the
// innermost dialog that is ready (visible, enabled = waiting in its modal loop, never one still initialising)
// gets a WM_CLOSE (same as its [x] / Esc), and the frame closes once no dialog is left.
//
// By design there is NO upper bound on the wait (T-EXITb): a dialog that ignores WM_CLOSE (the Yes/No overwrite
// prompt of a save dialog has no IDCANCEL), hangs, or is blocked by another thread / process keeps the frame
// open until the user answers it. Forcing DestroyWindow would bring the crash back, so a plain WM_CLOSE (taskkill
// without /f, taskbar close) waits for the visible dialog. Log-off / shutdown is not affected: it goes through
// WM_QUERYENDSESSION / WM_ENDSESSION and never sends WM_CLOSE.
// A dialog gets our WM_CLOSE once per "Cancel is usable" state (m_closeSent). One that ignores it and stays
// open with Cancel enabled (the Yes/No prompt has none) is not re-poked: DefDlgProc would beep on every 100 ms
// retry. One that turns the WM_CLOSE into IDCANCEL and then disables Cancel (the Load Test progress dialog until
// its test process is gone) is skipped while Cancel is disabled (it would beep as well) and gets one more
// WM_CLOSE once Cancel is back (there: captioned "Close") - otherwise it would stay open for good and so would
// the frame. The disabled phase can be shorter than the retry interval, so a changed Cancel caption counts as
// a new state as well.
// A minimised frame hides its owned dialogs (IsWindowVisible == false, indistinguishable from "still
// initialising"), so the close would spin until the user restores it: the frame is restored instead (once per
// pending close, m_closeRestored - the user may minimise it again while waiting) so that the dialog being waited
// for is visible.
// T18b3 (md 5.4 S2 / G2): the close is also blocked while the idle executor runs, while a document broadcast runs
// (a recipient may pump messages) and while any DocView / pane handler is on the stack (a pane's DoModal,
// MessageBox or ShellExecuteW pump). These conditions are APPENDED to the return expression only: the owned
// dialogs (e.g. a pane's Properties) still get their WM_CLOSE above, end, and the retry then closes the frame.
bool CMainFrame::CloseBlocked()
{
    // T17b1 (review_TEXIT O1): a menu loop (menu bar, a pane's context menu: TrackPopupMenu) is a modal loop of this
    // thread too; destroying the frame under it would leave TrackPopupMenu's callers (ModuleTree / ModuleList /
    // SymbolList) running on destroyed panes. EndMenu() leaves the loop (we are on the UI thread, inside it); the
    // WM_CLOSE is then handled like any deferred one (retry timer).
    bool menuEnded = false;
    GUITHREADINFO gti = {};
    gti.cbSize = sizeof(gti);
    if (::GetGUIThreadInfo(::GetCurrentThreadId(), &gti) && (gti.flags & GUI_INMENUMODE) != 0) {
        ::EndMenu();
        menuEnded = true;
    }
    OwnedDialogs d = { m_hWnd, &m_modeless, {} };
    ::EnumThreadWindows(::GetCurrentThreadId(), CollectOwnedDialog, reinterpret_cast<LPARAM>(&d));
    // forget dialogs that are gone (their HWND values may be reused)
    for (size_t i = m_closeSent.size(); i-- > 0;) {
        if (std::find(d.found.begin(), d.found.end(), m_closeSent[i].h) == d.found.end())
            m_closeSent.erase(m_closeSent.begin() + static_cast<std::ptrdiff_t>(i));
    }
    if (!d.found.empty() && !m_closeRestored && ::IsIconic(m_hWnd)) {
        m_closeRestored = true;
        ::ShowWindow(m_hWnd, SW_RESTORE);
    }
    for (HWND h : d.found) {
        bool ownsDialog = false;
        for (HWND e : d.found) {
            if (::GetWindow(e, GW_OWNER) == h) {
                ownsDialog = true;
                break;
            }
        }
        if (ownsDialog || !::IsWindowVisible(h) || !::IsWindowEnabled(h))
            continue;
        const auto sent = std::find_if(m_closeSent.begin(), m_closeSent.end(), [h](const CloseSent& s) { return s.h == h; });
        const HWND cancel = ::GetDlgItem(h, IDCANCEL);
        if (cancel && !::IsWindowEnabled(cancel)) {   // WM_CLOSE would only beep; ask again once Cancel is back
            if (sent != m_closeSent.end())
                m_closeSent.erase(sent);
            continue;
        }
        // The caption tells "Cancel" (we asked, it is going away) from "Close" (its test is over, it needs another
        // WM_CLOSE): the disabled phase in between can be shorter than the 100 ms retry and then goes unseen.
        wchar_t caption[64] = {};
        if (cancel)
            ::GetWindowTextW(cancel, caption, static_cast<int>(_countof(caption)));
        if (sent != m_closeSent.end()) {
            if (wcscmp(sent->cancelText, caption) == 0)
                continue;
            wcscpy_s(sent->cancelText, caption);   // fixed buffer: nothing here can throw (review_TEXIT Q1)
        } else {
            CloseSent cs = {};
            cs.h = h;
            wcscpy_s(cs.cancelText, caption);
            try {
                m_closeSent.push_back(cs);   // capacity reserved in OnCreate; if it still fails, the WM_CLOSE
                                             // below is simply sent again on the next retry (a beep at worst)
            } catch (const std::bad_alloc&) {
            }
        }
        ::PostMessageW(h, WM_CLOSE, 0, 0);   // DefDlgProc: IDCANCEL if Cancel is enabled
    }
    return menuEnded || !d.found.empty() || m_modalDepth > 0
        || m_executing || m_broadcasting > 0 || DocView::TotalDispatchDepth() > 0;   // T18b3 (G2): appended only
}

// T17b1 (review_TEXIT O2): log-off / shutdown sends WM_QUERYENDSESSION / WM_ENDSESSION, never WM_CLOSE, and the
// process may be terminated right after the WM_ENDSESSION(TRUE) handler returns: persist the window state and the
// MRU now (SaveState is only INI writes; no window is destroyed here, the OS ends the process).
LRESULT CMainFrame::OnEndSession(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    if (wParam != FALSE && m_created)
        SaveState();
    bHandled = FALSE;   // default processing (returns 0)
    return 0;
}

LRESULT CMainFrame::OnClose(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    if (CloseBlocked()) {
        if (!m_closePending) {
            m_closePending = true;
            SetTimer(kCloseRetryTimer, kCloseRetryMs);
        }
        bHandled = TRUE;   // no DestroyWindow under the running dialog; OnTimer posts WM_CLOSE again
        return 0;
    }
    if (m_closePending) {
        KillTimer(kCloseRetryTimer);
        m_closePending = false;
    }
    m_closeSent.clear();
    m_closeRestored = false;
    bHandled = FALSE;   // DefWindowProc -> DestroyWindow -> OnDestroy
    return 0;
}

LRESULT CMainFrame::OnTimer(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    if (wParam == kIdleWorkTimer)
        return 0;   // G1: does nothing - its only purpose is the idle message that makes WTL call OnIdle again
    if (wParam != kCloseRetryTimer) {
        bHandled = FALSE;
        return 0;
    }
    if (m_closePending)
        PostMessage(WM_CLOSE);   // re-evaluated by OnClose
    else
        KillTimer(kCloseRetryTimer);
    return 0;
}

// G1: the two wake-up messages only produce an idle message (WM_APP_* are idle messages for WTL's Run); they never
// run the executor or any of its steps themselves.
LRESULT CMainFrame::OnIdleWake(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    m_wakePosted = false;
    bHandled = TRUE;
    return 0;
}

LRESULT CMainFrame::OnOpenRequest(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    bHandled = TRUE;   // kept message number (FrameHost.h 8.); does nothing
    return 0;
}

void CMainFrame::SaveState()
{
    Settings::Data& s = Settings::Get();

    WINDOWPLACEMENT wp = {};
    wp.length = sizeof(wp);
    if (GetWindowPlacement(&wp)) {
        bool maximized = (wp.showCmd == SW_SHOWMAXIMIZED) ||
            (wp.showCmd == SW_SHOWMINIMIZED && (wp.flags & WPF_RESTORETOMAXIMIZED) != 0);
        wp.showCmd = maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        s.placement = wp;
        s.hasPlacement = true;
    }

    // md 1.4: the active view's ratios; without a tab Settings keeps the last ones (written whenever a view was
    // deactivated or closed, OnTabActivated).
    if (m_active)
        m_active->SaveRatios(s);

    SaveMru();
    Settings::Save();
}

// ------------------------------------------------------------------------------------------ DPI / fonts

void CMainFrame::ApplyFonts()
{
    if (m_status.m_hWnd)
        m_status.SetFont(m_font);
    m_welcome.SetFont(m_font);
    if (m_tabs.m_hWnd)
        m_tabs.SetFont(m_font, TRUE);   // S12: CTabViewImpl re-measures the tab height and re-lays out
    HFONT list = m_listFont ? m_listFont : m_font;
    for (const std::unique_ptr<DocView>& v : m_views) {   // R9: hidden views too
        v->ApplyFont(list);
        v->SetUiFont(m_font);
    }
}

void CMainFrame::RebuildListFont()
{
    HFONT oldList = m_listFont;
    m_listFont = CreateListFont(m_dpi);
    ApplyFonts();
    if (oldList)
        ::DeleteObject(oldList);
}

void CMainFrame::ApplyDpi(UINT dpi)
{
    if (dpi == 0)
        return;
    m_dpi = dpi;

    HFONT oldFont = m_font;
    HFONT oldList = m_listFont;
    m_font = Dpi::CreateUiFont(dpi);
    m_listFont = CreateListFont(dpi);
    ApplyFonts();   // every view and the tab strip first, then the old fonts go
    if (oldFont)
        ::DeleteObject(oldFont);
    if (oldList)
        ::DeleteObject(oldList);
    for (const std::unique_ptr<DocView>& v : m_views)
        v->OnDpiChanged(dpi);   // the panes

    UpdateAppIcons();
    BuildToolbar();
    for (const std::unique_ptr<DocView>& v : m_views)
        v->SetupSplitterMetrics(dpi);

    int panes[] = { ID_DEFAULT_PANE, IDS_PANE_MODULES, IDS_PANE_PROBLEMS, IDS_PANE_ELAPSED };
    m_status.SetPanes(panes, 4, false);   // re-measured with the new font

    UpdateLayout();
}

LRESULT CMainFrame::OnDpiChanged(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    const RECT* prc = reinterpret_cast<const RECT*>(lParam);
    if (prc) {
        SetWindowPos(nullptr, prc->left, prc->top, prc->right - prc->left, prc->bottom - prc->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }
    ApplyDpi(LOWORD(wParam));
    bHandled = TRUE;
    return 0;
}

// ------------------------------------------------------------------------------------------ toolbar

void CMainFrame::UpdateAppIcons()
{
    // Big icon (alt-tab, 32 px at 100 %) and small icon (caption, taskbar button; 16 px at 100 %) for the current DPI;
    // LoadImage picks the frame of app.ico with exactly that size where there is one.
    HICON big = Icons::LoadAppIcon(Dpi::MetricForDpi(SM_CXICON, m_dpi));
    HICON smallIcon = Icons::LoadAppIcon(Dpi::MetricForDpi(SM_CXSMICON, m_dpi));
    if (big) {
        SendMessage(WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big));
        if (m_iconBig)
            ::DestroyIcon(m_iconBig);
        m_iconBig = big;
    }
    if (smallIcon) {
        SendMessage(WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
        if (m_iconSmall)
            ::DestroyIcon(m_iconSmall);
        m_iconSmall = smallIcon;
    }
}

void CMainFrame::BuildToolbar()
{
    // T19: 32 bpp icons from the IDI_TB_* resources, frame size for m_dpi (Icons::ToolbarIconPx). Disabled buttons are
    // drawn by comctl32 from the same list. On failure (nullptr) the previous list stays.
    HIMAGELIST newImgs = Icons::CreateToolbarImages(m_dpi);

    const bool first = (m_tb.m_hWnd == nullptr);
    if (first) {
        // ATL_SIMPLE_TOOLBAR_PANE_STYLE contains TBSTYLE_TOOLTIPS: the tips come from the frame (WTL OnToolTipText ->
        // the text after '\n' of the string with the command's id, app.rc "status text\ntooltip").
        m_tb.Create(m_hWnd, rcDefault, nullptr, ATL_SIMPLE_TOOLBAR_PANE_STYLE | TBSTYLE_FLAT, 0, ATL_IDW_TOOLBAR);
        m_tb.SetButtonStructSize(sizeof(TBBUTTON));
    }

    if (newImgs) {
        HIMAGELIST oldImgs = m_tb.SetImageList(newImgs);
        if (oldImgs && oldImgs != m_imgs)
            ::ImageList_Destroy(oldImgs);
        if (m_imgs && m_imgs != newImgs)
            ::ImageList_Destroy(m_imgs);
        m_imgs = newImgs;
    }

    if (first) {
        // File | tree | view toggles | problems | tools. To add a button (T20 / T21): see internal design notes.
        TBBUTTON buttons[] = {
            MakeButton(Icons::kImgOpen, IDM_FILE_OPEN, BTNS_BUTTON),
            MakeButton(Icons::kImgRefresh, IDM_FILE_REFRESH, BTNS_BUTTON),
            MakeButton(Icons::kImgClose, IDM_FILE_CLOSE, BTNS_BUTTON),
            MakeButton(Icons::kImgExport, IDM_FILE_EXPORT, BTNS_BUTTON),
            MakeButton(Icons::kImgCopyDeps, IDM_DOC_COPY_DEPS, BTNS_BUTTON),   // T21: active tab
            MakeSeparator(),
            MakeButton(Icons::kImgExpandAll, IDM_VIEW_EXPAND_ALL, BTNS_BUTTON),
            MakeButton(Icons::kImgCollapseAll, IDM_VIEW_COLLAPSE_ALL, BTNS_BUTTON),
            MakeButton(Icons::kImgFind, IDM_VIEW_FIND, BTNS_BUTTON),
            MakeButton(Icons::kImgCopyLibrary, IDM_TREE_COPY_LIBRARY, BTNS_BUTTON),   // T21: the active tab's tree
            MakeSeparator(),
            MakeButton(Icons::kImgFullPaths, IDM_VIEW_FULLPATHS, BTNS_CHECK),
            MakeButton(Icons::kImgUndecorate, IDM_VIEW_UNDECORATE, BTNS_CHECK),
            MakeSeparator(),
            MakeButton(Icons::kImgProblems, IDM_VIEW_PROBLEMS, BTNS_BUTTON),
            MakeSeparator(),
            MakeButton(Icons::kImgLoadTest, IDM_OPT_LOADTEST, BTNS_BUTTON),
            MakeButton(Icons::kImgSettings, IDM_OPT_SETTINGS, BTNS_BUTTON),
        };
        m_tb.AddButtons(static_cast<int>(sizeof(buttons) / sizeof(buttons[0])), buttons);
    } else {
        // The old band was sized for the old icon size: drop it and add it again.
        WTL::CReBarCtrl rebar(m_hWndToolBar);
        if (rebar.GetBandCount() > 0)
            rebar.DeleteBand(0);
    }

    m_tb.AutoSize();
    AddSimpleReBarBand(m_tb);
    m_tb.ShowWindow(SW_SHOW);
}

// ------------------------------------------------------------------------------------------ state

void CMainFrame::SyncUiState()
{
    const Settings::Data& s = Settings::Get();
    UISetCheck(IDM_VIEW_STATUSBAR, s.statusBar);
    UISetCheck(IDM_VIEW_FULLPATHS, s.fullPaths);
    UISetCheck(IDM_VIEW_UNDECORATE, s.undecorate);
    int tb = s.treeBuild;
    if (tb < Settings::kChildOnly || tb > Settings::kRecursive)
        tb = Settings::kRecursiveOnlyOnDirectImports;
    UISetRadioMenuItem(IDM_OPT_TREE_CHILDONLY + tb, IDM_OPT_TREE_CHILDONLY, IDM_OPT_TREE_RECURSIVE);
}

void CMainFrame::ShowDocumentView(bool hasTabs)
{
    // md 1.5: the tab view is the client while >= 1 tab exists, the welcome view otherwise.
    if (hasTabs) {
        m_welcome.ShowWindow(SW_HIDE);
        m_tabs.ShowWindow(SW_SHOW);
        m_hWndClient = m_tabs;
    } else {
        m_tabs.ShowWindow(SW_HIDE);
        m_welcome.ShowWindow(SW_SHOW);
        m_hWndClient = m_welcome;
    }
    UpdateLayout();
}

void CMainFrame::UpdatePanes() noexcept
{
    if (!m_status.m_hWnd)
        return;
    // T9 (PLAN status format): "N modules[ (incomplete)]" | "M problems (K benign)" | "X ms"; empty while the active
    // tab has no model (no tab, queued, analysing, failed). No allocation (review_T18a H2).
    const Document* doc = m_active ? &m_active->m_doc : nullptr;
    if (!doc || !doc->IsOpen() || doc->IsBusy()) {
        m_status.SetPaneText(IDS_PANE_MODULES, L"");
        m_status.SetPaneText(IDS_PANE_PROBLEMS, L"");
        m_status.SetPaneText(IDS_PANE_ELAPSED, L"");
        return;
    }
    wchar_t buf[96];
    _snwprintf_s(buf, _TRUNCATE, L"%d modules%s", doc->ModuleCount(), doc->IsIncomplete() ? L" (incomplete)" : L"");
    m_status.SetPaneText(IDS_PANE_MODULES, buf);
    _snwprintf_s(buf, _TRUNCATE, L"%d problems (%d benign)", doc->ProblemCount(), doc->BenignCount());
    m_status.SetPaneText(IDS_PANE_PROBLEMS, buf);
    _snwprintf_s(buf, _TRUNCATE, L"%lu ms", static_cast<unsigned long>(doc->ElapsedMs()));
    m_status.SetPaneText(IDS_PANE_ELAPSED, buf);
}

void CMainFrame::UpdateTitle()
{
    // md 1.7: follows the PUBLISHED view (so test hook 7 stays consistent with the facade).
    std::wstring t = m_baseTitle;
    if (m_published && m_published->m_doc.IsOpen()) {
        t += L" - ";
        t += m_published->m_doc.Path();
    }
    SetWindowText(t.c_str());
}

void CMainFrame::SetStatus(const std::wstring& text)
{
    if (m_status.m_hWnd)
        m_status.SetPaneText(ID_DEFAULT_PANE, text.c_str());
    if (m_active)
        m_active->m_status = text;   // shown again when the user comes back to this tab (md 2.2)
}

void CMainFrame::ShowViewStatus(const DocView& v) noexcept
{
    if (m_status.m_hWnd)
        m_status.SetPaneText(ID_DEFAULT_PANE, v.m_status.c_str());
}

void CMainFrame::SetViewStatus(DocView& v, const std::wstring& text)
{
    v.m_status = text;
    if (&v == m_active)
        ShowViewStatus(v);
}

void CMainFrame::ViewStatusChanged(DocView& v)
{
    if (&v == m_active)
        ShowViewStatus(v);
}

void CMainFrame::UpdateDocUi() noexcept
{
    // md 3.3 (was UpdateBusyUi): by the ACTIVE tab's state. Only UIEnable (no allocation, review_T18a H2: it runs in
    // the noexcept OnTabActivated).
    const BOOL busy = (m_active && m_active->IsBusy()) ? TRUE : FALSE;
    const BOOL idle = busy ? FALSE : TRUE;
    UIEnable(IDM_FILE_CANCEL, busy);   // T9
    UIEnable(IDM_FILE_REFRESH, idle);
    UIEnable(IDM_FILE_EXPORT, idle);
    UIEnable(IDM_VIEW_PROBLEMS, idle);
    UIEnable(IDM_VIEW_MANIFEST, idle);
    const int tabs = m_tabs.m_hWnd ? m_tabs.GetPageCount() : 0;
    UIEnable(IDM_FILE_CLOSE_ALL, tabs >= 1 ? TRUE : FALSE);
    UIEnable(IDM_VIEW_NEXT_TAB, tabs >= 2 ? TRUE : FALSE);
    UIEnable(IDM_VIEW_PREV_TAB, tabs >= 2 ? TRUE : FALSE);
    UpdateCopyUi();
    UIUpdateToolBar();
}

// T21: also run from OnIdle (the tree selection changes without a document state change). Only UIEnable, no allocation.
void CMainFrame::UpdateCopyUi() noexcept
{
    DocView* v = m_active;
    const bool doc = v && v->CurrentDocument() != nullptr;   // not queued / analysing / failed, a tab exists
    bool lib = false;
    if (doc && v->m_tree.m_hWnd) {
        // the rule of the tree's context menu item (ui::LibraryFilePath non-empty), without the string copy
        if (const DepModule* m = v->m_tree.SelectedModuleData())
            lib = !m->IsMissing() && !(m->flags & ModuleFlag::ApiSetVirtual) && !m->path.empty();
    }
    UIEnable(IDM_DOC_COPY_DEPS, doc ? TRUE : FALSE);
    UIEnable(IDM_TREE_COPY_LIBRARY, lib ? TRUE : FALSE);
}

// ------------------------------------------------------------------------------------------ MRU

void CMainFrame::FindRecentMenu()
{
    HMENU hBar = ::GetMenu(m_hWnd);
    if (!hBar)
        return;
    HMENU hRecent = nullptr;
    const int nTop = ::GetMenuItemCount(hBar);
    for (int i = 0; i < nTop && !hRecent; ++i) {
        HMENU hPopup = ::GetSubMenu(hBar, i);
        if (!hPopup)
            continue;
        const int nSub = ::GetMenuItemCount(hPopup);
        for (int j = 0; j < nSub; ++j) {
            HMENU hSub = ::GetSubMenu(hPopup, j);
            if (hSub && ::GetMenuItemID(hSub, 0) == static_cast<UINT>(IDM_FILE_RECENT_FIRST)) {
                hRecent = hSub;
                break;
            }
        }
    }
    if (!hRecent)
        return;
    m_mru.SetMenuHandle(hRecent);
    m_mru.SetMaxEntries(Settings::kMaxMru);
    m_mru.SetMaxItemLength(80);
}

void CMainFrame::SaveMru()
{
    Settings::Data& s = Settings::Get();
    s.mru.clear();
    for (int i = m_mru.m_arrDocs.GetSize() - 1; i >= 0; --i) {   // newest first
        if (static_cast<int>(s.mru.size()) >= Settings::kMaxMru)
            break;
        s.mru.push_back(m_mru.m_arrDocs[i].szDocName);
    }
}

// ------------------------------------------------------------------------------------------ facade (md 2.2)

void CMainFrame::OnModuleSelected(const std::wstring& module, ModuleSource source)
{
    if (m_published)
        m_published->OnModuleSelected(module, source);
    else
        m_noViewSelected = module;
}

void CMainFrame::RequestSelectInTree(const std::wstring& module)
{
    if (m_published)
        m_published->RequestSelectInTree(module);
}

const std::wstring& CMainFrame::SelectedModule() const
{
    return m_published ? m_published->SelectedModule() : m_noViewSelected;
}

void CMainFrame::PostDocCommand(UINT cmd)
{
    if (m_active && m_hWnd)
        PostMessage(WM_APP_TAB_COMMAND, static_cast<WPARAM>(cmd), static_cast<LPARAM>(m_active->Id()));
}

void CMainFrame::RequestOpen(const std::wstring& path) noexcept
{
    if (path.empty() || !m_hWnd)
        return;
    EnqueueOpen(path, OpenSource::Request);
}

// ------------------------------------------------------------------------------------------ requests (md 5.1)
// Callable from any context (comctl32 notifications, cross-thread WM_APP_TEST, WM_DROPFILES, WM_COMMAND, nested
// pumps): they only queue and wake the executor. noexcept; an allocation failure drops the request with a fixed
// status text (G5).

bool CMainFrame::RequestCloseView(UINT id) noexcept
{
    if (id == 0 || !m_hWnd || m_destroying)
        return false;
    if (std::find(m_pendingCloses.begin(), m_pendingCloses.end(), id) == m_pendingCloses.end()) {
        try {
            m_pendingCloses.push_back(id);
        } catch (const std::bad_alloc&) {
            if (m_status.m_hWnd)
                m_status.SetPaneText(ID_DEFAULT_PANE, L"Close: out of memory - try again");
            return false;
        }
    }
    RequestIdleWork();
    return true;
}

bool CMainFrame::EnqueueOpen(const std::wstring& path, OpenSource source) noexcept
{
    if (path.empty() || !m_hWnd || m_destroying)
        return false;
    try {
        m_openQueue.push_back(OpenRequest{ path, source });
    } catch (const std::bad_alloc&) {
        if (m_status.m_hWnd)
            m_status.SetPaneText(ID_DEFAULT_PANE, L"Cannot open: out of memory");
        return false;
    }
    RequestIdleWork();
    return true;
}

bool CMainFrame::DeferRefresh(UINT id, RefreshKind kind) noexcept
{
    if (id == 0 || !m_hWnd || m_destroying)
        return false;
    for (PendingRefresh& p : m_pendingRefresh) {
        if (p.id == id) {
            if (kind == RefreshKind::Force || (kind == RefreshKind::Refresh && p.kind == RefreshKind::Settings))
                p.kind = kind;   // the stronger request wins
            RequestIdleWork();
            return true;
        }
    }
    try {
        m_pendingRefresh.push_back(PendingRefresh{ id, kind });
    } catch (const std::bad_alloc&) {
        if (m_status.m_hWnd)
            m_status.SetPaneText(ID_DEFAULT_PANE, L"Refresh: out of memory - try again");
        return false;
    }
    RequestIdleWork();
    return true;
}

// TBVN_PAGEACTIVATED (a click / ActivatePage (Ctrl+Tab, hook 17) / ActivatePageQuiet (end of an open slice, T18d) /
// RemovePageQuiet (step 2) / RemoveAllPages (WM_DESTROY); InsertPageQuiet never activates): NEVER refuses (I12). Only
// syncs m_active (first statement), the command UI and the status bar; the facade is published by the executor.
void CMainFrame::OnTabActivated(int page) noexcept
{
    DocView* const old = m_active;
    m_active = (page >= 0 && m_tabs.m_hWnd) ? m_tabs.PageView(page) : nullptr;
    if (m_destroying)
        return;   // RemoveAllPages in WM_DESTROY: nothing pending any more
    if (old && old != m_active)
        old->SaveRatios(Settings::Get());   // md 1.4 "m_lastRatios" (ints only)
    UpdateDocUi();
    UpdatePanes();
    if (m_active)
        ShowViewStatus(*m_active);
    m_activationPending = true;
    if (!m_executing)
        RequestIdleWork();
    DW32_VERIFY(m_active == (m_tabs.GetActivePage() >= 0 ? m_tabs.PageView(m_tabs.GetActivePage()) : nullptr));
}

void CMainFrame::MarkStartQueued() noexcept
{
    m_startQueued = true;
    RequestIdleWork();
}

void CMainFrame::RequestIdleWork() noexcept
{
    if (!m_hWnd || m_destroying)
        return;
    if (!m_wakePosted)
        m_wakePosted = PostMessage(WM_APP_IDLE_WAKE) != FALSE;
    if (!m_idleTimerOn)
        m_idleTimerOn = SetTimer(kIdleWorkTimer, kIdleWorkMs) != 0;
}

void CMainFrame::StopIdleTimer() noexcept
{
    if (m_idleTimerOn) {
        KillTimer(kIdleWorkTimer);
        m_idleTimerOn = false;
    }
}

bool CMainFrame::HasPendingWork() const noexcept
{
    if (!m_openQueue.empty() || !m_pendingCloses.empty() || !m_pendingRefresh.empty() || m_startQueued ||
        m_activationPending || m_closeNoDoc || m_published != m_active || NeedPublishEnd() ||
        (!m_openErrors.empty() && !m_openErrorsPosted))
        return true;
    for (const std::unique_ptr<DocView>& v : m_views)
        if (v->m_analysisLost)
            return true;
    return false;
}

bool CMainFrame::InSafeState() const noexcept
{
    if (m_broadcasting != 0 || m_destroying || m_modalDepth != 0 || !m_hWnd || !IsWindowEnabled() ||
        DocView::TotalDispatchDepth() != 0)
        return false;
    GUITHREADINFO gti = {};
    gti.cbSize = sizeof(gti);
    if (::GetGUIThreadInfo(::GetCurrentThreadId(), &gti) &&
        (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_INMOVESIZE)) != 0)
        return false;
    return true;
}

LRESULT CMainFrame::OnEnable(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    // md 5.5: EndDialog sends this synchronously (the dialog procedure and the caller of DoModal are still on the
    // stack): only wake the executor, never do the work here (M1 case 1).
    if (wParam != FALSE && HasPendingWork())
        RequestIdleWork();
    bHandled = FALSE;   // default processing continues
    return 0;
}

// ------------------------------------------------------------------------------------------ the executor (md 5.1)

void CMainFrame::RunPendingWork()
{
    if (!HasPendingWork()) {
        StopIdleTimer();
        return;
    }
    if (DocView::TotalDispatchDepth() != 0) {   // impossible from OnIdle: trip-wire (I11)
        DW32_VERIFY(DocView::TotalDispatchDepth() == 0);
        return;
    }
    if (!InSafeState()) {   // defence in depth; the timer retries
        if (!m_idleTimerOn)
            m_idleTimerOn = SetTimer(kIdleWorkTimer, kIdleWorkMs) != 0;
        return;
    }
    {
        ExecScope ex(m_executing);   // CanSwitchTab(), hook 17, CloseBlocked, OnViewAnalysisMsg look at it
#ifdef _DEBUG
        m_dbgExecClosings = 0;
        m_dbgExecEnds = 0;
        m_dbgInStep6 = false;
#endif
        // Each step on its own (G5): a bad_alloc gives up that step only; its requests stay queued where possible.
        const auto oom = [this]() noexcept {
            if (m_status.m_hWnd)
                m_status.SetPaneText(ID_DEFAULT_PANE, L"Out of memory");
        };
        try { HandleLostAnalysis(); } catch (const std::bad_alloc&) { oom(); }      // 1
        try { ExecutePendingCloses(); } catch (const std::bad_alloc&) { oom(); }    // 2
        try { ProcessOpenQueue(); } catch (const std::bad_alloc&) { oom(); }        // 3
        try { ProcessPendingRefresh(); } catch (const std::bad_alloc&) { oom(); }   // 4
        try { StartQueuedAnalyses(); } catch (const std::bad_alloc&) { oom(); }     // 5
        // 6. T18d (md 6.3 / S14): a batch opened over several slices is published once, after its last slice; until
        //    then the open queue keeps HasPendingWork() true (the timer runs the next slice). fix1: OpenBatchRunning
        //    (queue left by any slice, not only a time-cut one); the (b) end FinishOpen / FailOpen held back meanwhile
        //    is sent here (NeedPublishEnd).
        if (!OpenBatchRunning()) {
            try {
#ifdef _DEBUG
                m_dbgInStep6 = true;
#endif
                CompleteActivation();
            } catch (const std::bad_alloc&) {
                oom();
            }
        }
#ifdef _DEBUG
        m_dbgInStep6 = false;
#endif
        // 7. no modal UI in the executor (I14): the summary box is shown by the WM_APP_OPEN_ERRORS handler. T18d: one
        //    box per batch - not before the last slice of a cut batch (the box would pause the rest of the batch)
        if (!m_openErrors.empty() && !m_openErrorsPosted && !OpenBatchRunning())
            m_openErrorsPosted = PostMessage(WM_APP_OPEN_ERRORS) != FALSE;
    }
    if (!HasPendingWork())
        StopIdleTimer();
    else if (!m_idleTimerOn)   // what is left waits for the timer (no busy loop through WM_APP_IDLE_WAKE)
        m_idleTimerOn = SetTimer(kIdleWorkTimer, kIdleWorkMs) != 0;
}

// Step 1 (T17b1 R1-2, per view): a view whose current result was lost gets its stuck "busy" document closed.
void CMainFrame::HandleLostAnalysis()
{
    for (size_t i = 0; i < m_views.size(); ++i) {
        DocView& v = *m_views[i];
        if (!v.m_analysisLost)
            continue;
        v.m_analysisLost = false;
        if (!v.m_doc.IsBusy() || v.m_doc.Generation() != v.m_lostGeneration)
            continue;   // superseded meanwhile (closed / opened again): nothing is stuck
        v.m_doc.Close();   // cancels the (finished) job, busy -> false
        FailOpen(v, L"Not enough memory to deliver the analysis result.");   // in the executor: no (b) end here
    }
}

// Step 2 (md 5.2).
void CMainFrame::ExecutePendingCloses()
{
    if (m_pendingCloses.empty() && !m_closeNoDoc)
        return;
    // G5: everything that may throw first (the whole step is given up, the requests stay queued).
    std::vector<DocView*> set;
    set.reserve(m_pendingCloses.size());
    const std::vector<HWND> modeless = m_modeless;   // snapshot for the (b) Closing
    for (UINT id : m_pendingCloses) {
        DocView* v = FindView(id);
        if (v && std::find(set.begin(), set.end(), v) == set.end())
            set.push_back(v);   // reserved: no allocation
    }
    m_pendingCloses.clear();
    const bool closeNoDoc = m_closeNoDoc;
    m_closeNoDoc = false;
    CloseViewsNow(set, modeless, closeNoDoc);
}

void CMainFrame::CloseViewsNow(const std::vector<DocView*>& set, const std::vector<HWND>& modeless, bool closeNoDoc)
{
    DW32_VERIFY(m_executing && DocView::TotalDispatchDepth() == 0);
    if (set.empty()) {
        // File > Close without a tab (md 1.6): Closing(null) now, Closed from step 6 (hook 9 "15", the old behaviour)
        if (closeNoDoc && m_views.empty()) {
            if (!m_pubClosingSent)
                EmitPubClosing();
            SetStatus(LoadStr(IDS_STATUS_WELCOME));
        }
        return;
    }
    const bool publishedClosed = std::find(set.begin(), set.end(), m_published) != set.end();
    {
        // 1.-2. (a) Closing to every closed view's panes, then - if the published view is among them - (b) Closing
        // (ALWAYS, also when a Closing is already open: "close = Closing + Closed"); then it is not published.
        BroadcastDepth depthGuard(m_broadcasting);
        for (DocView* v : set)
            v->NotifyPanes(kDocClosing, v->CurrentDocument());
        if (publishedClosed) {
#ifdef _DEBUG
            ++m_dbgExecClosings;
            DW32_VERIFY(m_dbgExecClosings <= 1);
#endif
            m_pubClosingSent = true;
            const LPARAM lp = static_cast<LPARAM>(m_published->m_doc.Generation());
            for (HWND h : modeless) {
                if (std::find(m_modeless.begin(), m_modeless.end(), h) == m_modeless.end())
                    continue;
                if (!::IsWindow(h)) {
                    RemoveModeless(h);
                    continue;
                }
                ::SendMessageW(h, WM_APP_DOCUMENT_CHANGED, static_cast<WPARAM>(kDocClosing), lp);
            }
            m_published = nullptr;   // the Closing above was sent with the old facade (I13)
            m_noViewSelected.clear();   // no allocation
        }
    }
    FlushDeferredAnalysis();   // only posts (recipients may have pumped messages)
    if (publishedClosed) {
        try {
            UpdateTitle();   // md 1.7: the title follows the facade (no published view now)
        } catch (const std::bad_alloc&) {   // only the title is affected
        }
    }
    // Steps 3-6 below do not allocate or throw (G5). Only step 7 (status text / tab labels) may throw bad_alloc,
    // after every state change is done: RunPendingWork then only shows "Out of memory".
    for (DocView* v : set) {
        v->m_selected.clear();
        v->m_refreshPath.clear();
        // 3. not queued any more; drop its deferred analysis messages (a DONE result is freed: md 3.1 step 5)
        RemoveFromRunQueue(v->Id());
        m_pendingRefresh.erase(std::remove_if(m_pendingRefresh.begin(), m_pendingRefresh.end(),
                                              [v](const PendingRefresh& p) { return p.id == v->Id(); }),
                               m_pendingRefresh.end());
        size_t keep = 0;
        for (size_t i = 0; i < m_deferredAnalysis.size(); ++i) {
            const DeferredAnalysisMsg d = m_deferredAnalysis[i];
            if (d.target == v->m_hWnd) {
                if (d.msg == WM_APP_ANALYSIS_DONE)
                    v->m_doc.DiscardResult(d.lParam);   // its disposer thread is handed to the reaper by Retire
            } else {
                m_deferredAnalysis[keep++] = d;
            }
        }
        m_deferredAnalysis.resize(keep);
        // 4. gate closed, cancelled, queued DONE results freed, thread handles to the reaper, owner forgotten; no
        //    wait; the model is kept until the pane windows are gone (O1). PeekMessage may dispatch cross-thread
        //    sent messages (O2): hooks then see "retired, tab still there"; switches are refused, closes queued.
        v->m_doc.Retire(m_reaper);
    }
    // 5. the tabs (re-activates a neighbour synchronously: TBVN_PAGEACTIVATED -> OnTabActivated). RemovePageQuiet
    //    (DocTabs.h): without WTL's synchronous full repaint (md 5.2 / tmdi item 4: measured up to 500 ms otherwise)
    m_tabs.DropCloseButton();   // its page index would be stale
    for (DocView* v : set) {
        const int idx = m_tabs.PageOfView(v);
        if (idx >= 0)
            m_tabs.RemovePageQuiet(idx);
    }
    // 6. the windows, then the models (on disposer threads), then the objects
    for (DocView* v : set) {
        DW32_VERIFY(v->DispatchDepth() == 0 && DocView::TotalDispatchDepth() == 0 && m_executing);
        if (v->m_hWnd)
            v->DestroyWindow();
        m_reaper.DisposeAsync(v->m_doc.TakeModel());
        for (size_t i = 0; i < m_views.size(); ++i) {
            if (m_views[i].get() == v) {
                m_views.erase(m_views.begin() + static_cast<std::ptrdiff_t>(i));   // ~DocView: ~Document is a no-op
                break;
            }
        }
    }
    // 7.
    DW32_VERIFY(m_active == nullptr || FindView(m_active->Id()) == m_active);
    UpdateDocUi();
    UpdatePanes();
    MarkStartQueued();   // slots may be free (the (b) end of the publication follows in step 6)
    if (m_views.empty()) {
        ShowDocumentView(false);
        SetStatus(LoadStr(IDS_STATUS_WELCOME));
    } else {
        RefreshTabLabels();
    }
}

// Step 3 (md 6.3). T18d: one SLICE of the queue per executor run. At least one file, then files until kOpenSliceMs
// have passed; the rest stays queued and the next run (WM_TIMER kIdleWorkTimer -> OnIdle, after the queued input,
// paint and analysis messages) continues - so the message loop (input, paint, cross-thread sends) is never blocked
// longer than about one slice plus one view creation, whatever the batch size. Inside the slice: InsertPageQuiet, no
// activation, labels refreshed once (EndOpenSlice, on every exit path through the scope below). fix1: EndOpenSlice
// marks the batch as still running whenever the slice leaves files queued (OpenBatchRunning).
void CMainFrame::ProcessOpenQueue()
{
    m_openBatchCut = false;
    if (m_closePending) {   // the app is closing: do not start analyses (the batch, if any, ends here)
        m_openQueue.clear();
        return;
    }
    if (m_openQueue.empty())
        return;
    struct SliceScope {
        CMainFrame& f;
        explicit SliceScope(CMainFrame& frame) noexcept : f(frame)
        {
            f.m_openSlice = true;
            f.m_sliceInserted = false;
            f.m_sliceTarget = nullptr;
            f.m_sliceFailText.clear();
        }
        ~SliceScope() { f.EndOpenSlice(); }   // also when OpenOne throws (RunPendingWork catches bad_alloc)
        SliceScope(const SliceScope&) = delete;
        SliceScope& operator=(const SliceScope&) = delete;
    } slice(*this);
    const DWORD start = ::GetTickCount();
    bool first = true;
    while (!m_openQueue.empty()) {
        if (!InSafeState())
            break;   // the rest stays queued (a broadcast recipient may have opened a modal UI)
        if (!first && static_cast<DWORD>(::GetTickCount() - start) >= kOpenSliceMs)
            break;   // time budget used up: the rest in the next executor run(s)
        first = false;
        OpenRequest req = std::move(m_openQueue.front());
        m_openQueue.pop_front();
        OpenOne(req);
    }
}

// End of a step-3 slice (every exit path; noexcept: runs in a destructor). Activates the tab of the last processed
// file ONCE (md 6.3: it becomes m_active; quietly, the repaint follows through WM_PAINT; TBVN_PAGEACTIVATED ->
// OnTabActivated syncs m_active, I12), then the one label pass of the slice. A label pass that runs out of memory only
// leaves stale texts (the next RefreshTabLabels repairs them). fix1: files left in the queue (time budget,
// !InSafeState(), bad_alloc) = the batch is still running (OpenBatchRunning); the slice that empties the queue ends it.
// When the slice's last processed file failed, its "Cannot open" is shown again after the activation (review O2).
void CMainFrame::EndOpenSlice() noexcept
{
    m_openSlice = false;
    m_openBatchCut = !m_openQueue.empty();
    DocView* const target = m_sliceTarget;
    m_sliceTarget = nullptr;
    if (target) {
        const int idx = m_tabs.PageOfView(target);
        if (idx >= 0)
            m_tabs.ActivatePageQuiet(idx);   // no-op when it is already the active page
    }
    if (!m_sliceFailText.empty()) {
        if (m_status.m_hWnd)
            m_status.SetPaneText(ID_DEFAULT_PANE, m_sliceFailText.c_str());   // no allocation
        m_sliceFailText.clear();
    }
    if (m_sliceInserted || m_labelsDirty) {
        try {
            RefreshTabLabels();
        } catch (const std::bad_alloc&) {
        }
    }
    if (m_sliceInserted)
        UpdateDocUi();   // tab count (Close All / Next / Previous) also when the active page did not change
    m_sliceInserted = false;
}

// review_T18d O2: inside a slice m_active is not the failed file's tab (no tab was made; m_active is the tab active
// before the slice), so the text goes to the status bar only, never into another tab's m_status. EndOpenSlice shows it
// again after its activation when this was the slice's last file (t8_auto: status 'Cannot open:*').
void CMainFrame::ShowOpenFailure(const std::wstring& path)
{
    m_sliceFailText = L"Cannot open: " + path;
    if (m_status.m_hWnd)
        m_status.SetPaneText(ID_DEFAULT_PANE, m_sliceFailText.c_str());
}

void CMainFrame::OpenOne(const OpenRequest& req)
{
    wchar_t full[MAX_PATH * 4] = L"";
    const DWORD n = ::GetFullPathNameW(req.path.c_str(), static_cast<DWORD>(_countof(full)), full, nullptr);
    const std::wstring path = (n > 0 && n < _countof(full)) ? std::wstring(full) : req.path;

    // md 6.3 step 2: missing / a directory -> no tab, one summary box later (WM_APP_OPEN_ERRORS)
    const DWORD attr = ::GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        m_openErrors.push_back(path);   // T17 (review_T18d O-c): queued first - ShowOpenFailure allocates and may throw
        ShowOpenFailure(path);
        return;
    }

    // md 6.4: same-file check. The 8.3 short names are expanded first (the file exists).
    std::wstring longPath = path;
    {
        wchar_t lp[MAX_PATH * 4] = L"";
        const DWORD ln = ::GetLongPathNameW(path.c_str(), lp, static_cast<DWORD>(_countof(lp)));
        if (ln > 0 && ln < _countof(lp))
            longPath = lp;
    }
    const std::wstring key = util::NormalizeKey(longPath);
    FileIdent fid;
    if (DocView* same = FindSameFile(key, longPath, &fid)) {
        // Incomplete / Failed / Cancelled -> re-analyse (S7); Ready / Queued / Analyzing -> only switch
        const ViewState st = same->State();
        if (st == ViewState::Incomplete || st == ViewState::Failed || st == ViewState::Cancelled)
            StartAnalysis(*same, RefreshKind::Force, false);
        m_sliceTarget = same;   // activated when the slice ends (EndOpenSlice -> OnTabActivated); published in step 6
        m_sliceFailText.clear();   // the slice's last file is not a failure (any more)
        if (same->HasModel())
            SetViewStatus(*same, same->Path());   // md 1.7: the path, as when an open completes
        return;
    }

    // md 6.3 step 3 (S13): Create -> InsertPage -> only then Document::Open / the run queue.
    std::unique_ptr<DocView> up;
    try {
        m_views.reserve(m_views.size() + 1);   // the push_back below cannot throw
        up.reset(new DocView(*this, ++m_nextViewId));
    } catch (const std::bad_alloc&) {
        m_openErrors.push_back(path + L" (out of memory)");   // queued first (O-c)
        ShowOpenFailure(path);
        return;
    }
    const Settings::Data& s = Settings::Get();
    int sm = s.splitMain, st = s.splitTree, ss = s.splitSym;
    if (m_active)
        m_active->GetRatios(&sm, &st, &ss);   // md 1.4: the new view takes the active view's ratios
    if (!up->CreateView(m_tabs, m_dpi, sm, st, ss)) {
        if (up->m_hWnd)
            up->DestroyWindow();   // nothing was started: no thread, no message (we are in the executor)
        m_openErrors.push_back(path + L" (cannot create the window)");   // queued first (O-c)
        ShowOpenFailure(path);
        return;
    }
    up->m_path = path;
    up->m_key = key;
    up->m_fileId = fid;
    up->ApplyFont(m_listFont ? m_listFont : m_font);
    up->SetUiFont(m_font);
    DocView* v = up.get();
    m_views.push_back(std::move(up));   // reserved above
    std::wstring label;
    bool inserted = false;
    try {
        label = TabLabel(*v, std::wstring_view());
        // T18d: not activated here (no synchronous repaint per file); EndOpenSlice activates the slice's last tab
        inserted = m_tabs.InsertPageQuiet(m_tabs.GetPageCount(), *v, label.c_str(), -1, v);
    } catch (const std::bad_alloc&) {
    }
    if (!inserted) {
        v->DestroyWindow();
        m_views.pop_back();
        m_openErrors.push_back(path + L" (out of memory)");   // queued first (O-c)
        ShowOpenFailure(path);
        return;
    }
    m_sliceInserted = true;
    m_sliceTarget = v;   // md 6.3: the last processed file's tab becomes m_active (EndOpenSlice)
    m_sliceFailText.clear();
    if (m_tabs.GetPageCount() == 1)
        ShowDocumentView(true);
    StartAnalysis(*v, RefreshKind::Force, false);   // starts it or queues it (md 4); no (b): v is not published
    RefreshTabLabels();   // inside the slice: only marks the labels dirty (one pass in EndOpenSlice)
}

// Step 4: Refresh / settings re-analysis requested while it was not safe (md 3.3).
void CMainFrame::ProcessPendingRefresh()
{
    // In place, front first, no allocation (review_T18b3 O4): an entry is taken off the queue before it runs, so a
    // request made by a nested pump during RefreshView (DeferRefresh: merged into a later entry, or appended) is
    // kept, and the entries not reached (InSafeState() turned false, or RefreshView threw) stay queued. Only the
    // entries that were queued when this step began are handled now; appended ones wait for the next run.
    size_t budget = m_pendingRefresh.size();
    while (budget > 0 && !m_pendingRefresh.empty()) {
        if (!InSafeState())
            return;   // the rest stays in m_pendingRefresh (RunPendingWork retries)
        --budget;
        const PendingRefresh p = m_pendingRefresh.front();
        m_pendingRefresh.erase(m_pendingRefresh.begin());   // never allocates
        DocView* v = FindView(p.id);
        if (!v || m_closePending)
            continue;
        RefreshView(*v, p.kind, p.kind == RefreshKind::Refresh ? L"Refresh" : L"Settings");
    }
}

// Step 5 (md 4): FIFO, the active tab first (fix2).
void CMainFrame::StartQueuedAnalyses()
{
    m_startQueued = false;
    while (!m_runQueue.empty() && RunningCount() < m_maxConcurrent) {
        if (!InSafeState()) {
            m_startQueued = true;
            break;
        }
        size_t pick = 0;
        if (m_active) {
            const auto it = std::find(m_runQueue.begin(), m_runQueue.end(), m_active->Id());
            if (it != m_runQueue.end())
                pick = static_cast<size_t>(it - m_runQueue.begin());
        }
        const UINT id = m_runQueue[pick];
        m_runQueue.erase(m_runQueue.begin() + static_cast<std::ptrdiff_t>(pick));
        DocView* v = FindView(id);
        if (v && v->State() == ViewState::Queued)
            DoStart(*v, false);
    }
}

// Step 6 (md 3.2): publish the active view. The ONLY place an executor run sends a (b) end (I13).
void CMainFrame::CompleteActivation()
{
    m_activationPending = false;
    const bool change = (m_published != m_active);
    if (!change && !NeedPublishEnd())
        return;
    if (change) {
        if (!m_pubClosingSent)
            EmitPubClosing();   // CurrentDocument() is still the old published document
        DW32_VERIFY(m_pubClosingSent);
        m_published = m_active;
        m_noViewSelected.clear();
        try {
            UpdateTitle();
        } catch (const std::bad_alloc&) {   // only the title is affected
        }
    }
    DocView* const p = m_published;
    if (!p) {
        EmitPubEnd(kDocClosed);   // no tab any more
    } else if (p->HasModel()) {
        // D12: a background tab whose analysis settings changed is re-analysed when it is published
        if (change && !m_closePending && p->m_doc.AnalysisSettingsChanged()) {
            StartAnalysis(*p, RefreshKind::Settings, true);   // (a) Closing; the (b) Closing is open already
            if (p->State() == ViewState::Analyzing)   // queued / failed keep StartAnalysis' own status text
                SetViewStatus(*p, L"Analyzing (settings changed): " + p->Path());
            if (!p->IsBusy())
                EmitPubEnd(kDocClosed);   // Document::Open failed synchronously (FailOpen sent no (b) here)
            // else: the end follows its DONE / FAILED (FinishOpen / FailOpen)
        } else {
            EmitPubEnd(kDocReady);
        }
    } else if (!p->IsBusy()) {
        EmitPubEnd(kDocClosed);   // Failed / Cancelled
    }
    // else Queued / Analyzing: FinishOpen / FailOpen send the end (a Queued one cancelled -> NeedPublishEnd later)
    DW32_VERIFY(!(m_published && m_published->IsBusy()) || m_pubClosingSent);   // fix2 G3 (3)
}

// ------------------------------------------------------------------------------------------ view state changes

DocView* CMainFrame::FindView(UINT id) const noexcept
{
    for (const std::unique_ptr<DocView>& v : m_views)
        if (v->Id() == id)
            return v.get();
    return nullptr;
}

// md 6.4 (S6: a mistake may only open one tab too many, never merge two different files).
DocView* CMainFrame::FindSameFile(const std::wstring& key, const std::wstring& longPath, FileIdent* idOut) const
{
    for (const std::unique_ptr<DocView>& v : m_views)
        if (SameKey(key, v->m_key))
            return v.get();   // the path key decides
    // The file ID helps only when the paths differ (subst / mapped drives vs UNC, junctions, hard links), only on
    // NTFS, and only after the candidate's CURRENT identity was read again and matches in every field.
    if (!QueryFileIdent(longPath, idOut) || !idOut->usable)
        return nullptr;
    for (const std::unique_ptr<DocView>& v : m_views) {
        const FileIdent& c = v->m_fileId;
        if (!c.usable || c.volume != idOut->volume || c.index != idOut->index)
            continue;
        FileIdent now;
        if (QueryFileIdent(v->m_path, &now) && now.usable && now.volume == idOut->volume && now.index == idOut->index &&
            now.size == idOut->size && now.lastWrite == idOut->lastWrite)
            return v.get();
    }
    return nullptr;
}

int CMainFrame::RunningCount(const DocView* except) const noexcept
{
    int n = 0;
    for (const std::unique_ptr<DocView>& v : m_views)
        if (v.get() != except && v->State() == ViewState::Analyzing)
            ++n;
    return n;
}

void CMainFrame::RemoveFromRunQueue(UINT id) noexcept
{
    m_runQueue.erase(std::remove(m_runQueue.begin(), m_runQueue.end(), id), m_runQueue.end());
}

// (Re)analyse v.m_path: Closing to v's panes (+ the modeless windows when v is published and no Closing is open:
// "in-place replacement", md 3.2), clear the panes, then start now or queue (md 4). Callers: the executor (open,
// re-open, pending refresh, D12) and command handlers when CanActNow() (F5, settings, search folders).
void CMainFrame::StartAnalysis(DocView& v, RefreshKind, bool isRefresh)
{
    // Refresh keeps the splitters visible (cleared panes), as before T18b3; a first analysis shows the message page.
    const bool keepSplitters = v.HasModel() || (v.State() == ViewState::Analyzing && v.ShowsSplitters());
    Broadcast(&v, kDocClosing, (&v == m_published && !m_pubClosingSent) ? static_cast<int>(kDocClosing) : kPubNone);
    v.m_selected.clear();
    v.ClearPanes();
    RemoveFromRunQueue(v.Id());
    v.m_refreshPath = isRefresh ? v.m_path : std::wstring();
    if (RunningCount(&v) >= m_maxConcurrent) {
        if (v.m_doc.IsOpen())
            v.m_doc.Close();   // a queued view holds no model (md 4); cancels a running job of its own
        v.m_state = ViewState::Queued;
        try {
            m_runQueue.push_back(v.Id());
        } catch (const std::bad_alloc&) {
            FailOpen(v, L"Not enough memory to queue the analysis.");
            return;
        }
        v.ShowMessage(L"Waiting for another analysis to finish...\n\n" + v.m_path);
        SetViewStatus(v, L"Analyzing (queued): " + v.m_path);   // "Analyzing*": t9_lib IsBusy (md 1.7)
        RefreshTabLabels();
        if (&v == m_active) {
            UpdatePanes();
            UpdateDocUi();
        }
        if (&v == m_published)
            UpdateTitle();
        return;
    }
    DoStart(v, keepSplitters);
}

bool CMainFrame::DoStart(DocView& v, bool keepSplitters)
{
    std::wstring err;
    // Owner = the view window (md 3.1): the worker posts its messages there (DocView -> OnViewAnalysisMsg).
    if (!v.m_doc.Open(v.m_hWnd, v.m_path, &err)) {   // closes the old model, starts the (asynchronous) analysis
        FailOpen(v, err);   // the tab stays, "[failed]" (D10)
        return false;
    }
    v.m_state = ViewState::Analyzing;
    if (keepSplitters)
        v.ShowSplitters();
    else
        v.ShowMessage(L"Analyzing " + v.m_path + L"...\n\n(Ctrl+Break to cancel)");
    SetViewStatus(v, L"Analyzing: " + v.m_path);
    RefreshTabLabels();
    if (&v == m_active) {
        UpdatePanes();
        UpdateDocUi();
    }
    if (&v == m_published)
        UpdateTitle();
    return true;
}

void CMainFrame::FinishOpen(DocView& v)
{
    // fix2 G3 (3): the published view was busy, so its (b) Closing is open.
    DW32_VERIFY(&v != m_published || m_pubClosingSent);
    const std::wstring path = v.m_doc.Path();
    v.ShowDocumentInPanes();   // tree + module list rebuild from the new model
    v.m_state = v.m_doc.IsIncomplete() ? ViewState::Incomplete : ViewState::Ready;
    v.ShowSplitters();

    if (path.size() < 1024) {   // T9: only a finished analysis enters the MRU (also a background tab, md 6.2)
        m_mru.AddToList(path.c_str());
        SaveMru();
    }

    const bool refreshed = !v.m_refreshPath.empty() && v.m_refreshPath == path;
    v.m_refreshPath.clear();
    if (v.m_doc.IsIncomplete())   // T9: File > Cancel Analysis -> the partial graph is the model
        SetViewStatus(v, L"Analysis cancelled - incomplete result: " + path);
    else
        SetViewStatus(v, refreshed ? L"Refreshed: " + path : path);
    RefreshTabLabels();
    if (&v == m_active) {
        UpdatePanes();
        UpdateDocUi();
    }
    if (&v == m_published)
        UpdateTitle();
    MarkStartQueued();   // a slot is free: only a flag (I6: no open / close / activation here)
    // (a) Ready to v's panes; (b) Ready only when v is published and we are not inside the executor (fix2 G3) nor
    // between two slices of a batch (T18d fix1, review S1: step 6 sends the end after the batch, NeedPublishEnd)
    Broadcast(&v, kDocReady,
              (&v == m_published && !m_executing && !OpenBatchRunning()) ? static_cast<int>(kDocReady) : kPubNone);
}

void CMainFrame::FailOpen(DocView& v, const std::wstring& reason)
{
    // The document is closed at this point (Document::Open / OnAnalysisFailed / HandleLostAnalysis closed it).
    v.m_refreshPath.clear();
    v.ClearPanes();
    v.m_state = ViewState::Failed;
    try {
        v.ShowMessage(L"Cannot analyze " + v.m_path + (reason.empty() ? std::wstring() : L":\n" + reason) +
                      L"\n\nPress F5 to retry or Ctrl+W to close.");
    } catch (const std::bad_alloc&) {
    }
    SetViewStatus(v, L"Cannot open: " + v.m_path);   // as before T18b3 (no message box any more: D10)
    RefreshTabLabels();
    if (&v == m_active) {
        UpdatePanes();
        UpdateDocUi();
    }
    if (&v == m_published)
        UpdateTitle();
    MarkStartQueued();
    // (b) Closed: as FinishOpen (not in the executor, not between two slices of a batch: T18d fix1, review S1)
    Broadcast(&v, kDocClosed,
              (&v == m_published && !m_executing && !OpenBatchRunning()) ? static_cast<int>(kDocClosed) : kPubNone);
}

void CMainFrame::CancelQueued(DocView& v)
{
    RemoveFromRunQueue(v.Id());
    v.m_state = ViewState::Cancelled;
    v.m_refreshPath.clear();
    try {
        v.ShowMessage(L"Analysis cancelled before it started.\n\nPress F5 to analyze.");
    } catch (const std::bad_alloc&) {
    }
    SetViewStatus(v, L"Cancelled before it started: " + v.m_path);
    RefreshTabLabels();
    if (&v == m_active) {
        UpdatePanes();
        UpdateDocUi();
    }
    RequestIdleWork();   // a published one gets its (b) Closed from the executor (NeedPublishEnd)
}

// F5 / settings / search folders on one view (immediately or from the executor). false = nothing started.
bool CMainFrame::RefreshView(DocView& v, RefreshKind kind, const wchar_t* reason)
{
    switch (kind) {
    case RefreshKind::Refresh:
        if (v.IsBusy()) {
            SetViewStatus(v, std::wstring(reason) + L": an analysis is running");
            return false;
        }
        break;
    case RefreshKind::Settings:   // only when the model was built with other settings (also restarts a run)
        if (!v.m_doc.IsOpen() || !v.m_doc.AnalysisSettingsChanged())
            return false;
        break;
    case RefreshKind::Force:      // search folders changed: the open file again, also when running
        if (!v.m_doc.IsOpen())
            return false;
        break;
    }
    StartAnalysis(v, kind, true);   // "Refreshed: <path>" when done (as the old Reanalyze)
    return true;
}

void CMainFrame::ReanalyzeActiveIfSettingsChanged(const wchar_t* reason)
{
    // D12: the active tab now (or from the executor), the others when they are published next.
    if (!m_active || m_closePending)
        return;
    DocView& v = *m_active;
    if (!v.m_doc.IsOpen() || !v.m_doc.AnalysisSettingsChanged())
        return;
    if (CanActNow())
        RefreshView(v, RefreshKind::Settings, reason);
    else
        DeferRefresh(v.Id(), RefreshKind::Settings);
}

// ------------------------------------------------------------------------------------------ notifications (md 3.2)

void CMainFrame::Broadcast(DocView* paneView, DocChange panePhase, int pubPhase)
{
    {
    BroadcastDepth depthGuard(m_broadcasting);   // T9-fix: depth, a nested broadcast must not end the outer one
    // (a) the view's panes first (S3)
    if (paneView)
        paneView->NotifyPanes(panePhase, paneView->CurrentDocument());
    // (b) the modeless windows, about the published document
    if (pubPhase >= 0) {
        const DocChange phase = static_cast<DocChange>(pubPhase);
        if (phase == kDocClosing) {
            m_pubClosingSent = true;   // a Closing is open (EmitPubClosing)
#ifdef _DEBUG
            if (m_executing) {
                ++m_dbgExecClosings;
                DW32_VERIFY(m_dbgExecClosings <= 1);   // I13 (1)
            }
#endif
        } else {
            DW32_VERIFY(m_pubClosingSent);   // every end follows a Closing (I13)
            m_pubClosingSent = false;          // EmitPubEnd
#ifdef _DEBUG
            if (m_executing) {
                ++m_dbgExecEnds;
                DW32_VERIFY(m_dbgExecEnds <= 1 && m_dbgInStep6);   // I13 (2): one end, only in step 6
            }
#endif
        }
        // Snapshot: a recipient may RemoveModeless() / DestroyWindow() itself or another dialog meanwhile.
        const WPARAM wp = static_cast<WPARAM>(phase);
        const LPARAM lp = static_cast<LPARAM>(m_published ? m_published->m_doc.Generation() : 0);
        const std::vector<HWND> snapshot = m_modeless;
        for (HWND h : snapshot) {
            if (std::find(m_modeless.begin(), m_modeless.end(), h) == m_modeless.end())
                continue;   // unregistered by an earlier recipient
            if (!::IsWindow(h)) {
                RemoveModeless(h);
                continue;
            }
            ::SendMessageW(h, WM_APP_DOCUMENT_CHANGED, wp, lp);
        }
    }
    }   // depthGuard released here; an exception above skips the flush below (OnIdle flushes later)
    if (m_broadcasting > 0)
        return;   // the outermost broadcast flushes
    FlushDeferredAnalysis();   // T9: review_T8 item 1 (only posts)
    if (HasPendingWork())
        RequestIdleWork();     // md 5.1: requests made by recipients run from the executor
}

void CMainFrame::FlushDeferredAnalysis()
{
    if (m_broadcasting > 0 || m_deferredAnalysis.empty() || !m_hWnd)
        return;
    // Back into the queue of the view window it was posted to, in arrival order (not handled here). A message the
    // queue refuses (10000-message limit) stays and is retried from OnIdle. Compacted in place (no allocation: a
    // DONE result can never be lost to bad_alloc here); PostMessage does not dispatch. The entries of a closed view
    // were dropped by the executor before its window was destroyed (md 3.1 step 5); a target that is gone anyway
    // gets its DONE result freed off the UI thread.
    size_t keep = 0;
    for (size_t i = 0; i < m_deferredAnalysis.size(); ++i) {
        const DeferredAnalysisMsg d = m_deferredAnalysis[i];
        if (!::IsWindow(d.target)) {
            DW32_VERIFY(::IsWindow(d.target));   // the executor drops a closed view's entries first (md 3.1-5)
            if (d.msg == WM_APP_ANALYSIS_DONE)
                m_reaper.DisposeAsync(std::unique_ptr<DepGraph>(reinterpret_cast<DepGraph*>(d.lParam)));
            continue;
        }
        if (!::PostMessageW(d.target, d.msg, d.wParam, d.lParam))
            m_deferredAnalysis[keep++] = d;
    }
    m_deferredAnalysis.resize(keep);
}

bool CMainFrame::DeferAnalysisMsg(DocView& v, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // T9-fix (review_T9 suggestion 2): push_back may throw bad_alloc - the DONE result (lParam = DepGraph*)
    // must neither leak nor escape the message handler. Fallback: back into the view's queue (it comes back here
    // until the broadcast ends); if the queue refuses it as well, a DONE result is freed and a FAILED one
    // (no ownership) is dropped. If that message belongs to the current analysis the document would stay
    // busy: see the lost-analysis flag below / HandleLostAnalysis (out-of-memory only).
    try {
        m_deferredAnalysis.push_back({ v.m_hWnd, msg, wParam, lParam });
        return true;
    } catch (const std::bad_alloc&) {
    }
    if (::PostMessageW(v.m_hWnd, msg, wParam, lParam))
        return true;
    if (msg == WM_APP_ANALYSIS_DONE)
        v.m_doc.DiscardResult(lParam);
    // T17b1 (review_T9 R1-2) / T17b1-fix1: only when the lost message carries the CURRENT generation (wParam).
    if (static_cast<UINT>(wParam) == v.m_doc.Generation()) {
        v.m_lostGeneration = static_cast<UINT>(wParam);
        v.m_analysisLost = true;
        RequestIdleWork();   // the executor closes the stuck document (step 1)
    }
    return false;
}

// ---- analysis worker messages (FrameHost.h 6.): posted to the view window, forwarded here by DocView; the
// view's Document checks the generation. v's handler is on the stack: never closes / opens / activates (I6).

LRESULT CMainFrame::OnViewAnalysisMsg(DocView& v, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_APP_ANALYSIS_PROGRESS: {
        std::wstring text;
        if (v.m_doc.OnAnalysisProgress(wParam, lParam, &text)) {
            if (!text.empty())
                SetViewStatus(v, text);   // background tabs: only their own status text
        } else {
#ifdef _DEBUG
            ++m_staleDropped;
#endif
        }
        return 0;
    }
    case WM_APP_ANALYSIS_DONE:
        // T9 (review_T8 item 1): FinishOpen would nest a Ready broadcast; T18b3: never applied inside the executor
        // (it may arrive in a broadcast recipient's pump there)
        if (m_broadcasting > 0 || m_executing) {
            DeferAnalysisMsg(v, msg, wParam, lParam);
            return 0;
        }
        if (v.m_doc.OnAnalysisDone(wParam, lParam))   // takes ownership of lParam in every case
            FinishOpen(v);
#ifdef _DEBUG
        else
            ++m_staleDropped;
#endif
        return 0;
    case WM_APP_ANALYSIS_FAILED: {
        if (m_broadcasting > 0 || m_executing) {
            DeferAnalysisMsg(v, msg, wParam, lParam);
            return 0;
        }
        std::wstring reason;
        if (v.m_doc.OnAnalysisFailed(wParam, lParam, &reason))   // closes the document
            FailOpen(v, reason);
#ifdef _DEBUG
        else
            ++m_staleDropped;
#endif
        return 0;
    }
    default:
        return 0;
    }
}

// ------------------------------------------------------------------------------------------ tabs

// ---- tab labels (T19b, review_T18b3 O7) ----
// A label is "<file name>[ - <folder qualifier>][ <state suffix>]". The name and the qualifier are cut separately (middle cut,
// "..."), so the part that tells two same-named tabs apart can no longer be eaten by the cut of a long path. The state
// suffix is always kept in full. The tooltip keeps the full path.
//
// Qualifier (per same-named tab i): the shortest folder tail that differs from every other same-named tab's tail of the
// same depth (TabQualifier). When it is longer than its budget, AppendQualifier shows "first\...\last" (each cut in the
// middle). That elision can hide the segment in which two tabs differ (review_T19b S1 / S1-R), so RefreshTabLabels checks
// every same-named group afterwards: when two labels of a group are equal IGNORING CASE (state suffix not counted; two
// tabs of the SAME folder, i.e. a case-only difference, do not count; review_T19b re-review 2 S1-R2: every "equal" of
// this scheme ignores ASCII case only, like util::EqualNoCase: a case-only difference in a non-ASCII letter counts as
// different here although Windows folds it; T17, review_T19b re-review 3 O3) the WHOLE group is rebuilt (T19b fix2):
//  1. BuildGroupQualifiers: a tail that fits the budget is shown whole. The others are aligned from the right and a set
//     of kept segment positions is chosen so that every two of them differ in a kept segment (plus the parent folder
//     when it fits). Every member shows a kept position in the SAME form: the whole segment, or the part in which the
//     values at that position differ (the "core": what is left after the prefix and suffix all of them share) with some
//     context, or the first 'head' core characters, enough to tell apart every pair this position is responsible for.
//     Forms are chosen shortest first, then widened while the text fits. Gaps are "\...\" (just "\" next to a "...");
//     when the parent folder is dropped the text ends in "\..." (review_T19b re-review 2 O1; only when that fits).
//     So two members that have a segment at the same kept positions can only get equal texts when the budget is too
//     small for the shortest forms or a folder name itself contains "..."; members with different sets of present
//     positions, and a member without any kept segment (RenderMember: the primary form), are not covered by that
//     argument (review_T19b re-review 2 O2). Step 2 catches all of these. The members are taken in path order, so the
//     result does not depend on the tab order.
//  2. A final check: members whose labels are still equal get " #k" (k = rank of the full path among the equal ones,
//     case-insensitive order, so it does not depend on the tab order); if that is still not enough (the middle cut
//     that makes room for " #1" can make two different labels equal, or a folder name itself ends in " #k";
//     review_T19b re-review 2 O3) EVERY member of the group gets " #k" with its rank in the group. That last form
//     always differs: the text after the last blank is "#k" with a distinct k.
// Cost: the group pass runs only for a group with equal labels; it needs O(group) allocations (segment lists, texts) and
// O(group^2 * depth * segment length) comparisons, no per-pair allocation.
namespace {

const size_t kMaxName = 40;        // a label without qualifier: file name
const size_t kMaxQualified = 50;   // a label with qualifier: name + " - " + qualifier (the dash is " \x2014 ", 3 characters)
const size_t kQualSep = 3;
const size_t kMinQualBudget = 26;  // the qualifier keeps at least this much (the name is the same in the whole group)
const size_t kLongestSuffix = sizeof(L" [incomplete]") / sizeof(wchar_t) - 1;
static_assert(kMaxName + kLongestSuffix <= static_cast<size_t>(CDocTabView::kTabTextMax) &&
                  kMaxQualified + kLongestSuffix <= static_cast<size_t>(CDocTabView::kTabTextMax),
              "the longest label must fit the tab text length");

inline bool IsPathSep(wchar_t c) { return c == L'\\' || c == L'/'; }

// Folder part of 'path' as a view into it (util::DirName without the copy): "C:\a\b\x.dll" -> "C:\a\b", "C:\x.dll" -> "C:\".
std::wstring_view DirView(std::wstring_view path)
{
    const size_t p = path.find_last_of(L"\\/");
    if (p == std::wstring_view::npos)
        return std::wstring_view();
    if (p == 0)
        return path.substr(0, 1);
    if (path[p - 1] == L':')
        return path.substr(0, p + 1);
    size_t e = p;
    while (e > 0 && IsPathSep(path[e - 1]))
        --e;
    return e == 0 ? path.substr(0, 1) : path.substr(0, e);
}

// The last 'k' path segments of 'dir' ("C:\a\b\c", 2 -> "b\c"); the whole folder when it has fewer / exactly k.
std::wstring_view DirTail(std::wstring_view dir, int k)
{
    size_t begin = dir.size();
    for (int seg = 0; seg < k && begin > 0; ++seg) {
        while (begin > 0 && IsPathSep(dir[begin - 1]))
            --begin;
        if (begin == 0)
            break;
        while (begin > 0 && !IsPathSep(dir[begin - 1]))
            --begin;
    }
    return begin == 0 ? dir : dir.substr(begin);
}

// The shortest folder tail of view i that differs (case-insensitively) from the same-depth tail of every other view with the
// same file name (bases, cached by the caller); the whole folder when no depth tells them apart. No allocation.
// *depth (optional) = the depth k that was used (0 when the file has no folder part).
std::wstring_view TabQualifier(const std::vector<const DocView*>& views, const std::vector<std::wstring>& bases, size_t i,
                               int* depth = nullptr)
{
    const std::wstring_view mine = DirView(views[i]->Path());
    std::wstring_view tail = mine;
    if (depth)
        *depth = 0;
    for (int k = 1; tail.size() > 0; ++k) {
        if (depth)
            *depth = k;
        tail = DirTail(mine, k);
        bool clash = false;
        for (size_t j = 0; j < views.size() && !clash; ++j) {
            clash = j != i && views[j] && util::EqualNoCase(bases[j], bases[i]) &&
                    util::EqualNoCase(DirTail(DirView(views[j]->Path()), k), tail);
        }
        if (!clash || tail.size() == mine.size())
            break;
    }
    return tail;
}

// Appends 's' cut in the MIDDLE to at most 'budget' characters: its start and its end stay visible. Never splits a
// surrogate pair (a split pair is dropped on either side).
void AppendCut(std::wstring& out, std::wstring_view s, size_t budget)
{
    if (s.size() <= budget) {
        out.append(s);
        return;
    }
    if (budget < 5) {   // too small for "x...y": plain start
        size_t n = budget;
        if (n > 0 && s[n - 1] >= 0xD800 && s[n - 1] <= 0xDBFF)
            --n;
        out.append(s.substr(0, n));
        return;
    }
    size_t head = (budget - 3) / 2;                             // kMaxName 40: 18 characters, "...", the last 19
    size_t tail = s.size() - (budget - 3 - head);
    if (head > 0 && s[head - 1] >= 0xD800 && s[head - 1] <= 0xDBFF)
        --head;
    if (s[tail] >= 0xDC00 && s[tail] <= 0xDFFF)
        ++tail;
    out.append(s.substr(0, head));
    out.append(L"...");
    out.append(s.substr(tail));
}

// The folder qualifier within 'budget' characters. A long multi-segment tail keeps its FIRST segment and its LAST segment
// (the parent folder), each cut in the middle; the segments in between become "\...\". This is the PRIMARY form; it does
// not promise that two tabs stay different (the differing segment may be one of the elided ones): RefreshTabLabels
// detects that and rebuilds the group (BuildGroupQualifiers, review_T19b S1 / S1-R).
void AppendQualifier(std::wstring& out, std::wstring_view q, size_t budget)
{
    if (q.size() <= budget) {
        out.append(q);
        return;
    }
    const size_t firstSep = q.find_first_of(L"\\/");
    const size_t lastSep = q.find_last_of(L"\\/");
    if (budget < 8 || firstSep == std::wstring_view::npos || firstSep == 0 || lastSep + 1 >= q.size()) {   // one segment, UNC / root forms
        AppendCut(out, q, budget);
        return;
    }
    const bool middle = firstSep != lastSep;
    const size_t rem = budget - (middle ? 5 : 1);
    const std::wstring_view first = q.substr(0, firstSep);
    const std::wstring_view last = q.substr(lastSep + 1);
    size_t fb = (std::min)(first.size(), (rem + 1) / 2);
    const size_t lb = (std::min)(last.size(), rem - fb);
    fb = (std::min)(first.size(), rem - lb);
    AppendCut(out, first, fb);
    out.append(middle ? L"\\...\\" : L"\\");
    AppendCut(out, last, lb);
}

// Characters the qualifier may use for a file name of 'nameSize' characters (the name keeps the rest of kMaxQualified).
size_t QualifierBudget(size_t nameSize)
{
    const size_t avail = kMaxQualified - kQualSep;
    const size_t b = avail > nameSize ? avail - nameSize : 0;
    return b < kMinQualBudget ? kMinQualBudget : b;
}

// Splits a folder tail into its segments (views into 't'). A leading separator run (UNC "\\srv") stays with the first
// segment, a trailing one ("C:\") with the last.
void SplitSegments(std::wstring_view t, std::vector<std::wstring_view>& out)
{
    size_t pos = 0;
    while (pos < t.size()) {
        size_t s = pos;
        while (s < t.size() && IsPathSep(t[s]))
            ++s;
        if (s >= t.size()) {   // only separators left
            if (out.empty())
                out.push_back(t);
            else
                out.back() = std::wstring_view(out.back().data(), static_cast<size_t>(t.data() + t.size() - out.back().data()));
            break;
        }
        size_t e = s;
        while (e < t.size() && !IsPathSep(t[e]))
            ++e;
        out.push_back(out.empty() ? t.substr(0, e) : t.substr(s, e - s));
        pos = e;
    }
}

inline bool IsHighSurrogate(wchar_t c) { return c >= 0xD800 && c <= 0xDBFF; }
inline bool IsLowSurrogate(wchar_t c) { return c >= 0xDC00 && c <= 0xDFFF; }
inline wchar_t FoldAscii(wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c; }   // = util::EqualNoCase

// One tab of a same-named group in BuildGroupQualifiers whose folder tail does not fit the budget. Segments are aligned
// from the RIGHT: position D-1 is the parent folder, position 0 the left-most segment of the longest tail; a shorter
// tail has no segments at positions < off.
struct GroupMember {
    std::wstring_view tail;                // the folder tail at the tab's own depth (TabQualifier)
    std::vector<std::wstring_view> seg;    // its segments
    size_t off = 0;                        // D - seg.size()
    size_t index = 0;                      // index into the group (BuildGroupQualifiers' 'out')
};

// The segment of 'm' at aligned position p; nullptr when it has none there.
const std::wstring_view* SegAt(const GroupMember& m, size_t p) { return p >= m.off ? &m.seg[p - m.off] : nullptr; }

bool SegDiffers(const GroupMember& a, const GroupMember& b, size_t p)
{
    const bool pa = p >= a.off, pb = p >= b.off;
    if (!pa || !pb)
        return pa != pb;   // present vs absent differs, absent vs absent does not
    return !util::EqualNoCase(a.seg[p - a.off], b.seg[p - b.off]);
}

// One kept segment position and the form in which EVERY member shows its segment there. The form is the same for all
// members, so two members show the same text there only when their segments agree in the shown part:
//   kWhole  - the whole segment;
//   kWindow - the whole "core" (the segment without the prefix 'pre' and the suffix 'suf' that all values at this
//             position share, case-insensitively), L characters of the prefix and R of the suffix around it, "..." where
//             prefix or suffix are cut;
//   kHead   - L characters of the prefix, the first H core characters, "..." after it. H >= head, the length after which
//             every pair of members this position is responsible for (AssignHeads) differs.
struct KeptPos {
    enum Level { kHead, kWindow, kWhole };
    size_t p = 0;           // aligned position
    bool differs = false;   // not all values are equal (else the form is always kWhole)
    size_t full = 0;        // longest value
    size_t pre = 0, suf = 0, core = 0, head = 1;   // common prefix / suffix, longest core, see kHead
    Level level = kWhole;
    size_t L = 0, R = 0, H = 0;
};

std::wstring_view KeptCore(const KeptPos& k, std::wstring_view v) { return v.substr(k.pre, v.size() - k.pre - k.suf); }

// differs / full / pre / suf / core of kept position k over the members that have a segment there. pre and suf never end
// inside a surrogate pair.
void MeasurePos(const std::vector<GroupMember>& m, KeptPos& k)
{
    k.differs = false;
    k.full = k.pre = k.suf = k.core = 0;
    k.head = 1;
    const std::wstring_view* first = nullptr;
    size_t minLen = 0;
    for (const GroupMember& x : m) {
        const std::wstring_view* v = SegAt(x, k.p);
        if (!v)
            continue;
        k.full = (std::max)(k.full, v->size());
        if (!first) {
            first = v;
            k.pre = minLen = v->size();
            continue;
        }
        if (!util::EqualNoCase(*v, *first))
            k.differs = true;
        minLen = (std::min)(minLen, v->size());
        size_t n = 0;
        while (n < k.pre && n < v->size() && FoldAscii((*v)[n]) == FoldAscii((*first)[n]))
            ++n;
        k.pre = n;
    }
    if (!k.differs) {
        k.pre = 0;
        return;
    }
    if (k.pre > 0 && IsHighSurrogate((*first)[k.pre - 1]))
        --k.pre;
    k.suf = minLen - k.pre;
    for (const GroupMember& x : m) {
        const std::wstring_view* v = SegAt(x, k.p);
        if (!v)
            continue;
        size_t n = 0;
        while (n < k.suf && FoldAscii((*v)[v->size() - 1 - n]) == FoldAscii((*first)[first->size() - 1 - n]))
            ++n;
        k.suf = n;
    }
    if (k.suf > 0 && IsLowSurrogate((*first)[first->size() - k.suf]))
        --k.suf;
    for (const GroupMember& x : m) {
        if (const std::wstring_view* v = SegAt(x, k.p))
            k.core = (std::max)(k.core, v->size() - k.pre - k.suf);
    }
}

// The length of the common start (case-insensitive) of the cores of a and b at kept position k; npos when they do not
// both have a segment there or the two segments are equal.
size_t CoreLcp(const KeptPos& k, const GroupMember& a, const GroupMember& b)
{
    const std::wstring_view* va = SegAt(a, k.p);
    const std::wstring_view* vb = SegAt(b, k.p);
    if (!va || !vb || util::EqualNoCase(*va, *vb))
        return std::wstring_view::npos;
    const std::wstring_view ca = KeptCore(k, *va), cb = KeptCore(k, *vb);
    size_t n = 0;
    while (n < ca.size() && n < cb.size() && FoldAscii(ca[n]) == FoldAscii(cb[n]))
        ++n;
    return n;
}

// Every two members that differ in a kept segment are told apart by ONE of those positions: the one where their cores
// differ earliest (right-most on a tie). The head form of that position must show one character past that common start.
void AssignHeads(const std::vector<GroupMember>& m, std::vector<KeptPos>& ks)
{
    for (size_t a = 0; a < m.size(); ++a) {
        for (size_t b = a + 1; b < m.size(); ++b) {
            size_t best = ks.size(), bestLcp = 0;
            for (size_t q = 0; q < ks.size(); ++q) {
                const size_t n = CoreLcp(ks[q], m[a], m[b]);
                if (n != std::wstring_view::npos && (best == ks.size() || n <= bestLcp)) {
                    best = q;
                    bestLcp = n;
                }
            }
            if (best < ks.size() && bestLcp + 1 > ks[best].head)
                ks[best].head = bestLcp + 1;
        }
    }
}

// The shortest form of 'level' ("..." never stands for 3 characters or fewer). A head that is not shorter than the core
// gives the window form.
void SetForm(KeptPos& k, KeptPos::Level level)
{
    if (level == KeptPos::kWhole || !k.differs) {
        k.level = KeptPos::kWhole;
        k.L = k.pre;
        k.R = k.suf;
        k.H = k.core;
    } else if (level == KeptPos::kWindow || k.head >= k.core) {
        k.level = KeptPos::kWindow;
        k.L = k.pre <= 3 ? k.pre : 0;
        k.R = k.suf <= 3 ? k.suf : 0;
        k.H = k.core;
    } else {
        k.level = KeptPos::kHead;
        k.L = k.pre <= 3 ? k.pre : 0;
        k.R = 0;
        k.H = k.head;
    }
}

bool KeptLead(const KeptPos& k) { return k.level != KeptPos::kWhole && k.L < k.pre; }   // the text starts with "..."
bool KeptTrail(const KeptPos& k)                                                           // the text ends with "..."
{
    return k.level == KeptPos::kHead || (k.level == KeptPos::kWindow && k.R < k.suf);
}

size_t KeptSegLen(const KeptPos& k)   // the longest text of a member at this position
{
    if (k.level == KeptPos::kWhole)
        return k.full;
    return (KeptLead(k) ? 3 : 0) + k.L + k.H + k.R + (KeptTrail(k) ? 3 : 0);
}

// The separator in front of kept position q for a member that has all kept positions: in front of the first one "...\"
// when segments precede it, else nothing; between two "\", or the gap "\...\". A gap next to a "..." of the segment
// text is only "\" (in front of the first one: nothing).
size_t KeptSepLen(const std::vector<KeptPos>& ks, size_t q)
{
    const bool gap = q == 0 ? ks[q].p > 0 : ks[q].p != ks[q - 1].p + 1;
    if (!gap || KeptLead(ks[q]) || (q > 0 && KeptTrail(ks[q - 1])))
        return q == 0 ? 0 : 1;
    return q == 0 ? 4 : 5;
}

// What follows the last kept segment when the parent folder is not kept (segments follow it):
//   kAlways  - "\..." (review_T19b re-review 2 O1: the text must not read as if the last kept segment were the folder);
//   kIfPlain - "\..." only when the text has no "..." elsewhere (no lead, gap or cut segment): the fallback when
//              kAlways does not fit and the group has tails that are shown whole. The member that has ALL kept
//              positions then always contains "..." and cannot equal a tail that is shown whole; a member with fewer
//              kept positions may render without any "..." - such collisions are left to the final uniqueness check
//              (" #k"; T17, review_T19b re-review 3 O1);
//   kNone    - nothing (the parent folder is kept, or kAlways does not fit and every tail of the group is rebuilt).
enum class EndMark { kNone, kIfPlain, kAlways };

size_t KeptEndLen(const std::vector<KeptPos>& ks, EndMark endMark)
{
    if (endMark != EndMark::kIfPlain)
        return endMark == EndMark::kAlways ? 4 : 0;
    for (size_t q = 0; q < ks.size(); ++q) {
        const bool gap = q == 0 ? ks[q].p > 0 : ks[q].p != ks[q - 1].p + 1;
        if (gap || KeptLead(ks[q]) || KeptTrail(ks[q]))
            return 0;
    }
    return 4;
}

// The text length of a member with all kept positions (members with fewer kept positions are not longer).
size_t KeptTotalLen(const std::vector<KeptPos>& ks, EndMark endMark)
{
    size_t n = KeptEndLen(ks, endMark);
    for (size_t q = 0; q < ks.size(); ++q)
        n += KeptSepLen(ks, q) + KeptSegLen(ks[q]);
    return n;
}

// Chooses the forms within 'budget': every position starts in its shortest form (kHead, which still tells its pairs
// apart); then, cheapest first, whole cores (kWindow) and whole segments (kWhole); what is left widens the shown text one
// character at a time, round robin. False (unless 'force') when even the shortest forms do not fit; with 'force' the
// heads are shortened below 'head' then (labels may become equal: the caller's final check handles that).
bool AllocateKept(std::vector<KeptPos>& ks, EndMark endMark, size_t budget, bool force)
{
    for (KeptPos& k : ks)
        SetForm(k, KeptPos::kHead);
    if (KeptTotalLen(ks, endMark) > budget) {
        if (!force)
            return false;
        for (bool progress = true; progress && KeptTotalLen(ks, endMark) > budget;) {
            progress = false;
            for (KeptPos& k : ks) {
                if (k.level != KeptPos::kWhole && k.H > 1 && KeptTotalLen(ks, endMark) > budget) {
                    k.level = KeptPos::kHead;
                    k.R = 0;
                    --k.H;
                    progress = true;
                }
            }
        }
        return true;
    }
    for (const KeptPos::Level level : {KeptPos::kWindow, KeptPos::kWhole}) {
        for (;;) {
            size_t best = ks.size(), bestLen = 0;
            for (size_t q = 0; q < ks.size(); ++q) {
                if (ks[q].level >= level)
                    continue;
                const KeptPos save = ks[q];
                SetForm(ks[q], level);
                const size_t n = KeptTotalLen(ks, endMark);
                ks[q] = save;
                if (n <= budget && (best == ks.size() || n <= bestLen)) {   // cheapest, right-most on a tie
                    best = q;
                    bestLen = n;
                }
            }
            if (best == ks.size())
                break;
            SetForm(ks[best], level);
        }
    }
    for (bool progress = true; progress;) {
        progress = false;
        for (KeptPos& k : ks) {
            if (k.level == KeptPos::kWhole)
                continue;
            size_t* const var[3] = {&k.H, &k.L, &k.R};
            const size_t cap[3] = {k.level == KeptPos::kHead ? k.core - 1 : k.H, k.pre, k.level == KeptPos::kWindow ? k.suf : 0};
            for (int w = 0; w < 3; ++w) {
                if (*var[w] >= cap[w])
                    continue;
                ++*var[w];
                if (KeptTotalLen(ks, endMark) <= budget) {
                    progress = true;
                    break;
                }
                --*var[w];
            }
        }
    }
    return true;
}

void LayoutKept(const std::vector<GroupMember>& m, const std::vector<size_t>& pos, std::vector<KeptPos>& ks)
{
    ks.assign(pos.size(), KeptPos());
    for (size_t q = 0; q < pos.size(); ++q) {
        ks[q].p = pos[q];
        MeasurePos(m, ks[q]);
    }
    AssignHeads(m, ks);
}

void AppendKeptSeg(std::wstring& out, const KeptPos& k, std::wstring_view v)
{
    if (k.level == KeptPos::kWhole) {
        out.append(v);
        return;
    }
    if (KeptLead(k))
        out.append(L"...");
    size_t L = k.L;
    if (L > 0 && L < k.pre && IsLowSurrogate(v[k.pre - L]))
        --L;
    out.append(v.substr(k.pre - L, L));
    const std::wstring_view c = KeptCore(k, v);
    if (k.level == KeptPos::kWindow) {
        size_t R = k.R;
        if (R > 0 && R < k.suf && IsHighSurrogate(v[v.size() - k.suf + R - 1]))
            --R;
        out.append(c);
        out.append(v.substr(v.size() - k.suf, R));
    } else {
        size_t n = (std::min)(k.H, c.size());
        if (n > 0 && n < c.size() && IsHighSurrogate(c[n - 1]))
            ++n;   // never a lone high surrogate (a longer head still differs where the shorter one did)
        out.append(c.substr(0, n));
    }
    if (KeptTrail(k))
        out.append(L"...");
}

std::wstring RenderMember(const GroupMember& x, const std::vector<KeptPos>& ks, EndMark endMark, size_t budget)
{
    std::wstring out;
    size_t prev = ks.size();
    for (size_t q = 0; q < ks.size(); ++q) {
        const KeptPos& k = ks[q];
        if (k.p < x.off)
            continue;
        const size_t t = k.p - x.off;
        const bool first = prev == ks.size();
        const bool gap = first ? t > 0 : k.p != ks[prev].p + 1;
        if (gap) {
            const bool merged = KeptLead(k) || (!first && KeptTrail(ks[prev]));
            if (first)
                out.append(merged ? L"" : L"...\\");
            else
                out.append(merged ? L"\\" : L"\\...\\");
        } else if (!first) {
            out += L'\\';
        }
        AppendKeptSeg(out, k, x.seg[t]);
        prev = q;
    }
    // No kept segment: all segments of this tail lie right of the kept positions (it is told apart from the longer
    // members by having no segment at a kept position; with the parent folder dropped it has nothing to show,
    // review_T19b re-review 2 O2), or its tail equals another member's one (the same folder). The primary first/last
    // form; the final check of RefreshTabLabels covers the rare case in which that equals another label.
    if (prev == ks.size()) {
        out.clear();
        AppendQualifier(out, x.tail, budget);
        return out;
    }
    if (KeptEndLen(ks, endMark) > 0)
        out.append(L"\\...");
    if (out.size() > budget) {   // only when even the forced forms do not fit (or a surrogate pair was completed)
        std::wstring cut;
        AppendCut(cut, out, budget);
        out.swap(cut);
    }
    return out;
}

// review_T19b S1 / S1-R. Rebuilds the qualifiers of ONE group of tabs with the same file name (members = indices into
// views, depth[i] = the depth TabQualifier used for tab i, so every tail of the group differs from the others). A tail
// that fits the budget is shown whole. For the others: the set of kept segment positions - for every two members that no
// kept position separates yet the right-most position where they differ (one pass is enough: positions are only added,
// so a separated pair stays separated) - plus the parent folder when that still fits; then AllocateKept / RenderMember.
// Without the parent folder the texts end in "\..." (EndMark::kAlways); only when that does not fit the fix2 rule
// (kIfPlain / kNone, KeptEndLen) is used, so the end mark never costs a " #k". out[a] belongs to members[a].
void BuildGroupQualifiers(const std::vector<const DocView*>& views, const std::vector<std::wstring>& bases,
                          const std::vector<size_t>& members, const std::vector<int>& depth, std::vector<std::wstring>& out)
{
    const size_t g = members.size();
    const size_t budget = QualifierBudget(bases[members[0]].size());   // the same for the whole group (same name length)
    out.assign(g, std::wstring());
    std::vector<GroupMember> m;
    size_t D = 0;
    for (size_t a = 0; a < g; ++a) {
        const std::wstring_view tail = DirTail(DirView(views[members[a]]->Path()), depth[members[a]]);
        if (tail.size() <= budget) {
            out[a].assign(tail);
            continue;
        }
        m.emplace_back();
        GroupMember& x = m.back();
        x.tail = tail;
        x.index = a;
        SplitSegments(tail, x.seg);
        D = (std::max)(D, x.seg.size());
    }
    if (D == 0)
        return;
    for (GroupMember& x : m)
        x.off = D - x.seg.size();
    std::vector<char> keep(D, 0);
    for (size_t a = 0; a < m.size(); ++a) {
        for (size_t b = a + 1; b < m.size(); ++b) {
            bool separated = false;
            for (size_t p = 0; p < D && !separated; ++p)
                separated = keep[p] && SegDiffers(m[a], m[b], p);
            if (separated)
                continue;
            for (size_t p = D; p-- > 0;) {   // right-most differing position (none: the tails are equal, nothing to do)
                if (SegDiffers(m[a], m[b], p)) {
                    keep[p] = 1;
                    break;
                }
            }
        }
    }
    std::vector<size_t> pos;
    for (size_t p = 0; p < D; ++p)
        if (keep[p])
            pos.push_back(p);
    std::vector<KeptPos> ks;
    bool done = false;
    EndMark endMark = EndMark::kNone;
    if (pos.empty() || pos.back() != D - 1) {   // with the parent folder, when it fits
        pos.push_back(D - 1);
        LayoutKept(m, pos, ks);
        done = AllocateKept(ks, endMark, budget, false);
        pos.pop_back();
    }
    if (!done) {
        if (pos.empty())
            pos.push_back(D - 1);
        LayoutKept(m, pos, ks);
        const bool dropped = pos.back() != D - 1;
        if (dropped) {   // review_T19b re-review 2 O1: "\..." after the last kept segment
            endMark = EndMark::kAlways;
            done = AllocateKept(ks, endMark, budget, false);
        }
        if (!done) {
            endMark = dropped && m.size() < g ? EndMark::kIfPlain : EndMark::kNone;
            if (!AllocateKept(ks, endMark, budget, false))
                AllocateKept(ks, endMark, budget, true);
        }
    }
    for (const GroupMember& x : m)
        out[x.index] = RenderMember(x, ks, endMark, budget);
}

// "<name>[ - <qualifier>]": the label without the state suffix. A qualifier longer than its budget goes through
// AppendQualifier (the primary first/last form); BuildGroupQualifiers hands in qualifiers that already fit.
std::wstring LabelCore(const std::wstring& name, std::wstring_view qualifier)
{
    std::wstring label;
    if (qualifier.empty()) {
        AppendCut(label, name, kMaxName);
    } else {
        const size_t avail = kMaxQualified - kQualSep;
        size_t qBudget = QualifierBudget(name.size());
        if (qBudget > qualifier.size())
            qBudget = qualifier.size();
        const size_t nBudget = avail - qBudget;
        AppendCut(label, name, nBudget);
        label += L" \x2014 ";   // em dash
        AppendQualifier(label, qualifier, qBudget);
    }
    return label;
}

void AppendStateSuffix(std::wstring& label, ViewState state)
{
    switch (state) {
    case ViewState::Queued: label += L" [queued]"; break;
    case ViewState::Analyzing: label += L" [analyzing]"; break;
    case ViewState::Incomplete: label += L" [incomplete]"; break;
    case ViewState::Failed: label += L" [failed]"; break;
    case ViewState::Cancelled: label += L" [cancelled]"; break;
    default: break;
    }
}

// True when two members of a same-named group have labels that are equal IGNORING CASE (util::EqualNoCase, like every
// other comparison of the label scheme and like Windows; review_T19b re-review 2 S1-R2) although their folders differ
// (two tabs of the same folder - a case-only difference - are not counted). 'mark' (optional, one entry per member): set
// to 1 for every member of such a pair. O(group^2) compares, no allocation.
bool FindClashes(const std::vector<const DocView*>& views, const std::vector<size_t>& members,
                 const std::vector<std::wstring>& cores, std::vector<size_t>* mark)
{
    bool any = false;
    for (size_t a = 0; a < members.size(); ++a) {
        for (size_t b = a + 1; b < members.size(); ++b) {
            const size_t i = members[a], j = members[b];
            if (!util::EqualNoCase(cores[i], cores[j]) ||
                util::EqualNoCase(DirView(views[i]->Path()), DirView(views[j]->Path())))
                continue;
            any = true;
            if (!mark)
                return true;
            (*mark)[a] = (*mark)[b] = 1;
        }
    }
    return any;
}

// A strict order of tabs that does not depend on the tab order (except for two tabs of the very same path): the full path
// case-insensitively, then case-sensitively, then the tab index.
bool PathBefore(const std::vector<const DocView*>& views, size_t i, size_t j)
{
    const std::wstring& a = views[i]->Path();
    const std::wstring& b = views[j]->Path();
    const int c = util::CompareNoCase(a, b);
    if (c != 0)
        return c < 0;
    if (a != b)
        return a < b;
    return i < j;
}

// 'q' cut to make room for " #k" (the last resort of RefreshTabLabels), within 'budget'.
std::wstring OrdinalQualifier(std::wstring_view q, size_t k, size_t budget)
{
    const std::wstring tag = L" #" + std::to_wstring(k);
    std::wstring out;
    AppendCut(out, q, budget > tag.size() ? budget - tag.size() : 0);
    out += tag;
    return out;
}

}  // namespace

void CMainFrame::RefreshTabLabels()
{
    if (!m_tabs.m_hWnd)
        return;
    if (m_openSlice) {   // T18d: inside a step-3 slice the labels are refreshed once, at its end (EndOpenSlice)
        m_labelsDirty = true;
        return;
    }
    m_labelsDirty = false;
    // review_T18b3 O5: the page views and their file names are read once (n allocations, not n^2); the duplicate
    // test compares the cached names without allocating. T19b: the qualifier is a view into the path (no allocation).
    // Allocations: the label strings, and in pass 2 for a group that is rebuilt O(group) more (members, the segment
    // lists, KeptPos / pos / keep, rank, the qualifier and " #k" strings; review_T19b re-review 2 O4), never one per
    // pair. All of them happen before pass 4 writes anything, so an out-of-memory only leaves stale tab texts.
    const int n = m_tabs.GetPageCount();
    std::vector<const DocView*> views;
    std::vector<std::wstring> bases;
    views.reserve(static_cast<size_t>(n));
    bases.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        const DocView* v = m_tabs.PageView(i);
        views.push_back(v);
        bases.push_back(v ? util::BaseName(v->Path()) : std::wstring());
    }
    // Pass 1: the labels without state suffix ("cores"). md 1.6 / review_T18b3 O7: tabs with the same file name show
    // "name - <shortest folder tail that tells them apart>".
    const size_t cnt = views.size();
    std::vector<char> dup(cnt, 0);
    std::vector<int> depth(cnt, 0);
    std::vector<std::wstring> cores(cnt);
    for (size_t i = 0; i < cnt; ++i) {
        if (!views[i])
            continue;
        for (size_t j = 0; j < cnt && !dup[i]; ++j)
            dup[i] = (j != i && views[j] && util::EqualNoCase(bases[j], bases[i])) ? 1 : 0;
        cores[i] = LabelCore(bases[i], dup[i] ? TabQualifier(views, bases, i, &depth[i]) : std::wstring_view());
    }
    // Pass 2 (review_T19b S1 / S1-R): the first/last elision of a long qualifier can hide the segment in which two tabs
    // differ. A same-named group with equal cores (state suffix not counted, ASCII case ignored: review_T19b re-review 2
    // S1-R2, also for the primary labels) is rebuilt as a whole; what is still equal afterwards gets " #k" (see the
    // block comment before the anonymous namespace).
    std::vector<char> checked(cnt, 0);
    for (size_t i = 0; i < cnt; ++i) {
        if (!dup[i] || checked[i])
            continue;
        std::vector<size_t> members;
        for (size_t j = i; j < cnt; ++j) {
            if (dup[j] && !checked[j] && util::EqualNoCase(bases[j], bases[i])) {
                members.push_back(j);
                checked[j] = 1;
            }
        }
        if (!FindClashes(views, members, cores, nullptr))
            continue;
        // In path order, so that the rebuilt texts do not depend on the tab order.
        std::sort(members.begin(), members.end(), [&views](size_t x, size_t y) { return PathBefore(views, x, y); });
        const size_t g = members.size();
        std::vector<std::wstring> quals;
        BuildGroupQualifiers(views, bases, members, depth, quals);
        for (size_t a = 0; a < g; ++a)
            cores[members[a]] = LabelCore(bases[members[a]], quals[a]);
        std::vector<size_t> rank(g, 0);
        if (!FindClashes(views, members, cores, &rank))
            continue;
        // Last resort 1: the members with equal labels (ignoring ASCII case, util::EqualNoCase) get " #k", k = 1 + the number of members with
        // the same label (ignoring ASCII case) whose path comes first (PathBefore).
        const size_t budget = QualifierBudget(bases[members[0]].size());
        for (size_t a = 0; a < g; ++a) {
            if (!rank[a])
                continue;
            for (size_t b = 0; b < g; ++b) {
                if (b != a && rank[b] && util::EqualNoCase(cores[members[b]], cores[members[a]]) &&
                    PathBefore(views, members[b], members[a]))
                    ++rank[a];
            }
        }
        for (size_t a = 0; a < g; ++a) {
            if (rank[a])
                cores[members[a]] = LabelCore(bases[members[a]], OrdinalQualifier(quals[a], rank[a], budget));
        }
        if (!FindClashes(views, members, cores, nullptr))
            continue;
        // Last resort 2 (review_T19b re-review 2 O3): resort 1 can still leave equal labels - two members with
        // DIFFERENT labels both get " #1" and the middle cut that makes room for it can make the two texts equal; or a
        // folder name itself ends in " #k". Every member gets " #k" with its rank in the group. The text after the last
        // blank is then "#k" with a different k for every member: always distinct, also ignoring ASCII case.
        for (size_t a = 0; a < g; ++a) {
            size_t k = 1;
            for (size_t b = 0; b < g; ++b) {
                if (b != a && PathBefore(views, members[b], members[a]))
                    ++k;
            }
            cores[members[a]] = LabelCore(bases[members[a]], OrdinalQualifier(quals[a], k, budget));
        }
    }
    // Pass 3 (review_T19b O1-R): the state suffixes. Every text is complete before the first one is written, so an
    // exception (bad_alloc) up to here leaves all tabs with their old texts.
    for (size_t i = 0; i < cnt; ++i) {
        if (!views[i])
            continue;
        AppendStateSuffix(cores[i], views[i]->State());
        DW32_VERIFY(cores[i].size() <= static_cast<size_t>(CDocTabView::kTabTextMax));
    }
    // Pass 4: set the texts that changed. SetPageTitle does not throw (WTL allocates with ATLTRY; a failed allocation
    // returns false and keeps that tab's old text).
    for (int i = 0; i < n; ++i) {
        const size_t s = static_cast<size_t>(i);
        if (!views[s])
            continue;
        const LPCTSTR cur = m_tabs.GetPageTitle(i);
        if (!cur || cores[s] != cur)
            m_tabs.SetPageTitle(i, cores[s].c_str());
    }
}

std::wstring CMainFrame::TabLabel(const DocView& v, std::wstring_view qualifier)
{
    // review_T18b3 S1: the ONLY place a label is shortened (CDocTabView::ShortenTitle never cuts: it copies the label
    // with every '&' doubled into the item text, review_T22 S4; m_cchTabTextLength = kTabItemTextMax = 2 x
    // kTabTextMax, so a label of <= kTabTextMax characters always fits). The name (and the qualifier) are cut in the MIDDLE, so their start and end (".dll", the folder)
    // stay visible; the state suffix (D10) always follows in full. A qualified label has kMaxQualified characters for
    // "name - qualifier": the qualifier keeps up to kMinQualBudget of them (more when the name is short), the name the
    // rest. The tooltip keeps the full path.
    std::wstring label = LabelCore(util::BaseName(v.Path()), qualifier);
    AppendStateSuffix(label, v.State());
    DW32_VERIFY(label.size() <= static_cast<size_t>(CDocTabView::kTabTextMax));
    return label;
}

LRESULT CMainFrame::OnTabPageActivated(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_tabs.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    OnTabActivated(static_cast<int>(static_cast<INT_PTR>(pnmh->idFrom)));
    return 0;
}

LRESULT CMainFrame::OnTabContextMenu(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_tabs.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    const WTL::LPTBVCONTEXTMENUINFO cmi = reinterpret_cast<WTL::LPTBVCONTEXTMENUINFO>(pnmh);
    const DocView* v = m_tabs.PageView(static_cast<int>(static_cast<INT_PTR>(pnmh->idFrom)));
    if (!v)
        return 0;
    const UINT viewId = v->Id();   // by id: the page index / view may change before the command runs (R13)
    HMENU hMenu = ::LoadMenuW(ATL::_AtlBaseModule.GetResourceInstance(), MAKEINTRESOURCEW(IDR_TAB_CONTEXT));
    if (!hMenu)
        return 0;
    HMENU hPopup = ::GetSubMenu(hMenu, 0);
    UINT cmd = 0;
    if (hPopup) {
        const int tabs = m_tabs.GetPageCount();
        ::EnableMenuItem(hPopup, IDM_TAB_CLOSE_OTHERS, MF_BYCOMMAND | (tabs > 1 ? MF_ENABLED : MF_GRAYED));
        ::EnableMenuItem(hPopup, IDM_TAB_REFRESH, MF_BYCOMMAND | (v->IsBusy() ? MF_GRAYED : MF_ENABLED));
        // I8: TPM_RETURNCMD, the command is posted (runs from the message loop, never inside the menu handling)
        cmd = static_cast<UINT>(::TrackPopupMenu(hPopup, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                                 cmi->pt.x, cmi->pt.y, 0, m_hWnd, nullptr));
    }
    ::DestroyMenu(hMenu);
    if (cmd != 0)
        PostMessage(WM_APP_TAB_COMMAND, static_cast<WPARAM>(cmd), static_cast<LPARAM>(viewId));
    return 0;
}

LRESULT CMainFrame::OnCloseTabMsg(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    bHandled = TRUE;
    UINT id = static_cast<UINT>(wParam);
    if (id == 0 && m_active)
        id = m_active->Id();
    RequestCloseView(id);   // queued only
    return 0;
}

LRESULT CMainFrame::OnTabCommand(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    bHandled = TRUE;
    TabContextCommand(static_cast<UINT>(wParam), static_cast<UINT>(lParam));
    return 0;
}

void CMainFrame::TabContextCommand(UINT cmd, UINT viewId)
{
    DocView* v = FindView(viewId);
    if (!v)
        return;   // closed meanwhile: ignore (R13)
    switch (cmd) {
    case IDM_TAB_CLOSE:
        RequestCloseView(viewId);
        break;
    case IDM_TAB_CLOSE_OTHERS:
    case IDM_TAB_CLOSE_ALL:
        for (const std::unique_ptr<DocView>& o : m_views)
            if (cmd == IDM_TAB_CLOSE_ALL || o.get() != v)
                RequestCloseView(o->Id());
        break;
    case IDM_TAB_COPY_PATH: {
        const ui::ClipResult r = ui::CopyTextToClipboardEx(m_hWnd, v->Path());
        SetStatus(r == ui::ClipResult::Ok ? L"Copied: " + v->Path()
                                          : std::wstring(L"Copy Full Path: the clipboard is not available"));
        break;
    }
    case IDM_TAB_OPEN_FOLDER: {
        // G7: the path is copied first; ShellExecuteW (COM / shell nested pump) runs inside a ModalScope, so the
        // executor and a WM_CLOSE wait for it.
        // T17 (review_T21 fix2 leftover): ShellPath turns the Sysnative alias of a 32-bit build into the
        // real System32 path that the 64-bit Explorer understands; any other path is unchanged.
        std::wstring args;
        try {
            args = L"/select,\"" + ui::ShellPath(v->Path()) + L"\"";
        } catch (...) {
            SetStatus(L"Open Containing Folder: out of memory");
            break;
        }
        ModalScope modal(m_modalDepth);
        const HINSTANCE r = ::ShellExecuteW(m_hWnd, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(r) <= 32)
            SetStatus(L"Open Containing Folder: cannot start explorer.exe");
        break;
    }
    case IDM_TAB_REFRESH:
        if (v->IsBusy())
            SetViewStatus(*v, L"Refresh: an analysis is running");
        else if (CanActNow())
            RefreshView(*v, RefreshKind::Refresh, L"Refresh");
        else
            DeferRefresh(viewId, RefreshKind::Refresh);
        break;
    case IDM_DOC_COPY_DEPS:   // T21: the tree root's context menu (PostDocCommand, by view id)
        CopyDependencies(*v);
        break;
    default:
        break;
    }
}

// T21 "Copy All Dependencies to Folder" (mdi_design 5.3 option A, review_T18b3 5.): a posted command may be dispatched by
// any nested pump (a pane's popup / DoModal, a broadcast recipient's box, the executor's own broadcasts): only when it is
// safe to run a modal dialog now (CanActNow), otherwise it is dropped with a status hint - never a second modal on top.
// The file list is copied from v's OWN document here, on the UI thread; the dialog's worker never reads the DepGraph.
// While the dialog runs the frame is disabled and m_modalDepth > 0: the executor does not run, so v (and its document)
// stay alive; a WM_CLOSE goes to the dialog through CloseBlocked (CLOSE CONTRACT 3).
void CMainFrame::CopyDependencies(DocView& v)
{
    if (!CanActNow()) {
        SetViewStatus(v, L"Copy Dependencies: busy - try again");
        return;
    }
    Document* doc = v.CurrentDocument();
    const DepGraph* graph = doc ? doc->Graph() : nullptr;
    if (!graph) {
        SetViewStatus(v, L"Copy Dependencies: no module data (the analysis is not finished).");
        return;
    }
    CopyDepsDlg::Outcome out;
    try {
        const CopyDepsDlg::SourceList list = CopyDepsDlg::BuildSourceList(*graph, doc->IsIncomplete());
        {
            ModalScope modal(m_modalDepth);   // CLOSE CONTRACT 1 (I8)
            out = CopyDepsDlg::Run(m_hWnd, list, &m_closePending);
        }
        if (out.straggler) {
            // the worker did not stop within its grace time after a cancel: the exit joins it with everything else
            // (OnDestroy: one 5000 ms budget, then ExitProcess - which may leave the file being copied incomplete)
            m_reaper.Reserve(1);
            m_reaper.Adopt(out.straggler);   // without reserved room Adopt joins (bounded) and may mark abandoned
            out.straggler = nullptr;
        }
        if (out.ran)
            SetViewStatus(v, util::Format(L"Copy Dependencies: copied %zu, skipped %zu, failed %zu%s", out.copied,
                                          out.skipped, out.failed, out.cancelled ? L" (cancelled)" : L""));
    } catch (...) {
        if (out.straggler) {
            m_reaper.Adopt(out.straggler);
            out.straggler = nullptr;
        }
        try {
            SetViewStatus(v, L"Copy Dependencies: not enough memory.");
        } catch (...) {
        }
    }
}

LRESULT CMainFrame::OnDocCopyDeps(WORD, WORD, HWND, BOOL&)
{
    if (m_active)
        CopyDependencies(*m_active);   // checks CanActNow and the document itself (accelerator-safe)
    return 0;
}

// T21: the toolbar's Copy Library = the tree context menu command of the ACTIVE tab's tree pane (I9: the pane uses its own
// Host() and selection; status text and checks are the pane's).
LRESULT CMainFrame::OnToolCopyLibrary(WORD, WORD, HWND, BOOL&)
{
    if (m_active && m_active->m_tree.m_hWnd)
        m_active->m_tree.SendMessage(WM_COMMAND, MAKEWPARAM(IDM_TREE_COPY_LIBRARY, 0), 0);
    return 0;
}

LRESULT CMainFrame::OnOpenErrors(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    bHandled = TRUE;
    m_openErrorsPosted = false;
    if (m_openErrors.empty())
        return 0;
    // G6: posted, so it may be dispatched by any nested pump (a pane's ShellExecuteW, a broadcast recipient's box):
    // only when it is safe, otherwise the executor posts it again later (I14).
    // T18d: also not between two slices of a batch (one box per batch, after its last slice; the executor posts it).
    if (!CanActNow() || OpenBatchRunning()) {
        RequestIdleWork();
        return 0;
    }
    std::vector<std::wstring> errors;
    errors.swap(m_openErrors);
    std::wstring text = errors.size() == 1 ? L"Cannot open the file:\n" : L"Cannot open the file(s):\n";
    for (size_t i = 0; i < errors.size(); ++i) {
        if (i)
            text += L"\n";
        text += errors[i];
    }
    ModalScope modal(m_modalDepth);   // CLOSE CONTRACT 1
    ::MessageBoxW(m_hWnd, text.c_str(), m_baseTitle.c_str(), MB_OK | MB_ICONWARNING);
    return 0;
}

// ------------------------------------------------------------------------------------------ open sources

LRESULT CMainFrame::OnOpenInitial(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    bHandled = TRUE;
    std::vector<std::wstring> files;
    files.swap(m_initialFiles);
    size_t queued = 0;
    for (const std::wstring& f : files) {
        if (queued >= kMaxBatchOpen)
            break;
        if (!EnqueueOpen(f, OpenSource::CmdLine))
            break;   // out of memory: the ones queued are opened (G5)
        ++queued;
    }
    if (files.size() > kMaxBatchOpen)
        SetStatus(L"Only the first 64 files were opened");
    return 0;
}

LRESULT CMainFrame::OnDropFiles(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    bHandled = TRUE;
    HDROP hDrop = reinterpret_cast<HDROP>(wParam);
    std::vector<std::wstring> paths;
    bool skippedDir = false, truncated = false, oom = false;
    const UINT count = ::DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    try {
        for (UINT i = 0; i < count; ++i) {
            const UINT len = ::DragQueryFileW(hDrop, i, nullptr, 0);
            std::wstring p(static_cast<size_t>(len) + 1, L'\0');
            ::DragQueryFileW(hDrop, i, &p[0], len + 1);
            p.resize(len);
            const DWORD attr = ::GetFileAttributesW(p.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                skippedDir = true;   // md 6.3: folders are skipped
                continue;
            }
            if (paths.size() >= kMaxBatchOpen) {
                truncated = true;
                break;
            }
            paths.push_back(std::move(p));
        }
    } catch (const std::bad_alloc&) {
        oom = true;   // open the ones we have (G5)
    }
    ::DragFinish(hDrop);
    for (const std::wstring& p : paths)
        if (!EnqueueOpen(p, OpenSource::Drop))
            return 0;   // status already says out of memory
    if (oom)
        m_status.SetPaneText(ID_DEFAULT_PANE, L"Drop: out of memory - not every file was opened");
    else if (truncated)
        m_status.SetPaneText(ID_DEFAULT_PANE, L"Only the first 64 files were opened");
    else if (skippedDir)
        m_status.SetPaneText(ID_DEFAULT_PANE, L"Folders are not opened (drop the files themselves)");
    return 0;
}

// ------------------------------------------------------------------------------------------ commands

LRESULT CMainFrame::OnFileOpen(WORD, WORD, HWND, BOOL&)
{
    ModalScope modal(m_modalDepth);   // T-EXIT: WM_CLOSE during the dialog is deferred (OnClose)
    SetStatus(L"Open: choose a file...");

    // IDS_FILTER_PE uses '|' as the separator (a resource string cannot hold embedded NULs).
    wchar_t filter[512] = L"";
    int n = ::LoadStringW(ATL::_AtlBaseModule.GetResourceInstance(), IDS_FILTER_PE, filter, 510);
    if (n < 0)
        n = 0;
    for (int i = 0; i < n; ++i) {
        if (filter[i] == L'|')
            filter[i] = L'\0';
    }
    filter[n] = L'\0';
    filter[n + 1] = L'\0';

    wchar_t file[MAX_PATH * 4] = L"";
    OPENFILENAMEW ofn;
    ::ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_hWnd;
    ofn.lpstrFilter = filter;
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file) / sizeof(file[0]));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER | OFN_DONTADDTORECENT |
        OFN_NOCHANGEDIR;
    if (::GetOpenFileNameW(&ofn)) {
        if (!m_closePending)   // the app is closing: do not start an analysis
            EnqueueOpen(file, OpenSource::Open);   // opened by the first idle run after the dialog (md 5.1)
    } else {
        SetStatus(m_active ? m_active->StatusText() : LoadStr(IDS_STATUS_WELCOME));
    }
    return 0;
}

LRESULT CMainFrame::OnFileRefresh(WORD, WORD, HWND, BOOL&)
{
    // md 3.3: the active tab; now when safe (same timing as before), otherwise from the executor.
    if (!m_active) {
        SetStatus(L"Refresh: no file is open");
        return 0;
    }
    DocView& v = *m_active;
    if (v.IsBusy()) {
        SetViewStatus(v, L"Refresh: an analysis is running");
        return 0;
    }
    if (CanActNow())
        RefreshView(v, RefreshKind::Refresh, L"Refresh");   // "Refreshed: <path>" once done
    else
        DeferRefresh(v.Id(), RefreshKind::Refresh);
    return 0;
}

LRESULT CMainFrame::OnFileCancel(WORD, WORD, HWND, BOOL&)
{
    // T9: the DONE message still arrives (current generation) with the partial graph -> FinishOpen shows it as
    // "(incomplete)". The accelerator bypasses the disabled menu item: re-checked here. A queued tab is cancelled
    // before it starts.
    DocView* v = m_active;
    if (v && v->State() == ViewState::Analyzing && v->m_doc.Cancel())
        SetViewStatus(*v, L"Cancelling the analysis...");
    else if (v && v->State() == ViewState::Queued)
        CancelQueued(*v);
    else
        SetStatus(L"Cancel Analysis: no analysis is running");
    return 0;
}

LRESULT CMainFrame::OnFileClose(WORD, WORD, HWND, BOOL&)
{
    if (m_active) {
        RequestCloseView(m_active->Id());   // queued; the executor closes it
    } else {
        m_closeNoDoc = true;   // the old "close with nothing open": Closing(null) + Closed from the executor
        RequestIdleWork();
    }
    return 0;
}

LRESULT CMainFrame::OnFileCloseAll(WORD, WORD, HWND, BOOL&)
{
    for (const std::unique_ptr<DocView>& v : m_views)
        RequestCloseView(v->Id());
    return 0;
}

LRESULT CMainFrame::OnFileExport(WORD, WORD, HWND, BOOL&)
{
    if (m_active && m_active->IsBusy()) {   // accelerators bypass the disabled menu item
        SetStatus(L"Export Report: an analysis is running");
        return 0;
    }
    ModalScope modal(m_modalDepth);   // T-EXIT: save dialog. md 3.4: no tab switch / close while it runs
    // false = cancelled / reported by the dialog itself (no frame message); no tab: m_noDoc ("no file is open")
    Extras::ExportReport(m_hWnd, m_active ? m_active->m_doc : m_noDoc);
    return 0;
}

LRESULT CMainFrame::OnFileExit(WORD, WORD, HWND, BOOL&)
{
    PostMessage(WM_CLOSE);
    return 0;
}

LRESULT CMainFrame::OnFileRecent(WORD, WORD wID, HWND, BOOL&)
{
    wchar_t buf[1024] = L"";
    if (!m_mru.GetFromList(wID, buf, static_cast<int>(sizeof(buf) / sizeof(buf[0]))))
        return 0;
    std::wstring path = buf;
    DWORD attr = ::GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        // The file is gone: drop the entry (the message box is shown after the list is consistent again).
        m_mru.RemoveById(wID);
        SaveMru();
        SetStatus(L"Removed from the recent list (file not found): " + path);
        ModalScope modal(m_modalDepth);   // T18b3 (md 5.5): this box had no ModalScope before
        ::MessageBoxW(m_hWnd, (L"The file no longer exists and was removed from the recent list:\n" + path).c_str(),
            m_baseTitle.c_str(), MB_OK | MB_ICONWARNING);
        return 0;
    }
    EnqueueOpen(path, OpenSource::Mru);   // a new tab, or a switch to the tab that shows it (md 6.2)
    return 0;
}

LRESULT CMainFrame::OnViewStatusBar(WORD, WORD, HWND, BOOL&)
{
    Settings::Data& s = Settings::Get();
    s.statusBar = !s.statusBar;
    ApplySettings(false);   // display only: no INI re-read, no re-analysis
    return 0;
}

LRESULT CMainFrame::OnViewFullPaths(WORD, WORD, HWND, BOOL&)
{
    Settings::Data& s = Settings::Get();
    s.fullPaths = !s.fullPaths;
    ApplySettings(false);   // display only: no INI re-read, no re-analysis
    SetStatus(s.fullPaths ? L"Full Paths: on" : L"Full Paths: off");
    return 0;
}

LRESULT CMainFrame::OnViewUndecorate(WORD, WORD, HWND, BOOL&)
{
    Settings::Data& s = Settings::Get();
    s.undecorate = !s.undecorate;
    ApplySettings(false);   // display only: no INI re-read, no re-analysis
    SetStatus(s.undecorate ? L"Undecorate C++ Names: on" : L"Undecorate C++ Names: off");
    return 0;
}

LRESULT CMainFrame::OnViewExpandAll(WORD, WORD, HWND, BOOL&)
{
    if (m_active)
        m_active->m_tree.ExpandAll();   // the pane reports its own state in the status bar
    else
        SetStatus(L"Expand All: no module tree (open a file first).");
    return 0;
}

LRESULT CMainFrame::OnViewCollapseAll(WORD, WORD, HWND, BOOL&)
{
    if (m_active)
        m_active->m_tree.CollapseAll();
    else
        SetStatus(L"Collapse All: no module tree (open a file first).");
    return 0;
}

LRESULT CMainFrame::OnViewFind(WORD, WORD, HWND, BOOL&)
{
    Extras::FindInTree(m_hWnd, m_active ? &m_active->m_tree : nullptr, false);   // false = cancelled
    return 0;
}

LRESULT CMainFrame::OnViewFindNext(WORD, WORD, HWND, BOOL&)
{
    Extras::FindInTree(m_hWnd, m_active ? &m_active->m_tree : nullptr, true);
    return 0;
}

LRESULT CMainFrame::OnViewProblems(WORD, WORD, HWND, BOOL&)
{
    if (m_active && m_active->IsBusy()) {
        SetStatus(L"Problems: an analysis is running");
        return 0;
    }
    Extras::ShowProblems(m_hWnd, m_active ? m_active->m_doc : m_noDoc);   // the viewer then follows the facade
    return 0;
}

LRESULT CMainFrame::OnViewManifest(WORD, WORD, HWND, BOOL&)
{
    if (m_active && m_active->IsBusy()) {
        SetStatus(L"Manifest: an analysis is running");
        return 0;
    }
    Extras::ShowManifest(m_hWnd, m_active ? m_active->m_doc : m_noDoc);
    return 0;
}

LRESULT CMainFrame::OnViewApiSets(WORD, WORD, HWND, BOOL&)
{
    Extras::ShowApiSets(m_hWnd);
    return 0;
}

LRESULT CMainFrame::OnViewKnownDlls(WORD, WORD, HWND, BOOL&)
{
    Extras::ShowKnownDlls(m_hWnd);
    return 0;
}

LRESULT CMainFrame::OnViewNextTab(WORD, WORD wID, HWND, BOOL&)
{
    const int n = m_tabs.m_hWnd ? m_tabs.GetPageCount() : 0;
    if (n < 2)
        return 0;
    if (!CanSwitchTab()) {   // md 5.1: never switch inside a nested pump / the executor
        SetStatus(L"Busy - try again");
        return 0;
    }
    const int cur = m_tabs.GetActivePage();
    const int next = (wID == IDM_VIEW_PREV_TAB) ? (cur > 0 ? cur - 1 : n - 1) : (cur + 1 < n ? cur + 1 : 0);
    m_tabs.ActivatePage(next);   // -> OnTabActivated; published by the next idle run
    return 0;
}

LRESULT CMainFrame::OnTreeBuild(WORD, WORD wID, HWND, BOOL&)
{
    int mode = static_cast<int>(wID) - IDM_OPT_TREE_CHILDONLY;
    if (mode < Settings::kChildOnly || mode > Settings::kRecursive)
        return 0;
    Settings::Get().treeBuild = mode;
    SyncUiState();
    static const wchar_t* const kNames[] = { L"Child Only", L"Recursive on Direct Imports Only", L"Recursive" };
    SetStatus(std::wstring(L"Tree Build Behaviour: ") + kNames[mode]);
    ReanalyzeActiveIfSettingsChanged(L"Tree Build Behaviour");   // T9 / D12: the active tab with the new mode
    return 0;
}

LRESULT CMainFrame::OnOptSearchFolders(WORD, WORD, HWND, BOOL&)
{
    ModalScope modal(m_modalDepth);   // T-EXIT
    if (Dialogs::ShowSearchFolders(m_hWnd)) {
        // T-EXITb: the folders are already stored (SaveState runs in OnDestroy); no analysis for a closing app
        if (!m_closePending) {
            // the search order changed: resolve the active tab again (also when running); the other tabs when they
            // are published next (D12). Inside the ModalScope -> from the executor right after this handler.
            if (m_active && m_active->State() == ViewState::Queued)
                SetStatus(L"Search Folders: the queued analysis will use the new folders");   // it resolves later
            else if (!m_active || !m_active->m_doc.IsOpen())
                SetStatus(L"Search Folders: no file is open");
            else if (CanActNow())
                RefreshView(*m_active, RefreshKind::Force, L"Search Folders");
            else
                DeferRefresh(m_active->Id(), RefreshKind::Force);
        }
    }   // else: cancelled / unchanged - no message (T17b1: the "(stub)" status text is gone)
    return 0;
}

LRESULT CMainFrame::OnOptSettings(WORD, WORD, HWND, BOOL&)
{
    ModalScope modal(m_modalDepth);   // T-EXIT
    if (Dialogs::ShowSettings(m_hWnd))
        ApplySettings(!m_closePending);   // the dialog changed Settings::Get(): re-sync menu / toolbar / status bar
                                          // / panes; T-EXITb: no re-analysis (false) while the app is closing
    // else: cancelled / unchanged - no message
    return 0;
}

LRESULT CMainFrame::OnSettingsChangedMsg(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    ApplySettings();
    bHandled = TRUE;
    return 0;
}

void CMainFrame::ApplySettings(bool analysisSettings)
{
    const Settings::Data& s = Settings::Get();
    SyncUiState();
    if (m_status.m_hWnd) {
        const bool visible = (m_status.IsWindowVisible() != FALSE);
        if (visible != s.statusBar) {
            m_status.ShowWindow(s.statusBar ? SW_SHOWNA : SW_HIDE);
            UpdateLayout();   // bars count as present only while visible
        }
    }
    RebuildListFont();   // listFontFace / listFontSize may have changed (ApplyFont reaches the panes first)
    for (const std::unique_ptr<DocView>& v : m_views)
        v->OnSettingsChanged();   // every view's panes, hidden tabs too (R9)
    if (analysisSettings)   // T9-fix (review_T9 suggestion 5): not for the View toggles
        ReanalyzeActiveIfSettingsChanged(L"Settings");   // D12: the active tab; the others on activation
}

#ifdef _DEBUG
namespace {
// Test modeless window (WM_APP_TEST 2): subclassed to record WM_APP_DOCUMENT_CHANGED like a real viewer would.
WNDPROC g_testOldProc = nullptr;
long long g_testLog = -1;      // FrameHost.h WM_APP_TEST 9
bool g_testArmed = false;      // FrameHost.h WM_APP_TEST 10
bool g_notifyArmed = false;    // FrameHost.h WM_APP_TEST 21
int g_notifyFilter = 0;        // 0 = any phase, else 1 + phase

LRESULT CALLBACK TestModelessProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_APP_DOCUMENT_CHANGED) {
        IFrameHost* host = GetFrameHost();
        Document* doc = host ? host->CurrentDocument() : nullptr;   // the documented primary path
        const long long digit = 1 + static_cast<long long>(wParam) * 2 + (doc ? 1 : 0);
        if (g_testLog < 0) g_testLog = 0;
        if (g_testLog < 100000000LL)   // keep it within 9 digits (LRESULT is 32-bit on x86)
            g_testLog = g_testLog * 10 + digit;
        if (g_notifyArmed && (g_notifyFilter == 0 || g_notifyFilter == static_cast<int>(wParam) + 1)) {
            // hook 21: a broadcast recipient that pumps messages (one-shot; other phases do not consume it)
            g_notifyArmed = false;
            ::MessageBoxW(hWnd, L"notify", L"DW32 test notify box", MB_OK);
        }
        if (g_testArmed && host) {
            g_testArmed = false;
            host->RemoveModeless(hWnd);   // both calls happen inside the broadcast on purpose
            ::DestroyWindow(hWnd);
            return 0;
        }
        return 0;
    }
    return ::CallWindowProcW(g_testOldProc, hWnd, msg, wParam, lParam);
}
}  // namespace

// Automation hook (Debug builds only), see FrameHost.h.
LRESULT CMainFrame::OnAppTest(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    bHandled = TRUE;
    if (m_testWnd && !::IsWindow(m_testWnd))   // destroyed itself (case 10)
        m_testWnd = nullptr;
    const int page = static_cast<int>(lParam);
    switch (wParam) {
    case 1: {   // pretend the settings dialog returned true after changing Settings
        Settings::Data& s = Settings::Get();
        s.statusBar = !s.statusBar;
        s.fullPaths = !s.fullPaths;
        s.undecorate = !s.undecorate;
        ApplySettings();
        return 0;
    }
    case 2: {   // modeless test window with two edit boxes
        if (m_testWnd && ::IsWindow(m_testWnd))
            return reinterpret_cast<LRESULT>(::GetDlgItem(m_testWnd, 1001));
        m_testWnd = ::CreateWindowExW(WS_EX_TOOLWINDOW, L"#32770", L"DW32 test modeless",
            WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, 100, 100, 300, 120, m_hWnd, nullptr,
            ATL::_AtlBaseModule.GetModuleInstance(), nullptr);
        if (!m_testWnd)
            return 0;
        ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 10, 10, 200, 22,
            m_testWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(1001)), nullptr, nullptr);
        ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 10, 40, 200, 22,
            m_testWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(1002)), nullptr, nullptr);
        g_testLog = 0;
        g_testArmed = false;
        g_notifyArmed = false;   // review_T18a H4
        g_notifyFilter = 0;
        g_testOldProc = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(m_testWnd, GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(&TestModelessProc)));
        AddModeless(m_testWnd);
        return reinterpret_cast<LRESULT>(::GetDlgItem(m_testWnd, 1001));
    }
    case 3:
        if (m_testWnd) {
            RemoveModeless(m_testWnd);
            ::DestroyWindow(m_testWnd);
            m_testWnd = nullptr;
        }
        g_testArmed = false;
        g_notifyArmed = false;   // review_T18a H4: no stale arming for the next test window
        g_notifyFilter = 0;
        return 0;
    case 4: {
        wchar_t sys[1024] = L"";
        ::GetSystemDirectoryW(sys, 1024);
        RequestOpen(std::wstring(sys) + L"\\cmd.exe");
        return 0;
    }
    case 5:
        if (IFrameHost* host = GetFrameHost())
            host->OnModuleSelected(L"test.dll", ModuleSource::Tree);
        return SelectedModule() == L"test.dll" ? 1 : 0;
    case 6:
        return static_cast<LRESULT>(m_modeless.size());
    case 7: {
        IFrameHost* host = GetFrameHost();
        Document* doc = host ? host->CurrentDocument() : nullptr;
        if (!doc)
            return 0;
        const int len = GetWindowTextLength();
        std::wstring title(static_cast<size_t>(len > 0 ? len : 0) + 1, L'\0');
        GetWindowText(&title[0], len + 1);
        title.resize(static_cast<size_t>(len > 0 ? len : 0));
        const bool ok = m_published && doc == &m_published->m_doc && doc->IsOpen() && !doc->IsBusy() &&
            !doc->Path().empty() && title == m_baseTitle + L" - " + doc->Path();
        return ok ? 1 : 2;
    }
    case 8: {
        // lParam != 0: queue them for the CURRENT generation, then refresh -> they arrive stale while busy.
        // Posted to the active view's window, where its worker posts them (md 7.1).
        DocView* v = m_active;
        if (!v)
            return 0;
        const WPARAM stale = static_cast<WPARAM>(lParam ? v->m_doc.Generation() : v->m_doc.Generation() - 1);
        ::PostMessageW(v->m_hWnd, WM_APP_ANALYSIS_PROGRESS, stale, 5);
        ::PostMessageW(v->m_hWnd, WM_APP_ANALYSIS_DONE, stale, 0);
        ::PostMessageW(v->m_hWnd, WM_APP_ANALYSIS_FAILED, stale, 2);
        if (lParam) {
            if (CanActNow())
                RefreshView(*v, RefreshKind::Refresh, L"Refresh");
            else
                DeferRefresh(v->Id(), RefreshKind::Refresh);
        }
        return v->m_doc.IsBusy() ? 1 : 0;
    }
    case 9:
        return static_cast<LRESULT>(g_testLog);
    case 10:
        g_testArmed = (m_testWnd != nullptr);
        return g_testArmed ? 1 : 0;
    case 11:
        return static_cast<LRESULT>(m_staleDropped);
    case 12:   // the active tab is busy, or an open / refresh request is still queued
        return ((m_active && m_active->IsBusy()) || !m_openQueue.empty() || !m_pendingRefresh.empty() ||
                !m_initialFiles.empty()) ? 1 : 0;
    case 13:
        return m_tabs.m_hWnd ? m_tabs.GetPageCount() : 0;
    case 14:
        return m_tabs.m_hWnd ? m_tabs.GetActivePage() : -1;
    case 15: {
        const DocView* v = m_tabs.m_hWnd ? m_tabs.PageView(page) : nullptr;
        return v ? static_cast<LRESULT>(v->State()) : 0;
    }
    case 16: {
        m_reaper.Reap();
        LRESULT n = static_cast<LRESULT>(m_reaper.Count());
        for (const std::unique_ptr<DocView>& v : m_views)
            n += v->m_doc.LiveThreadCount();
        return n;
    }
    case 17: {
        DocView* target = m_tabs.m_hWnd ? m_tabs.PageView(page) : nullptr;
        if (!target)
            return 0;
        if (target == m_active)
            return 1;
        if (!CanSwitchTab())
            return 0;
        m_tabs.ActivatePage(page);
        return m_active == target ? 1 : 0;
    }
    case 18: {
        const DocView* v = m_tabs.m_hWnd ? m_tabs.PageView(page) : nullptr;
        if (!v)
            return 0;
        RequestCloseView(v->Id());
        return 1;
    }
    case 19:
        return static_cast<LRESULT>(m_runQueue.size());
    case 20: {
        const DocView* v = nullptr;
        if (m_tabs.m_hWnd)
            v = (page == -1) ? m_active : m_tabs.PageView(page);
        return v ? reinterpret_cast<LRESULT>(v->m_hWnd) : 0;
    }
    case 21:
        if (!m_testWnd || lParam < 0 || lParam > 3)
            return 0;
        g_notifyArmed = true;
        g_notifyFilter = static_cast<int>(lParam);
        return 1;
    case 22:   // message-dispatch depth of all DocViews + their panes (0 at the top level; >= 1 in a pane's DoModal)
        return static_cast<LRESULT>(DocView::TotalDispatchDepth());
    case 23:   // number of failed DW32_VERIFY checks so far
        return static_cast<LRESULT>(g_invariantFailures);
    case 24:
        return static_cast<LRESULT>(m_pendingCloses.size());
    case 25:
        return static_cast<LRESULT>(RunningCount());
    case 26: {
        static const wchar_t* const kFiles[] = { L"kernel32.dll", L"user32.dll", L"gdi32.dll", L"advapi32.dll",
                                                 L"ole32.dll", L"shell32.dll", L"comctl32.dll", L"msvcrt.dll" };
        if (lParam < 1 || lParam > 8)
            return 0;
        wchar_t sys[1024] = L"";
        ::GetSystemDirectoryW(sys, 1024);
        LRESULT queued = 0;
        for (LPARAM i = 0; i < lParam; ++i) {   // one handler, one batch (the drop path)
            if (!EnqueueOpen(std::wstring(sys) + L"\\" + kFiles[i], OpenSource::Drop))
                break;
            ++queued;
        }
        return queued;
    }
    case 27: {   // review_T18b2 S1: positive control of hook 23
        volatile bool never = false;
        DW32_VERIFY(never);
        return static_cast<LRESULT>(g_invariantFailures);
    }
    // ---- T19b toolbar hooks ----
    case 28: {   // the toolbar's image list: icon size | bits per pixel << 8 | image count << 16 (0 = no list)
        HIMAGELIST il = m_tb.m_hWnd ? m_tb.GetImageList() : nullptr;
        int cx = 0, cy = 0;
        IMAGEINFO ii = {};
        if (!il || !::ImageList_GetIconSize(il, &cx, &cy) || !::ImageList_GetImageInfo(il, 0, &ii))
            return 0;
        BITMAP bm = {};
        ::GetObject(ii.hbmImage, sizeof(bm), &bm);
        return static_cast<LRESULT>(cx | (bm.bmBitsPixel << 8) | (::ImageList_GetImageCount(il) << 16));
    }
    case 29: {   // button at index lParam: command id (0 = separator); -1 = no such button
        TBBUTTON b = {};
        if (!m_tb.m_hWnd || !m_tb.GetButton(page, &b))
            return -1;
        return (b.fsStyle & BTNS_SEP) ? 0 : static_cast<LRESULT>(b.idCommand);
    }
    case 30: {   // image index of the button at index lParam (-1: separator / none)
        TBBUTTON b = {};
        if (!m_tb.m_hWnd || !m_tb.GetButton(page, &b) || (b.fsStyle & BTNS_SEP))
            return -1;
        return static_cast<LRESULT>(b.iBitmap);
    }
    case 31: {   // CreateToolbarImages(dpi = lParam): same packing as hook 28, the list is destroyed again
        HIMAGELIST il = Icons::CreateToolbarImages(static_cast<UINT>(lParam));
        int cx = 0, cy = 0;
        IMAGEINFO ii = {};
        LRESULT r = 0;
        if (il && ::ImageList_GetIconSize(il, &cx, &cy) && ::ImageList_GetImageInfo(il, 0, &ii)) {
            BITMAP bm = {};
            ::GetObject(ii.hbmImage, sizeof(bm), &bm);
            r = static_cast<LRESULT>(cx | (bm.bmBitsPixel << 8) | (::ImageList_GetImageCount(il) << 16));
        }
        if (il)
            ::ImageList_Destroy(il);
        return r;
    }
    case 32: {   // tooltip text of the toolbar button with command id (lParam & 0xFFFF), character (lParam >> 16); -1 = end
        // Goes through the real path: a TTN_GETDISPINFOW notification to the frame (WTL's OnToolTipTextW).
        NMTTDISPINFOW di = {};
        di.hdr.hwndFrom = m_tb.m_hWnd ? m_tb.GetToolTips() : nullptr;
        di.hdr.idFrom = static_cast<UINT_PTR>(lParam & 0xFFFF);
        di.hdr.code = TTN_GETDISPINFOW;
        SendMessage(WM_NOTIFY, di.hdr.idFrom, reinterpret_cast<LPARAM>(&di));
        const int idx = static_cast<int>((lParam >> 16) & 0xFFFF);
        if (idx >= 80 || di.szText[idx] == L'\0')
            return -1;
        return static_cast<LRESULT>(di.szText[idx]);
    }
    case 33:   // simulate a DPI change to lParam (no window move): fonts, toolbar images, band
        ApplyDpi(static_cast<UINT>(lParam));
        return static_cast<LRESULT>(m_dpi);
    // ---- T23a tab strip hooks (DocTabs.cpp) ----
    case 34:   // tab switch cross-fade duration = lParam ms (0 = default 150); returns the previous duration
        return m_tabs.m_hWnd ? static_cast<LRESULT>(m_tabs.DbgSetAnimMs(static_cast<DWORD>(lParam))) : 0;
    case 35:   // animation state: fading tabs | 0x100 timer running | 0x200 animations enabled now
        return m_tabs.m_hWnd ? m_tabs.DbgAnimState() : 0;
    case 36:   // "activeness" of page lParam x 1000 (0 inactive .. 1000 active), -1 = no such page
        return m_tabs.m_hWnd ? m_tabs.DbgLevel(page) : -1;
    case 37:   // force flags: bit 0 = high contrast palette, bit 1 = animations off; returns the previous flags
        return m_tabs.m_hWnd ? m_tabs.DbgSetForce(lParam) : 0;
    case 38: {   // T23a rework 1 (G1): tab font = the UI font at lfHeight -lParam px (a large message font); 0 = m_font
        if (!m_tabs.m_hWnd)
            return 0;
        HFONT old = m_dbgTabFont;
        m_dbgTabFont = nullptr;
        if (lParam > 0 && m_font) {
            LOGFONTW lf = {};
            if (::GetObjectW(m_font, sizeof(lf), &lf) == sizeof(lf)) {
                lf.lfHeight = -static_cast<LONG>(lParam);
                lf.lfWidth = 0;
                m_dbgTabFont = ::CreateFontIndirectW(&lf);
            }
        }
        m_tabs.SetFont(m_dbgTabFont ? m_dbgTabFont : m_font, TRUE);   // CalcTabHeight + UpdateLayout (as ApplyFonts)
        if (old)
            ::DeleteObject(old);
        RECT rc = {};
        ::GetWindowRect(m_tabs.m_tab.m_hWnd, &rc);
        return static_cast<LRESULT>(rc.bottom - rc.top);   // the tab control height
    }
    }
    return 0;
}
#endif

LRESULT CMainFrame::OnOptLoadTest(WORD, WORD, HWND, BOOL&)
{
    ModalScope modal(m_modalDepth);   // T-EXIT: file picker, message boxes, progress dialog
    LoadTestDlg::Run(m_hWnd, (m_active && m_active->m_doc.IsOpen()) ? m_active->m_doc.Path() : std::wstring(),
                     &m_closePending);
    return 0;
}

LRESULT CMainFrame::OnHelpAbout(WORD, WORD, HWND, BOOL&)
{
    ModalScope modal(m_modalDepth);   // T-EXIT
    Dialogs::ShowAbout(m_hWnd);
    return 0;
}
