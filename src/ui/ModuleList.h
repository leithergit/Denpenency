// ModuleList.h - the module list pane (T12), the bottom pane of the main frame.
//
// One row per unique module of the analysed graph (DepGraph::ModuleCount(): the same number as
// the command-line test tool's -chain output), including missing / wrong-machine / API-set placeholder rows.
// Columns: Module, Path, Cpu, Type (EXE/DLL/.NET), File size, Image base, Virtual size, Entry point, Subsystem,
//          Checksum, Link timestamp, Resolved by. Numeric columns show the same text as the command-line test tool's -headers output.
// Data: copied into pane-owned rows when the document becomes ready (PeInfo already parsed by the analysis; no PE
//       file is read on the UI thread). No DepGraph / DepModule / PeFile pointer is kept: the graph pointer is only
//       remembered as an identity to skip a redundant rebuild, never dereferenced. Closing / Closed clear the list.
// The list is a virtual (LVS_OWNERDATA) ListView: 'm_rows' holds the data, 'm_view' the sorted index array.
// Header click sorts (numeric columns numerically, text case-insensitively); the same column again reverses.
// Selecting a row calls IFrameHost::OnModuleSelected(key, ModuleList); double-click / Enter calls
// IFrameHost::RequestSelectInTree(key) (the list never touches the tree directly).
// Missing modules are red, wrong-machine / unparsable ones dark orange. Ctrl+C copies the selected rows, Ctrl+A
// selects all; the context menu has Copy, Select All, Copy Path, Copy Library, Open Containing Folder, Open with PE
// Viewer, Analyze This Module and Properties. Copy Library (T20) copies the files of every selected row that has one.
// Debug builds only: WM_APP + 0x42 (test hooks for the GUI regression tests; compiled out of Release).
#pragma once
#include "PaneBase.h"
#include "Document.h"
#include "resource.h"
#include <string>
#include <vector>

class ModuleList : public PaneImpl<ModuleList, WTL::CListViewCtrl,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN |
        LVS_REPORT | LVS_SHOWSELALWAYS | LVS_OWNERDATA,
        WS_EX_CLIENTEDGE>
{
public:
    typedef PaneImpl<ModuleList, WTL::CListViewCtrl,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN |
        LVS_REPORT | LVS_SHOWSELALWAYS | LVS_OWNERDATA,
        WS_EX_CLIENTEDGE> PaneBase;

    DECLARE_WND_CLASS_EX(L"DW32.ModuleList", CS_HREDRAW | CS_VREDRAW, COLOR_WINDOW)

    // ---- hooks the frame calls (FrameHost.h) ----
    void OnCtrlCreated();                                       // columns, extended styles
    void ApplyFont(HFONT hFont);
    void OnSettingsChanged();
    void OnDpiChanged(UINT dpi);
    void OnDocumentChanged(DocChange phase, Document* doc);     // Closing / Closed: clear; Ready: (re)build
    void SetDocument(Document* doc);                            // nullptr: clear; else rebuild from doc->Graph()

    // ---- API ----
    int RowCount() const { return static_cast<int>(m_view.size()); }

    // ---- message map ----
    BEGIN_MSG_MAP(ModuleList)
        MESSAGE_HANDLER(WM_CONTEXTMENU, OnContextMenu)
#ifdef _DEBUG
        MESSAGE_HANDLER(WM_APP + 0x42, OnTestHook)
#endif
        COMMAND_ID_HANDLER(IDM_LIST_COPY, OnCmdCopy)
        COMMAND_ID_HANDLER(IDM_LIST_SELECT_ALL, OnCmdSelectAll)
        COMMAND_ID_HANDLER(IDM_TREE_COPY_PATH, OnCmdCopyPath)
        COMMAND_ID_HANDLER(IDM_LIST_COPY_LIBRARY, OnCmdCopyLibrary)
        COMMAND_ID_HANDLER(IDM_TREE_OPEN_FOLDER, OnCmdOpenFolder)
        COMMAND_ID_HANDLER(IDM_TREE_OPEN_PEVIEWER, OnCmdOpenViewer)
        COMMAND_ID_HANDLER(IDM_TREE_ANALYZE_MODULE, OnCmdAnalyze)
        COMMAND_ID_HANDLER(IDM_TREE_PROPERTIES, OnCmdProperties)
        NOTIFY_CODE_HANDLER(LVN_GETDISPINFOW, OnGetDispInfo)
        NOTIFY_CODE_HANDLER(LVN_ODFINDITEMW, OnFindItem)
        NOTIFY_CODE_HANDLER(LVN_COLUMNCLICK, OnColumnClick)
        NOTIFY_CODE_HANDLER(LVN_KEYDOWN, OnKeyDown)
        NOTIFY_CODE_HANDLER(LVN_ITEMCHANGED, OnItemChanged)
        NOTIFY_CODE_HANDLER(LVN_ODSTATECHANGED, OnStateChanged)
        NOTIFY_CODE_HANDLER(NM_DBLCLK, OnDblClk)
        NOTIFY_CODE_HANDLER(NM_CUSTOMDRAW, OnCustomDraw)
        CHAIN_MSG_MAP(PaneBase)
    END_MSG_MAP()

    LRESULT OnContextMenu(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnCmdCopy(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdSelectAll(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdCopyPath(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdCopyLibrary(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdOpenFolder(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdOpenViewer(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdAnalyze(WORD, WORD, HWND, BOOL&);
    LRESULT OnCmdProperties(WORD, WORD, HWND, BOOL&);
    LRESULT OnGetDispInfo(int, LPNMHDR, BOOL&);
    LRESULT OnFindItem(int, LPNMHDR, BOOL&);
    LRESULT OnColumnClick(int, LPNMHDR, BOOL&);
    LRESULT OnKeyDown(int, LPNMHDR, BOOL&);
    LRESULT OnItemChanged(int, LPNMHDR, BOOL&);
    LRESULT OnStateChanged(int, LPNMHDR, BOOL&);
    LRESULT OnDblClk(int, LPNMHDR, BOOL&);
    LRESULT OnCustomDraw(int, LPNMHDR, BOOL&);
#ifdef _DEBUG
    LRESULT OnTestHook(UINT, WPARAM, LPARAM, BOOL&);
#endif

private:
    enum Col {
        kColModule, kColPath, kColCpu, kColType, kColSize, kColBase, kColVSize, kColEntry, kColSubsystem,
        kColChecksum, kColTimestamp, kColResolved, kColCount
    };
    enum State : unsigned char { kNormal = 0, kMissing = 1, kProblem = 2 };   // kProblem: wrong machine / unparsable

    struct Row {
        std::wstring key;                    // DepModule::key (module identity for the frame)
        std::wstring path;                   // full path, empty for missing modules (also for the actions)
        std::wstring cell[kColCount];        // displayed text
        std::wstring lk[kColCount];          // lower-case sort keys of the text columns
        ULONGLONG num[kColCount] = {};       // numeric sort keys
        unsigned hasNum = 0;                 // bit per column: num[] valid (blank cells sort first when ascending, last when descending)
        State state = kNormal;
    };

    void BuildRows(const DepGraph* g);       // fills m_rows from the graph (copies everything)
    void Rebuild(bool keepSelection, bool toTop);   // sort -> m_view, refresh the control
    void ClearData();
    void SetupColumns();
    void UpdateSortArrow();
    void SortByColumn(int col);              // header click semantics
    static bool IsNumericCol(int col);       // File size .. Entry point, Checksum, Link timestamp
    void ReportSingleSelection();            // exactly one row selected: tell the frame (once per key)
    const std::wstring& CellText(const Row& r, int col) const;
    const Row* RowAt(int pos) const;         // by displayed position, nullptr when out of range
    int ActionPos() const;                   // row Enter / the context menu act on: focused row if selected, else first selected, else -1
    const Row* SelectedRow() const;          // RowAt(ActionPos())
    void ActivateRow(int pos);               // double-click / Enter: RequestSelectInTree
    std::wstring SelectedText();
    void CopyToClipboard(const std::wstring& text) const;
    HWND OwnerWindow() const;

    const void* m_graphId = nullptr;         // identity of the graph the rows were built from (never dereferenced)
    std::vector<Row> m_rows;                 // one per module, index = module id
    std::vector<int> m_view;                 // row indices in display order
    int  m_sortCol = -1;                     // -1 = natural (graph) order
    bool m_sortAsc = true;
    bool m_updating = false;                 // Rebuild in progress: selection changes are not reported
    std::wstring m_lastReported;             // key last sent to OnModuleSelected while single-selected (dedupe)
    UINT m_dpi = 96;
    HFONT m_font = nullptr;
#ifdef _DEBUG
    long long m_fillUs = 0;                  // last BuildRows + Rebuild time (microseconds)
#endif
};
