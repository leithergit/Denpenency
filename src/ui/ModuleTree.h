// ModuleTree.h - the dependency tree (left pane), T10. The pane owns a TreeView (m_ctrl) and handles its own
// notifications and context menu (see PaneBase.h / FrameHost.h).
//
// Model -> tree (C# Dependencies semantics):
//   * root = DepGraph::Root(); the children of a module are its outEdges of kind Static / Delay, in outEdges
//     order (= import table order, then the delay-import table). Forwarded edges are not shown.
//   * every module is shown with its full subtree at its shallowest occurrence (first in a breadth-first
//     walk over Static / Delay edges, like DepGraph's DepEdge::treeChild and C# Dependencies) - the
//     "primary" node. Other occurrences are "already seen" (gray icon); they can still be expanded on
//     demand. A node whose module already appears on its own ancestor chain is a cycle: cycle icon, never
//     expandable. A module is expandable when DepGraph walked its imports completely (ModuleFlag::Expanded)
//     and it has Static / Delay edges, so a partial graph (Document::IsIncomplete) shows truncated modules
//     as leaves.
//   * the TreeView items are created lazily (I_CHILDRENCALLBACK + LPSTR_TEXTCALLBACK): children are
//     inserted on the first TVN_ITEMEXPANDING. The text follows Settings::Get().fullPaths at paint time.
//   * Expand All works in time slices (WM_TIMER). It expands the primary nodes a breadth-first walk reaches and
//     stops at kMaxExpandNodes TreeView nodes / depth kMaxExpandDepth (status-bar message). Only primary nodes
//     are expanded automatically. T10c: the TreeView's redraw stays on (its SetRedraw(TRUE) re-measures every
//     shown item); window updates are suppressed per slice instead, and small subtrees are built below a
//     collapsed item and then shown by one TVE_EXPAND (at most kRevealBatch items), see BuildExpandOrder.
//     T10e: the tree stays hidden after a slice until the posted WM_TREE_SHOW, and it is repainted at most every
//     kProgressPaintMs while the job runs plus once at its end (see RunExpandSlice / OnTreeShow).
//     T10e fix1: between those repaints the screen may show an older picture of the (visible) tree (m_paintStale).
//     Every cancel path repaints it (FlushTreePaint), and a mouse click / key / wheel input that reaches the tree
//     while the picture is stale first repaints it synchronously (TreeSubclassProc); a click is then processed only
//     if the old picture showed the same item at that point (PaintSnapshot), otherwise it is swallowed.
//   * Collapse All (T10d) is synchronous: TVE_COLLAPSE on the expanded level-1 items only, then only the
//     TVIS_EXPANDED bit of the now hidden deeper items is cleared; same window-update suppression, no SetRedraw.
//
// Module identity for Host()->OnModuleSelected: DepModule::key.
#pragma once
#include "PaneBase.h"
#include "Document.h"
#include <string>
#include <vector>

constexpr DWORD kModuleTreeCtrlStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN |
    TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT | TVS_SHOWSELALWAYS | TVS_DISABLEDRAGDROP;

class ModuleTree : public PaneImpl<ModuleTree, WTL::CTreeViewCtrl, kModuleTreeCtrlStyle, WS_EX_CLIENTEDGE>
{
public:
    DECLARE_WND_CLASS_EX(L"DW32.ModuleTree", CS_HREDRAW | CS_VREDRAW, COLOR_WINDOW)
    typedef PaneImpl<ModuleTree, WTL::CTreeViewCtrl, kModuleTreeCtrlStyle, WS_EX_CLIENTEDGE> PaneBase;

    static constexpr int kMaxExpandNodes = 50000;   // Expand All stops before the tree exceeds this many nodes
    static constexpr int kMaxExpandDepth = 32;      // Expand All does not expand nodes at this depth (root = 0)
    static constexpr int kRevealBatch = 1000;       // Expand All: max items one TVE_EXPAND makes visible (T10c)
    static constexpr DWORD kProgressPaintMs = 1000; // Expand All (T10e): at most one repaint per interval while it runs
    static constexpr DWORD kFinalPaintGapMs = 500;  // Expand All (T10e): min. gap progress repaint -> final repaint

    // Rebuilds the tree for 'doc' (nullptr clears it). Does nothing when the same document / generation /
    // graph is already shown.
    void SetDocument(Document* doc);
    // Selects the primary (shallowest, fully expandable) occurrence of the module ('module' as accepted by Document::FindModule:
    // key, full path or name), creating lazily-built ancestors, and makes it visible. Fires
    // OnModuleSelected through TVN_SELCHANGED. false = unknown / not in the tree; this includes modules that
    // are reachable only through Forwarded edges (forwarded-export targets are not shown in the tree).
    bool SelectModule(const std::wstring& moduleName);
    // Both return true (handled). ExpandAll may finish asynchronously (time slices).
    bool ExpandAll();
    bool CollapseAll();

    // Searches module nodes in pre-order, starting after the current selection (or at the root when
    // fromStart / nothing selected), wrapping once. Match = case-insensitive substring of the base name,
    // or of the full path when matchPath. Each module's subtree is searched only at its primary occurrence
    // (already-seen and cycle nodes are matched themselves but not descended into), so the search is
    // O(modules). Materialises lazily-created nodes along the path, selects the hit (which fires
    // OnModuleSelected) and EnsureVisible. Returns false when nothing matches (selection unchanged).
    // A hit cancels a running Expand All (like SelectModule / a document change); no match leaves a running
    // Expand All alone (nothing in the tree changed, so there is no reason to stop it).
    bool FindNext(const std::wstring& text, bool matchPath, bool fromStart);

    // T21: the graph module of the selected node (nullptr: no document / nothing selected). Valid until the next
    // OnDocumentChanged(kDocClosing) of this pane; no allocation (the frame's toolbar state for "Copy Library").
    const DepModule* SelectedModuleData() const noexcept;

    // Pane hooks (hide PaneImpl's defaults).
    void OnCtrlCreated();
    void OnSettingsChanged();
    void OnDpiChanged(UINT dpi);
    void OnDocumentChanged(DocChange phase, Document* doc);

    // Private (pane window). WM_TREE_SELECT_ROOT: wParam = generation. WM_TREE_SHOW (T10e): shows the tree again
    // after an Expand All slice, wParam = m_showSeq at posting, lParam = 1 after the job's last slice.
    enum : UINT { WM_TREE_SELECT_ROOT = WM_APP + 0x31, WM_TREE_SHOW = WM_APP + 0x32 };

    BEGIN_MSG_MAP(ModuleTree)
        NOTIFY_CODE_HANDLER(TVN_GETDISPINFOW, OnGetDispInfo)
        NOTIFY_CODE_HANDLER(TVN_ITEMEXPANDINGW, OnItemExpanding)
        NOTIFY_CODE_HANDLER(TVN_SELCHANGEDW, OnSelChanged)
        NOTIFY_CODE_HANDLER(NM_RCLICK, OnRClick)
        MESSAGE_HANDLER(WM_CONTEXTMENU, OnContextMenu)
        MESSAGE_HANDLER(WM_COMMAND, OnCommand)
        MESSAGE_HANDLER(WM_TIMER, OnTimer)
        MESSAGE_HANDLER(WM_TREE_SELECT_ROOT, OnSelectRoot)
        MESSAGE_HANDLER(WM_TREE_SHOW, OnTreeShow)
#ifdef _DEBUG
        MESSAGE_HANDLER(WM_COPYDATA, OnCopyData)   // test hook (Debug builds only, see ModuleTree.cpp)
#endif
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        CHAIN_MSG_MAP(PaneBase)
    END_MSG_MAP()

private:
    // Breadth-first "primary occurrence" layout, computed once per document (O(edges) + cycle checks).
    struct Entry {
        int edge = -1;        // DepEdge index (-1 root)
        int module = 0;
        int parent = -1;      // entry index
        int kidsBegin = -1;   // first child entry (children are contiguous); -1 = no children
        int kidCount = 0;
        int depth = 0;
        bool primary = false;
        bool cycle = false;
    };
    // One TreeView item (created lazily). lParam of the item = node index.
    struct Node {
        int edge = -1;
        int module = 0;
        int parent = -1;      // node index
        int entry = -1;       // Entry index; -1 for nodes below an on-demand expanded "already seen" node
        int depth = 0;
        int firstChild = -1;
        int childCount = 0;
        HTREEITEM item = nullptr;
        bool primary = false;
        bool cycle = false;
        bool populated = false;
    };
    struct ExpandJob {
        bool active = false;
        std::vector<int> ops;      // entry * 2 (+1 = TVE_EXPAND, +0 = Populate), see BuildExpandOrder
        std::vector<int> reveal;   // per op: items its TVE_EXPAND makes visible (planned; 0 = none / not visible)
        size_t opHead = 0;
        double msPerItem = 0.05;   // measured cost of a visible TVE_EXPAND per item it shows (T10e slice planning)
        DWORD lastPaint = 0;       // GetTickCount of the job start / last progress repaint
        bool progressPainted = false;
        bool capHit = false;
        bool depthHit = false;
    };
    // T10e fix1: what the last WM_PAINT of the tree put on the screen while the picture was not stale (taken after
    // that paint; the screen outside a later update region still shows it). rows[i] = item drawn in row i (from
    // TVGN_FIRSTVISIBLE, nullptr past the last item), expanded[i] = its TVIS_EXPANDED bit at that time.
    struct ScrollState {
        BOOL ok = FALSE;
        int nMin = 0, nMax = 0, nPos = 0;
        UINT nPage = 0;
        bool operator==(const ScrollState& o) const {
            return ok == o.ok && (!ok || (nMin == o.nMin && nMax == o.nMax && nPos == o.nPos && nPage == o.nPage));
        }
    };
    struct PaintSnapshot {
        bool valid = false;
        int itemHeight = 0;
        std::vector<HTREEITEM> rows;
        std::vector<unsigned char> expanded;
        ScrollState vert, horz;
    };

    LRESULT OnGetDispInfo(int, LPNMHDR pnmh, BOOL& bHandled);
    LRESULT OnItemExpanding(int, LPNMHDR pnmh, BOOL& bHandled);
    LRESULT OnSelChanged(int, LPNMHDR pnmh, BOOL& bHandled);
    LRESULT OnRClick(int, LPNMHDR pnmh, BOOL& bHandled);
    LRESULT OnContextMenu(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled);
    LRESULT OnCommand(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled);
    LRESULT OnTimer(UINT, WPARAM wParam, LPARAM, BOOL& bHandled);
    LRESULT OnSelectRoot(UINT, WPARAM wParam, LPARAM, BOOL& bHandled);
    LRESULT OnTreeShow(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled);
#ifdef _DEBUG
    LRESULT OnCopyData(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled);
#endif
    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled);

    void Build(Document* doc);
    void Clear();
    void BuildLayout();
    int AddNode(int parent, int edge, int module, int entry, bool primary, bool cycle, int depth);
    HTREEITEM InsertItem(int node, HTREEITEM parent);
    void Populate(int node);
    int MaterializeEntry(int entry);   // node index of the entry (ancestors populated + expanded); -1 on error
    void SelectNode(int node);
    bool IsValidNode(int node) const;
    bool IsNodeExpandable(int node) const;
    bool OnAncestorChain(int node, int module) const;
    int SelectedNode() const;
    int ImageFor(int node) const;
    std::wstring DisplayText(int node, bool fullPath) const;
    bool EntryMatches(int entry, const std::wstring& lowerNeedle, bool matchPath) const;
    void RebuildImages();
    void RunExpandSlice();
    void BuildExpandOrder();         // fills m_job.ops (throws std::bad_alloc)
    void AppendExpandOrder(int entry, const std::vector<int>& shown, const std::vector<unsigned char>& mark,
        bool visible);
    void FinishExpand();
    void CancelExpand();
    void AbortExpandOutOfMemory();   // CancelExpand + status-bar message (exception inside Expand All)
    void ShowTree(bool repaint);     // ends m_treeHidden (T10e); repaint = invalidate client area + frame
    void FlushTreePaint();           // shows the tree and does a pending final / stale repaint now (cancel paths)
    void RepaintTree(bool now);      // full repaint of the visible tree (now = synchronous); ends m_paintStale
    bool PictureStale() const;       // the screen may not show the tree's current state (T10e fix1)
    void RepaintForInput();          // synchronous repaint before a mouse / key input is processed (S1)
    bool ClickMatchesPicture(UINT msg, LPARAM lParam) const;   // the stale picture showed what the click hits now
    void OnTreePainted();            // after each WM_PAINT of the tree: snapshot (when not stale)
    void OnTreePaintStart();         // before the TreeView's WM_PAINT: a full-client paint ends m_paintStale (fix2 O1)
    UINT SwallowedDoubleClickAsDown(UINT msg, LPARAM lParam) const;   // fix2 S1: DBLCLK -> its button-down, else 0
    static ScrollState ReadScroll(HWND hwnd, int bar);
    static LRESULT CALLBACK TreeSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR id,
        DWORD_PTR ref);
    void ShowContextMenu(POINT screen);
    void CopyText(const std::wstring& text);
    void CopyLibrary();              // IDM_TREE_COPY_LIBRARY (T20): the selected module's file -> clipboard (CF_HDROP)

    Document* m_doc = nullptr;
    const DepGraph* m_graph = nullptr;
    UINT m_generation = 0;
    std::vector<std::vector<int>> m_kids;    // per module: Static / Delay edge indices, outEdges order
    std::vector<unsigned char> m_expandable; // per module
    std::vector<Entry> m_entries;
    std::vector<int> m_preorder;             // entry indices in depth-first pre-order (display order)
    std::vector<int> m_entryPos;             // entry -> position in m_preorder
    std::vector<int> m_entryNode;            // entry -> node (-1 = not created yet)
    std::vector<int> m_firstEntry;           // module -> its primary entry (-1 = not in the tree)
    std::vector<Node> m_nodes;
    ExpandJob m_job;
    // T10e: the tree's WS_VISIBLE bit is cleared by an Expand All slice (DefWindowProc WM_SETREDRAW) and set again by
    // WM_TREE_SHOW / ShowTree; m_showSeq identifies the WM_TREE_SHOW that belongs to the current hidden state.
    bool m_treeHidden = false;
    bool m_paintPending = false;     // kPaintTimer runs: the final Expand All repaint is still due
    UINT m_showSeq = 0;
    // T10e fix1 (review_T10e M1 / S1): m_paintStale = the tree was shown again without a repaint (ShowTree(false)), so
    // the screen keeps the picture from before the hidden slices; cleared by the next full repaint of the visible tree
    // (RepaintTree). m_fullPaintQueued = RepaintTree invalidated the tree and its WM_PAINT has not run yet.
    bool m_paintStale = false;
    bool m_fullPaintQueued = false;
    UINT m_swallowUp = 0;            // button-up message that belongs to a swallowed button-down (0 = none)
    // T10e fix2 (review_T10e re-review 1 S1): the last swallowed client-area click as WM_L/R/MBUTTONDOWN (0 = none;
    // reset by every click that reaches the subclass), its GetMessageTime and lParam. The system's double-click detection
    // still counts it as a first click: the matching WM_xBUTTONDBLCLK is passed on as the plain button-down.
    UINT m_swallowedDown = 0;
    DWORD m_swallowedTime = 0;
    LPARAM m_swallowedPos = 0;
    PaintSnapshot m_snap;
#ifdef _DEBUG
    bool m_testPaused = false;       // test hook cmd 6: WM_TIMER runs no Expand All slices
    UINT m_testInputRepaints = 0;    // test hook cmd 8: RepaintForInput calls / swallowed clicks
    UINT m_testSwallowed = 0;
#endif
    HIMAGELIST m_images = nullptr;
    UINT m_dpi = 96;
    bool m_clearing = false;
};
