// ModuleList.cpp - the module list pane (T12). See ModuleList.h.
#include "ModuleList.h"
#include "Clipboard.h"
#include "Dpi.h"
#include "Document.h"
#include "Settings.h"
#include "Dialogs.h"
#include "core/DepGraph.h"
#include "core/PeFile.h"
#include "core/Resolver.h"
#include "util/Str.h"
#include "util/Path.h"
#include "resource.h"
#include <windowsx.h>
#include <shellapi.h>
#include <algorithm>
#include <cwchar>

namespace {

const COLORREF kMissingColor = RGB(192, 0, 0);       // module not found
const COLORREF kProblemColor = RGB(196, 96, 0);      // wrong machine / not parsable

std::wstring Lower(const std::wstring& s) { return util::ToLowerAscii(std::wstring_view(s)); }

std::wstring Hex(ULONGLONG v, int width) { return util::Format(L"0x%0*llX", width, v); }

// "YYYY-MM-DD hh:mm:ss UTC (0x%08X)"; the hex stamp in parentheses is the text the command-line test tool's -headers output shows.
// A zero stamp is shown as 0x00000000, exactly like the command-line test tool's -headers output.
std::wstring FormatUtcStamp(DWORD stamp)
{
    if (stamp == 0)
        return L"0x00000000";
    const ULONGLONG ticks = static_cast<ULONGLONG>(stamp) * 10000000ULL + 116444736000000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFu);
    ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    SYSTEMTIME st = {};
    if (!::FileTimeToSystemTime(&ft, &st))
        return util::Format(L"0x%08X", stamp);
    return util::Format(L"%04u-%02u-%02u %02u:%02u:%02u UTC (0x%08X)",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, stamp);
}

}  // namespace

bool ModuleList::IsNumericCol(int col)
{
    return col == kColSize || col == kColBase || col == kColVSize || col == kColEntry || col == kColChecksum ||
           col == kColTimestamp;
}

// ------------------------------------------------------------------------------------------ creation / layout

void ModuleList::OnCtrlCreated()
{
    m_dpi = Dpi::ForWindow(m_hWnd);
    m_ctrl.SetExtendedListViewStyle(LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_HEADERDRAGDROP, 0);
    ::SetWindowTheme(m_ctrl.m_hWnd, L"Explorer", nullptr);
    SetupColumns();
    if (m_font)
        ApplyFont(m_font);
}

void ModuleList::SetupColumns()
{
    struct C { const wchar_t* title; int width; int fmt; };
    static const C kCols[kColCount] = {
        { L"Module",          170, LVCFMT_LEFT },
        { L"Path",            420, LVCFMT_LEFT },
        { L"Cpu",              60, LVCFMT_LEFT },
        { L"Type",             55, LVCFMT_LEFT },
        { L"File size",        85, LVCFMT_RIGHT },
        { L"Image base",      120, LVCFMT_RIGHT },
        { L"Virtual size",     90, LVCFMT_RIGHT },
        { L"Entry point",      90, LVCFMT_RIGHT },
        { L"Subsystem",        90, LVCFMT_LEFT },
        { L"Checksum",         90, LVCFMT_RIGHT },
        { L"Link timestamp",  230, LVCFMT_LEFT },
        { L"Resolved by",     130, LVCFMT_LEFT },
    };
    for (int i = 0; i < kColCount; ++i) {
        m_ctrl.InsertColumn(i, kCols[i].title, kCols[i].fmt, Dpi::Scale(kCols[i].width, m_dpi));
    }
}

void ModuleList::ApplyFont(HFONT hFont)
{
    m_font = hFont;
    if (m_ctrl.m_hWnd)
        m_ctrl.SetFont(hFont, TRUE);
}

void ModuleList::OnSettingsChanged()
{
    if (m_ctrl.m_hWnd)
        m_ctrl.Invalidate();
}

void ModuleList::OnDpiChanged(UINT dpi)
{
    if (dpi == 0 || dpi == m_dpi)
        return;
    if (m_ctrl.m_hWnd) {
        for (int i = 0; i < kColCount; ++i) {
            const int w = m_ctrl.GetColumnWidth(i);
            m_ctrl.SetColumnWidth(i, ::MulDiv(w, static_cast<int>(dpi), static_cast<int>(m_dpi)));
        }
    }
    m_dpi = dpi;
}

HWND ModuleList::OwnerWindow() const
{
    return Host() ? Host()->FrameWindow() : m_hWnd;
}

// ------------------------------------------------------------------------------------------ data

void ModuleList::ClearData()
{
    m_graphId = nullptr;
    m_lastReported.clear();
    m_rows.clear();
    m_view.clear();
    if (m_ctrl.m_hWnd) {
        m_updating = true;
        m_ctrl.SetItemCountEx(0, 0);
        m_ctrl.Invalidate();
        m_updating = false;
    }
}

void ModuleList::SetDocument(Document* doc)
{
    const DepGraph* g = doc ? doc->Graph() : nullptr;
    if (!g) {
        ClearData();
        return;
    }
#ifdef _DEBUG
    LARGE_INTEGER f, a, b;
    ::QueryPerformanceFrequency(&f);
    ::QueryPerformanceCounter(&a);
#endif
    BuildRows(g);
    Rebuild(false, true);
#ifdef _DEBUG
    ::QueryPerformanceCounter(&b);
    m_fillUs = (b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart;
#endif
}

void ModuleList::OnDocumentChanged(DocChange phase, Document* doc)
{
    if (phase == kDocReady && doc) {
        const DepGraph* g = doc->Graph();
        // The frame normally called SetDocument() just before; rebuild only when the graph changed. (A new graph
        // is always preceded by kDocClosing, which cleared m_graphId, so a recycled address cannot be mistaken.)
        if (g && g != m_graphId)
            SetDocument(doc);
        else if (!g)
            ClearData();
    } else {
        ClearData();   // Closing / Closed: drop every pointer into the old model
    }
}

void ModuleList::BuildRows(const DepGraph* g)
{
    m_rows.clear();
    m_view.clear();
    m_graphId = g;
    m_lastReported.clear();
    if (!g)
        return;
    const size_t n = g->ModuleCount();
    m_rows.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const DepModule& m = g->Module(static_cast<int>(i));
        Row& r = m_rows[i];
        r.key = m.key;
        r.path = m.path;
        r.state = m.IsMissing() ? kMissing : ((m.flags & (ModuleFlag::Mismatch | ModuleFlag::ParseFailed)) ? kProblem : kNormal);

        static const wchar_t* const kDash = L"-";
        for (int c = kColCpu; c < kColCount; ++c)
            r.cell[c] = kDash;
        r.cell[kColModule] = m.name;
        r.cell[kColPath] = !m.path.empty() ? m.path : m.rejectedPath;
        r.cell[kColResolved] = ResolveHowName(m.how);

        if (m.pe) {
            const PeInfo& pi = m.pe->Info();
            const int pw = pi.is64 ? 16 : 8;
            r.cell[kColCpu] = PeFile::MachineName(pi.machine);
            r.cell[kColType] = pi.isDotNet ? L".NET" : (pi.isDll ? L"DLL" : L"EXE");
            r.cell[kColSize] = util::Format(L"%llu", static_cast<ULONGLONG>(pi.fileSize));
            r.cell[kColBase] = Hex(pi.imageBase, pw);
            r.cell[kColVSize] = Hex(pi.sizeOfImage, 8);
            r.cell[kColEntry] = Hex(pi.entryPoint, 8);
            r.cell[kColSubsystem] = PeFile::SubsystemName(pi.subsystem);
            r.cell[kColChecksum] = Hex(pi.checksum, 8);
            r.cell[kColTimestamp] = FormatUtcStamp(pi.timeDateStamp);
            r.num[kColSize] = pi.fileSize;
            r.num[kColBase] = pi.imageBase;
            r.num[kColVSize] = pi.sizeOfImage;
            r.num[kColEntry] = pi.entryPoint;
            r.num[kColChecksum] = pi.checksum;
            r.num[kColTimestamp] = pi.timeDateStamp;
            for (int c = 0; c < kColCount; ++c)
                if (IsNumericCol(c))
                    r.hasNum |= 1u << c;
        } else if (m.machine != 0) {
            r.cell[kColCpu] = PeFile::MachineName(m.machine);
        } else if (m.rejectedMachine != 0) {
            r.cell[kColCpu] = PeFile::MachineName(m.rejectedMachine);   // the wrong-machine candidate
        }
        for (int c = 0; c < kColCount; ++c)
            if (!IsNumericCol(c))
                r.lk[c] = Lower(r.cell[c]);
    }
}

const std::wstring& ModuleList::CellText(const Row& r, int col) const
{
    static const std::wstring kEmpty;
    if (col < 0 || col >= kColCount)
        return kEmpty;
    return r.cell[col];
}

const ModuleList::Row* ModuleList::RowAt(int pos) const
{
    if (pos < 0 || static_cast<size_t>(pos) >= m_view.size())
        return nullptr;
    return &m_rows[static_cast<size_t>(m_view[static_cast<size_t>(pos)])];
}

// The one row that Enter and the context menu commands act on: the focused row when it is selected, else the first
// selected row, else none (the focus can stay on a row that Ctrl+click has just deselected, or be missing after Ctrl+A /
// a rebuild; an unselected focused row is never acted on).
int ModuleList::ActionPos() const
{
    if (!m_ctrl.m_hWnd)
        return -1;
    WTL::CListViewCtrl& lv = const_cast<WTL::CListViewCtrl&>(m_ctrl);
    int pos = lv.GetNextItem(-1, LVNI_FOCUSED);
    if (pos < 0 || !(lv.GetItemState(pos, LVIS_SELECTED) & LVIS_SELECTED))
        pos = lv.GetNextItem(-1, LVNI_SELECTED);
    return pos;
}

const ModuleList::Row* ModuleList::SelectedRow() const
{
    return RowAt(ActionPos());
}

// ------------------------------------------------------------------------------------------ sort

void ModuleList::Rebuild(bool keepSelection, bool toTop)
{
    if (!m_ctrl.m_hWnd)
        return;
    std::vector<int> selIds;
    int focusId = -1;                                   // row index (not position) that had the focus
    if (keepSelection) {
        const int fp = m_ctrl.GetNextItem(-1, LVNI_FOCUSED);
        if (fp >= 0 && static_cast<size_t>(fp) < m_view.size())
            focusId = m_view[static_cast<size_t>(fp)];
        int pos = -1;
        while ((pos = m_ctrl.GetNextItem(pos, LVNI_SELECTED)) != -1)
            if (static_cast<size_t>(pos) < m_view.size())
                selIds.push_back(m_view[static_cast<size_t>(pos)]);
        std::sort(selIds.begin(), selIds.end());
    }

    m_view.resize(m_rows.size());
    for (size_t i = 0; i < m_rows.size(); ++i)
        m_view[i] = static_cast<int>(i);
    if (m_sortCol >= 0 && m_sortCol < kColCount) {
        const int col = m_sortCol;
        const bool asc = m_sortAsc;
        const bool numeric = IsNumericCol(col);
        std::sort(m_view.begin(), m_view.end(), [&](int a, int b) {
            const Row& ra = m_rows[static_cast<size_t>(a)];
            const Row& rb = m_rows[static_cast<size_t>(b)];
            int c = 0;
            if (numeric) {
                const bool ha = (ra.hasNum >> col) & 1u, hb = (rb.hasNum >> col) & 1u;
                if (ha != hb)
                    c = ha ? 1 : -1;                       // blank cells first when ascending, last when descending
                else if (ha)
                    c = ra.num[col] < rb.num[col] ? -1 : (ra.num[col] > rb.num[col] ? 1 : 0);
            } else {
                c = ra.lk[col].compare(rb.lk[col]);
            }
            if (c == 0)
                return a < b;                              // stable: graph order
            return asc ? c < 0 : c > 0;
        });
    }

    m_updating = true;
    m_ctrl.SetRedraw(FALSE);
    m_ctrl.SetItemState(-1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    m_ctrl.SetItemCountEx(static_cast<int>(m_view.size()), LVSICF_NOINVALIDATEALL | LVSICF_NOSCROLL);
    int focusPos = -1;                                  // where the focus goes: the old focused row, else the first selected
    if (!selIds.empty() || focusId >= 0) {
        int firstSel = -1;
        for (size_t pos = 0; pos < m_view.size(); ++pos) {
            const int id = m_view[pos];
            if (std::binary_search(selIds.begin(), selIds.end(), id)) {
                m_ctrl.SetItemState(static_cast<int>(pos), LVIS_SELECTED, LVIS_SELECTED);
                if (firstSel < 0)
                    firstSel = static_cast<int>(pos);
            }
            if (id == focusId)
                focusPos = static_cast<int>(pos);
        }
        if (focusPos < 0)
            focusPos = firstSel;
        if (focusPos >= 0)
            m_ctrl.SetItemState(focusPos, LVIS_FOCUSED, LVIS_FOCUSED);
    }
    // Always reset the selection mark (-1 when nothing was restored): LVM_SETITEMCOUNT keeps a stale mark below the
    // new count, and Shift+click / Shift+arrow would otherwise extend from the pre-sort position.
    m_ctrl.SetSelectionMark(focusPos);
    if (toTop && !m_view.empty())
        m_ctrl.EnsureVisible(0, FALSE);
    else if (!toTop && focusPos >= 0)
        m_ctrl.EnsureVisible(focusPos, FALSE);          // keep the kept selection / focus in view after a sort
    m_ctrl.SetRedraw(TRUE);
    m_ctrl.Invalidate();
    m_updating = false;
    UpdateSortArrow();
}

void ModuleList::SortByColumn(int col)
{
    if (col < 0 || col >= kColCount)
        return;
    if (col == m_sortCol) {
        m_sortAsc = !m_sortAsc;
    } else {
        m_sortCol = col;
        m_sortAsc = true;
    }
    Rebuild(true, false);
}

void ModuleList::UpdateSortArrow()
{
    if (!m_ctrl.m_hWnd)
        return;
    WTL::CHeaderCtrl hdr = m_ctrl.GetHeader();
    if (!hdr.m_hWnd)
        return;
    const int n = hdr.GetItemCount();
    for (int i = 0; i < n; ++i) {
        HDITEMW hi = {};
        hi.mask = HDI_FORMAT;
        if (!hdr.GetItem(i, &hi))
            continue;
        hi.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
        if (i == m_sortCol)
            hi.fmt |= m_sortAsc ? HDF_SORTUP : HDF_SORTDOWN;
        hdr.SetItem(i, &hi);
    }
}

// ------------------------------------------------------------------------------------------ notifications

LRESULT ModuleList::OnGetDispInfo(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    NMLVDISPINFOW* di = reinterpret_cast<NMLVDISPINFOW*>(pnmh);
    if (di->item.mask & LVIF_TEXT) {
        if (const Row* r = RowAt(di->item.iItem)) {
            const std::wstring& t = CellText(*r, di->item.iSubItem);
            // The control reads the text right away; rows are not touched until the next Rebuild / clear.
            di->item.pszText = const_cast<LPWSTR>(t.c_str());
        }
    }
    return 0;
}

LRESULT ModuleList::OnFindItem(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    NMLVFINDITEMW* fi = reinterpret_cast<NMLVFINDITEMW*>(pnmh);
    if (!(fi->lvfi.flags & (LVFI_STRING | LVFI_PARTIAL)) || !fi->lvfi.psz)
        return -1;
    const std::wstring key = Lower(fi->lvfi.psz);
    const int n = static_cast<int>(m_view.size());
    if (n == 0 || key.empty())
        return -1;
    const int start = fi->iStart < 0 ? 0 : fi->iStart;
    for (int k = 0; k < n; ++k) {
        if (!(fi->lvfi.flags & LVFI_WRAP) && start + k >= n)
            break;
        const int pos = (start + k) % n;
        const Row* r = RowAt(pos);
        if (r && r->lk[kColModule].compare(0, key.size(), key) == 0)
            return pos;
    }
    return -1;
}

LRESULT ModuleList::OnColumnClick(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    SortByColumn(reinterpret_cast<NMLISTVIEW*>(pnmh)->iSubItem);
    return 0;
}

LRESULT ModuleList::OnItemChanged(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    if (m_updating)
        return 0;
    const NMLISTVIEW* lv = reinterpret_cast<NMLISTVIEW*>(pnmh);
    if (!(lv->uChanged & LVIF_STATE))
        return 0;
    // Only selection transitions (or the "all items" iItem == -1 case) matter; a focus-only change does not.
    if (lv->iItem != -1 && !((lv->uNewState ^ lv->uOldState) & LVIS_SELECTED))
        return 0;
    ReportSingleSelection();
    return 0;
}

// An owner-data list reports range changes (Ctrl+A, Shift+click, "deselect all" when clicking one row of a
// multi-selection) with LVN_ODSTATECHANGED instead of per-item LVN_ITEMCHANGED.
LRESULT ModuleList::OnStateChanged(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    if (!m_updating)
        ReportSingleSelection();
    return 0;
}

// Called after any selection change: when exactly one row is selected (also when a multi-selection shrank to one
// row, which sends no "selected" notification for that row) tell the frame, once per key. Any other selection
// count forgets the key, so selecting the same row again after a multi-selection reports it again.
void ModuleList::ReportSingleSelection()
{
    if (m_updating || !m_ctrl.m_hWnd)
        return;
    if (m_ctrl.GetSelectedCount() != 1) {
        m_lastReported.clear();
        return;
    }
    const Row* r = RowAt(m_ctrl.GetNextItem(-1, LVNI_SELECTED));
    if (!r || !Host() || r->key == m_lastReported)
        return;
    const std::wstring key = r->key;            // copy: the callee must not see a changing row
    m_lastReported = key;
    Host()->OnModuleSelected(key, ModuleSource::ModuleList);
}

void ModuleList::ActivateRow(int pos)
{
    const Row* r = RowAt(pos);
    if (!r || !Host())
        return;
    const std::wstring key = r->key;
    Host()->RequestSelectInTree(key);
}

LRESULT ModuleList::OnDblClk(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    const NMITEMACTIVATE* ia = reinterpret_cast<NMITEMACTIVATE*>(pnmh);
    int pos = ia->iItem;
    if (pos < 0) {
        LVHITTESTINFO ht = {};
        ht.pt = ia->ptAction;
        pos = m_ctrl.HitTest(&ht);
    }
    ActivateRow(pos);
    return 0;
}

LRESULT ModuleList::OnKeyDown(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    const NMLVKEYDOWN* kd = reinterpret_cast<NMLVKEYDOWN*>(pnmh);
    const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (ctrl && (kd->wVKey == 'C' || kd->wVKey == VK_INSERT)) {
        CopyToClipboard(SelectedText());
    } else if (ctrl && kd->wVKey == 'A') {
        m_ctrl.SetItemState(-1, LVIS_SELECTED, LVIS_SELECTED);
    } else if (kd->wVKey == VK_RETURN) {
        // Same row as the context menu commands (ActionPos): only a selected row is activated.
        const int pos = ActionPos();
        if (pos >= 0)
            ActivateRow(pos);
    }
    return 0;
}

LRESULT ModuleList::OnCustomDraw(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return CDRF_DODEFAULT;
    }
    NMLVCUSTOMDRAW* cd = reinterpret_cast<NMLVCUSTOMDRAW*>(pnmh);
    switch (cd->nmcd.dwDrawStage) {
    case CDDS_PREPAINT:
        return CDRF_NOTIFYITEMDRAW;
    case CDDS_ITEMPREPAINT: {
        if (const Row* r = RowAt(static_cast<int>(cd->nmcd.dwItemSpec))) {
            if (r->state == kMissing)
                cd->clrText = kMissingColor;
            else if (r->state == kProblem)
                cd->clrText = kProblemColor;
        }
        return CDRF_DODEFAULT;
    }
    }
    return CDRF_DODEFAULT;
}

// ------------------------------------------------------------------------------------------ copy / menu / actions

std::wstring ModuleList::SelectedText()
{
    int order[kColCount];
    for (int i = 0; i < kColCount; ++i)
        order[i] = i;
    m_ctrl.GetColumnOrderArray(kColCount, order);

    std::wstring out;
    bool firstRow = true;
    int pos = -1;
    while ((pos = m_ctrl.GetNextItem(pos, LVNI_SELECTED)) != -1) {
        const Row* r = RowAt(pos);
        if (!r)
            break;
        if (!firstRow)
            out += L"\r\n";
        firstRow = false;
        bool first = true;
        for (int idx : order) {
            if (!first)
                out += L'\t';
            first = false;
            out += CellText(*r, idx);
        }
    }
    return out;
}

void ModuleList::CopyToClipboard(const std::wstring& text) const
{
    ui::CopyTextToClipboard(m_hWnd, text);   // shared helper (Clipboard.h): retries a busy clipboard briefly
}

LRESULT ModuleList::OnCmdCopy(WORD, WORD, HWND, BOOL&)
{
    CopyToClipboard(SelectedText());
    return 0;
}

LRESULT ModuleList::OnCmdSelectAll(WORD, WORD, HWND, BOOL&)
{
    m_ctrl.SetItemState(-1, LVIS_SELECTED, LVIS_SELECTED);
    return 0;
}

LRESULT ModuleList::OnCmdCopyPath(WORD, WORD, HWND, BOOL&)
{
    const Row* r = SelectedRow();
    if (r && !r->path.empty())
        CopyToClipboard(r->path);
    return 0;
}

// "Copy Library" (T20): the files of all selected rows that have one -> clipboard (CF_HDROP + Preferred DropEffect copy).
// I9 (strict): this handler runs in the pane that showed the menu (the popup is tracked without TPM_RETURNCMD, so the
// WM_COMMAND is delivered to this pane after the menu loop, whatever tab is active by then). It therefore uses only this
// pane's Host() - its own DocView - and looks every selected row up again in THAT view's document: the rows are only
// keys, the document may have been re-analysed (the list is rebuilt on Ready) or be gone (nothing is copied then).
LRESULT ModuleList::OnCmdCopyLibrary(WORD, WORD, HWND, BOOL&)
{
    IFrameHost* host = Host();
    Document* doc = host ? host->CurrentDocument() : nullptr;
    if (!host)
        return 0;
    try {
        if (!doc) {
            host->SetStatus(L"Copy Library: no module data (the analysis is not finished).");
            return 0;
        }
        std::vector<std::wstring> paths;   // one entry per selected row, empty = no file
        int pos = -1;
        while ((pos = m_ctrl.GetNextItem(pos, LVNI_SELECTED)) != -1) {
            const Row* r = RowAt(pos);
            if (!r)
                break;
            paths.push_back(ui::LibraryFilePath(doc->FindModule(r->key)));
        }
        if (paths.empty()) {
            host->SetStatus(L"Copy Library: no module is selected.");
            return 0;
        }
        const ui::LibraryCopy res = ui::CopyLibraryFiles(m_hWnd, paths);
        host->SetStatus(ui::LibraryCopyMessage(res));
    } catch (...) {
        try {   // building / storing the message can run out of memory again: it must not escape the handler
            host->SetStatus(L"Copy Library: not enough memory.");
        } catch (...) {
        }
    }
    return 0;
}

LRESULT ModuleList::OnCmdOpenFolder(WORD, WORD, HWND, BOOL&)
{
    const Row* r = SelectedRow();
    if (!r || r->path.empty())
        return 0;
    const std::wstring path = ui::ShellPath(r->path);   // the 64-bit Explorer has no "Sysnative" (review_T21 O-R3)
    ::ShellExecuteW(OwnerWindow(), nullptr, L"explorer.exe", (L"/select,\"" + path + L"\"").c_str(), nullptr,
        SW_SHOWNORMAL);
    return 0;
}

LRESULT ModuleList::OnCmdOpenViewer(WORD, WORD, HWND, BOOL&)
{
    const Row* r = SelectedRow();
    if (!r || r->path.empty())
        return 0;
    const std::wstring path = r->path;
    HWND owner = OwnerWindow();
    const std::wstring viewer = util::ExpandEnv(Settings::Get().peViewerPath);
    if (viewer.empty()) {
        ::MessageBoxW(owner, L"No PE viewer is configured.\n\nSet one in Options > Settings...",
            L"Open with PE Viewer", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    const INT_PTR res = reinterpret_cast<INT_PTR>(::ShellExecuteW(owner, nullptr, viewer.c_str(),
        (L"\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL));
    if (res <= 32)
        ::MessageBoxW(owner, (L"Cannot start the PE viewer:\n" + viewer).c_str(), L"Open with PE Viewer",
            MB_OK | MB_ICONWARNING);
    return 0;
}

LRESULT ModuleList::OnCmdAnalyze(WORD, WORD, HWND, BOOL&)
{
    const Row* r = SelectedRow();
    if (!r || r->path.empty() || !Host())
        return 0;
    const std::wstring path = r->path;   // copy: RequestOpen replaces the document later
    Host()->RequestOpen(path);
    return 0;
}

LRESULT ModuleList::OnCmdProperties(WORD, WORD, HWND, BOOL&)
{
    const Row* r = SelectedRow();
    if (!r || r->path.empty())
        return 0;
    const std::wstring path = r->path;   // copy: the dialog runs a message loop
    Dialogs::ShowProperties(OwnerWindow(), path, Host());   // T20 (I9): resolved in THIS view's document
    return 0;
}

LRESULT ModuleList::OnContextMenu(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    const HWND src = reinterpret_cast<HWND>(wParam);
    if (src != m_ctrl.m_hWnd && src != m_hWnd && src != m_ctrl.GetHeader().m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    if (pt.x == -1 && pt.y == -1) {
        // keyboard (Shift+F10 / menu key): at the row the commands will act on (ActionPos), else at the focused row
        int fi = ActionPos();
        if (fi < 0)
            fi = m_ctrl.GetNextItem(-1, LVNI_FOCUSED);
        RECT rc = {};
        if (fi >= 0)
            m_ctrl.EnsureVisible(fi, FALSE);            // scrolled out of view: GetItemRect would be off the list
        if (fi >= 0 && m_ctrl.GetItemRect(fi, &rc, LVIR_LABEL)) {
            RECT cr = {};
            ::GetClientRect(m_ctrl.m_hWnd, &cr);
            pt.x = (std::max)(0L, (std::min)(rc.left + 8, cr.right - 1));
            pt.y = (std::max)(0L, (std::min)(rc.bottom, cr.bottom - 1));
            ::ClientToScreen(m_ctrl.m_hWnd, &pt);
        } else {
            RECT w;
            ::GetWindowRect(m_ctrl.m_hWnd, &w);
            pt.x = w.left + 8;
            pt.y = w.top + 8;
        }
    } else {
        POINT cp = pt;
        ::ScreenToClient(m_ctrl.m_hWnd, &cp);
        LVHITTESTINFO ht = {};
        ht.pt = cp;
        const int hit = m_ctrl.HitTest(&ht);
        if (hit >= 0 && !(m_ctrl.GetItemState(hit, LVIS_SELECTED) & LVIS_SELECTED)) {
            m_ctrl.SetItemState(-1, 0, LVIS_SELECTED);
            m_ctrl.SetItemState(hit, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
    }

    const Row* r = SelectedRow();
    const bool hasSel = m_ctrl.GetSelectedCount() > 0;
    const bool file = r && !r->path.empty();
    // Copy Library works on every selected row that has a file (missing / api-set virtual rows have no path)
    bool library = false;
    for (int pos = m_ctrl.GetNextItem(-1, LVNI_SELECTED); pos != -1 && !library; pos = m_ctrl.GetNextItem(pos, LVNI_SELECTED)) {
        const Row* sr = RowAt(pos);
        if (!sr)
            break;
        library = !sr->path.empty();
    }
    HMENU menu = ::CreatePopupMenu();
    if (menu) {
        auto add = [&](UINT id, const wchar_t* text, bool enabled) {
            ::AppendMenuW(menu, MF_STRING | (enabled ? MF_ENABLED : (MF_GRAYED | MF_DISABLED)), id, text);
        };
        add(IDM_LIST_COPY, L"&Copy\tCtrl+C", hasSel);
        add(IDM_LIST_SELECT_ALL, L"Select &All\tCtrl+A", !m_view.empty());
        ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        add(IDM_TREE_COPY_PATH, L"Copy &Path", file);
        add(IDM_LIST_COPY_LIBRARY, L"Copy &Library", library);
        add(IDM_TREE_OPEN_FOLDER, L"Open Containing &Folder", file);
        add(IDM_TREE_OPEN_PEVIEWER, L"Open with PE &Viewer", file);
        add(IDM_TREE_ANALYZE_MODULE, L"Analyze This &Module", file);
        ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        add(IDM_TREE_PROPERTIES, L"P&roperties", file);
        ::TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, m_hWnd, nullptr);
        ::DestroyMenu(menu);
    }
    bHandled = TRUE;
    return 0;
}

// ------------------------------------------------------------------------------------------ debug test hooks

#ifdef _DEBUG
// WM_APP+0x42 (GUI regression tests). wParam = operation, lParam = argument:
//   1: header-click sort of column lParam (same column again reverses) + forced repaint; returns microseconds
//   2: number of displayed rows
//   3: sort state: -1 natural order, else column*2 + (descending ? 1 : 0)
//   4: activate (double-click action) row at position lParam; returns 1 when the host's selected module is
//      then that row's key, 0 if not, -1 position out of range
//   5: select only the row at position lParam (EnsureVisible); returns the selected-row count (or -1 out of range)
//   6: 1 when Host()->SelectedModule() equals the key of the row at position lParam, 0 not, -1 out of range
//   7: consistency with the current document: 0 = ok (no graph and no rows, or one row per module in graph order
//      with equal keys and graph == remembered graph), else 1 + number of differences
//   8: microseconds of the last fill (BuildRows + Rebuild)
//   9: state of the row at position lParam (0 normal, 1 missing, 2 problem; -1 out of range)
//  10: client position (MAKELONG(x, y), in the list control) of the label of the row at position lParam; -1 if not visible
//  11: header position (MAKELONG(x, y), in the header control) of the middle of column lParam; -1 on error
//  12: window handle of the list control (low 32 bits)
//  13: length of the marker literal L"DW32_T12_TEST_HOOK" (18); the literal only exists in Debug binaries
//  14: (T20) add the displayed rows LOWORD(lParam)..HIWORD(lParam) to the selection (the focus moves to the last one);
//      returns the selected-row count, -1 when a position is out of range
LRESULT ModuleList::OnTestHook(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    bHandled = TRUE;
    switch (wParam) {
    case 1: {
        LARGE_INTEGER f, a, b;
        ::QueryPerformanceFrequency(&f);
        ::QueryPerformanceCounter(&a);
        SortByColumn(static_cast<int>(lParam));
        m_ctrl.RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        ::QueryPerformanceCounter(&b);
        return static_cast<LRESULT>((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
    }
    case 2:
        return static_cast<LRESULT>(m_view.size());
    case 3:
        return m_sortCol < 0 ? -1 : m_sortCol * 2 + (m_sortAsc ? 0 : 1);
    case 4: {
        const Row* r = RowAt(static_cast<int>(lParam));
        if (!r)
            return -1;
        const std::wstring key = r->key;
        ActivateRow(static_cast<int>(lParam));
        return (Host() && Host()->SelectedModule() == key) ? 1 : 0;
    }
    case 5: {
        const int pos = static_cast<int>(lParam);
        if (!RowAt(pos))
            return -1;
        m_ctrl.SetItemState(-1, 0, LVIS_SELECTED);
        m_ctrl.SetItemState(pos, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        m_ctrl.EnsureVisible(pos, FALSE);
        return static_cast<LRESULT>(m_ctrl.GetSelectedCount());
    }
    case 6: {
        const Row* r = RowAt(static_cast<int>(lParam));
        if (!r)
            return -1;
        return (Host() && Host()->SelectedModule() == r->key) ? 1 : 0;
    }
    case 7: {
        Document* doc = Host() ? Host()->CurrentDocument() : nullptr;
        const DepGraph* g = doc ? doc->Graph() : nullptr;
        if (!g)
            return (m_rows.empty() && m_view.empty() && !m_graphId) ? 0 : 1 + static_cast<LRESULT>(m_rows.size());
        LRESULT diff = 0;
        if (m_graphId != g)
            ++diff;
        if (m_rows.size() != g->ModuleCount() || m_view.size() != m_rows.size())
            ++diff;
        const size_t n = (std::min)(m_rows.size(), g->ModuleCount());
        for (size_t i = 0; i < n; ++i)
            if (m_rows[i].key != g->Module(static_cast<int>(i)).key)
                ++diff;
        return diff ? 1 + diff : 0;
    }
    case 8:
        return static_cast<LRESULT>(m_fillUs);
    case 9: {
        const Row* r = RowAt(static_cast<int>(lParam));
        return r ? static_cast<LRESULT>(r->state) : -1;
    }
    case 10: {
        RECT rc = {};
        if (!RowAt(static_cast<int>(lParam)) || !m_ctrl.GetItemRect(static_cast<int>(lParam), &rc, LVIR_LABEL))
            return -1;
        return MAKELONG(rc.left + 10, (rc.top + rc.bottom) / 2);
    }
    case 11: {
        WTL::CHeaderCtrl hdr = m_ctrl.GetHeader();
        RECT rc = {};
        if (!hdr.m_hWnd || !hdr.GetItemRect(static_cast<int>(lParam), &rc))
            return -1;
        return MAKELONG((rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2);
    }
    case 12:
        return static_cast<LRESULT>(reinterpret_cast<UINT_PTR>(m_ctrl.m_hWnd) & 0xFFFFFFFFu);
    case 14: {
        const int lo = static_cast<int>(LOWORD(lParam)), hi = static_cast<int>(HIWORD(lParam));
        if (lo > hi || !RowAt(lo) || !RowAt(hi))
            return -1;
        for (int i = lo; i <= hi; ++i)
            m_ctrl.SetItemState(i, LVIS_SELECTED, LVIS_SELECTED);
        m_ctrl.SetItemState(hi, LVIS_FOCUSED, LVIS_FOCUSED);
        return static_cast<LRESULT>(m_ctrl.GetSelectedCount());
    }
    case 13: {
        // marker literal: the Release-exe string check first finds it in the Debug exe (positive control)
        static const wchar_t kMarker[] = L"DW32_T12_TEST_HOOK";
        return static_cast<LRESULT>(::lstrlenW(kMarker));
    }
    }
    return 0;
}
#endif
