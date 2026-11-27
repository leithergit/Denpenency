// Extras.cpp - T14: report export, the modeless viewers (Problems, Manifest, API Set Schema, Known DLLs) and
// "Find in Tree". See Extras.h for the entry points and core\Report.h for the report formats.
//
// Lifetime rules (FrameHost.h 2a):
//   * Every viewer is a modeless ATL::CDialogImpl owned by the frame, registered with IFrameHost::AddModeless
//     (so Tab / Esc / mnemonics work) and removed in OnDestroy. Each kind exists at most once; calling the menu
//     command again refreshes and activates the open window.
//   * A viewer keeps COPIED data only (std::wstring / rows). It never stores a Document* / DepGraph* / ModuleInfo*.
//     WM_APP_DOCUMENT_CHANGED: kDocClosing / kDocClosed clear the window ("No file is open."), kDocReady reloads
//     from IFrameHost::CurrentDocument(). The API Set / Known DLLs viewers do not depend on the document.
//   * ExportReport shows a modal save dialog that pumps messages: the Document generation is compared after it.
//
// Debug builds only (DW32_T14_TEST_HOOK, compiled out of Release):
//   * WM_COPYDATA to a viewer window (found by its caption, class #32770), dwData = 0x54140000 | cmd:
//       cmd 1: lpData = UTF-16 file path; the window writes its visible content there (UTF-8, no BOM). Returns 1.
//       cmd 2: returns 1 + number of visible rows (list viewers) / lines (text viewers).
//       cmd 3: returns 2 when the window currently holds document data, 1 when it shows the empty state.
//     (the Find window dumps "selected=<module key>\nmsg=<message line>")
//   * Environment variable DW32_T14_EXPORT_PATH: ExportReport skips the dialog and writes there (format by extension).
#include "Extras.h"
#include "Clipboard.h"
#include "MonoFont.h"
#include "Wtl.h"
#include "resource.h"
#include "extras_ids.h"
#include "FrameHost.h"
#include "Document.h"
#include "ModuleTree.h"
#include "core/Report.h"
#include "core/ApiSet.h"
#include "core/KnownDlls.h"
#include "core/PeFile.h"
#include "util/Path.h"
#include "util/Str.h"
#include <commdlg.h>
#include <algorithm>
#include <array>
#include <exception>
#include <new>
#include <string>
#include <vector>

namespace {

constexpr UINT kDocChangedMsg = WM_APP_DOCUMENT_CHANGED;
const wchar_t kAppCaption[] = L"Dependencies";
const wchar_t kNoFile[] = L"No file is open.";

// ---------------------------------------------------------------------------------------------------
// helpers

// "\n" -> "\r\n" for edit controls ("\r\n" stays as is).
std::wstring ToCrLf(const std::wstring& s)
{
    std::wstring o;
    o.reserve(s.size() + s.size() / 16);
    for (size_t i = 0; i < s.size(); ++i) {
        const wchar_t c = s[i];
        if (c == L'\r' && i + 1 < s.size() && s[i + 1] == L'\n') continue;
        if (c == L'\n') o += L'\r';
        o += c;
    }
    return o;
}

void SetStatus(const std::wstring& text)
{
    if (IFrameHost* h = GetFrameHost()) h->SetStatus(text);
}

std::wstring ErrorText(DWORD err)
{
    wchar_t* buf = nullptr;
    const DWORD n = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                     nullptr, err, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring s = util::Format(L"error %lu", static_cast<unsigned long>(err));
    if (n && buf) s += L": " + util::Trim(std::wstring(buf, n));
    if (buf) ::LocalFree(buf);
    return s;
}

// ui::CopyTextToClipboardEx (Clipboard.h) + a status bar message that names the real reason when it did not work.
// The helper retries a busy clipboard within a 75 ms budget (about 90 ms at the very worst, see Clipboard.h).
void CopyOrReport(HWND owner, const std::wstring& text)
{
    try {   // T17 R1: the NoMemory message itself allocates a std::wstring; no exception may escape a WM_COMMAND handler
        switch (ui::CopyTextToClipboardEx(owner, text)) {
        case ui::ClipResult::Ok:       break;
        case ui::ClipResult::NoMemory: SetStatus(L"Copy failed: out of memory"); break;
        case ui::ClipResult::Busy:     SetStatus(L"Copy failed: the clipboard is in use by another program"); break;
        default:                       SetStatus(L"Copy failed: the clipboard did not accept the text"); break;
        }
    } catch (...) {
    }
}

// The whole text of a dialog control (no fixed-size buffer, nothing is truncated).
std::wstring ItemText(HWND dlg, int id)
{
    HWND h = ::GetDlgItem(dlg, id);
    if (!h) return std::wstring();
    const int len = ::GetWindowTextLengthW(h);
    if (len <= 0) return std::wstring();
    std::vector<wchar_t> buf(static_cast<size_t>(len) + 1, L'\0');
    const int got = ::GetWindowTextW(h, buf.data(), len + 1);
    return std::wstring(buf.data(), static_cast<size_t>(got > 0 ? got : 0));
}

// Creates a modeless dialog object that deletes itself in OnFinalMessage once Own() was called. When Create fails (also
// when the window was created and destroyed again inside Create, which already sent WM_NCDESTROY) the object is still
// ours: it is deleted here exactly once. Returns false on failure (the object is gone).
template <class T>
bool CreateOwned(T* d, HWND owner)
{
    HWND h = d->Create(owner);
    if (!h || !::IsWindow(h)) {
        delete d;
        return false;
    }
    d->Own();
    return true;
}

void ReportCreateFailure(HWND owner, bool outOfMemory)
{
    ::MessageBoxW(owner, outOfMemory ? L"Not enough memory to open the window." : L"The window could not be created.",
                  kAppCaption, MB_OK | MB_ICONERROR);
}

// Fixed-pitch font with the height of the dialog font (caller owns it). T33l: shared with the Load Test report, a CJK
// fixed-pitch font on CJK systems (MonoFont.h).
HFONT MakeMonoFont(HFONT dlgFont)
{
    return ui::CreateReportFont(dlgFont);
}

void Activate(HWND h)
{
    if (::IsIconic(h)) ::ShowWindow(h, SW_RESTORE);
    else ::ShowWindow(h, SW_SHOW);
    ::SetForegroundWindow(h);
}

void Register(HWND h)
{
    if (IFrameHost* host = GetFrameHost()) host->AddModeless(h);
}
void Unregister(HWND h)
{
    if (IFrameHost* host = GetFrameHost()) host->RemoveModeless(h);
}

#ifdef _DEBUG
constexpr DWORD kHookMagic = 0x54140000;

bool WriteUtf8File(const std::wstring& path, const std::wstring& text)
{
    const std::string u = util::WideToUtf8(text);
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    const bool ok = ::WriteFile(h, u.data(), static_cast<DWORD>(u.size()), &n, nullptr) && n == u.size();
    ::CloseHandle(h);
    return ok;
}

// Common part of the WM_COPYDATA test hook; returns true when the message was for us (result in *res).
// 'dump' = the visible content, 'lines' = visible rows, 'hasData' = document data shown.
bool HandleHook(LPARAM lp, const std::wstring& dump, size_t lines, bool hasData, LRESULT* res)
{
    const COPYDATASTRUCT* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
    if (!cds || (cds->dwData & 0xFFFF0000u) != kHookMagic) return false;
    const unsigned cmd = (cds->dwData >> 8) & 0xFF;
    ::OutputDebugStringW((L"DW32_T14_TEST_HOOK cmd " + std::to_wstring(cmd) + L"\n").c_str());
    *res = 0;
    if (cmd == 1 && cds->lpData && cds->cbData >= sizeof(wchar_t)) {
        const std::wstring path(static_cast<const wchar_t*>(cds->lpData), cds->cbData / sizeof(wchar_t));
        const size_t z = path.find(L'\0');
        *res = WriteUtf8File(z == std::wstring::npos ? path : path.substr(0, z), dump) ? 1 : 0;
    } else if (cmd == 2) {
        *res = static_cast<LRESULT>(1 + lines);
    } else if (cmd == 3) {
        *res = hasData ? 2 : 1;
    }
    return true;
}

size_t CountLines(const std::wstring& s)
{
    size_t n = 0;
    for (wchar_t c : s) if (c == L'\n') ++n;
    return n;
}
#endif

// ---------------------------------------------------------------------------------------------------
// text viewers: Problems, Manifest

enum class TextKind { Problems = 0, Manifest = 1 };

struct TextView {
    std::wstring info;
    std::wstring text;
    bool hasData = false;
};

TextView EmptyView()
{
    TextView v;
    v.info = kNoFile;
    return v;
}

TextView BuildProblemsView(const Document* d)
{
    const DepGraph* g = d ? d->Graph() : nullptr;
    if (!g) return EmptyView();
    TextView v;
    v.hasData = true;
    size_t benign = 0;
    for (const DepProblem& p : g->Problems()) if (p.benign) ++benign;
    const size_t total = g->Problems().size();
    v.info = util::Format(L"%s - %lu problem(s), %lu benign%s", d->Path().c_str(), static_cast<unsigned long>(total - benign),
                          static_cast<unsigned long>(benign), d->IsIncomplete() ? L" (analysis incomplete)" : L"");
    if (total == 0) {
        v.text = L"No problems found.\n";
        return v;
    }
    if (total > benign) {
        v.text += L"Problems:\n";
        for (const DepProblem& p : g->Problems()) if (!p.benign) v.text += L"  " + report::ProblemLine(*g, p) + L"\n";
    }
    if (benign) {
        if (!v.text.empty()) v.text += L"\n";
        v.text += L"Benign (expected on some systems, e.g. optional API sets / delay-load fallbacks):\n";
        for (const DepProblem& p : g->Problems()) if (p.benign) v.text += L"  " + report::ProblemLine(*g, p) + L"\n";
    }
    return v;
}

TextView BuildManifestView(const Document* d)
{
    const DepGraph* g = d ? d->Graph() : nullptr;
    if (!g) return EmptyView();
    const DepModule* m = nullptr;
    if (IFrameHost* host = GetFrameHost()) {
        const std::wstring& sel = host->SelectedModule();
        if (!sel.empty()) m = d->FindModule(sel);
    }
    if (!m) m = &g->Root();
    TextView v;
    v.hasData = true;
    const std::wstring name = !m->path.empty() ? m->path : m->name;
    if (!m->pe) {
        v.info = L"Manifest of " + name;
        v.text = L"(the file was not parsed: no manifest available)\n";
        return v;
    }
    const std::string& raw = m->pe->Manifest();
    if (raw.empty()) {
        v.info = L"Manifest of " + name;
        v.text = L"(no embedded manifest)\n";
        return v;
    }
    std::wstring w = util::Utf8ToWide(raw);
    if (!w.empty() && w[0] == 0xFEFF) w.erase(0, 1);
    // SetDlgItemTextW stops at the first NUL: show embedded NULs as U+2400 (SYMBOL FOR NULL) so the rest stays visible.
    for (wchar_t& c : w)
        if (c == L'\0') c = 0x2400;
    v.info = L"Manifest of " + name;
    v.text = std::move(w);
    if (v.text.empty() || v.text.back() != L'\n') v.text += L"\n";
    return v;
}

class CTextDlg;
CTextDlg* g_text[2] = {nullptr, nullptr};

class CTextDlg : public ATL::CDialogImpl<CTextDlg>, public WTL::CDialogResize<CTextDlg>
{
public:
    enum { IDD = IDD_X_TEXT };

    explicit CTextDlg(TextKind k) : m_kind(k) {}
    ~CTextDlg() { if (m_font) ::DeleteObject(m_font); }
    CTextDlg(const CTextDlg&) = delete;
    CTextDlg& operator=(const CTextDlg&) = delete;

    BEGIN_MSG_MAP(CTextDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        MESSAGE_HANDLER(kDocChangedMsg, OnDocChanged)
#ifdef _DEBUG
        MESSAGE_HANDLER(WM_COPYDATA, OnCopyData)
#endif
        COMMAND_ID_HANDLER(IDCANCEL, OnClose)
        COMMAND_ID_HANDLER(IDC_X_COPY, OnCopy)
        CHAIN_MSG_MAP(WTL::CDialogResize<CTextDlg>)
    END_MSG_MAP()

    BEGIN_DLGRESIZE_MAP(CTextDlg)
        DLGRESIZE_CONTROL(IDC_X_INFO, DLSZ_SIZE_X)
        DLGRESIZE_CONTROL(IDC_X_EDIT, DLSZ_SIZE_X | DLSZ_SIZE_Y)
        DLGRESIZE_CONTROL(IDC_X_COPY, DLSZ_MOVE_X | DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDCANCEL, DLSZ_MOVE_X | DLSZ_MOVE_Y)
    END_DLGRESIZE_MAP()

    void SetView(const TextView& v)
    {
        m_view = v;
        if (!m_hWnd) return;
        this->SetDlgItemText(IDC_X_INFO, m_view.info.c_str());
        this->SetDlgItemText(IDC_X_EDIT, ToCrLf(m_view.text).c_str());
        this->GetDlgItem(IDC_X_COPY).EnableWindow(!m_view.text.empty());
    }

    virtual void OnFinalMessage(HWND) override
    {
        if (g_text[static_cast<int>(m_kind)] == this) g_text[static_cast<int>(m_kind)] = nullptr;
        if (m_owned) delete this;
    }

    void Own() { m_owned = true; }

private:
    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        this->SetWindowText(m_kind == TextKind::Problems ? L"Problems" : L"Manifest");
        this->CenterWindow(this->GetParent());
        m_font = MakeMonoFont(this->GetFont());
        if (m_font) this->GetDlgItem(IDC_X_EDIT).SetFont(m_font);
        ::SendDlgItemMessageW(m_hWnd, IDC_X_EDIT, EM_SETLIMITTEXT, 0x7FFFFFFE, 0);
        this->DlgResize_Init();
        return TRUE;
    }

    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& handled)
    {
        Unregister(m_hWnd);
        m_view = TextView();
        handled = FALSE;
        return 0;
    }

    LRESULT OnDocChanged(UINT, WPARAM wParam, LPARAM, BOOL&)
    {
        if (static_cast<UINT>(wParam) == kDocReady) {
            IFrameHost* host = GetFrameHost();
            const Document* d = host ? host->CurrentDocument() : nullptr;
            SetView(m_kind == TextKind::Problems ? BuildProblemsView(d) : BuildManifestView(d));
        } else {
            SetView(EmptyView());   // Closing / Closed: nothing from the old document stays
        }
        return 0;
    }

    LRESULT OnClose(WORD, WORD, HWND, BOOL&)
    {
        this->DestroyWindow();
        return 0;
    }

    LRESULT OnCopy(WORD, WORD, HWND, BOOL&)
    {
        if (!m_view.text.empty()) CopyOrReport(m_hWnd, m_view.text);
        return 0;
    }

#ifdef _DEBUG
    LRESULT OnCopyData(UINT, WPARAM, LPARAM lp, BOOL& handled)
    {
        LRESULT r = 0;
        if (HandleHook(lp, m_view.info + L"\n" + m_view.text, CountLines(m_view.text), m_view.hasData, &r)) return r;
        handled = FALSE;
        return 0;
    }
#endif

    TextKind m_kind;
    TextView m_view;
    HFONT m_font = nullptr;
    bool m_owned = false;   // see CreateOwned
};

bool ShowText(HWND owner, TextKind kind, const TextView& v)
{
    CTextDlg*& slot = g_text[static_cast<int>(kind)];
    if (slot && !::IsWindow(slot->m_hWnd)) slot = nullptr;
    if (!slot) {
        CTextDlg* d = new (std::nothrow) CTextDlg(kind);
        if (!d) {
            ReportCreateFailure(owner, true);
            return true;
        }
        if (!CreateOwned(d, owner)) {
            ReportCreateFailure(owner, false);
            return true;
        }
        slot = d;
        Register(d->m_hWnd);
    }
    slot->SetView(v);
    Activate(slot->m_hWnd);
    return true;
}

// ---------------------------------------------------------------------------------------------------
// list viewers: API Set Schema, Known DLLs

enum class ListKind { ApiSets = 0, KnownDlls = 1 };

struct ListData {
    std::wstring info;
    std::array<std::wstring, 3> columns;
    std::vector<std::array<std::wstring, 3>> rows;
};

ListData BuildApiSetData()
{
    ListData d;
    d.columns = {L"API set contract", L"Importer", L"Host DLL"};
    const ApiSetSchema& s = ApiSetSchema::Process();
    if (!s.IsLoaded()) {
        d.info = L"The API set schema is not available: " + s.Error();
        return d;
    }
    size_t vals = 0;
    for (const ApiSetEntry& e : s.Entries()) {
        if (e.values.empty()) {
            d.rows.push_back({e.name, std::wstring(), std::wstring()});
            continue;
        }
        for (const ApiSetValue& v : e.values) {
            d.rows.push_back({e.name, v.importer.empty() ? std::wstring(L"(default)") : v.importer, v.host});
            ++vals;
        }
    }
    d.info = util::Format(L"API set schema version %d: %lu contracts, %lu mappings", s.Version(),
                          static_cast<unsigned long>(s.Entries().size()), static_cast<unsigned long>(vals));
    return d;
}

ListData BuildKnownDllsData()
{
    ListData d;
    d.columns = {L"DLL", L"Bitness", L"Directory"};
    std::wstring info;
    for (int pass = 0; pass < 2; ++pass) {
        const bool want64 = pass == 0;
        const KnownDllList& l = knowndlls::List(want64);
        const wchar_t* label = want64 ? L"64-bit" : L"32-bit";
        if (!l.available) continue;
        const std::wstring dir = knowndlls::Directory(want64, true);
        for (const std::wstring& n : l.names) d.rows.push_back({n, label, dir});
        if (!info.empty()) info += L";  ";
        info += util::Format(L"%s: %lu (%s)", label, static_cast<unsigned long>(l.names.size()),
                             l.fromRegistry ? L"registry list" : (l.objectDir.empty() ? L"object directory" : l.objectDir.c_str()));
    }
    d.info = info.empty() ? std::wstring(L"The KnownDLLs lists are not available.") : (L"Known DLLs - " + info);
    return d;
}

class CListDlg;
CListDlg* g_list[2] = {nullptr, nullptr};

class CListDlg : public ATL::CDialogImpl<CListDlg>, public WTL::CDialogResize<CListDlg>
{
public:
    enum { IDD = IDD_X_LIST };

    explicit CListDlg(ListKind k) : m_kind(k) {}
    CListDlg(const CListDlg&) = delete;
    CListDlg& operator=(const CListDlg&) = delete;

    BEGIN_MSG_MAP(CListDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        MESSAGE_HANDLER(kDocChangedMsg, OnDocChanged)
#ifdef _DEBUG
        MESSAGE_HANDLER(WM_COPYDATA, OnCopyData)
#endif
        COMMAND_ID_HANDLER(IDCANCEL, OnClose)
        COMMAND_ID_HANDLER(IDC_X_COPY, OnCopy)
        COMMAND_HANDLER(IDC_X_FILTER, EN_CHANGE, OnFilter)
        NOTIFY_HANDLER(IDC_X_LIST, LVN_GETDISPINFOW, OnGetDispInfo)
        CHAIN_MSG_MAP(WTL::CDialogResize<CListDlg>)
    END_MSG_MAP()

    BEGIN_DLGRESIZE_MAP(CListDlg)
        DLGRESIZE_CONTROL(IDC_X_INFO, DLSZ_SIZE_X)
        DLGRESIZE_CONTROL(IDC_X_LIST, DLSZ_SIZE_X | DLSZ_SIZE_Y)
        DLGRESIZE_CONTROL(IDC_X_COPY, DLSZ_MOVE_X | DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDCANCEL, DLSZ_MOVE_X | DLSZ_MOVE_Y)
    END_DLGRESIZE_MAP()

    void Reload()
    {
        m_data = (m_kind == ListKind::ApiSets) ? BuildApiSetData() : BuildKnownDllsData();
        m_lower.clear();
        m_lower.reserve(m_data.rows.size());
        for (const auto& r : m_data.rows) m_lower.push_back(util::ToLowerAscii(r[0] + L"\t" + r[1] + L"\t" + r[2]));
        if (m_hWnd) {
            this->SetDlgItemText(IDC_X_INFO, m_data.info.c_str());
            ApplyFilter();
        }
    }

    virtual void OnFinalMessage(HWND) override
    {
        if (g_list[static_cast<int>(m_kind)] == this) g_list[static_cast<int>(m_kind)] = nullptr;
        if (m_owned) delete this;
    }

    void Own() { m_owned = true; }

private:
    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        this->SetWindowText(m_kind == ListKind::ApiSets ? L"API Set Schema" : L"Known DLLs");
        this->CenterWindow(this->GetParent());
        m_lv = this->GetDlgItem(IDC_X_LIST);
        m_lv.SetExtendedListViewStyle(LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        const int widths[3] = {m_kind == ListKind::ApiSets ? 190 : 120, m_kind == ListKind::ApiSets ? 100 : 50, 110};
        for (int i = 0; i < 3; ++i) {
            RECT r = {0, 0, widths[i], 0};
            ::MapDialogRect(m_hWnd, &r);
            m_lv.InsertColumn(i, m_data.columns[i].c_str(), LVCFMT_LEFT, r.right);
        }
        this->DlgResize_Init();
        Reload();
        return TRUE;
    }

    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& handled)
    {
        Unregister(m_hWnd);
        m_data = ListData();
        m_lower.clear();
        m_view.clear();
        handled = FALSE;
        return 0;
    }

    LRESULT OnDocChanged(UINT, WPARAM, LPARAM, BOOL&) { return 0; }   // the schema / KnownDLLs are process-wide

    LRESULT OnClose(WORD, WORD, HWND, BOOL&)
    {
        this->DestroyWindow();
        return 0;
    }

    std::wstring FilterText()
    {
        return util::ToLowerAscii(util::Trim(ItemText(m_hWnd, IDC_X_FILTER)));
    }

    void ApplyFilter()
    {
        const std::wstring f = FilterText();
        m_view.clear();
        for (size_t i = 0; i < m_data.rows.size(); ++i)
            if (f.empty() || m_lower[i].find(f) != std::wstring::npos) m_view.push_back(i);
        if (m_lv.m_hWnd) {
            m_lv.SetItemCountEx(static_cast<int>(m_view.size()), 0);
            m_lv.Invalidate();
        }
        std::wstring info = m_data.info;
        if (!f.empty()) info += util::Format(L"  -  %lu shown", static_cast<unsigned long>(m_view.size()));
        this->SetDlgItemText(IDC_X_INFO, info.c_str());
    }

    LRESULT OnFilter(WORD, WORD, HWND, BOOL&)
    {
        ApplyFilter();
        return 0;
    }

    LRESULT OnGetDispInfo(int, LPNMHDR hdr, BOOL&)
    {
        NMLVDISPINFOW* di = reinterpret_cast<NMLVDISPINFOW*>(hdr);
        if ((di->item.mask & LVIF_TEXT) && di->item.iItem >= 0 && static_cast<size_t>(di->item.iItem) < m_view.size() &&
            di->item.iSubItem >= 0 && di->item.iSubItem < 3) {
            const std::wstring& s = m_data.rows[m_view[di->item.iItem]][di->item.iSubItem];
            di->item.pszText = const_cast<wchar_t*>(s.c_str());
        }
        return 0;
    }

    std::wstring VisibleText() const
    {
        std::wstring t = m_data.columns[0] + L"\t" + m_data.columns[1] + L"\t" + m_data.columns[2] + L"\r\n";
        for (size_t i : m_view) {
            const auto& r = m_data.rows[i];
            t += r[0] + L"\t" + r[1] + L"\t" + r[2] + L"\r\n";
        }
        return t;
    }

    LRESULT OnCopy(WORD, WORD, HWND, BOOL&)
    {
        CopyOrReport(m_hWnd, VisibleText());
        return 0;
    }

#ifdef _DEBUG
    LRESULT OnCopyData(UINT, WPARAM, LPARAM lp, BOOL& handled)
    {
        LRESULT r = 0;
        if (HandleHook(lp, VisibleText(), m_view.size(), false, &r)) return r;
        handled = FALSE;
        return 0;
    }
#endif

    ListKind m_kind;
    ListData m_data;
    std::vector<std::wstring> m_lower;   // lower-cased row text for the filter
    std::vector<size_t> m_view;          // filtered row indices
    WTL::CListViewCtrl m_lv;
    bool m_owned = false;                // see CreateOwned
};

bool ShowList(HWND owner, ListKind kind)
{
    CListDlg*& slot = g_list[static_cast<int>(kind)];
    if (slot && !::IsWindow(slot->m_hWnd)) slot = nullptr;
    if (!slot) {
        CListDlg* d = new (std::nothrow) CListDlg(kind);
        if (!d) {
            ReportCreateFailure(owner, true);
            return true;
        }
        if (!CreateOwned(d, owner)) {
            ReportCreateFailure(owner, false);
            return true;
        }
        slot = d;
        Register(d->m_hWnd);
    } else {
        slot->Reload();
    }
    Activate(slot->m_hWnd);
    return true;
}

// ---------------------------------------------------------------------------------------------------
// Find in Tree

std::wstring g_findText;       // last search (survives closing the dialog; F3 uses it)
bool g_findPath = false;
bool g_findHave = false;       // g_findText is meaningful
bool g_findFresh = true;       // the next search starts at the top (first search / text or option changed)
UINT g_findGen = 0;            // Document generation of the last search: a new document (open / close) starts at the top,
                               // also when the Find dialog was closed meanwhile (F3) and got no kDocChangedMsg

// Runs one search; returns the message shown to the user. T18b3: tree == nullptr = no tab (kNoFile).
bool DoFind(ModuleTree* tree, const std::wstring& text, bool matchPath, std::wstring* msg)
{
    if (!tree) {
        *msg = kNoFile;
        SetStatus(*msg);
        return false;
    }
    IFrameHost* gh = GetFrameHost();
    Document* gd = gh ? gh->CurrentDocument() : nullptr;
    const UINT gen = gd ? gd->Generation() : 0;
    const bool newDoc = gen != g_findGen;
    g_findGen = gen;
    const bool changed = !g_findHave || text != g_findText || matchPath != g_findPath || g_findFresh || newDoc;
    g_findText = text;
    g_findPath = matchPath;
    g_findHave = true;
    const bool found = tree->FindNext(text, matchPath, changed);
    g_findFresh = !found;   // after a miss the next search starts at the top again
    if (found) {
        *msg = L"Found: " + text;
    } else {
        IFrameHost* host = GetFrameHost();
        *msg = (host && !host->CurrentDocument()) ? std::wstring(kNoFile) : (L"Not found: " + text);
    }
    SetStatus(*msg);
    return found;
}

class CFindDlg;
CFindDlg* g_find = nullptr;

class CFindDlg : public ATL::CDialogImpl<CFindDlg>
{
public:
    enum { IDD = IDD_X_FIND };

    CFindDlg() = default;

    BEGIN_MSG_MAP(CFindDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        MESSAGE_HANDLER(kDocChangedMsg, OnDocChanged)
#ifdef _DEBUG
        MESSAGE_HANDLER(WM_COPYDATA, OnCopyData)
#endif
        COMMAND_ID_HANDLER(IDCANCEL, OnClose)
        COMMAND_ID_HANDLER(IDOK, OnFindNext)
        COMMAND_ID_HANDLER(IDC_X_FIND_NEXT, OnFindNext)
    END_MSG_MAP()

    void Prepare()
    {
        if (g_findHave) this->SetDlgItemText(IDC_X_FIND_TEXT, g_findText.c_str());
        this->CheckDlgButton(IDC_X_FIND_PATH, g_findPath ? BST_CHECKED : BST_UNCHECKED);
        this->GetDlgItem(IDC_X_FIND_TEXT).SetFocus();
        ::SendDlgItemMessageW(m_hWnd, IDC_X_FIND_TEXT, EM_SETSEL, 0, -1);
    }

    virtual void OnFinalMessage(HWND) override
    {
        if (g_find == this) g_find = nullptr;
        if (m_owned) delete this;
    }

    void Own() { m_owned = true; }

private:
    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        this->CenterWindow(this->GetParent());
        return FALSE;   // Prepare() sets the focus
    }

    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& handled)
    {
        Unregister(m_hWnd);
        handled = FALSE;
        return 0;
    }

    // The tree is rebuilt: the previous result no longer applies.
    LRESULT OnDocChanged(UINT, WPARAM, LPARAM, BOOL&)
    {
        g_findFresh = true;
        m_msg.clear();
        this->SetDlgItemText(IDC_X_FIND_MSG, L"");
        return 0;
    }

    LRESULT OnClose(WORD, WORD, HWND, BOOL&)
    {
        this->DestroyWindow();
        return 0;
    }

    LRESULT OnFindNext(WORD, WORD, HWND, BOOL&)
    {
        const std::wstring text = util::Trim(ItemText(m_hWnd, IDC_X_FIND_TEXT));
        const bool path = this->IsDlgButtonChecked(IDC_X_FIND_PATH) == BST_CHECKED;
        if (text.empty()) {
            m_msg = L"Enter the module name (or part of it) to look for.";
        } else {
            // T18b3 (mdi_design 2.3 / 3.4): no cached tree - the published tab's tree, fetched for every search
            // (nullptr without a tab -> kNoFile). Tabs come and go while this modeless window stays open.
            IFrameHost* host = GetFrameHost();
            DoFind(host ? host->ActiveTree() : nullptr, text, path, &m_msg);
        }
        this->SetDlgItemText(IDC_X_FIND_MSG, m_msg.c_str());
        return 0;
    }

#ifdef _DEBUG
    LRESULT OnCopyData(UINT, WPARAM, LPARAM lp, BOOL& handled)
    {
        IFrameHost* host = GetFrameHost();
        const std::wstring dump = L"selected=" + (host ? host->SelectedModule() : std::wstring()) + L"\nmsg=" + m_msg + L"\n";
        LRESULT r = 0;
        if (HandleHook(lp, dump, 2, host && host->CurrentDocument(), &r)) return r;
        handled = FALSE;
        return 0;
    }
#endif

    std::wstring m_msg;
    bool m_owned = false;   // see CreateOwned
};

// ---------------------------------------------------------------------------------------------------
// Export

std::wstring DefaultReportName(const std::wstring& docPath, report::Format f)
{
    std::wstring base = util::BaseName(docPath);
    if (base.empty()) base = L"report";
    return base + L"." + report::FormatExt(f);
}

bool FormatFromExtension(const std::wstring& path, report::Format* f)
{
    const std::wstring e = util::ToLowerAscii(util::Extension(path));
    if (e == L".json") { *f = report::Format::Json; return true; }
    if (e == L".csv")  { *f = report::Format::Csv;  return true; }
    if (e == L".txt")  { *f = report::Format::Text; return true; }
    return false;
}

std::wstring g_lastExportDir;

// Save dialog; false = cancelled.
bool AskSavePath(HWND owner, const std::wstring& docPath, std::wstring* path, report::Format* fmt)
{
    std::vector<wchar_t> buf(MAX_PATH * 4, L'\0');
    const std::wstring def = DefaultReportName(docPath, report::Format::Text);
    wcsncpy_s(buf.data(), buf.size(), def.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Text report (*.txt)\0*.txt\0JSON report (*.json)\0*.json\0CSV module list (*.csv)\0*.csv\0All files (*.*)\0*.*\0\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrDefExt = L"txt";
    ofn.lpstrTitle = L"Export Report";
    if (!g_lastExportDir.empty()) ofn.lpstrInitialDir = g_lastExportDir.c_str();
    ofn.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (!::GetSaveFileNameW(&ofn)) return false;
    std::wstring p = buf.data();
    report::Format f = report::Format::Text;
    if (!FormatFromExtension(p, &f)) {
        // Not .txt / .json / .csv: the selected filter decides the format ("All files": text). The file name the user
        // confirmed (OFN_OVERWRITEPROMPT) stays as it is, e.g. "deps.log". Only a name without any extension gets one
        // (the dialog normally appends it already); that new name was not confirmed yet, so ask again if it exists.
        f = ofn.nFilterIndex == 2 ? report::Format::Json : (ofn.nFilterIndex == 3 ? report::Format::Csv : report::Format::Text);
        const std::wstring ext = util::Extension(p);
        if (ext.empty() || ext == L".") {
            while (!p.empty() && p.back() == L'.') p.pop_back();
            p += L".";
            p += report::FormatExt(f);
            if (::GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES &&
                ::MessageBoxW(owner, (p + L" already exists.\nDo you want to replace it?").c_str(), L"Export Report",
                              MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                return false;
        }
    }
    g_lastExportDir = util::DirName(p);
    *path = p;
    *fmt = f;
    return true;
}

}  // namespace

namespace Extras {

namespace {

// Wait cursor for the (blocking) report write; restored on every exit path, also when an exception unwinds.
struct WaitCursorScope {
    HCURSOR old;
    WaitCursorScope() : old(::SetCursor(::LoadCursorW(nullptr, IDC_WAIT))) {}
    ~WaitCursorScope() { ::SetCursor(old); }
    WaitCursorScope(const WaitCursorScope&) = delete;
    WaitCursorScope& operator=(const WaitCursorScope&) = delete;
};

bool ExportReportImpl(HWND hWndOwner, const Document& doc)
{
    const DepGraph* g = doc.Graph();
    if (!g) {
        const std::wstring m = doc.IsBusy() ? L"Export Report: an analysis is running" : L"Export Report: no file is open";
        SetStatus(m);
        ::MessageBoxW(hWndOwner, (doc.IsBusy() ? L"The analysis is still running. Export the report when it has finished."
                                               : L"There is no analysis result to export. Open a file first."),
                      kAppCaption, MB_OK | MB_ICONINFORMATION);
        return true;
    }
    const UINT gen = doc.Generation();
    std::wstring path;
    report::Format fmt = report::Format::Text;
    bool silent = false;   // Debug test hook: path from the environment, no dialog
#ifdef _DEBUG
    {
        wchar_t env[MAX_PATH * 4] = L"";
        const DWORD n = ::GetEnvironmentVariableW(L"DW32_T14_EXPORT_PATH", env, _countof(env));
        if (n > 0 && n < _countof(env)) {
            ::OutputDebugStringW(L"DW32_T14_TEST_HOOK export\n");
            path = env;
            FormatFromExtension(path, &fmt);
            silent = true;
        }
    }
#endif
    if (!silent && !AskSavePath(hWndOwner, doc.Path(), &path, &fmt)) {
        SetStatus(L"Export Report cancelled");
        return true;
    }
    // The save dialog pumped messages: the document may have been closed / replaced meanwhile.
    g = doc.Graph();
    if (!g || doc.Generation() != gen) {
        SetStatus(L"Export Report: the document changed, nothing was written");
        if (!silent)
            ::MessageBoxW(hWndOwner, L"The document was closed or re-analysed while the dialog was open. Nothing was written.",
                          kAppCaption, MB_OK | MB_ICONWARNING);
        return true;
    }
    DWORD err = 0;
    bool ok = false;
    std::wstring failure;   // set when an exception was caught (err is meaningless then)
    {
        // WriteReport does not pump messages, so no WM_SETCURSOR resets the cursor while it runs (T14 O7).
        WaitCursorScope wait;
        try {
            ok = report::WriteReport(path, fmt, *g, &err);
        } catch (const std::bad_alloc&) {
            failure = L"out of memory";
        } catch (const std::exception& ex) {
            failure = L"internal error: " + util::AcpToWide(ex.what());
        } catch (...) {
            failure = L"internal error";
        }
    }
    if (ok) {
        SetStatus(L"Report saved: " + path);
    } else {
        const std::wstring why = failure.empty() ? ErrorText(err) : failure;
        SetStatus(L"Export Report failed: " + why);
        if (!silent)
            ::MessageBoxW(hWndOwner, (L"The report could not be written to\n" + path + L"\n\n" + why).c_str(), kAppCaption,
                          MB_OK | MB_ICONERROR);
    }
    return true;
}

}  // namespace

bool ExportReport(HWND hWndOwner, const Document& doc)
{
    // P3: AskSavePath, the path / message string building and the status text all sit inside this guard, so a
    // bad_alloc never leaves the command handler (the WriteReport call has its own, more specific catch).
    try {
        return ExportReportImpl(hWndOwner, doc);
    } catch (...) {
        try {
            SetStatus(L"Export Report failed: out of memory");
        } catch (...) {
        }
        return true;
    }
}

bool ShowProblems(HWND hWndOwner, const Document& doc)
{
    return ShowText(hWndOwner, TextKind::Problems, BuildProblemsView(&doc));
}

bool ShowManifest(HWND hWndOwner, const Document& doc)
{
    return ShowText(hWndOwner, TextKind::Manifest, BuildManifestView(&doc));
}

bool ShowApiSets(HWND hWndOwner)
{
    return ShowList(hWndOwner, ListKind::ApiSets);
}

bool ShowKnownDlls(HWND hWndOwner)
{
    return ShowList(hWndOwner, ListKind::KnownDlls);
}

bool FindInTree(HWND hWndOwner, ModuleTree* tree, bool next)
{
    if (g_find && !::IsWindow(g_find->m_hWnd)) g_find = nullptr;
    if (next && g_findHave) {
        std::wstring msg;
        DoFind(tree, g_findText, g_findPath, &msg);
        if (g_find)
            g_find->SetDlgItemText(IDC_X_FIND_MSG, msg.c_str());
        return true;
    }
    if (!g_find) {
        CFindDlg* d = new (std::nothrow) CFindDlg();
        if (!d) {
            ReportCreateFailure(hWndOwner, true);
            return true;
        }
        if (!CreateOwned(d, hWndOwner)) {
            ReportCreateFailure(hWndOwner, false);
            return true;
        }
        g_find = d;
        Register(d->m_hWnd);
    }
    Activate(g_find->m_hWnd);
    g_find->Prepare();
    return true;
}

}  // namespace Extras
