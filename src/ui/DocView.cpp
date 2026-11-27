// DocView.cpp - see DocView.h.
#include "DocView.h"
#include "MainFrm.h"
#include "Dpi.h"
#include "Settings.h"
#include <climits>
#include <cwchar>

int DispatchCounter::s_total = 0;

#ifdef _DEBUG
long g_invariantFailures = 0;

void Dw32VerifyFailed(const wchar_t* file, int line, const wchar_t* expr) noexcept
{
    ++g_invariantFailures;
    wchar_t buf[600];
    _snwprintf_s(buf, _TRUNCATE, L"%s(%d): DW32_VERIFY failed: %s\n", file ? file : L"?", line, expr ? expr : L"?");
    ::OutputDebugStringW(buf);
    if (::IsDebuggerPresent())
        __debugbreak();
}
#endif

namespace {

// Splitter ratios are stored in permille (Settings splitMain / splitTree / splitSym); the splitters work with
// their proportional position (0..INT_MAX, SPLIT_PROPORTIONAL).
int ClampPermille(int v)
{
    return v < 50 ? 50 : (v > 950 ? 950 : v);
}

int ToPermille(int proportionalPos)
{
    return ClampPermille(::MulDiv(proportionalPos, 1000, INT_MAX));
}

int FromPermille(int permille)
{
    return ::MulDiv(ClampPermille(permille), INT_MAX, 1000);
}

const COLORREF kMessageBg = RGB(255, 255, 255);

}  // namespace

// ------------------------------------------------------------------------------------------ file identity

bool QueryFileIdent(const std::wstring& path, FileIdent* out) noexcept
{
    *out = FileIdent();
    HANDLE h = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION fi = {};
    const bool ok = ::GetFileInformationByHandle(h, &fi) != FALSE;
    wchar_t fs[1024 + 1] = L"";
    // Vista+ kernel32. Only NTFS gives a stable, unique 64-bit index (ReFS ids are 128-bit, FAT/exFAT indexes move
    // with the directory entry, network file systems may return 0 or unreliable values): mdi_design 6.4.
    const bool fsOk = ::GetVolumeInformationByHandleW(h, nullptr, 0, nullptr, nullptr, nullptr, fs, 1024 + 1) != FALSE;
    ::CloseHandle(h);
    if (!ok)
        return false;
    out->volume = fi.dwVolumeSerialNumber;
    out->index = (static_cast<ULONGLONG>(fi.nFileIndexHigh) << 32) | fi.nFileIndexLow;
    out->size = (static_cast<ULONGLONG>(fi.nFileSizeHigh) << 32) | fi.nFileSizeLow;
    out->lastWrite = (static_cast<ULONGLONG>(fi.ftLastWriteTime.dwHighDateTime) << 32) | fi.ftLastWriteTime.dwLowDateTime;
    out->usable = fsOk && ::lstrcmpiW(fs, L"NTFS") == 0 && out->index != 0;
    return true;
}

// ------------------------------------------------------------------------------------------ message page

void DocMessagePage::SetFont(HFONT hFont)
{
    m_font = hFont;
    if (m_hWnd)
        Invalidate();
}

void DocMessagePage::SetText(const std::wstring& text)
{
    m_text = text;
    if (m_hWnd)
        Invalidate();
}

LRESULT DocMessagePage::OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    bHandled = TRUE;
    return 1;   // painted entirely in WM_PAINT
}

LRESULT DocMessagePage::OnPaint(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    PAINTSTRUCT ps;
    HDC dc = ::BeginPaint(m_hWnd, &ps);
    RECT rc;
    GetClientRect(&rc);
    HBRUSH bg = ::CreateSolidBrush(kMessageBg);
    ::FillRect(dc, &rc, bg);
    ::DeleteObject(bg);
    HGDIOBJ old = ::SelectObject(dc, m_font ? static_cast<HGDIOBJ>(m_font) : ::GetStockObject(DEFAULT_GUI_FONT));
    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, ::GetSysColor(COLOR_WINDOWTEXT));
    RECT box = rc;
    ::InflateRect(&box, -16, 0);   // keep long paths off the edges
    RECT calc = box;
    ::DrawTextW(dc, m_text.c_str(), -1, &calc, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL | DT_CALCRECT);
    const int h = calc.bottom - calc.top;
    RECT draw = box;
    draw.top = rc.top + ((rc.bottom - rc.top) - h) / 2;
    draw.bottom = draw.top + h;
    ::DrawTextW(dc, m_text.c_str(), -1, &draw, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
    ::SelectObject(dc, old);
    ::EndPaint(m_hWnd, &ps);
    bHandled = TRUE;
    return 0;
}

// ------------------------------------------------------------------------------------------ view

DocView::DocView(CMainFrame& frame, UINT id) : m_frame(frame), m_id(id)
{
}

DocView::~DocView()
{
    // I11: never destroyed while one of its (or its panes') message handlers is on the stack.
    DW32_VERIFY(m_dispatch.depth == 0);
}

bool DocView::CreateView(HWND hParent, UINT dpi, int splitMainPermille, int splitTreePermille, int splitSymPermille)
{
    // Host() must be valid from the panes' OnCtrlCreated on (PaneBase.h): set before the panes are created.
    m_tree.SetHost(this);
    m_imports.SetHost(this);
    m_exports.SetHost(this);
    m_modules.SetHost(this);

    if (!Create(hParent, rcDefault))   // hidden (no WS_VISIBLE): the tab view shows it when it becomes active
        return false;

    const DWORD kSplitStyle = WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;   // shown by ShowSplitters
    // SPLIT_FIXEDBARSIZE: otherwise GetSystemSettings() would overwrite m_cxySplitBar with the system value.
    const DWORD kSplitExt = SPLIT_PROPORTIONAL | SPLIT_FIXEDBARSIZE;
    m_hSplitMain.SetSplitterExtendedStyle(kSplitExt);
    m_vSplit.SetSplitterExtendedStyle(kSplitExt);
    m_hSplitSym.SetSplitterExtendedStyle(kSplitExt);
    if (!m_hSplitMain.Create(m_hWnd, rcDefault, nullptr, kSplitStyle))
        return false;
    if (!m_vSplit.Create(m_hSplitMain, rcDefault, nullptr, kSplitStyle | WS_VISIBLE))
        return false;
    if (!m_hSplitSym.Create(m_vSplit, rcDefault, nullptr, kSplitStyle | WS_VISIBLE))
        return false;

    if (!m_tree.Create(m_vSplit) || !m_imports.Create(m_hSplitSym, SymbolList::Imports) ||
        !m_exports.Create(m_hSplitSym, SymbolList::Exports) || !m_modules.Create(m_hSplitMain))
        return false;

    m_hSplitSym.SetSplitterPanes(m_imports, m_exports, false);
    m_vSplit.SetSplitterPanes(m_tree, m_hSplitSym, false);
    m_hSplitMain.SetSplitterPanes(m_vSplit, m_modules, false);
    SetupSplitterMetrics(dpi);
    // The saved ratio is applied by the splitter on its first non-empty WM_SIZE.
    m_hSplitMain.m_nProportionalPos = FromPermille(splitMainPermille);
    m_vSplit.m_nProportionalPos = FromPermille(splitTreePermille);
    m_hSplitSym.m_nProportionalPos = FromPermille(splitSymPermille);

    if (!m_message.Create(m_hWnd, rcDefault, nullptr, WS_CHILD | WS_CLIPSIBLINGS))
        return false;
    return true;
}

// ------------------------------------------------------------------------------------------ pane hooks

void DocView::ApplyFont(HFONT listFont)
{
    m_tree.ApplyFont(listFont);
    m_imports.ApplyFont(listFont);
    m_exports.ApplyFont(listFont);
    m_modules.ApplyFont(listFont);
}

void DocView::SetUiFont(HFONT uiFont)
{
    m_message.SetFont(uiFont);
}

void DocView::OnSettingsChanged()
{
    m_tree.OnSettingsChanged();
    m_imports.OnSettingsChanged();
    m_exports.OnSettingsChanged();
    m_modules.OnSettingsChanged();
}

void DocView::OnDpiChanged(UINT dpi)
{
    m_tree.OnDpiChanged(dpi);
    m_imports.OnDpiChanged(dpi);
    m_exports.OnDpiChanged(dpi);
    m_modules.OnDpiChanged(dpi);
}

void DocView::SetupSplitterMetrics(UINT dpi)
{
    const int bar = Dpi::Scale(4, dpi);
    const int minPane = Dpi::Scale(60, dpi);
    m_hSplitMain.m_cxySplitBar = bar;
    m_hSplitMain.m_cxyMin = minPane;
    m_vSplit.m_cxySplitBar = bar;
    m_vSplit.m_cxyMin = minPane;
    m_hSplitSym.m_cxySplitBar = bar;
    m_hSplitSym.m_cxyMin = minPane;
    // SetSplitterRect() refreshes the layout with the new bar width (no-op until the first WM_SIZE).
    if (m_hSplitSym.m_hWnd)
        m_hSplitSym.SetSplitterRect();
    if (m_vSplit.m_hWnd)
        m_vSplit.SetSplitterRect();
    if (m_hSplitMain.m_hWnd)
        m_hSplitMain.SetSplitterRect();
}

bool DocView::GetRatios(int* splitMain, int* splitTree, int* splitSym) const
{
    // GetSplitterPos() < 0: never laid out (the view was never shown at a real size).
    if (!m_hSplitMain.m_hWnd || m_hSplitMain.GetSplitterPos() < 0 || m_vSplit.GetSplitterPos() < 0 ||
        m_hSplitSym.GetSplitterPos() < 0)
        return false;
    *splitMain = ToPermille(m_hSplitMain.m_nProportionalPos);
    *splitTree = ToPermille(m_vSplit.m_nProportionalPos);
    *splitSym = ToPermille(m_hSplitSym.m_nProportionalPos);
    return true;
}

void DocView::SaveRatios(Settings::Data& s) const
{
    // GetSplitterPos() < 0: never laid out - keep the stored ratio.
    if (m_hSplitMain.m_hWnd && m_hSplitMain.GetSplitterPos() >= 0)
        s.splitMain = ToPermille(m_hSplitMain.m_nProportionalPos);
    if (m_vSplit.m_hWnd && m_vSplit.GetSplitterPos() >= 0)
        s.splitTree = ToPermille(m_vSplit.m_nProportionalPos);
    if (m_hSplitSym.m_hWnd && m_hSplitSym.GetSplitterPos() >= 0)
        s.splitSym = ToPermille(m_hSplitSym.m_nProportionalPos);
}

void DocView::NotifyPanes(DocChange phase, Document* doc)
{
    m_tree.OnDocumentChanged(phase, doc);
    m_imports.OnDocumentChanged(phase, doc);
    m_exports.OnDocumentChanged(phase, doc);
    m_modules.OnDocumentChanged(phase, doc);
}

void DocView::ShowDocumentInPanes()
{
    m_tree.SetDocument(&m_doc);
    m_modules.SetDocument(&m_doc);
}

void DocView::ClearPanes()
{
    m_tree.SetDocument(nullptr);
    m_modules.SetDocument(nullptr);
    m_imports.SetModule(std::wstring());
    m_exports.SetModule(std::wstring());
}

// ------------------------------------------------------------------------------------------ display

void DocView::LayoutChildren()
{
    RECT rc;
    GetClientRect(&rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (m_hSplitMain.m_hWnd)
        m_hSplitMain.SetWindowPos(nullptr, 0, 0, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    if (m_message.m_hWnd)
        m_message.SetWindowPos(nullptr, 0, 0, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

void DocView::ShowSplitters()
{
    if (m_showSplitters && (m_hSplitMain.GetStyle() & WS_VISIBLE) != 0)
        return;
    m_showSplitters = true;
    LayoutChildren();
    m_hSplitMain.ShowWindow(SW_SHOWNA);
    m_message.ShowWindow(SW_HIDE);
}

void DocView::ShowMessage(const std::wstring& text)
{
    m_message.SetText(text);   // may throw: before anything visible changes
    m_showSplitters = false;
    LayoutChildren();
    m_message.ShowWindow(SW_SHOWNA);
    if (m_hSplitMain.m_hWnd) {
        // the focus must not stay in a hidden pane
        const HWND f = ::GetFocus();
        const bool focusInside = f && (f == m_hSplitMain.m_hWnd || m_hSplitMain.IsChild(f));
        m_hSplitMain.ShowWindow(SW_HIDE);
        if (focusInside && IsWindowVisible())
            SetFocus();
    }
}

void DocView::RememberFocus() noexcept
{
    const HWND f = ::GetFocus();
    if (f && m_hWnd && IsChild(f))
        m_lastFocus = f;
}

// ------------------------------------------------------------------------------------------ IFrameHost

void DocView::OnModuleSelected(const std::wstring& module, ModuleSource)
{
    m_selected = module;
    m_imports.SetModule(module);
    m_exports.SetModule(module);
}

void DocView::RequestSelectInTree(const std::wstring& module)
{
    if (!m_tree.SelectModule(module))
        SetStatus(L"Select in Tree: " + module +
                  L" is not in the dependency tree (it may be referenced only through forwarded exports).");
}

void DocView::RequestOpen(const std::wstring& path)
{
    m_frame.RequestOpen(path);
}

void DocView::SetStatus(const std::wstring& text)
{
    m_status = text;
    m_frame.ViewStatusChanged(*this);   // the status bar, if this is the active tab
}

void DocView::AddModeless(HWND hDlg)
{
    m_frame.AddModeless(hDlg);
}

void DocView::RemoveModeless(HWND hDlg)
{
    m_frame.RemoveModeless(hDlg);
}

HWND DocView::FrameWindow() const
{
    return m_frame.m_hWnd;
}

void DocView::PostDocCommand(UINT cmd)
{
    // By view id, never by HWND (mdi_design R13): the frame finds the view or ignores the command.
    if (m_frame.m_hWnd)
        ::PostMessageW(m_frame.m_hWnd, WM_APP_TAB_COMMAND, static_cast<WPARAM>(cmd), static_cast<LPARAM>(m_id));
}

// ------------------------------------------------------------------------------------------ messages

BOOL DocView::ProcessWindowMessage(HWND, UINT uMsg, WPARAM wParam, LPARAM lParam, LRESULT& lResult,
                                   DWORD dwMsgMapID)
{
    DispatchScope scope(m_dispatch);
    if (dwMsgMapID != 0)
        return FALSE;
    switch (uMsg) {
    case WM_SIZE:
        // The splitter tree / the message page fill the view (the tab view sizes the active page).
        if (wParam != SIZE_MINIMIZED)
            LayoutChildren();
        lResult = 0;
        return TRUE;
    case WM_SETFOCUS:
        // Focus memory (mdi_design 1.4): back to the child that had it when the tab was deactivated; otherwise the
        // same chain as before T18b3 (view -> outer splitter -> its default pane). The message page keeps it here.
        if (m_showSplitters) {
            if (m_lastFocus && ::IsWindow(m_lastFocus) && IsChild(m_lastFocus) && ::IsWindowVisible(m_lastFocus))
                ::SetFocus(m_lastFocus);
            else if (m_hSplitMain.m_hWnd)
                m_hSplitMain.SetFocus();
        }
        lResult = 0;
        return TRUE;
    case WM_ERASEBKGND:
        lResult = 1;   // the splitter tree or the message page covers the whole client area
        return TRUE;
    case WM_APP_ANALYSIS_PROGRESS:
    case WM_APP_ANALYSIS_DONE:
    case WM_APP_ANALYSIS_FAILED:
        // The worker posts to the Document's owner window, i.e. here (mdi_design 3.1); the frame applies it to
        // this view (generation check, deferral during a broadcast / the executor, FinishOpen / FailOpen).
        lResult = m_frame.OnViewAnalysisMsg(*this, uMsg, wParam, lParam);
        return TRUE;
    default:
        return FALSE;
    }
}
