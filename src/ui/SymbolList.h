// SymbolList.h - the import / export symbol panes (T11), two instances in the frame's right splitter.
//
// Imports: the functions the SELECTED module imports (all its import descriptors, static and delay-load; the
//          Module column names the imported DLL). Exports: the selected module's export table.
// Data: copied into pane-owned arrays by SetModule() (no DepGraph / PeFile pointer is kept: the panes stay
//       valid across kDocClosing). The list is a virtual (LVS_OWNERDATA) ListView: 'm_rows' holds the data,
//       'm_view' is the sorted + filtered index array the control displays.
// Colours: a symbol the target DLL does not export is red; a symbol that could not be validated (the target's
//          export table is incomplete) is grey, with a tooltip note. Exports that are forwarders are normal.
// Header strip above the list: a filter edit box (case-insensitive substring of the function name, live) and a
//          summary label ("N of M symbols, K missing[, U unknown]").
// Keys: Ctrl+C copies the selected rows (tab separated, no marker column), Ctrl+A selects all; the context menu
//          (IDR_LIST_CONTEXT) has the same commands.
// C++ names are undecorated through core\Undecorate (system dbghelp, loaded at run time) while
//          Settings::Get().undecorate is on; OnSettingsChanged() re-renders without a re-analysis.
// Debug builds only: WM_APP_SYMLIST_TEST (test hooks for the GUI regression tests; compiled out of Release).
#pragma once
#include "PaneBase.h"
#include "resource.h"
#include <string>
#include <vector>

class SymbolList : public PaneImpl<SymbolList, WTL::CListViewCtrl,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN |
        LVS_REPORT | LVS_SHOWSELALWAYS | LVS_OWNERDATA,
        WS_EX_CLIENTEDGE>
{
public:
    typedef PaneImpl<SymbolList, WTL::CListViewCtrl,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN |
        LVS_REPORT | LVS_SHOWSELALWAYS | LVS_OWNERDATA,
        WS_EX_CLIENTEDGE> PaneBase;

    DECLARE_WND_CLASS_EX(L"DW32.SymbolList", CS_HREDRAW | CS_VREDRAW, COLOR_WINDOW)

    enum Mode { Imports, Exports };

    HWND Create(HWND hParent, Mode mode, UINT nID = 0)
    {
        m_mode = mode;
        return PaneBase::Create(hParent, nID);
    }

    Mode GetMode() const { return m_mode; }

    // ---- hooks the frame calls (FrameHost.h) ----
    void OnCtrlCreated();                              // columns, extended styles, filter box, summary label
    void ApplyFont(HFONT hFont);
    void OnSettingsChanged();                          // Undecorate on/off: re-render, no re-analysis
    void OnDpiChanged(UINT dpi);
    void OnDocumentChanged(DocChange phase, Document* doc);   // Closing/Closed: clear; Ready: root module

    // ---- API ----
    // module = DepModule::key / path / base name (Document::FindModule), "" = clear.
    void SetModule(const std::wstring& moduleName);
    void SetFilter(const std::wstring& text);          // also puts the text in the filter box
    int  VisibleCount() const { return static_cast<int>(m_view.size()); }
    int  TotalCount() const { return static_cast<int>(m_rows.size()); }

    // ---- message map ----
    BEGIN_MSG_MAP(SymbolList)
        MESSAGE_HANDLER(WM_SIZE, OnSize)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBkgnd)
        MESSAGE_HANDLER(WM_CONTEXTMENU, OnContextMenu)
#ifdef _DEBUG
        MESSAGE_HANDLER(WM_APP + 0x41, OnTestHook)
#endif
        COMMAND_HANDLER(kIdFilter, EN_CHANGE, OnFilterChanged)
        COMMAND_ID_HANDLER(IDM_LIST_COPY, OnCmdCopy)
        COMMAND_ID_HANDLER(IDM_LIST_COPY_FUNCTION, OnCmdCopyFunction)
        COMMAND_ID_HANDLER(IDM_LIST_SELECT_ALL, OnCmdSelectAll)
        NOTIFY_CODE_HANDLER(LVN_GETDISPINFOW, OnGetDispInfo)
        NOTIFY_CODE_HANDLER(LVN_ODFINDITEMW, OnFindItem)
        NOTIFY_CODE_HANDLER(LVN_COLUMNCLICK, OnColumnClick)
        NOTIFY_CODE_HANDLER(LVN_KEYDOWN, OnKeyDown)
        NOTIFY_CODE_HANDLER(LVN_GETINFOTIPW, OnGetInfoTip)
        NOTIFY_CODE_HANDLER(NM_CUSTOMDRAW, OnCustomDraw)
        CHAIN_MSG_MAP(PaneBase)
    END_MSG_MAP()

    LRESULT OnSize(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnContextMenu(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnFilterChanged(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdCopy(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdCopyFunction(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdSelectAll(WORD, WORD, HWND, BOOL&);
    LRESULT OnGetDispInfo(int, LPNMHDR, BOOL&);
    LRESULT OnFindItem(int, LPNMHDR, BOOL&);
    LRESULT OnColumnClick(int, LPNMHDR, BOOL&);
    LRESULT OnKeyDown(int, LPNMHDR, BOOL&);
    LRESULT OnGetInfoTip(int, LPNMHDR, BOOL&);
    LRESULT OnCustomDraw(int, LPNMHDR, BOOL&);
#ifdef _DEBUG
    LRESULT OnTestHook(UINT, WPARAM, LPARAM, BOOL&);
#endif

private:
    enum { kIdFilter = 2, kIdSummary = 3 };
    enum Col { kColMark, kColOrdinal, kColFunction, kColModule, kColDelay, kColVa, kColFwd };
    enum Mark : unsigned char { kOk = 0, kMissing = 1, kUnknown = 2, kForwarder = 3 };

    struct Row {
        std::wstring ord;        // "<ordinal> (<hint>)" / "N/A (<hint>)" / "<ordinal>"
        std::wstring func;       // shown name (undecorated when the setting is on), "#N" for ordinals
        std::wstring raw;        // name as stored in the file ("#N" for ordinals)
        std::wstring mod;        // imports: imported DLL name
        std::wstring va;         // exports: "0x%08X" (blank for forwarders)
        std::wstring fwd;        // forwarder string ("DLL.Func"), else blank
        std::wstring lfunc, lraw, lmod, lfwd;   // lower-case sort / filter keys
        DWORD ordKey = 0, vaKey = 0;
        Mark mark = kOk;
        bool delay = false;
    };

    bool BuildRows(const std::wstring& moduleName);     // fills m_rows (no undecoration yet); true = module found
    void RefreshNames();                                // func / lfunc from raw + the Undecorate setting
    void Rebuild(bool keepSelection, bool toTop);       // filter + sort -> m_view
    void UpdateSummary();
    void SetupColumns();
    void UpdateSortArrow();
    void Layout();
    const std::wstring& CellText(const Row& r, int col) const;
    int  ColumnId(int index) const { return index >= 0 && index < static_cast<int>(m_cols.size()) ? m_cols[index] : -1; }
    std::wstring SelectedText(bool functionOnly);
    void CopyToClipboard(const std::wstring& text) const;
    std::wstring NoteFor(const Row& r) const;
    void ClearData();

    Mode m_mode = Imports;
    std::wstring m_module;            // key requested by the last SetModule (not a model pointer)
    // Same-module guard (S2): the rows were built for (m_module, document generation, graph). BuildRows clears
    // both; SetModule arms them only at its very end (module found AND RefreshNames + Rebuild done), so a
    // SetModule before the graph exists, or one interrupted by an exception, never suppresses the next one.
    // Not model pointers that are dereferenced: the graph pointer is only compared.
    UINT m_builtGen = 0;
    const void* m_builtGraph = nullptr;
    unsigned m_buildCount = 0;        // BuildRows calls (debug test hook)
    std::wstring m_filter;            // as typed
    std::wstring m_filterLower;
    std::vector<Row> m_rows;
    std::vector<int> m_view;          // row ids in display order
    std::vector<int> m_cols;          // column index -> Col
    bool m_incomplete = false;        // the module's table could not be read completely
    bool m_noPe = false;              // the module is a placeholder / failed to parse
    int  m_sortCol = -1;              // column index, -1 = natural (file) order
    bool m_sortAsc = true;
    UINT m_dpi = 96;
    bool m_undecorate = false;
    HFONT m_font = nullptr;
    WTL::CEdit m_edit;
    WTL::CStatic m_summary;
};
