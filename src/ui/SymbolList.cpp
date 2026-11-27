// SymbolList.cpp - import / export symbol panes (T11). See SymbolList.h.
#include "SymbolList.h"
#include "Clipboard.h"
#include "Dpi.h"
#include "Document.h"
#include "Settings.h"
#include "core/DepGraph.h"
#include "core/Undecorate.h"
#include "util/Str.h"
#include "resource.h"
#include <windowsx.h>
#include <algorithm>
#include <cwchar>

namespace {

std::wstring NarrowToWide(const std::string& s)
{
    if (s.empty())
        return std::wstring();
    std::wstring w = util::Utf8ToWide(s);
    if (w.empty())
        w = util::AcpToWide(s);   // not valid UTF-8: fall back to the ANSI code page
    return w;
}

std::wstring Lower(const std::wstring& s) { return util::ToLowerAscii(std::wstring_view(s)); }

int CmpU(DWORD a, DWORD b) { return a < b ? -1 : a > b ? 1 : 0; }

const COLORREF kMissingColor = RGB(192, 0, 0);

}  // namespace

// ------------------------------------------------------------------------------------------ creation / layout

void SymbolList::OnCtrlCreated()
{
    m_dpi = Dpi::ForWindow(m_hWnd);
    m_ctrl.SetExtendedListViewStyle(
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_HEADERDRAGDROP | LVS_EX_INFOTIP, 0);
    ::SetWindowTheme(m_ctrl.m_hWnd, L"Explorer", nullptr);
    SetupColumns();

    m_edit.Create(m_hWnd, ATL::CWindow::rcDefault, nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, static_cast<UINT>(kIdFilter));
    if (m_edit.m_hWnd) {
        m_edit.SendMessage(EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Filter"));
        m_edit.SetWindowPos(HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);   // first in tab order
    }
    m_summary.Create(m_hWnd, ATL::CWindow::rcDefault, L"",
        WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_ENDELLIPSIS | SS_NOPREFIX | SS_CENTERIMAGE, 0, static_cast<UINT>(kIdSummary));
    if (m_font)
        ApplyFont(m_font);
    Layout();
}

void SymbolList::SetupColumns()
{
    m_cols.clear();
    struct C { int id; const wchar_t* title; int width; };
    static const C kImports[] = {
        { kColMark, L"", 26 }, { kColOrdinal, L"Ordinal (Hint)", 110 }, { kColFunction, L"Function", 320 },
        { kColModule, L"Module", 160 }, { kColDelay, L"Delayload", 70 }, { kColFwd, L"Forwarder", 180 } };
    static const C kExports[] = {
        { kColMark, L"", 26 }, { kColOrdinal, L"Ordinal (Hint)", 110 }, { kColFunction, L"Function", 320 },
        { kColVa, L"Virtual Address", 110 }, { kColFwd, L"Forwarder", 200 } };
    const C* cols = m_mode == Imports ? kImports : kExports;
    const int n = m_mode == Imports ? static_cast<int>(_countof(kImports)) : static_cast<int>(_countof(kExports));
    for (int i = 0; i < n; ++i) {
        m_ctrl.AddColumn(cols[i].title, i);
        m_ctrl.SetColumnWidth(i, Dpi::Scale(cols[i].width, m_dpi));
        m_cols.push_back(cols[i].id);
    }
}

void SymbolList::ApplyFont(HFONT hFont)
{
    m_font = hFont;
    if (m_ctrl.m_hWnd)
        m_ctrl.SetFont(hFont, TRUE);
    if (m_edit.m_hWnd)
        m_edit.SetFont(hFont, TRUE);
    if (m_summary.m_hWnd)
        m_summary.SetFont(hFont, TRUE);
    Layout();
}

void SymbolList::OnDpiChanged(UINT dpi)
{
    if (dpi == 0 || dpi == m_dpi) {
        Layout();
        return;
    }
    if (m_ctrl.m_hWnd) {
        const int n = static_cast<int>(m_cols.size());
        for (int i = 0; i < n; ++i) {
            const int w = m_ctrl.GetColumnWidth(i);
            m_ctrl.SetColumnWidth(i, ::MulDiv(w, static_cast<int>(dpi), static_cast<int>(m_dpi)));
        }
    }
    m_dpi = dpi;
    Layout();
}

void SymbolList::Layout()
{
    if (!m_ctrl.m_hWnd)
        return;
    RECT rc;
    ::GetClientRect(m_hWnd, &rc);
    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    const int fh = m_font ? Dpi::FontHeight(m_font) : Dpi::Scale(16, m_dpi);
    const int editH = fh + Dpi::Scale(8, m_dpi);
    const int pad = Dpi::Scale(2, m_dpi);
    int barH = editH + 2 * pad;
    if (barH > h)
        barH = h;
    int editW = (w * 45) / 100;
    editW = (std::max)(editW, Dpi::Scale(120, m_dpi));
    editW = (std::min)(editW, (std::max)(w - 2 * pad, 0));
    if (m_edit.m_hWnd)
        m_edit.MoveWindow(pad, pad, editW, editH, TRUE);
    if (m_summary.m_hWnd) {
        const int x = pad + editW + Dpi::Scale(8, m_dpi);
        m_summary.MoveWindow(x, pad, (std::max)(w - x - pad, 0), editH, TRUE);
    }
    m_ctrl.MoveWindow(0, barH, w, (std::max)(h - barH, 0), TRUE);
}

LRESULT SymbolList::OnSize(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    if (wParam != SIZE_MINIMIZED)
        Layout();
    bHandled = TRUE;
    return 0;
}

LRESULT SymbolList::OnEraseBkgnd(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    RECT rc;
    ::GetClientRect(m_hWnd, &rc);
    ::FillRect(reinterpret_cast<HDC>(wParam), &rc, ::GetSysColorBrush(COLOR_BTNFACE));
    bHandled = TRUE;
    return 1;
}

// ------------------------------------------------------------------------------------------ data

void SymbolList::ClearData()
{
    m_builtGen = 0;
    m_builtGraph = nullptr;
    m_rows.clear();
    m_view.clear();
    m_incomplete = false;
    m_noPe = false;
    if (m_ctrl.m_hWnd) {
        m_ctrl.SetItemCountEx(0, 0);
        m_ctrl.Invalidate();
    }
    UpdateSummary();
}

void SymbolList::OnDocumentChanged(DocChange phase, Document* doc)
{
    if (phase == kDocReady && doc && doc->Graph()) {
        // FrameHost contract: CurrentDocument() is valid at Ready. Show what the tree selected, else the root.
        std::wstring sel = Host() ? Host()->SelectedModule() : std::wstring();
        if (sel.empty() || !doc->FindModule(sel))
            sel = doc->Graph()->Root().key;
        SetModule(sel);
    } else {
        m_module.clear();
        ClearData();
    }
}

void SymbolList::SetModule(const std::wstring& moduleName)
{
    // Same module of the same document (generation) and graph: nothing changed, keep rows, selection and scroll
    // (T10 posts a root selection after kDocReady, which already built the root). A new generation (Open /
    // Refresh / Close) or another graph always rebuilds.
    Document* doc = Host() ? Host()->CurrentDocument() : nullptr;
    if (doc && doc->Graph() && m_builtGraph && moduleName == m_module &&
        doc->Generation() == m_builtGen && static_cast<const void*>(doc->Graph()) == m_builtGraph)
        return;
    m_module = moduleName;
    const bool found = BuildRows(moduleName);   // clears the guard
    RefreshNames();
    Rebuild(false, true);
    // Arm the guard only now that the rows, names and the view are complete (A1): an early return or an
    // exception above leaves it cleared, so the next SetModule of the same module rebuilds.
    if (found && doc && doc->Graph() && m_ctrl.m_hWnd) {
        m_builtGen = doc->Generation();
        m_builtGraph = doc->Graph();
    }
}

bool SymbolList::BuildRows(const std::wstring& moduleName)
{
    m_builtGen = 0;
    m_builtGraph = nullptr;
    m_rows.clear();
    m_incomplete = false;
    m_noPe = false;
    if (moduleName.empty())
        return false;
    Document* doc = Host() ? Host()->CurrentDocument() : nullptr;
    if (!doc)
        return false;
    const DepGraph* g = doc->Graph();
    const DepModule* mi = doc->FindModule(moduleName);
    if (!g || !mi)
        return false;
    ++m_buildCount;   // counts real builds only (not the empty SetModule(L"") of ClearPanes)
    if (!mi->pe) {
        m_noPe = true;
        return true;
    }
    const PeFile& pe = *mi->pe;

    if (m_mode == Imports) {
        const std::vector<PeImportModule>& imps = pe.Imports();
        m_incomplete = !pe.ImportsComplete() || !pe.DelayImportsComplete();
        // import descriptor index -> the edge that carries its validation result
        std::vector<const DepEdge*> edgeOf(imps.size(), nullptr);
        const std::vector<DepEdge>& edges = g->Edges();
        for (int ei : mi->outEdges) {
            if (ei < 0 || static_cast<size_t>(ei) >= edges.size())
                continue;
            const DepEdge& e = edges[static_cast<size_t>(ei)];
            if (e.kind == EdgeKind::Forwarded || e.importIndex < 0 ||
                static_cast<size_t>(e.importIndex) >= imps.size())
                continue;
            edgeOf[static_cast<size_t>(e.importIndex)] = &e;
        }
        size_t total = 0;
        for (const PeImportModule& im : imps)
            total += im.funcs.size();
        m_rows.reserve(total);

        for (size_t k = 0; k < imps.size(); ++k) {
            const PeImportModule& im = imps[k];
            const DepEdge* e = edgeOf[k];
            const std::wstring modName = NarrowToWide(im.dllName);
            // "unknown" symbols: the target's export table is incomplete, so a failed lookup proves nothing
            depgraph::ExportIndex idx;
            const PeFile* tpe = nullptr;
            if (e && e->validated && e->unknownCount > 0 && e->to >= 0 &&
                static_cast<size_t>(e->to) < g->ModuleCount()) {
                tpe = g->Module(e->to).pe.get();
                if (tpe)
                    idx.Build(tpe->Exports(), tpe->OrdinalBase(), tpe->NumberOfExportFunctions(),
                              tpe->ExportsComplete());
            }
            for (size_t i = 0; i < im.funcs.size(); ++i) {
                const PeImportFunc& f = im.funcs[i];
                Row r;
                r.raw = NarrowToWide(depgraph::SymbolText(f));
                r.mod = modName;
                r.delay = im.delayLoad;
                if (f.byOrdinal) {
                    r.ord = util::Format(L"%u (N/A)", static_cast<unsigned>(f.ordinal));
                    r.ordKey = f.ordinal;
                } else {
                    r.ord = util::Format(L"N/A (%u)", static_cast<unsigned>(f.hint));
                    r.ordKey = f.hint;
                }
                if (e) {
                    const DWORD di = static_cast<DWORD>(i);
                    if (std::binary_search(e->missing.begin(), e->missing.end(), di)) {
                        r.mark = kMissing;
                    } else {
                        for (const auto& fw : e->forwards)
                            if (fw.first == di) {
                                r.fwd = NarrowToWide(fw.second);
                                break;
                            }
                        if (tpe && depgraph::LookupSymbol(idx, tpe->Exports(), f, nullptr) < 0)
                            r.mark = kUnknown;
                    }
                }
                m_rows.push_back(std::move(r));
            }
        }
    } else {
        const std::vector<PeExport>& exps = pe.Exports();
        m_incomplete = !pe.ExportsComplete();
        m_rows.reserve(exps.size());
        for (const PeExport& x : exps) {
            Row r;
            if (x.name.empty())
                r.raw = util::Format(L"#%u", static_cast<unsigned>(x.ordinal));
            else
                r.raw = NarrowToWide(x.name);
            if (x.nameIndex != 0xFFFF && !x.name.empty())
                r.ord = util::Format(L"%u (%u)", static_cast<unsigned>(x.ordinal), static_cast<unsigned>(x.nameIndex));
            else
                r.ord = util::Format(L"%u (N/A)", static_cast<unsigned>(x.ordinal));
            r.ordKey = x.ordinal;
            if (x.isForwarder) {
                r.mark = kForwarder;
                r.fwd = NarrowToWide(x.forwarder);
            } else {
                r.va = util::Format(L"0x%08X", static_cast<unsigned>(x.rva));
                r.vaKey = x.rva;
            }
            m_rows.push_back(std::move(r));
        }
    }
    return true;
}

// func / lower-case keys from the stored data and the Undecorate setting
void SymbolList::RefreshNames()
{
    m_undecorate = Settings::Get().undecorate;
    for (Row& r : m_rows) {
        if (m_undecorate && !r.raw.empty() && r.raw[0] == L'?')
            r.func = undecorate::Name(r.raw);
        else
            r.func = r.raw;
        r.lfunc = Lower(r.func);
        r.lraw = (r.func == r.raw) ? r.lfunc : Lower(r.raw);
        r.lmod = Lower(r.mod);
        r.lfwd = Lower(r.fwd);
    }
}

const std::wstring& SymbolList::CellText(const Row& r, int col) const
{
    static const std::wstring kEmpty, kBang(L"!"), kQuestion(L"?"), kF(L"F"), kYes(L"Yes");
    switch (col) {
    case kColMark:     return r.mark == kMissing ? kBang : r.mark == kUnknown ? kQuestion : r.mark == kForwarder ? kF : kEmpty;
    case kColOrdinal:  return r.ord;
    case kColFunction: return r.func;
    case kColModule:   return r.mod;
    case kColDelay:    return r.delay ? kYes : kEmpty;
    case kColVa:       return r.va;
    case kColFwd:      return r.fwd;
    }
    return kEmpty;
}

std::wstring SymbolList::NoteFor(const Row& r) const
{
    const std::wstring target = r.mod.empty() ? std::wstring(L"the target module") : r.mod;
    if (r.mark == kMissing)
        return L"Not exported by " + target;
    if (r.mark == kUnknown)
        return L"Cannot be verified: the export table of " + target + L" could not be read completely";
    if (!r.fwd.empty())
        return L"Forwarded to " + r.fwd;
    if (r.mark == kForwarder)
        return L"Forwarder (target string unreadable)";
    return std::wstring();
}

// ------------------------------------------------------------------------------------------ filter / sort

void SymbolList::Rebuild(bool keepSelection, bool toTop)
{
    if (!m_ctrl.m_hWnd)
        return;
    std::vector<int> selIds;
    int focusId = -1;
    if (keepSelection) {
        const int fpos = m_ctrl.GetNextItem(-1, LVNI_FOCUSED);
        if (fpos >= 0 && static_cast<size_t>(fpos) < m_view.size())
            focusId = m_view[static_cast<size_t>(fpos)];
        int pos = -1;
        while ((pos = m_ctrl.GetNextItem(pos, LVNI_SELECTED)) != -1)
            if (static_cast<size_t>(pos) < m_view.size())
                selIds.push_back(m_view[static_cast<size_t>(pos)]);
        std::sort(selIds.begin(), selIds.end());
    }

    m_view.clear();
    m_view.reserve(m_rows.size());
    for (size_t i = 0; i < m_rows.size(); ++i) {
        if (m_filterLower.empty() || m_rows[i].lfunc.find(m_filterLower) != std::wstring::npos ||
            m_rows[i].lraw.find(m_filterLower) != std::wstring::npos)
            m_view.push_back(static_cast<int>(i));
    }
    const int sortId = ColumnId(m_sortCol);
    if (sortId >= 0) {
        const bool asc = m_sortAsc;
        std::sort(m_view.begin(), m_view.end(), [&](int a, int b) {
            const Row& ra = m_rows[static_cast<size_t>(a)];
            const Row& rb = m_rows[static_cast<size_t>(b)];
            int c = 0;
            switch (sortId) {
            case kColMark:     c = static_cast<int>(ra.mark) - static_cast<int>(rb.mark); break;
            case kColOrdinal:  c = CmpU(ra.ordKey, rb.ordKey); break;
            case kColFunction: c = ra.lfunc.compare(rb.lfunc); break;
            case kColModule:   c = ra.lmod.compare(rb.lmod); break;
            case kColDelay:    c = static_cast<int>(ra.delay) - static_cast<int>(rb.delay); break;
            case kColVa:       c = CmpU(ra.vaKey, rb.vaKey); break;
            case kColFwd:      c = ra.lfwd.compare(rb.lfwd); break;
            }
            if (c == 0)
                return a < b;   // stable: natural (file) order
            return asc ? c < 0 : c > 0;
        });
    }

    m_ctrl.SetRedraw(FALSE);
    m_ctrl.SetItemState(-1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    m_ctrl.SetItemCountEx(static_cast<int>(m_view.size()), LVSICF_NOINVALIDATEALL | LVSICF_NOSCROLL);
    int firstSel = -1, focusPos = -1;
    if (!selIds.empty() || focusId >= 0) {
        for (size_t pos = 0; pos < m_view.size(); ++pos) {
            const bool sel = std::binary_search(selIds.begin(), selIds.end(), m_view[pos]);
            const bool foc = m_view[pos] == focusId;
            if (!sel && !foc)
                continue;
            m_ctrl.SetItemState(static_cast<int>(pos), (sel ? LVIS_SELECTED : 0) | (foc ? LVIS_FOCUSED : 0),
                                LVIS_SELECTED | LVIS_FOCUSED);
            if (sel && firstSel < 0)
                firstSel = static_cast<int>(pos);
            if (foc)
                focusPos = static_cast<int>(pos);
        }
    }
    // Selection mark (shift-click / shift-arrow anchor) follows the restored rows (A2); the stale position
    // from before the sort / filter would extend a range from the wrong row.
    // Always set (-1 = none is a valid value, B1): LVM_SETITEMCOUNT keeps a stale mark that is still below the new
    // count, so with nothing restored (another module, a filter that hides the kept row, a sort without selection)
    // Shift+click would extend from the old position.
    const int mark = focusPos >= 0 ? focusPos : firstSel;
    m_ctrl.SetSelectionMark(mark);
    if (toTop && !m_view.empty())
        m_ctrl.EnsureVisible(0, FALSE);
    else if (focusPos >= 0 && (firstSel < 0 || m_ctrl.GetItemState(focusPos, LVIS_SELECTED)))
        m_ctrl.EnsureVisible(focusPos, FALSE);    // the focused row (selected or not) stays in view
    else if (firstSel >= 0)
        m_ctrl.EnsureVisible(firstSel, FALSE);
    m_ctrl.SetRedraw(TRUE);
    m_ctrl.Invalidate();
    UpdateSortArrow();
    UpdateSummary();
}

void SymbolList::UpdateSortArrow()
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

void SymbolList::UpdateSummary()
{
    std::wstring t;
    if (m_noPe) {
        t = L"No symbol data (module not analysed)";
    } else if (!m_module.empty()) {
        int missing = 0, unknown = 0, fwd = 0;
        for (const Row& r : m_rows) {
            if (r.mark == kMissing) ++missing;
            else if (r.mark == kUnknown) ++unknown;
            else if (r.mark == kForwarder) ++fwd;
        }
        const wchar_t* what = m_mode == Imports ? L"imports" : L"exports";
        t = util::Format(L"%d of %d %s", static_cast<int>(m_view.size()), static_cast<int>(m_rows.size()), what);
        if (missing)
            t += util::Format(L", %d missing", missing);
        if (unknown)
            t += util::Format(L", %d unverified", unknown);
        if (fwd)
            t += util::Format(L", %d forwarders", fwd);
        if (m_incomplete)
            t += L", table incomplete";
    }
    if (m_summary.m_hWnd)
        m_summary.SetWindowText(t.c_str());
}

void SymbolList::SetFilter(const std::wstring& text)
{
    if (m_edit.m_hWnd)
        m_edit.SetWindowText(text.c_str());   // EN_CHANGE -> OnFilterChanged (only sent when the text changed)
    if (text != m_filter) {
        m_filter = text;
        m_filterLower = Lower(text);
        Rebuild(true, false);
    }
}

LRESULT SymbolList::OnFilterChanged(WORD, WORD, HWND, BOOL&)
{
    const int len = m_edit.GetWindowTextLength();
    std::wstring text(len > 0 ? static_cast<size_t>(len) + 1 : 1, L'\0');
    const int n = len > 0 ? m_edit.GetWindowText(&text[0], len + 1) : 0;
    text.resize(n > 0 ? static_cast<size_t>(n) : 0);
    if (text == m_filter)
        return 0;
    m_filter = text;
    m_filterLower = Lower(text);
    Rebuild(true, false);
    return 0;
}

void SymbolList::OnSettingsChanged()
{
    if (Settings::Get().undecorate != m_undecorate && !m_rows.empty()) {
        RefreshNames();
        Rebuild(true, false);
    } else {
        m_undecorate = Settings::Get().undecorate;
        if (m_ctrl.m_hWnd)
            m_ctrl.Invalidate();
    }
}

// ------------------------------------------------------------------------------------------ notifications

LRESULT SymbolList::OnGetDispInfo(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    NMLVDISPINFOW* di = reinterpret_cast<NMLVDISPINFOW*>(pnmh);
    if ((di->item.mask & LVIF_TEXT) && di->item.iItem >= 0 && static_cast<size_t>(di->item.iItem) < m_view.size()) {
        const Row& r = m_rows[static_cast<size_t>(m_view[static_cast<size_t>(di->item.iItem)])];
        const std::wstring& t = CellText(r, ColumnId(di->item.iSubItem));
        // The control reads the text right away; the rows are not touched until the next Rebuild.
        di->item.pszText = const_cast<LPWSTR>(t.c_str());
    }
    return 0;
}

LRESULT SymbolList::OnFindItem(int, LPNMHDR pnmh, BOOL& bHandled)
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
        const Row& r = m_rows[static_cast<size_t>(m_view[static_cast<size_t>(pos)])];
        if (r.lfunc.compare(0, key.size(), key) == 0)
            return pos;
    }
    return -1;
}

LRESULT SymbolList::OnColumnClick(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    NMLISTVIEW* lv = reinterpret_cast<NMLISTVIEW*>(pnmh);
    if (lv->iSubItem == m_sortCol) {
        m_sortAsc = !m_sortAsc;
    } else {
        m_sortCol = lv->iSubItem;
        m_sortAsc = true;
    }
    Rebuild(true, false);
    return 0;
}

LRESULT SymbolList::OnKeyDown(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    NMLVKEYDOWN* kd = reinterpret_cast<NMLVKEYDOWN*>(pnmh);
    const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (ctrl && (kd->wVKey == 'C' || kd->wVKey == VK_INSERT))
        CopyToClipboard(SelectedText(false));
    else if (ctrl && kd->wVKey == 'A')
        m_ctrl.SetItemState(-1, LVIS_SELECTED, LVIS_SELECTED);
    return 0;
}

LRESULT SymbolList::OnGetInfoTip(int, LPNMHDR pnmh, BOOL& bHandled)
{
    if (pnmh->hwndFrom != m_ctrl.m_hWnd) {
        bHandled = FALSE;
        return 0;
    }
    NMLVGETINFOTIPW* tip = reinterpret_cast<NMLVGETINFOTIPW*>(pnmh);
    if (tip->iItem >= 0 && static_cast<size_t>(tip->iItem) < m_view.size() && tip->pszText && tip->cchTextMax > 0) {
        const Row& r = m_rows[static_cast<size_t>(m_view[static_cast<size_t>(tip->iItem)])];
        const std::wstring note = NoteFor(r);
        if (!note.empty())
            ::wcsncpy_s(tip->pszText, static_cast<size_t>(tip->cchTextMax), note.c_str(), _TRUNCATE);
    }
    return 0;
}

LRESULT SymbolList::OnCustomDraw(int, LPNMHDR pnmh, BOOL& bHandled)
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
        const size_t pos = static_cast<size_t>(cd->nmcd.dwItemSpec);
        if (pos < m_view.size()) {
            const Mark m = m_rows[static_cast<size_t>(m_view[pos])].mark;
            if (m == kMissing)
                cd->clrText = kMissingColor;
            else if (m == kUnknown)
                cd->clrText = ::GetSysColor(COLOR_GRAYTEXT);
        }
        return CDRF_DODEFAULT;
    }
    }
    return CDRF_DODEFAULT;
}

// ------------------------------------------------------------------------------------------ copy / menu

std::wstring SymbolList::SelectedText(bool functionOnly)
{
    std::vector<int> order(m_cols.size());
    for (size_t i = 0; i < order.size(); ++i)
        order[i] = static_cast<int>(i);
    if (!functionOnly && !order.empty())
        m_ctrl.GetColumnOrderArray(static_cast<int>(order.size()), order.data());

    std::wstring out;
    bool firstRow = true;
    int pos = -1;
    while ((pos = m_ctrl.GetNextItem(pos, LVNI_SELECTED)) != -1) {
        if (static_cast<size_t>(pos) >= m_view.size())
            break;
        const Row& r = m_rows[static_cast<size_t>(m_view[static_cast<size_t>(pos)])];
        if (!firstRow)
            out += L"\r\n";
        firstRow = false;
        if (functionOnly) {
            out += r.func;
            continue;
        }
        bool first = true;
        for (int idx : order) {
            const int id = ColumnId(idx);
            if (id == kColMark)
                continue;
            if (!first)
                out += L'\t';
            first = false;
            out += CellText(r, id);
        }
    }
    return out;
}

void SymbolList::CopyToClipboard(const std::wstring& text) const
{
    ui::CopyTextToClipboard(m_hWnd, text);   // shared helper (Clipboard.h): retries a busy clipboard briefly
}

LRESULT SymbolList::OnCmdCopy(WORD, WORD, HWND, BOOL&)
{
    CopyToClipboard(SelectedText(false));
    return 0;
}

LRESULT SymbolList::OnCmdCopyFunction(WORD, WORD, HWND, BOOL&)
{
    CopyToClipboard(SelectedText(true));
    return 0;
}

LRESULT SymbolList::OnCmdSelectAll(WORD, WORD, HWND, BOOL&)
{
    m_ctrl.SetItemState(-1, LVIS_SELECTED, LVIS_SELECTED);
    return 0;
}

LRESULT SymbolList::OnContextMenu(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    const HWND src = reinterpret_cast<HWND>(wParam);
    if (src != m_ctrl.m_hWnd && src != m_hWnd) {
        bHandled = FALSE;   // the filter box keeps its own menu
        return 0;
    }
    POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    if (pt.x == -1 && pt.y == -1) {
        // keyboard (Shift+F10 / menu key): at the focused row
        const int fi = m_ctrl.GetNextItem(-1, LVNI_FOCUSED);
        RECT rc = {};
        if (fi >= 0)
            m_ctrl.EnsureVisible(fi, FALSE);   // scroll first, so the rect below is the on-screen one
        if (fi >= 0 && m_ctrl.GetItemRect(fi, &rc, LVIR_LABEL)) {
            RECT cr = {};
            ::GetClientRect(m_ctrl.m_hWnd, &cr);
            RECT hr = {};
            WTL::CHeaderCtrl hdr = m_ctrl.GetHeader();
            if (hdr.m_hWnd && ::GetWindowRect(hdr.m_hWnd, &hr))
                cr.top = (std::min)(cr.top + (hr.bottom - hr.top), cr.bottom);   // rows start below the header
            pt.x = (std::max)(cr.left, (std::min)(rc.left + 8, cr.right - 1));
            pt.y = (std::max)(cr.top, (std::min)(rc.bottom, cr.bottom - 1));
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
    HMENU hRoot = ::LoadMenuW(ATL::_AtlBaseModule.GetResourceInstance(), MAKEINTRESOURCEW(IDR_LIST_CONTEXT));
    if (hRoot) {
        HMENU hSub = ::GetSubMenu(hRoot, 0);
        if (hSub) {
            const UINT sel = m_ctrl.GetSelectedCount();
            const UINT flags = sel ? MF_ENABLED : (MF_GRAYED | MF_DISABLED);
            ::EnableMenuItem(hSub, IDM_LIST_COPY, MF_BYCOMMAND | flags);
            ::EnableMenuItem(hSub, IDM_LIST_COPY_FUNCTION, MF_BYCOMMAND | flags);
            ::EnableMenuItem(hSub, IDM_LIST_SELECT_ALL,
                MF_BYCOMMAND | (m_view.empty() ? (MF_GRAYED | MF_DISABLED) : MF_ENABLED));
            ::TrackPopupMenu(hSub, TPM_LEFTALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, m_hWnd, nullptr);
        }
        ::DestroyMenu(hRoot);
    }
    bHandled = TRUE;
    return 0;
}

// ------------------------------------------------------------------------------------------ debug test hooks

#ifdef _DEBUG
// WM_APP+0x41 (GUI regression tests). wParam = operation:
//   1: sort by column lParam (ascending) + forced repaint; returns the elapsed microseconds
//   2: EnsureVisible(lParam) + forced repaint; returns the elapsed microseconds
//   3: total row count (unfiltered)
//   4: mark of the row shown at position lParam (0 ok, 1 missing, 2 unknown, 3 forwarder), -1 out of range
//   5: 1 when the displayed name at position lParam differs from the raw name (undecorated), 0 if equal, -1 out of range
//   6: BuildRows count; 7: SetModule(m_module) again; 8: sort column lParam keeping the selection;
//   9: select + focus + EnsureVisible row lParam; 10: length of the Debug-only marker literal
//  11: length of the stored filter text (m_filter), to check long filters are not cut
//  12: undecoration boundary probe: undecorate "?" + lParam x 'a' + "@@YAXXZ" (true undecorated length lParam + 19)
//      twice (2nd from the cache). Returns the length when both results are the complete expected name, -1 when
//      both are the raw name (rejected), -2 when a result is neither (e.g. cut off), -3 when the two differ,
//      -4 bad lParam, -5 when the 1st call left the cache empty, -6 when undecorate::CacheSize() changed across the
//      2nd call (= it was not a cache hit).
LRESULT SymbolList::OnTestHook(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    bHandled = TRUE;
    LARGE_INTEGER f, a, b;
    ::QueryPerformanceFrequency(&f);
    switch (wParam) {
    case 1:
    case 2: {
        ::QueryPerformanceCounter(&a);
        if (wParam == 1) {
            m_sortCol = static_cast<int>(lParam);
            m_sortAsc = true;
            Rebuild(false, true);
        } else {
            m_ctrl.EnsureVisible(static_cast<int>(lParam), FALSE);
        }
        m_ctrl.RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        ::QueryPerformanceCounter(&b);
        return static_cast<LRESULT>((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
    }
    case 3:
        return static_cast<LRESULT>(m_rows.size());
    case 4:
        return (lParam >= 0 && static_cast<size_t>(lParam) < m_view.size())
            ? static_cast<LRESULT>(m_rows[static_cast<size_t>(m_view[static_cast<size_t>(lParam)])].mark) : -1;
    case 6:     // BuildRows count (same-module guard)
        return static_cast<LRESULT>(m_buildCount);
    case 7:     // SetModule(current module) again: what T10's posted root selection does
        SetModule(std::wstring(m_module));
        return static_cast<LRESULT>(m_buildCount);
    case 8:     // sort by column lParam ascending, KEEPING the selection / focus (like a header click)
        m_sortCol = static_cast<int>(lParam);
        m_sortAsc = true;
        Rebuild(true, false);
        return 0;
    case 9:     // select + focus displayed row lParam (only that one), scrolled into view
        if (lParam < 0 || static_cast<size_t>(lParam) >= m_view.size())
            return -1;
        m_ctrl.SetItemState(-1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        m_ctrl.SetItemState(static_cast<int>(lParam), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        m_ctrl.EnsureVisible(static_cast<int>(lParam), FALSE);
        return 0;
    case 10: {  // length of the marker literal that only the Debug exe contains (test positive control)
        static const wchar_t kHookMarker[] = L"DW32_SYMLIST_HOOK_MARKER_9F3A";
        return static_cast<LRESULT>(::lstrlenW(kHookMarker));
    }
    case 11:
        return static_cast<LRESULT>(m_filter.size());
    case 12: {
        if (lParam <= 0 || lParam > 200000)
            return -4;
        const size_t n = static_cast<size_t>(lParam);
        const std::string raw = "?" + std::string(n, 'a') + "@@YAXXZ";
        const std::wstring expect = L"void __cdecl " + std::wstring(n, L'a') + L"(void)";
        const std::wstring rawW(raw.begin(), raw.end());
        std::wstring r1, r2;
        const bool c1 = undecorate::TryUndecorate(raw, &r1);
        const size_t n1 = undecorate::CacheSize();
        const bool c2 = undecorate::TryUndecorate(raw, &r2);   // must be served by the cache
        const size_t n2 = undecorate::CacheSize();
        if (c1 != c2 || r1 != r2)
            return -3;
        if (n1 == 0)
            return -5;   // the 1st result (also a truncated -> raw name one) was not cached
        if (n2 != n1)
            return -6;   // a miss would have added an entry (or flushed the cache): the 2nd call was not a hit
        if (c1 && r1 == expect)
            return static_cast<LRESULT>(r1.size());
        if (!c1 && r1 == rawW)
            return -1;
        return -2;
    }
    case 5:
        if (lParam >= 0 && static_cast<size_t>(lParam) < m_view.size()) {
            const Row& r = m_rows[static_cast<size_t>(m_view[static_cast<size_t>(lParam)])];
            return r.func != r.raw ? 1 : 0;
        }
        return -1;
    }
    return 0;
}
#endif
