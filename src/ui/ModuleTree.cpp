// ModuleTree.cpp - the dependency tree (T10). See ModuleTree.h.
#include "ModuleTree.h"
#include "resource.h"
#include "Clipboard.h"
#include "Dpi.h"
#include "Icons.h"
#include "Settings.h"
#include "Dialogs.h"
#include "util/Path.h"
#include "util/Str.h"
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>

namespace {

const UINT_PTR kExpandTimer = 0x7410;
const UINT_PTR kPaintTimer = 0x7411;   // T10e: the delayed final Expand All repaint (see ModuleTree::OnTreeShow)
const DWORD kSliceMs = 40;   // Expand All: work per slice before yielding to the message loop
const UINT_PTR kTreeSubclassId = 0x5431;   // T10e fix1: ModuleTree::TreeSubclassProc on the TreeView
// T10e fix1 (review_T10e O3): bounds of the learned cost per item a visible TVE_EXPAND shows (one preempted measurement
// must not make every later big TVE_EXPAND run in a slice of its own until the weighted average decays).
const double kMinMsPerItem = 0.005;
const double kMaxMsPerItem = 0.5;

bool IsApiSetHow(ResolveHow how)
{
    return how == ResolveHow::ApiSet || how == ResolveHow::ApiSetNoHost || how == ResolveHow::ApiSetUnknown;
}

std::wstring Lower(std::wstring s)
{
    if (!s.empty())
        ::CharLowerBuffW(&s[0], static_cast<DWORD>(s.size()));
    return s;
}

bool ContainsLower(const std::wstring& hay, const std::wstring& lowerNeedle)
{
    if (hay.size() < lowerNeedle.size())
        return false;
    return Lower(hay).find(lowerNeedle) != std::wstring::npos;
}

}  // namespace

// ---------------------------------------------------------------- public API

void ModuleTree::SetDocument(Document* doc)
{
    if (!doc) {
        Clear();
        return;
    }
    if (doc == m_doc && doc->Generation() == m_generation && doc->Graph() == m_graph && m_graph)
        return;
    Build(doc);
}

void ModuleTree::OnDocumentChanged(DocChange phase, Document* doc)
{
    if (phase == kDocReady && doc) {
        if (doc != m_doc || doc->Generation() != m_generation || doc->Graph() != m_graph || !m_graph)
            Build(doc);
    } else {
        Clear();   // kDocClosing: every pointer into the graph goes now; kDocClosed: nothing to show
    }
}

bool ModuleTree::SelectModule(const std::wstring& moduleName)
{
    if (!m_doc || !m_graph || m_nodes.empty() || moduleName.empty())
        return false;
    const ModuleInfo* mi = m_doc->FindModule(moduleName);
    if (!mi || mi->id < 0 || static_cast<size_t>(mi->id) >= m_firstEntry.size())
        return false;
    const int entry = m_firstEntry[mi->id];
    if (entry < 0)
        return false;
    CancelExpand();
    const int node = MaterializeEntry(entry);
    if (node < 0)
        return false;
    SelectNode(node);
    return true;
}

bool ModuleTree::ExpandAll()
{
    CancelExpand();
    if (!m_ctrl.m_hWnd || m_nodes.empty()) {
        if (IFrameHost* h = Host())
            h->SetStatus(L"Expand All: no module tree (open a file first).");
        return true;
    }
    m_job = ExpandJob();
    m_job.active = true;
    m_job.lastPaint = ::GetTickCount();
    try {
        BuildExpandOrder();
    } catch (...) {
        AbortExpandOutOfMemory();
        return true;
    }
    // Redraw stays on (T10c): see BuildExpandOrder for why and how the steps are ordered.
    RunExpandSlice();
    if (m_job.active)
        SetTimer(kExpandTimer, 10);
    return true;
}

bool ModuleTree::CollapseAll()
{
    CancelExpand();
    if (!m_ctrl.m_hWnd || m_nodes.empty()) {
        if (IFrameHost* h = Host())
            h->SetStatus(L"Collapse All: no module tree (open a file first).");
        return true;
    }
    // Move the selection up to a level-1 node first: collapsing an ancestor of the selection would move it
    // one level per collapse (one TVN_SELCHANGED each).
    int sel = SelectedNode();
    if (sel > 0) {
        int n = sel;
        while (m_nodes[n].depth > 1)
            n = m_nodes[n].parent;
        if (n != sel)
            SelectNode(n);
    }
    // T10d. The root stays expanded (its direct imports remain visible); everything below them is collapsed.
    // Earlier versions collapsed every node deepest-first with the TreeView's redraw off: each TVE_COLLAPSE of a
    // shown item updates comctl32's layout (0.8-1.2 s for an expanded explorer.exe tree), and SetRedraw(TRUE)
    // re-measures every shown item. Now only the expanded level-1 items get a TVE_COLLAPSE (window updates
    // suppressed through DefWindowProc as in RunExpandSlice, so their scrolling / repainting is a no-op); the
    // items below them are hidden after that, and only their TVIS_EXPANDED bit is cleared (TVM_SETITEM; the
    // reverse of RunExpandSlice's state-bit expansion; TVIS_EXPANDEDONCE stays set, as after TVE_COLLAPSE).
    // comctl32 counts the shown items from the state bits when an ancestor is expanded again.
    const bool hideUpdates = (m_ctrl.GetStyle() & WS_VISIBLE) != 0;
    if (hideUpdates)
        ::DefWindowProcW(m_ctrl.m_hWnd, WM_SETREDRAW, FALSE, 0);
    const HWND tree = m_ctrl.m_hWnd;
    auto expanded = [tree](HTREEITEM item) {
        return (TreeView_GetItemState(tree, item, TVIS_EXPANDED) & TVIS_EXPANDED) != 0;
    };
    const Node& root = m_nodes[0];
    for (int i = 0; root.populated && i < root.childCount; ++i) {
        const Node& n = m_nodes[root.firstChild + i];
        if (n.item && expanded(n.item))
            TreeView_Expand(tree, n.item, TVE_COLLAPSE);
    }
    // Children have larger indices than their parent (Populate appends them), so reverse index order visits a
    // node's descendants before the node itself, as the old deepest-first loop did.
    for (size_t i = m_nodes.size(); i-- > 1;) {
        const Node& n = m_nodes[i];
        if (n.depth < 2 || !n.item || !expanded(n.item))
            continue;
        bool hidden = false;   // an ancestor is collapsed (normally the level-1 ancestor collapsed above)
        for (int a = n.parent; a > 0 && !hidden; a = m_nodes[a].parent)
            hidden = !m_nodes[a].item || !expanded(m_nodes[a].item);
        if (hidden) {
            TVITEMW ti = {};
            ti.mask = TVIF_STATE | TVIF_HANDLE;
            ti.hItem = n.item;
            ti.state = 0;
            ti.stateMask = TVIS_EXPANDED;
            TreeView_SetItem(tree, &ti);
        } else {
            // Defensive, normally unreachable: every ancestor is still expanded only if the level-1 TVE_COLLAPSE
            // above failed; then fall back to the old per-node collapse (deepest first).
            TreeView_Expand(tree, n.item, TVE_COLLAPSE);
        }
    }
    if (hideUpdates) {
        ::DefWindowProcW(tree, WM_SETREDRAW, TRUE, 0);
        // RDW_ERASE (T10e fix2, review_T10e O7): as RepaintTree - the rows changed while not drawn, so the TreeView's
        // WM_PAINT (rows only) alone could leave parts of the old picture.
        ::RedrawWindow(tree, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME);
    }
    sel = SelectedNode();
    if (sel >= 0)
        TreeView_EnsureVisible(m_ctrl.m_hWnd, m_nodes[sel].item);
    return true;
}

bool ModuleTree::FindNext(const std::wstring& text, bool matchPath, bool fromStart)
{
    if (!m_graph || m_preorder.empty() || text.empty() || !m_ctrl.m_hWnd)
        return false;
    const std::wstring needle = Lower(text);
    size_t start = 0;
    if (!fromStart) {
        int n = SelectedNode();
        while (n >= 0 && m_nodes[n].entry < 0)
            n = m_nodes[n].parent;
        if (n >= 0)
            start = static_cast<size_t>(m_entryPos[m_nodes[n].entry]) + 1;
    }
    const size_t count = m_preorder.size();
    for (size_t i = 0; i < count; ++i) {
        const int e = m_preorder[(start + i) % count];
        if (!EntryMatches(e, needle, matchPath))
            continue;
        CancelExpand();
        const int node = MaterializeEntry(e);
        if (node < 0)
            return false;
        SelectNode(node);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- pane hooks

void ModuleTree::OnCtrlCreated()
{
    m_dpi = Dpi::ForWindow(m_hWnd);
    RebuildImages();
    // T10e fix1: input / paint hooks of the TreeView (comctl32 v6, already a dependency); removed in its WM_NCDESTROY.
    // This object outlives the TreeView window (DocView member).
    ::SetWindowSubclass(m_ctrl.m_hWnd, TreeSubclassProc, kTreeSubclassId, reinterpret_cast<DWORD_PTR>(this));
}

void ModuleTree::OnSettingsChanged()
{
    if (!m_ctrl.m_hWnd)
        return;
    // Full Paths changes every item's text: re-setting the font makes the TreeView re-measure the (callback)
    // texts, so the horizontal extent follows.
    m_ctrl.SetFont(m_ctrl.GetFont(), TRUE);
    m_ctrl.Invalidate();
}

void ModuleTree::OnDpiChanged(UINT dpi)
{
    m_dpi = dpi ? dpi : 96;
    RebuildImages();
}

void ModuleTree::RebuildImages()
{
    if (!m_ctrl.m_hWnd)
        return;
    HIMAGELIST il = Icons::CreateTreeImages(m_dpi);
    if (!il)
        return;
    TreeView_SetImageList(m_ctrl.m_hWnd, il, TVSIL_NORMAL);
    if (m_images)
        ImageList_Destroy(m_images);
    m_images = il;
}

// ---------------------------------------------------------------- model -> tree

void ModuleTree::Clear()
{
    CancelExpand();
    // T10e fix2 (review_T10e O2): the snapshot's HTREEITEMs die with the items (comctl32 may reuse the addresses for
    // the new ones); the next not-stale WM_PAINT takes a new one.
    m_snap.valid = false;
    m_swallowedDown = 0;
    if (m_ctrl.m_hWnd) {
        m_clearing = true;
        m_ctrl.SetRedraw(FALSE);
        TreeView_DeleteAllItems(m_ctrl.m_hWnd);
        m_ctrl.SetRedraw(TRUE);
        m_ctrl.Invalidate();
        m_clearing = false;
    }
    m_doc = nullptr;
    m_graph = nullptr;
    m_generation = 0;
    m_kids.clear();
    m_expandable.clear();
    m_entries.clear();
    m_preorder.clear();
    m_entryPos.clear();
    m_entryNode.clear();
    m_firstEntry.clear();
    m_nodes.clear();
}

void ModuleTree::Build(Document* doc)
{
    Clear();
    if (!doc || !m_ctrl.m_hWnd)
        return;
    const DepGraph* g = doc->Graph();
    if (!g || g->ModuleCount() == 0)
        return;   // busy / nothing parsed: Ready (or SetDocument after it) rebuilds
    m_doc = doc;
    m_graph = g;
    m_generation = doc->Generation();
    bool redrawOff = false;
    try {
        BuildLayout();

        m_ctrl.SetRedraw(FALSE);
        redrawOff = true;
        const int root = AddNode(-1, -1, 0, 0, true, false, 0);
        m_entryNode[0] = root;
        InsertItem(root, TVI_ROOT);
        Populate(root);
        TreeView_Expand(m_ctrl.m_hWnd, m_nodes[root].item, TVE_EXPAND);
    } catch (...) {
        // Out of memory (bad_alloc) while building the layout or the first level: do not let it escape a message
        // handler (the frame calls Build from its Ready path). Leave a consistent, empty tree and say so.
        if (redrawOff)
            m_ctrl.SetRedraw(TRUE);
        Clear();
        m_ctrl.Invalidate();
        try {   // building the message can run out of memory again: it must not escape either
            if (IFrameHost* h = Host())
                h->SetStatus(L"Dependency tree could not be built: out of memory.");
        } catch (...) {
        }
        return;
    }
    m_ctrl.SetRedraw(TRUE);
    m_ctrl.Invalidate();
    // Select the root once the frame finished its "ready" path (the symbol panes get the document first).
    PostMessage(WM_TREE_SELECT_ROOT, static_cast<WPARAM>(m_generation), 0);
}

void ModuleTree::BuildLayout()
{
    const DepGraph& g = *m_graph;
    const size_t nm = g.ModuleCount();
    const std::vector<DepEdge>& edges = g.Edges();
    m_kids.assign(nm, std::vector<int>());
    m_expandable.assign(nm, 0);
    for (size_t m = 0; m < nm; ++m) {
        const DepModule& mod = g.Module(static_cast<int>(m));
        for (int e : mod.outEdges) {
            if (e < 0 || static_cast<size_t>(e) >= edges.size())
                continue;
            const DepEdge& de = edges[e];
            if (de.kind == EdgeKind::Forwarded || de.to < 0 || static_cast<size_t>(de.to) >= nm)
                continue;
            m_kids[m].push_back(e);
        }
        m_expandable[m] = ((mod.flags & ModuleFlag::Expanded) != 0 && !m_kids[m].empty()) ? 1 : 0;
    }

    // Breadth-first walk (like DepGraph's treeChild / C# Dependencies): the shallowest occurrence of a module
    // (first in BFS order) is primary and owns its children block; entries are appended level by level, so
    // m_entries itself is the BFS queue.
    m_entries.clear();
    m_preorder.clear();
    m_firstEntry.assign(nm, -1);

    auto allocKids = [&](int entry) {
        const int mod = m_entries[entry].module;
        const int depth = m_entries[entry].depth;
        const std::vector<int>& kids = m_kids[mod];
        const int begin = static_cast<int>(m_entries.size());
        m_entries[entry].kidsBegin = begin;
        m_entries[entry].kidCount = static_cast<int>(kids.size());
        for (int e : kids) {
            Entry c;
            c.edge = e;
            c.module = edges[e].to;
            c.parent = entry;
            c.depth = depth + 1;
            m_entries.push_back(c);
        }
    };

    Entry root;
    root.module = 0;
    root.primary = true;
    m_entries.push_back(root);
    m_firstEntry[0] = 0;
    for (size_t qi = 0; qi < m_entries.size(); ++qi) {
        const int ei = static_cast<int>(qi);
        if (!m_entries[ei].primary || !m_expandable[m_entries[ei].module])
            continue;
        allocKids(ei);   // may reallocate m_entries (no references are held across this call)
        const int begin = m_entries[ei].kidsBegin;
        const int count = m_entries[ei].kidCount;
        for (int ci = begin; ci < begin + count; ++ci) {
            const int cm = m_entries[ci].module;
            if (m_firstEntry[cm] < 0) {
                // A module discovered for the first time cannot be on its own ancestor chain (every ancestor
                // was discovered earlier).
                m_entries[ci].primary = true;
                m_firstEntry[cm] = ci;
                continue;
            }
            // Already seen: a cycle when the module is on the ancestor chain (the primary of an ancestor
            // module is the ancestor itself, so only shallower primaries can qualify).
            if (m_entries[m_firstEntry[cm]].depth <= m_entries[ei].depth) {
                for (int a = ei; a >= 0; a = m_entries[a].parent) {
                    if (m_entries[a].module == cm) {
                        m_entries[ci].cycle = true;
                        break;
                    }
                }
            }
        }
    }

    // Depth-first pre-order of the resulting tree (FindNext order = display order).
    m_preorder.reserve(m_entries.size());
    std::vector<int> stack(1, 0);
    while (!stack.empty()) {
        const int ei = stack.back();
        stack.pop_back();
        m_preorder.push_back(ei);
        const Entry& e = m_entries[ei];
        for (int k = e.kidCount - 1; k >= 0; --k)
            stack.push_back(e.kidsBegin + k);
    }
    m_entryPos.assign(m_entries.size(), -1);
    for (size_t i = 0; i < m_preorder.size(); ++i)
        m_entryPos[m_preorder[i]] = static_cast<int>(i);
    m_entryNode.assign(m_entries.size(), -1);
}

int ModuleTree::AddNode(int parent, int edge, int module, int entry, bool primary, bool cycle, int depth)
{
    Node n;
    n.parent = parent;
    n.edge = edge;
    n.module = module;
    n.entry = entry;
    n.primary = primary;
    n.cycle = cycle;
    n.depth = depth;
    m_nodes.push_back(n);
    return static_cast<int>(m_nodes.size()) - 1;
}

HTREEITEM ModuleTree::InsertItem(int node, HTREEITEM parent)
{
    Node& n = m_nodes[node];
    TVINSERTSTRUCTW is = {};
    is.hParent = parent;
    is.hInsertAfter = TVI_LAST;
    if (n.parent >= 0) {
        // Children are inserted in order: append after the previous sibling (O(1) instead of a list walk).
        const Node& p = m_nodes[n.parent];
        if (node > p.firstChild && m_nodes[node - 1].item)
            is.hInsertAfter = m_nodes[node - 1].item;
    }
    TVITEMW& it = is.item;
    it.mask = TVIF_TEXT | TVIF_CHILDREN | TVIF_PARAM | TVIF_IMAGE | TVIF_SELECTEDIMAGE | TVIF_STATE;
    it.pszText = LPSTR_TEXTCALLBACKW;
    it.cChildren = I_CHILDRENCALLBACK;
    it.lParam = static_cast<LPARAM>(node);
    it.iImage = it.iSelectedImage = ImageFor(node);
    if (n.edge >= 0 && m_graph->Edges()[n.edge].kind == EdgeKind::Delay) {
        it.state = INDEXTOOVERLAYMASK(Icons::kTreeDelayOverlay);
        it.stateMask = TVIS_OVERLAYMASK;
    }
    HTREEITEM h = TreeView_InsertItem(m_ctrl.m_hWnd, &is);
    m_nodes[node].item = h;
    return h;
}

void ModuleTree::Populate(int node)
{
    if (!IsValidNode(node) || m_nodes[node].populated)
        return;
    if (IsNodeExpandable(node)) {
        // Make room first (geometric growth): a bad_alloc then leaves the node unpopulated and consistent.
        const size_t need = m_nodes.size() + m_kids[m_nodes[node].module].size();
        if (need > m_nodes.capacity())
            m_nodes.reserve(need > 2 * m_nodes.capacity() ? need : 2 * m_nodes.capacity());
    }
    m_nodes[node].populated = true;
    if (!IsNodeExpandable(node))
        return;
    const int module = m_nodes[node].module;
    const int entry = m_nodes[node].entry;
    const bool fromEntry = m_nodes[node].primary && entry >= 0 && m_entries[entry].kidsBegin >= 0;
    const HTREEITEM parentItem = m_nodes[node].item;
    const int depth = m_nodes[node].depth + 1;
    const std::vector<int>& kids = m_kids[module];
    const std::vector<DepEdge>& edges = m_graph->Edges();

    m_nodes[node].firstChild = static_cast<int>(m_nodes.size());
    m_nodes[node].childCount = static_cast<int>(kids.size());
    for (size_t k = 0; k < kids.size(); ++k) {
        const int e = kids[k];
        const int to = edges[e].to;
        int child;
        if (fromEntry) {
            const int ce = m_entries[entry].kidsBegin + static_cast<int>(k);
            child = AddNode(node, e, to, ce, m_entries[ce].primary, m_entries[ce].cycle, depth);
            m_entryNode[ce] = child;
        } else {
            child = AddNode(node, e, to, -1, false, OnAncestorChain(node, to), depth);
        }
        InsertItem(child, parentItem);
    }
}

int ModuleTree::MaterializeEntry(int entry)
{
    if (entry < 0 || static_cast<size_t>(entry) >= m_entries.size() || m_nodes.empty())
        return -1;
    try {
        std::vector<int> chain;   // entry, parent, ..., root entry 0
        for (int e = entry; e >= 0; e = m_entries[e].parent)
            chain.push_back(e);
        for (size_t i = chain.size(); i-- > 1;) {
            const int node = m_entryNode[chain[i]];
            if (node < 0)
                return -1;
            Populate(node);
            TreeView_Expand(m_ctrl.m_hWnd, m_nodes[node].item, TVE_EXPAND);
        }
        return m_entryNode[entry];
    } catch (...) {
        return -1;   // out of memory: "not found", the caller reports it like any unreachable entry
    }
}

void ModuleTree::SelectNode(int node)
{
    if (!IsValidNode(node) || !m_nodes[node].item)
        return;
    TreeView_SelectItem(m_ctrl.m_hWnd, m_nodes[node].item);
    TreeView_EnsureVisible(m_ctrl.m_hWnd, m_nodes[node].item);
}

bool ModuleTree::IsValidNode(int node) const
{
    return node >= 0 && static_cast<size_t>(node) < m_nodes.size();
}

bool ModuleTree::IsNodeExpandable(int node) const
{
    if (!IsValidNode(node))
        return false;
    const Node& n = m_nodes[node];
    return !n.cycle && static_cast<size_t>(n.module) < m_expandable.size() && m_expandable[n.module] != 0;
}

bool ModuleTree::OnAncestorChain(int node, int module) const
{
    for (int n = node; n >= 0; n = m_nodes[n].parent) {
        if (m_nodes[n].module == module)
            return true;
    }
    return false;
}

const DepModule* ModuleTree::SelectedModuleData() const noexcept
{
    const int sel = m_graph ? SelectedNode() : -1;
    return sel >= 0 ? &m_graph->Module(m_nodes[static_cast<size_t>(sel)].module) : nullptr;
}

int ModuleTree::SelectedNode() const
{
    if (!m_ctrl.m_hWnd || m_nodes.empty())
        return -1;
    HTREEITEM h = TreeView_GetSelection(m_ctrl.m_hWnd);
    if (!h)
        return -1;
    TVITEMW it = {};
    it.mask = TVIF_PARAM | TVIF_HANDLE;
    it.hItem = h;
    if (!TreeView_GetItem(m_ctrl.m_hWnd, &it))
        return -1;
    const int node = static_cast<int>(it.lParam);
    return (IsValidNode(node) && m_nodes[node].item == h) ? node : -1;
}

int ModuleTree::ImageFor(int node) const
{
    const Node& n = m_nodes[node];
    if (n.cycle)
        return Icons::kTreeCycle;
    const DepModule& m = m_graph->Module(n.module);
    const ResolveHow how = n.edge >= 0 ? m_graph->Edges()[n.edge].how : m.how;
    const DWORD f = m.flags;
    int img;
    bool error = true;
    if (f & ModuleFlag::Mismatch)
        img = Icons::kTreeMismatch;
    else if ((f & ModuleFlag::NotFound) && !(f & ModuleFlag::ApiSetVirtual))
        img = Icons::kTreeMissing;
    else if (f & ModuleFlag::ParseFailed)
        img = Icons::kTreeParseFailed;
    else {
        error = false;
        if ((f & ModuleFlag::ApiSetVirtual) || IsApiSetHow(how))
            img = Icons::kTreeApiSet;
        else if (f & ModuleFlag::DotNet)
            img = Icons::kTreeDotNet;
        else if ((f & ModuleFlag::Sxs) || how == ResolveHow::Sxs)
            img = Icons::kTreeSxs;
        else if ((f & ModuleFlag::KnownDll) || how == ResolveHow::KnownDll)
            img = Icons::kTreeKnownDll;
        else if (f & ModuleFlag::Root) {
            // The analysed file itself may be a DLL: IMAGE_FILE_DLL when the headers were parsed, else the
            // extension.
            bool isDll;
            if (m.pe && m.pe->HeadersValid())
                isDll = m.pe->Info().isDll;
            else
                isDll = !util::EndsWithNoCase(m.path.empty() ? m.name : m.path, L".exe");
            img = isDll ? Icons::kTreeDll : Icons::kTreeExe;
        } else if (util::EndsWithNoCase(m.path.empty() ? m.name : m.path, L".exe"))
            img = Icons::kTreeExe;
        else
            img = Icons::kTreeDll;
    }
    if (!n.primary && !error)
        img += Icons::kTreeSeenOffset;
    return img;
}

std::wstring ModuleTree::DisplayText(int node, bool fullPath) const
{
    const Node& n = m_nodes[node];
    const DepModule& m = m_graph->Module(n.module);
    if (n.edge < 0) {
        if (fullPath && !m.path.empty())
            return m.path;
        std::wstring b = m.path.empty() ? std::wstring() : util::BaseName(m.path);
        return b.empty() ? m.name : b;
    }
    const DepEdge& e = m_graph->Edges()[n.edge];
    const std::wstring& imp = e.importName.empty() ? m.name : e.importName;
    if (!fullPath || m.path.empty())
        return imp;
    if (IsApiSetHow(e.how) || (m.flags & ModuleFlag::ApiSetVirtual))
        return imp + L" -> " + m.path;
    return m.path;
}

bool ModuleTree::EntryMatches(int entry, const std::wstring& lowerNeedle, bool matchPath) const
{
    const Entry& en = m_entries[entry];
    const DepModule& m = m_graph->Module(en.module);
    bool apiSetEdge = false;
    if (en.edge >= 0) {
        const DepEdge& e = m_graph->Edges()[en.edge];
        apiSetEdge = IsApiSetHow(e.how);
        if (ContainsLower(e.importName.empty() ? m.name : e.importName, lowerNeedle))
            return true;
    } else if (ContainsLower(m.name, lowerNeedle)) {
        return true;
    }
    // The file's own base name (not for an api set node: its text is the contract name, not the host).
    if (!apiSetEdge && !m.path.empty() && ContainsLower(util::BaseName(m.path), lowerNeedle))
        return true;
    return matchPath && !m.path.empty() && ContainsLower(m.path, lowerNeedle);
}

// ---------------------------------------------------------------- Expand All (time slices)

void ModuleTree::RunExpandSlice()
{
    // QueryPerformanceCounter, checked before every step: GetTickCount64 ticks in ~16 ms steps, which let a
    // 40 ms slice run to ~56 ms. One step is one Populate (~0.3 ms), one state change of an item below a
    // collapsed ancestor (~0) or one TVE_EXPAND of a shown item (measures the items it shows: at most about
    // kRevealBatch; see BuildExpandOrder). T10e: such a TVE_EXPAND costs 25-70 ms for ~1000 items on a busy
    // machine, so a slice that already used part of its budget ends BEFORE a TVE_EXPAND whose planned item count
    // (m_job.reveal) times the measured cost per item (m_job.msPerItem) does not fit any more; the step then
    // starts the next slice. A slice is about kSliceMs, or one TVE_EXPAND when that alone is longer.
    LARGE_INTEGER freq, t0, now;
    ::QueryPerformanceFrequency(&freq);
    ::QueryPerformanceCounter(&t0);
    const LONGLONG sliceTicks = freq.QuadPart * kSliceMs / 1000;
    bool firstStep = true, more = false, oom = false;
    // Window updates are suppressed for the slice through DefWindowProc (it only clears / sets WS_VISIBLE), not
    // through the TreeView's own WM_SETREDRAW: comctl32 then still keeps its layout incrementally per TVE_EXPAND,
    // but the ScrollWindowEx / RedrawWindow it does for each expansion of a shown item (~10 ms each, mostly in
    // the kernel) become no-ops. comctl32's SetRedraw(TRUE) would instead measure every shown item again (the
    // 300-400 ms block T10c removed).
    // T10e: the tree is NOT shown again at the end of the slice but by the WM_TREE_SHOW posted below, and repainted
    // only every kProgressPaintMs (OnTreeShow). The UI-thread stalls of 100-480 ms seen in 40-70% of the Expand
    // All runs were the FIRST GDI write of a repaint to the window (the themed scroll bar: comctl32
    // DrawScrollBar / DrawThumb2 -> CCEndDoubleBuffer -> BitBlt) blocking in the kernel (NtGdiBitBlt, no CPU used
    // by the thread or the system meanwhile) - the desktop composition was not ready for the next update. Two
    // writes per slice caused them: the per-slice repaint (its WM_NCPAINT draws the scroll bars) and comctl32's
    // own posted scroll-bar recalculation (it calls SetScrollInfo, which draws the thumb at once when the tree is
    // visible). Posted messages are retrieved in order, so the recalculation posted during the slice is handled
    // before WM_TREE_SHOW, while the tree is still hidden (no drawing); and fewer repaints mean fewer writes that
    // can hit such a wait. Measurements: internal design notes.
    const bool wasHidden = m_treeHidden;   // WM_TREE_SHOW of the previous slice not handled yet (normally never)
    const bool hideUpdates = wasHidden || (m_ctrl.GetStyle() & WS_VISIBLE) != 0;
    if (hideUpdates && !wasHidden)
        ::DefWindowProcW(m_ctrl.m_hWnd, WM_SETREDRAW, FALSE, 0);
    m_treeHidden = false;   // set again below; FinishExpand / a cancel inside the slice must not show the tree
    // Runs inside WM_TIMER / WM_COMMAND: no exception may leave this function. Populate reserves before it
    // changes anything, so a bad_alloc leaves the nodes consistent; the job is dropped.
    try {
        while (m_job.active && m_job.opHead < m_job.ops.size()) {
            const int reveal = m_job.opHead < m_job.reveal.size() ? m_job.reveal[m_job.opHead] : 0;
            if (!firstStep) {
                ::QueryPerformanceCounter(&now);
                const LONGLONG used = now.QuadPart - t0.QuadPart;
                if (used >= sliceTicks || (reveal > 0 && static_cast<double>(used) * 1000.0 / freq.QuadPart +
                    reveal * m_job.msPerItem > static_cast<double>(kSliceMs))) {
                    more = true;   // next slice from WM_TIMER
                    break;
                }
            }
            firstStep = false;
            const int op = m_job.ops[m_job.opHead++];
            const int node = m_entryNode[op >> 1];   // created by the parent's populate step (earlier in ops)
            if (!IsValidNode(node))
                continue;
            if ((op & 1) == 0) {
                // The plan checked the node cap; check again in case nodes were added since (manual expands).
                if (!m_nodes[node].populated &&
                    m_nodes.size() + m_kids[m_nodes[node].module].size() > static_cast<size_t>(kMaxExpandNodes)) {
                    m_job.capHit = true;
                    break;
                }
                Populate(node);
            } else if (m_nodes[node].item) {
                bool hidden = false;   // an ancestor is collapsed
                for (int a = m_nodes[node].parent; a >= 0 && !hidden; a = m_nodes[a].parent)
                    hidden = !m_nodes[a].item ||
                        !(TreeView_GetItemState(m_ctrl.m_hWnd, m_nodes[a].item, TVIS_EXPANDED) & TVIS_EXPANDED);
                if (hidden && m_nodes[node].childCount > 0) {
                    // Only the state bits: TVE_EXPAND on a hidden item still costs ~2 ms of comctl32 bookkeeping.
                    // The ancestor's TVE_EXPAND later counts and measures everything below it (children are
                    // already populated, so no TVN_ITEMEXPANDING is needed).
                    TVITEMW ti = {};
                    ti.mask = TVIF_STATE | TVIF_HANDLE;
                    ti.hItem = m_nodes[node].item;
                    ti.state = TVIS_EXPANDED | TVIS_EXPANDEDONCE;
                    ti.stateMask = TVIS_EXPANDED | TVIS_EXPANDEDONCE;
                    TreeView_SetItem(m_ctrl.m_hWnd, &ti);
                } else {
                    LARGE_INTEGER a, b;
                    ::QueryPerformanceCounter(&a);
                    TreeView_Expand(m_ctrl.m_hWnd, m_nodes[node].item, TVE_EXPAND);
                    ::QueryPerformanceCounter(&b);
                    if (reveal >= 50) {   // learn the cost per shown item (weighted: follows the machine's load)
                        const double ms = 0.6 * m_job.msPerItem +
                            0.4 * (static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / freq.QuadPart / reveal);
                        m_job.msPerItem = ms < kMinMsPerItem ? kMinMsPerItem : (ms > kMaxMsPerItem ? kMaxMsPerItem : ms);
                    }
                }
            }
        }
    } catch (...) {
        oom = true;
    }
    const bool last = oom || !more || !m_job.active;
    if (oom)
        AbortExpandOutOfMemory();
    else if (!more && m_job.active)
        FinishExpand();   // hidden: its EnsureVisible scrolls without drawing
    if (hideUpdates) {
        m_treeHidden = true;
        if (!PostMessage(WM_TREE_SHOW, ++m_showSeq, last ? 1 : 0))
            ShowTree(true);   // queue full: show and repaint now
    }
}

// T10c: why this order. Earlier versions turned redraw off for the whole job; the final SetRedraw(TRUE) made
// comctl32 measure the text of every shown item (~15k DrawText / Uniscribe calls for explorer.exe: one 300-400 ms
// UI block), and comctl32 does that on every SetRedraw(TRUE), so redraw stays on here. Measured costs with redraw
// on (explorer.exe, ~15k items): Populate ~0.3 ms; TVE_EXPAND of an item below a collapsed ancestor ~2 ms of
// bookkeeping (RunExpandSlice sets only the state bits there: ~0); TVE_EXPAND of a shown item ~23 us per item it
// shows plus a fixed ~10 ms of scrolling / repainting (removed per slice, see RunExpandSlice).
// So the order keeps the number of TVE_EXPANDs on shown items low and the items each one shows bounded: a shown,
// still collapsed entry first gets the complete subtrees of its smallest children built below it (populated,
// expanded bottom-up) while its children plus those subtrees fit into kRevealBatch items, then its own TVE_EXPAND
// shows all of that at once; its remaining children are handled the same way, top-down.
// The set of expanded entries is the one the breadth-first walk of earlier versions expanded (same skip rules,
// depth limit and node cap, computed here on m_entries, which is in BFS order), only the order differs.
// Throws std::bad_alloc.
void ModuleTree::BuildExpandOrder()
{
    const size_t ne = m_entries.size();
    std::vector<unsigned char> mark(ne, 0);   // 1 = Expand All populates and expands this entry
    size_t total = m_nodes.size();            // tree nodes once the marked entries are populated
    for (size_t i = 0; i < ne; ++i) {
        const Entry& e = m_entries[i];
        if (i > 0 && (e.parent < 0 || !mark[e.parent]))
            continue;   // its parent is not expanded: not reached
        if (!e.primary || e.cycle || !m_expandable[e.module] || e.kidsBegin < 0)
            continue;
        if (e.depth >= kMaxExpandDepth) {
            m_job.depthHit = true;
            continue;
        }
        const int node = m_entryNode[i];
        if (node < 0 || !m_nodes[node].populated) {
            if (total + m_kids[e.module].size() > static_cast<size_t>(kMaxExpandNodes)) {
                m_job.capHit = true;   // the walk stops here (later entries stay collapsed)
                break;
            }
            total += m_kids[e.module].size();
        }
        mark[i] = 1;
    }
    // shown[e] = items that become visible below e once e and its marked descendants are expanded. Children
    // come after their parent in m_entries, so the reverse visits them first.
    std::vector<int> shown(ne, 0);
    size_t marked = 0;
    for (size_t i = ne; i-- > 0;) {
        if (!mark[i])
            continue;
        ++marked;
        const Entry& e = m_entries[i];
        int sum = 0;
        for (int k = 0; k < e.kidCount; ++k) {
            const int c = e.kidsBegin + k;
            sum += 1 + (mark[c] ? shown[c] : 0);
        }
        shown[i] = sum;
    }
    m_job.ops.clear();
    m_job.ops.reserve(2 * marked);
    m_job.reveal.clear();
    m_job.reveal.reserve(2 * marked);   // AppendExpandOrder pushes one entry per op: no reallocation there
    m_job.opHead = 0;
    if (ne > 0 && mark[0])
        AppendExpandOrder(0, shown, mark, true);
}

void ModuleTree::AppendExpandOrder(int entry, const std::vector<int>& shown, const std::vector<unsigned char>& mark,
    bool visible)
{
    // Recursion depth <= kMaxExpandDepth (only entries above that depth are marked).
    const Entry& e = m_entries[entry];
    m_job.ops.push_back(entry * 2);   // populate (children are inserted below a still collapsed item)
    m_job.reveal.push_back(0);
    if (!visible) {
        // Below a collapsed ancestor: expand bottom-up, nothing is shown or measured yet.
        for (int k = 0; k < e.kidCount; ++k) {
            if (mark[e.kidsBegin + k])
                AppendExpandOrder(e.kidsBegin + k, shown, mark, false);
        }
        m_job.ops.push_back(entry * 2 + 1);
        m_job.reveal.push_back(0);   // state bits only (RunExpandSlice), nothing is measured
        return;
    }
    std::vector<int> kids;   // marked children, display order
    for (int k = 0; k < e.kidCount; ++k) {
        if (mark[e.kidsBegin + k])
            kids.push_back(e.kidsBegin + k);
    }
    std::vector<unsigned char> packed(kids.size(), 0);
    const int node = m_entryNode[entry];
    const bool expanded = node >= 0 && m_nodes[node].item &&
        (TreeView_GetItemState(m_ctrl.m_hWnd, m_nodes[node].item, TVIS_EXPANDED) & TVIS_EXPANDED);
    int reveal = 0;   // items this entry's TVE_EXPAND shows (0: already expanded, the TVE_EXPAND is a no-op)
    if (!expanded) {
        // This entry's TVE_EXPAND shows its children plus the complete subtrees of the children built before it
        // (smallest first) while they fit into kRevealBatch items.
        reveal = e.kidCount;
        std::vector<int> bySize(kids.size());
        for (size_t i = 0; i < kids.size(); ++i)
            bySize[i] = static_cast<int>(i);
        std::stable_sort(bySize.begin(), bySize.end(),
            [&](int x, int y) { return shown[kids[x]] < shown[kids[y]]; });
        int budget = kRevealBatch - e.kidCount;
        for (int i : bySize) {
            if (shown[kids[i]] > budget)
                break;
            budget -= shown[kids[i]];
            reveal += shown[kids[i]];
            packed[i] = 1;
            AppendExpandOrder(kids[i], shown, mark, false);
        }
    }
    m_job.ops.push_back(entry * 2 + 1);   // visible: shows the children (+ packed subtrees); no-op if expanded
    m_job.reveal.push_back(reveal);
    for (size_t i = 0; i < kids.size(); ++i) {
        if (!packed[i])
            AppendExpandOrder(kids[i], shown, mark, true);
    }
}

void ModuleTree::AbortExpandOutOfMemory()
{
    CancelExpand();   // kills the timer, empties the queue
    try {   // review_T10e O1: building / storing the message can run out of memory again: it must not escape
        if (IFrameHost* h = Host())
            h->SetStatus(L"Expand All stopped: out of memory - expand the remaining nodes manually.");
    } catch (...) {
    }
}

void ModuleTree::FinishExpand()
{
    // A node-cap stop (capHit) ends the job early like a cancel: what is expanded stays expanded, including subtrees
    // expanded through the state bits below a collapsed ancestor (shown when the user expands it), see CancelExpand.
    const bool capHit = m_job.capHit, depthHit = m_job.depthHit;
    CancelExpand();
    const int sel = SelectedNode();
    if (sel >= 0)
        TreeView_EnsureVisible(m_ctrl.m_hWnd, m_nodes[sel].item);
    if (capHit || depthHit) {
        try {   // review_T10e O1: as in AbortExpandOutOfMemory (runs inside RunExpandSlice, no exception may escape)
            if (IFrameHost* h = Host()) {
                wchar_t buf[160];
                if (capHit)
                    wsprintfW(buf, L"Expand All stopped at %d tree nodes - expand the remaining nodes manually.",
                        kMaxExpandNodes);
                else
                    wsprintfW(buf, L"Expand All stopped at depth %d - expand deeper nodes manually.", kMaxExpandDepth);
                h->SetStatus(buf);
            }
        } catch (...) {
        }
    }
}

void ModuleTree::ShowTree(bool repaint)
{
    m_treeHidden = false;
    if (!m_ctrl.m_hWnd)
        return;
    ::DefWindowProcW(m_ctrl.m_hWnd, WM_SETREDRAW, TRUE, 0);
    if (repaint)
        RepaintTree(false);
    else
        m_paintStale = true;   // T10e fix1: what the hidden slices changed was not drawn (nothing was invalidated)
}

void ModuleTree::FlushTreePaint()
{
    // A cancel (Collapse All, a new Expand All, a document change, a FindNext hit / SelectModule, closing the tab ...)
    // must not leave the tree hidden, its final repaint pending or its picture stale (review_T10e M1: shown by a
    // WM_TREE_SHOW without a repaint - the cancel's own selection / EnsureVisible repaints only a few rows, or scrolls
    // the stale bits): repainted now (the stale WM_TREE_SHOW / timer are ignored / killed).
    const bool repaint = m_treeHidden || m_paintPending || m_paintStale;
    if (m_paintPending) {
        m_paintPending = false;
        if (m_hWnd)
            KillTimer(kPaintTimer);
    }
    if (m_treeHidden)
        ShowTree(true);
    else if (repaint)
        RepaintTree(false);
}

void ModuleTree::RepaintTree(bool now)
{
    if (!m_ctrl.m_hWnd)
        return;
    // Hidden by the running slice (a cancel / the end of the job inside RunExpandSlice): RedrawWindow would be a no-op.
    // m_paintStale stays; that slice's WM_TREE_SHOW (lParam 1 after a cancel or the last slice) repaints.
    if (!(m_ctrl.GetStyle() & WS_VISIBLE))
        return;
    m_paintStale = false;
    m_fullPaintQueued = true;   // cleared by the WM_PAINT (OnTreePainted; synchronous for now = true)
    // RDW_ERASE (T10e fix1): the TreeView's WM_PAINT draws the rows, not the whole background; without the erase the
    // parts of the old picture that the new one does not cover (text of rows that are now shorter or empty) stayed on
    // the screen. comctl32's own invalidations erase, but none of them happened while the slices ran hidden.
    ::RedrawWindow(m_ctrl.m_hWnd, nullptr, nullptr,
        RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | (now ? RDW_UPDATENOW : 0));
}

bool ModuleTree::PictureStale() const
{
    // m_fullPaintQueued alone is the normal state for a few ms after a repaint was requested; it counts only while
    // the WM_PAINT is still due (an input message is retrieved before WM_PAINT).
    return m_paintStale || m_paintPending ||
        (m_fullPaintQueued && m_ctrl.m_hWnd && ::GetUpdateRect(m_ctrl.m_hWnd, nullptr, FALSE));
}

void ModuleTree::RepaintForInput()
{
    // review_T10e S1: the user acts on what the screen shows. The 1 s throttle of the Expand All repaints stays (it
    // is what removed the stalls); an input that reaches the tree while the picture is stale
    // repaints it first, synchronously (also a due final repaint: kPaintTimer is killed). While the job runs this
    // counts as a progress repaint (the next one >= kProgressPaintMs later, the final one >= kFinalPaintGapMs).
    if (m_paintPending) {
        m_paintPending = false;
        if (m_hWnd)
            KillTimer(kPaintTimer);
    }
    RepaintTree(true);
    if (m_job.active) {
        m_job.lastPaint = ::GetTickCount();
        m_job.progressPainted = true;
    }
#ifdef _DEBUG
    ++m_testInputRepaints;
#endif
}

ModuleTree::ScrollState ModuleTree::ReadScroll(HWND hwnd, int bar)
{
    ScrollState s;
    SCROLLINFO si = { sizeof(si), SIF_ALL };
    s.ok = ::GetScrollInfo(hwnd, bar, &si);
    if (s.ok) {
        s.nMin = si.nMin;
        s.nMax = si.nMax;
        s.nPos = si.nPos;
        s.nPage = si.nPage;
    }
    return s;
}

void ModuleTree::OnTreePainted()
{
    m_fullPaintQueued = false;
    if (m_paintStale)
        return;   // only the update region was drawn; the rest of the screen still shows the old snapshot's picture
    // Not stale: the whole client area now shows the current state. A few in-process messages per paint (one per
    // visible row); nothing here may throw out of the TreeView's WM_PAINT.
    m_snap.valid = false;
    const HWND t = m_ctrl.m_hWnd;
    m_snap.itemHeight = TreeView_GetItemHeight(t);
    if (m_snap.itemHeight <= 0)
        return;
    const size_t rows = static_cast<size_t>(TreeView_GetVisibleCount(t)) + 1;   // + a partly visible last row
    try {
        m_snap.rows.clear();
        m_snap.expanded.clear();
        for (HTREEITEM h = TreeView_GetFirstVisible(t); h && m_snap.rows.size() < rows; h = TreeView_GetNextVisible(t, h)) {
            m_snap.rows.push_back(h);
            m_snap.expanded.push_back((TreeView_GetItemState(t, h, TVIS_EXPANDED) & TVIS_EXPANDED) ? 1 : 0);
        }
    } catch (...) {
        return;   // out of memory: no snapshot, a click on a stale picture is then swallowed
    }
    m_snap.vert = ReadScroll(t, SB_VERT);
    m_snap.horz = ReadScroll(t, SB_HORZ);
    m_snap.valid = true;
}

void ModuleTree::OnTreePaintStart()
{
    // T10e fix2 (review_T10e re-review 1 O1): a WM_PAINT whose update region covers the whole client area of the
    // visible tree draws all of it from the current state, e.g. switching back to the tab or uncovering the window
    // (T17, review_T10e re-review 2 O1: Expand All again while a job runs is NOT such a case - the hidden tree's
    // update region is dropped, no WM_PAINT follows, and the stale flag stays correct there). The
    // picture is then not stale any more: RepaintTree(false) inside this paint, before the TreeView's BeginPaint, only
    // adds the erase (the TreeView's WM_PAINT draws the rows, not the whole background) and the frame (scroll bars
    // changed while hidden) to this update - nothing is drawn twice - and ends m_paintStale; OnTreePainted then takes
    // the snapshot. A partial paint leaves the flag (the rest of the screen still shows the old picture).
    const HWND t = m_ctrl.m_hWnd;
    if (!m_paintStale || !t || !(m_ctrl.GetStyle() & WS_VISIBLE))
        return;
    RECT rc = {};
    if (!::GetClientRect(t, &rc) || ::IsRectEmpty(&rc))
        return;
    bool full = false;
    HRGN upd = ::CreateRectRgn(0, 0, 0, 0);
    HRGN rest = ::CreateRectRgnIndirect(&rc);
    if (upd && rest && ::GetUpdateRgn(t, upd, FALSE) > NULLREGION)
        full = ::CombineRgn(rest, rest, upd, RGN_DIFF) == NULLREGION;   // client minus update region is empty
    if (upd)
        ::DeleteObject(upd);
    if (rest)
        ::DeleteObject(rest);
    if (full) {
        RepaintTree(false);
        if (m_job.active) {   // T17 (review_T10e re-review 2 O2): counts as a progress repaint, as in RepaintForInput
            m_job.lastPaint = ::GetTickCount();
            m_job.progressPainted = true;
        }
    }
}

UINT ModuleTree::SwallowedDoubleClickAsDown(UINT msg, LPARAM lParam) const
{
    UINT down = 0;
    switch (msg) {
    case WM_LBUTTONDBLCLK: down = WM_LBUTTONDOWN; break;
    case WM_RBUTTONDBLCLK: down = WM_RBUTTONDOWN; break;
    case WM_MBUTTONDBLCLK: down = WM_MBUTTONDOWN; break;
    default: return 0;
    }
    if (down != m_swallowedDown)
        return 0;
    // Within the double-click time and rectangle (centred on the first click) of the swallowed click.
    const DWORD dt = static_cast<DWORD>(::GetMessageTime()) - m_swallowedTime;   // wrap-safe
    if (dt > ::GetDoubleClickTime())
        return 0;
    const int dx = GET_X_LPARAM(lParam) - GET_X_LPARAM(m_swallowedPos);
    const int dy = GET_Y_LPARAM(lParam) - GET_Y_LPARAM(m_swallowedPos);
    if ((dx < 0 ? -dx : dx) * 2 > ::GetSystemMetrics(SM_CXDOUBLECLK) ||
        (dy < 0 ? -dy : dy) * 2 > ::GetSystemMetrics(SM_CYDOUBLECLK))
        return 0;
    return down;
}

bool ModuleTree::ClickMatchesPicture(UINT msg, LPARAM lParam) const
{
    // The click does what it would do on the current picture if the stale picture shows the same thing there:
    //  - in the client area: the same item in that row (an item's indentation and button are its own) with the same
    //    expanded state (button glyph; a click on it toggles), the same row height and horizontal scroll position;
    //  - on the scroll bars (non-client): the same range / page / position of both bars.
    const HWND t = m_ctrl.m_hWnd;
    if (!m_snap.valid || !t)
        return false;
    if (msg == WM_NCLBUTTONDOWN || msg == WM_NCLBUTTONDBLCLK)
        return m_snap.vert == ReadScroll(t, SB_VERT) && m_snap.horz == ReadScroll(t, SB_HORZ);
    const int y = GET_Y_LPARAM(lParam);
    if (y < 0 || TreeView_GetItemHeight(t) != m_snap.itemHeight || ReadScroll(t, SB_HORZ).nPos != m_snap.horz.nPos)
        return false;
    const size_t row = static_cast<size_t>(y / m_snap.itemHeight);
    const HTREEITEM shown = row < m_snap.rows.size() ? m_snap.rows[row] : nullptr;
    HTREEITEM now = TreeView_GetFirstVisible(t);
    for (size_t i = 0; i < row && now; ++i)
        now = TreeView_GetNextVisible(t, now);
    if (shown != now)
        return false;
    if (!now)
        return true;   // empty area below the last item in both
    const bool expanded = (TreeView_GetItemState(t, now, TVIS_EXPANDED) & TVIS_EXPANDED) != 0;
    return expanded == (m_snap.expanded[row] != 0);
}

LRESULT CALLBACK ModuleTree::TreeSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR,
    DWORD_PTR ref)
{
    ModuleTree* self = reinterpret_cast<ModuleTree*>(ref);
    switch (msg) {
    case WM_PAINT: {
        if (!wParam)
            self->OnTreePaintStart();
        const LRESULT r = ::DefSubclassProc(hwnd, msg, wParam, lParam);
        if (!wParam)   // painted to the screen (not into a caller's DC)
            self->OnTreePainted();
        return r;
    }
    // review_T10e S1. Only real input: hovering / WM_SETCURSOR never repaints (that would bring back the repaints
    // the throttle removed while the cursor merely rests on the tree).
    // A click on a stale picture: repaint synchronously; then process it if the old picture showed the same item at
    // that point (the user clicked what is really there), otherwise swallow it (and its button-up): the user sees
    // the current picture now and clicks again. Processing it would select / toggle an item the user did not see
    // there (and TVN_SELCHANGED would switch the other panes to that module).
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK:
    case WM_NCLBUTTONDOWN: case WM_NCLBUTTONDBLCLK:
        // T10e fix2 (review_T10e re-review 1 S1): the second click of a double click whose first click was swallowed
        // is a plain click for the user (they clicked again on what is shown now, or the first click selected nothing):
        // passed on as the button-down, so comctl32 selects instead of toggling the item (NM_DBLCLK -> TVE_TOGGLE).
        // The time / distance checks only confirm what the system's double-click detection already implies (a DBLCLK
        // follows a down of the same button in the same window); WM_NCLBUTTONDBLCLK on a scroll bar acts as a click.
        if (const UINT down = self->SwallowedDoubleClickAsDown(msg, lParam))
            msg = down;
        self->m_swallowUp = 0;
        self->m_swallowedDown = 0;
        if (self->PictureStale()) {
            const bool same = self->ClickMatchesPicture(msg, lParam);   // before the repaint renews the snapshot
            self->RepaintForInput();
            if (!same) {
                switch (msg) {
                case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: self->m_swallowUp = WM_LBUTTONUP; break;
                case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: self->m_swallowUp = WM_RBUTTONUP; break;   // no WM_CONTEXTMENU
                case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: self->m_swallowUp = WM_MBUTTONUP; break;
                default: self->m_swallowUp = WM_NCLBUTTONUP; break;
                }
                switch (msg) {
                case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: self->m_swallowedDown = WM_LBUTTONDOWN; break;
                case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: self->m_swallowedDown = WM_RBUTTONDOWN; break;
                case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: self->m_swallowedDown = WM_MBUTTONDOWN; break;
                default: break;   // non-client: no conversion (see above)
                }
                self->m_swallowedTime = static_cast<DWORD>(::GetMessageTime());
                self->m_swallowedPos = lParam;
                if (msg != WM_NCLBUTTONDOWN && msg != WM_NCLBUTTONDBLCLK && ::GetFocus() != hwnd)
                    ::SetFocus(hwnd);   // what the click would have done anyway
#ifdef _DEBUG
                ++self->m_testSwallowed;
#endif
                return 0;
            }
        }
        break;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_NCLBUTTONUP:
        if (self->m_swallowUp == msg) {
            self->m_swallowUp = 0;
            return 0;
        }
        break;
    // Keys act on the selection (not on a screen position) and the wheel scrolls relative to the current position:
    // repaint first, then process them (the user sees the result on the current picture).
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_CHAR: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        if (self->PictureStale())
            self->RepaintForInput();
        break;
    case WM_NCDESTROY:
        ::RemoveWindowSubclass(hwnd, TreeSubclassProc, kTreeSubclassId);
        break;
    }
    return ::DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT ModuleTree::OnTreeShow(UINT, WPARAM wParam, LPARAM lParam, BOOL&)
{
    // T10e, posted by RunExpandSlice. Only the message of the current hidden state counts (a cancel showed the
    // tree already, and a later slice posted a newer one).
    if (!m_treeHidden || static_cast<UINT>(wParam) != m_showSeq)
        return 0;
    const DWORD now = ::GetTickCount();
    const DWORD since = now - m_job.lastPaint;   // wrap-safe
    if (lParam == 0) {
        // Job still running: repaint for progress at most every kProgressPaintMs. Otherwise the tree is shown
        // without a repaint (the screen keeps the previous picture; nothing is drawn now).
        const bool repaint = since >= kProgressPaintMs;
        if (repaint) {
            m_job.lastPaint = now;
            m_job.progressPainted = true;
        }
        ShowTree(repaint);
        return 0;
    }
    // The job ended (m_job is inactive; its paint fields stay until the next Expand All resets m_job). The final
    // repaint is not issued sooner than kFinalPaintGapMs after a progress repaint of this job: two repaints in
    // quick succession are the case in which the second one waited for the desktop composition (see
    // RunExpandSlice). Without a progress repaint the final one is immediate.
    if (m_job.progressPainted && since < kFinalPaintGapMs && m_hWnd &&
        SetTimer(kPaintTimer, kFinalPaintGapMs - since)) {
        m_paintPending = true;
        ShowTree(false);
        return 0;
    }
    ShowTree(true);
    return 0;
}

void ModuleTree::CancelExpand()
{
    FlushTreePaint();
    if (!m_job.active)
        return;
    m_job.active = false;
    m_job.ops.clear();
    m_job.reveal.clear();
    m_job.opHead = 0;
    if (m_hWnd)
        KillTimer(kExpandTimer);
    // Nothing else to restore: Expand All never turns the TreeView's redraw off (T10c); the DefWindowProc
    // WM_SETREDRAW FALSE of a slice is undone by WM_TREE_SHOW or, before that, by FlushTreePaint above. After a
    // cancel (or a node / depth cap stop) the tree stays as far as the job got: subtrees already expanded through
    // the state bits below a still collapsed ancestor stay expanded and
    // appear expanded when the user expands that ancestor (intended: that work is kept, not undone); nodes populated
    // but not expanded yet stay collapsed.
}

LRESULT ModuleTree::OnTimer(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    if (wParam == kPaintTimer) {
        KillTimer(kPaintTimer);
        if (m_paintPending) {
            m_paintPending = false;
            RepaintTree(false);
        }
        return 0;
    }
    if (wParam != kExpandTimer) {
        bHandled = FALSE;
        return 0;
    }
    if (m_job.active) {
#ifdef _DEBUG
        if (m_testPaused)
            return 0;   // test hook cmd 6: the slices run only through the hook (step) until it resumes
#endif
        RunExpandSlice();
    } else {
        KillTimer(kExpandTimer);
    }
    return 0;
}

// ---------------------------------------------------------------- notifications

LRESULT ModuleTree::OnGetDispInfo(int, LPNMHDR pnmh, BOOL&)
{
    NMTVDISPINFOW* di = reinterpret_cast<NMTVDISPINFOW*>(pnmh);
    const int node = static_cast<int>(di->item.lParam);
    if (!IsValidNode(node) || !m_graph)
        return 0;
    if ((di->item.mask & TVIF_TEXT) && di->item.pszText && di->item.cchTextMax > 0) {
        const std::wstring t = DisplayText(node, Settings::Get().fullPaths);
        ::lstrcpynW(di->item.pszText, t.c_str(), di->item.cchTextMax);
    }
    if (di->item.mask & TVIF_CHILDREN)
        di->item.cChildren = IsNodeExpandable(node) ? 1 : 0;
    return 0;
}

LRESULT ModuleTree::OnItemExpanding(int, LPNMHDR pnmh, BOOL&)
{
    NMTREEVIEWW* tv = reinterpret_cast<NMTREEVIEWW*>(pnmh);
    if ((tv->action & 0x0003) != TVE_EXPAND)   // TVE_ACTIONMASK (not in every SDK)
        return FALSE;
    const int node = static_cast<int>(tv->itemNew.lParam);
    if (!IsNodeExpandable(node))
        return TRUE;   // cycle / leaf: never expands
    try {
        Populate(node);
    } catch (...) {
        // Out of memory while materializing the children: veto this expansion instead of letting bad_alloc escape the
        // WM_NOTIFY handler. Populate reserves room first and only then marks the node populated and adds children, so a
        // throw from that reserve step leaves the node unpopulated and the expansion can be retried. (Populate's own
        // code allocates nowhere else; a throw out of a TVN_GETDISPINFO callback during InsertItem is theoretically
        // possible and would leave the node populated with fewer children - the veto still keeps it from escaping.)
        try {   // building the message can run out of memory again: it must not escape either
            if (IFrameHost* h = Host())
                h->SetStatus(L"Could not expand the node: out of memory.");
        } catch (...) {
        }
        return TRUE;
    }
    return FALSE;
}

LRESULT ModuleTree::OnSelChanged(int, LPNMHDR pnmh, BOOL&)
{
    if (m_clearing || !m_graph)
        return 0;
    NMTREEVIEWW* tv = reinterpret_cast<NMTREEVIEWW*>(pnmh);
    if (!tv->itemNew.hItem)
        return 0;
    const int node = static_cast<int>(tv->itemNew.lParam);
    if (!IsValidNode(node))
        return 0;
    if (IFrameHost* h = Host())
        h->OnModuleSelected(m_graph->Module(m_nodes[node].module).key, ModuleSource::Tree);
    return 0;
}

LRESULT ModuleTree::OnSelectRoot(UINT, WPARAM wParam, LPARAM, BOOL&)
{
    if (m_graph && !m_nodes.empty() && static_cast<UINT>(wParam) == m_generation &&
        !TreeView_GetSelection(m_ctrl.m_hWnd))
        SelectNode(0);
    return 0;
}

LRESULT ModuleTree::OnDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    CancelExpand();
    m_clearing = true;
    m_doc = nullptr;
    m_graph = nullptr;
    m_nodes.clear();
    if (m_ctrl.m_hWnd)
        TreeView_SetImageList(m_ctrl.m_hWnd, nullptr, TVSIL_NORMAL);
    if (m_images) {
        ImageList_Destroy(m_images);
        m_images = nullptr;
    }
    bHandled = FALSE;
    return 0;
}

// ---------------------------------------------------------------- context menu / commands

LRESULT ModuleTree::OnRClick(int, LPNMHDR, BOOL&)
{
    const DWORD pos = ::GetMessagePos();
    POINT screen = { static_cast<short>(LOWORD(pos)), static_cast<short>(HIWORD(pos)) };
    TVHITTESTINFO hit = {};
    hit.pt = screen;
    m_ctrl.ScreenToClient(&hit.pt);
    HTREEITEM h = TreeView_HitTest(m_ctrl.m_hWnd, &hit);
    if (h && (hit.flags & TVHT_ONITEM))
        TreeView_SelectItem(m_ctrl.m_hWnd, h);
    ShowContextMenu(screen);
    return 1;   // handled: no WM_CONTEXTMENU follows
}

LRESULT ModuleTree::OnContextMenu(UINT, WPARAM, LPARAM lParam, BOOL&)
{
    POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
    if (lParam == -1 || (pt.x == -1 && pt.y == -1)) {   // keyboard (Shift+F10 / Apps): below the selected item
        pt.x = pt.y = 0;
        const int sel = SelectedNode();
        RECT rc;
        // The selection may have been scrolled out of view: bring it back first (GetItemRect still succeeds
        // for an item outside the client area), then clamp to the client rectangle (partly visible item,
        // item wider than the pane, horizontal scroll).
        if (sel >= 0 && m_nodes[sel].item) {
            TreeView_EnsureVisible(m_ctrl.m_hWnd, m_nodes[sel].item);
            if (TreeView_GetItemRect(m_ctrl.m_hWnd, m_nodes[sel].item, &rc, TRUE)) {
                pt.x = rc.left;
                pt.y = rc.bottom;
            }
        }
        RECT client = {};
        m_ctrl.GetClientRect(&client);
        if (client.right > client.left && client.bottom > client.top) {
            if (pt.x < client.left) pt.x = client.left;
            if (pt.x > client.right - 1) pt.x = client.right - 1;
            if (pt.y < client.top) pt.y = client.top;
            if (pt.y > client.bottom - 1) pt.y = client.bottom - 1;
        }
        m_ctrl.ClientToScreen(&pt);
    }
    ShowContextMenu(pt);
    return 0;
}

void ModuleTree::ShowContextMenu(POINT screen)
{
    HMENU bar = ::LoadMenuW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDR_TREE_CONTEXT));
    if (!bar)
        return;
    HMENU menu = ::GetSubMenu(bar, 0);
    const int sel = m_graph ? SelectedNode() : -1;
    const bool any = !m_nodes.empty();
    bool file = false, library = false;
    if (sel >= 0) {
        const DepModule& m = m_graph->Module(m_nodes[sel].module);
        file = !m.IsMissing() && !m.path.empty();
        // T20: Copy Library asks the document of THIS view (I9): grayed for a missing / api-set virtual / file-less module
        IFrameHost* host = Host();
        Document* doc = host ? host->CurrentDocument() : nullptr;
        library = doc && !ui::LibraryFilePath(doc->FindModule(m.key)).empty();
    }
    const UINT on = MF_BYCOMMAND | MF_ENABLED, off = MF_BYCOMMAND | MF_GRAYED;
    ::EnableMenuItem(menu, IDM_VIEW_EXPAND_ALL, any ? on : off);
    ::EnableMenuItem(menu, IDM_VIEW_COLLAPSE_ALL, any ? on : off);
    ::EnableMenuItem(menu, IDM_TREE_COPY_NAME, sel >= 0 ? on : off);
    static const UINT fileCmds[] = { IDM_TREE_COPY_PATH, IDM_TREE_OPEN_FOLDER, IDM_TREE_OPEN_PEVIEWER,
                                     IDM_TREE_ANALYZE_MODULE, IDM_TREE_PROPERTIES };
    for (UINT id : fileCmds)
        ::EnableMenuItem(menu, id, file ? on : off);
    ::EnableMenuItem(menu, IDM_TREE_COPY_LIBRARY, library ? on : off);
    // T21: "Copy All Dependencies to Folder..." (with its separator, the last two items) belongs to the ROOT node only;
    // enabled when THIS view has a finished document (the frame re-checks everything when the posted command runs).
    // "Root" = the tree's top-level node (parent < 0; only Build's AddNode(-1, ...) creates one). module == 0 alone is
    // not enough: the main module re-appears as a cycle child (cycle == true, parent >= 0) when a dependency imports
    // it back, and that child keeps the ordinary non-root menu.
    const bool rootNode = sel >= 0 && m_nodes[sel].parent < 0 && m_nodes[sel].module == 0;
    if (rootNode) {
        IFrameHost* host = Host();
        ::EnableMenuItem(menu, IDM_DOC_COPY_DEPS, (host && host->CurrentDocument()) ? on : off);
        // T24a: the root (the analyzed file itself) drops Copy Name / Copy Path / Copy Library / Open Containing
        // Folder / Analyze This Module; then collapse leading / trailing / doubled separators left behind.
        static const UINT rootHidden[] = { IDM_TREE_COPY_NAME, IDM_TREE_COPY_PATH, IDM_TREE_COPY_LIBRARY,
                                           IDM_TREE_OPEN_FOLDER, IDM_TREE_ANALYZE_MODULE };
        for (UINT id : rootHidden)
            ::DeleteMenu(menu, id, MF_BYCOMMAND);
        bool prevSep = true;   // a separator at position 0 is dropped
        for (int i = 0; i < ::GetMenuItemCount(menu);) {
            const bool isSep = (::GetMenuState(menu, static_cast<UINT>(i), MF_BYPOSITION) & MF_SEPARATOR) != 0;
            if (isSep && prevSep) {
                ::DeleteMenu(menu, static_cast<UINT>(i), MF_BYPOSITION);
                continue;
            }
            prevSep = isSep;
            ++i;
        }
        const int tail = ::GetMenuItemCount(menu) - 1;
        if (tail >= 0 && (::GetMenuState(menu, static_cast<UINT>(tail), MF_BYPOSITION) & MF_SEPARATOR))
            ::DeleteMenu(menu, static_cast<UINT>(tail), MF_BYPOSITION);
    } else {
        ::DeleteMenu(menu, IDM_DOC_COPY_DEPS, MF_BYCOMMAND);
        const int last = ::GetMenuItemCount(menu) - 1;
        if (last >= 0 && (::GetMenuState(menu, static_cast<UINT>(last), MF_BYPOSITION) & MF_SEPARATOR))
            ::DeleteMenu(menu, static_cast<UINT>(last), MF_BYPOSITION);
    }
    const UINT cmd = ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN,
        screen.x, screen.y, 0, m_hWnd, nullptr);
    ::DestroyMenu(bar);
    if (cmd)
        SendMessage(WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
}

LRESULT ModuleTree::OnCommand(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    const UINT id = LOWORD(wParam);
    switch (id) {
    case IDM_VIEW_EXPAND_ALL:
        ExpandAll();
        return 0;
    case IDM_VIEW_COLLAPSE_ALL:
        CollapseAll();
        return 0;
    case IDM_TREE_COPY_LIBRARY:
        CopyLibrary();
        return 0;
    case IDM_DOC_COPY_DEPS:   // T21: a frame command for THIS view's document (mdi_design 5.3: posted by view id)
        if (IFrameHost* h = Host())
            h->PostDocCommand(IDM_DOC_COPY_DEPS);
        return 0;
    case IDM_TREE_COPY_NAME:
    case IDM_TREE_COPY_PATH:
    case IDM_TREE_OPEN_FOLDER:
    case IDM_TREE_OPEN_PEVIEWER:
    case IDM_TREE_ANALYZE_MODULE:
    case IDM_TREE_PROPERTIES:
        break;
    default:
        bHandled = FALSE;
        return 0;
    }
    const int sel = m_graph ? SelectedNode() : -1;
    if (sel < 0)
        return 0;
    const DepModule& m = m_graph->Module(m_nodes[sel].module);
    if (id == IDM_TREE_COPY_NAME) {
        CopyText(DisplayText(sel, false));
        return 0;
    }
    if (m.IsMissing() || m.path.empty())
        return 0;   // grayed in the menu; also guards a direct WM_COMMAND
    const std::wstring path = m.path;   // copy: Analyze / Properties may run a message loop
    HWND owner = Host() ? Host()->FrameWindow() : m_hWnd;
    switch (id) {
    case IDM_TREE_COPY_PATH:
        CopyText(path);
        break;
    case IDM_TREE_OPEN_FOLDER:   // ShellPath: the 64-bit Explorer has no "Sysnative" (32-bit build; review_T21 O-R3)
        ::ShellExecuteW(owner, nullptr, L"explorer.exe", (L"/select,\"" + ui::ShellPath(path) + L"\"").c_str(),
            nullptr, SW_SHOWNORMAL);
        break;
    case IDM_TREE_OPEN_PEVIEWER: {
        const std::wstring viewer = util::ExpandEnv(Settings::Get().peViewerPath);
        if (viewer.empty()) {
            ::MessageBoxW(owner, L"No PE viewer is configured.\n\nSet one in Options > Settings...",
                L"Open with PE Viewer", MB_OK | MB_ICONINFORMATION);
            break;
        }
        const INT_PTR r = reinterpret_cast<INT_PTR>(::ShellExecuteW(owner, nullptr, viewer.c_str(),
            (L"\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL));
        if (r <= 32)
            ::MessageBoxW(owner, (L"Cannot start the PE viewer:\n" + viewer).c_str(), L"Open with PE Viewer",
                MB_OK | MB_ICONWARNING);
        break;
    }
    case IDM_TREE_ANALYZE_MODULE:
        if (IFrameHost* h = Host())
            h->RequestOpen(path);
        break;
    case IDM_TREE_PROPERTIES:
        Dialogs::ShowProperties(owner, path, Host());   // T20 (I9): the module is resolved in THIS view's document
        break;
    }
    return 0;
}

void ModuleTree::CopyText(const std::wstring& text)
{
    ui::CopyTextToClipboard(m_hWnd, text);   // shared helper (Clipboard.h)
}

// "Copy Library" (T20): the file of the selected module goes to the clipboard as CF_HDROP + Preferred DropEffect = copy
// (Explorer can paste it). I9: the module is looked up in the document of THIS pane's view (Host()->CurrentDocument()),
// never through GetFrameHost() (the published view); the command re-checks the selection and the document because it is
// also reachable through a plain WM_COMMAND. The status text goes to this view (Host()->SetStatus).
void ModuleTree::CopyLibrary()
{
    IFrameHost* host = Host();
    Document* doc = host ? host->CurrentDocument() : nullptr;
    const int sel = (doc && m_graph) ? SelectedNode() : -1;
    try {
        if (sel < 0) {
            if (host)   // no document = the analysis is running / queued / failed (as in ModuleList)
                host->SetStatus(doc ? L"Copy Library: no module is selected."
                                    : L"Copy Library: no module data (the analysis is not finished).");
            return;
        }
        std::vector<std::wstring> paths;
        paths.push_back(ui::LibraryFilePath(doc->FindModule(m_graph->Module(m_nodes[sel].module).key)));
        const ui::LibraryCopy r = ui::CopyLibraryFiles(m_hWnd, paths);
        host->SetStatus(ui::LibraryCopyMessage(r));
    } catch (...) {
        try {   // building / storing the message can run out of memory again: it must not escape the handler
            if (host)
                host->SetStatus(L"Copy Library: not enough memory.");
        } catch (...) {
        }
    }
}

// ---------------------------------------------------------------- Debug-only test hook

// WM_COPYDATA to the pane window (class DW32.ModuleTree), dwData = 0x54310000 | cmd << 8 | flags, lpData = UTF-16
// text (no terminator needed). 0 = not handled. Release builds have neither the handler nor the map entry
// (WM_COPYDATA then goes to the default window procedure).
//   cmd 1 FindNext(text, flags & 1 matchPath, flags & 2 fromStart) -> 0x101 found / 0x100 not found
//   cmd 2 SelectModule(text)                                       -> 0x101 / 0x100
//   cmd 3 number of tree nodes created (lazily)                    -> 0x10000000 + count
//   cmd 4 Expand All job running                                   -> 0x101 / 0x100
//   cmd 5 number of pre-order entries (search space)               -> 0x10000000 + count
//   cmd 6 Expand All slices (T10e fix1): flags 1 pause (WM_TIMER runs no slice), 0 resume, 2 run one slice now
//         (paused or not; the slice ends as usual: tree hidden, WM_TREE_SHOW posted), 4 mark the visible tree's picture
//         stale without changing anything (= ShowTree(false) after a slice that changed no visible row; comctl32 scrolls
//         on every shown TVE_EXPAND, so such a slice cannot be produced on purpose) -> 0x101 job running / 0x100
//   cmd 7 picture state (T10e fix1)                                -> 0x10000000 + bits: 1 job running,
//         2 m_treeHidden, 4 m_paintStale, 8 m_paintPending, 0x10 m_fullPaintQueued, 0x20 TreeView WS_VISIBLE,
//         0x40 paused (cmd 6), 0x80 PictureStale(), 0x100 snapshot valid
//   cmd 8 input counters (T10e fix1) -> 0x10000000 + (RepaintForInput calls & 0xFFF) << 12 + (swallowed clicks & 0xFFF)
#ifdef _DEBUG
LRESULT ModuleTree::OnCopyData(UINT, WPARAM, LPARAM lParam, BOOL& bHandled)
{
    const COPYDATASTRUCT* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
    if (!cds || (cds->dwData & 0xFFFF0000) != 0x54310000) {
        bHandled = FALSE;
        return 0;
    }
    const UINT cmd = static_cast<UINT>((cds->dwData >> 8) & 0xFF);
    const UINT flags = static_cast<UINT>(cds->dwData & 0xFF);
    std::wstring text;
    if (cds->lpData && cds->cbData >= sizeof(wchar_t))
        text.assign(static_cast<const wchar_t*>(cds->lpData), cds->cbData / sizeof(wchar_t));
    while (!text.empty() && text.back() == L'\0')
        text.pop_back();
    ::OutputDebugStringW((L"DW32_T10_TEST_HOOK cmd " + std::to_wstring(cmd) + L"\n").c_str());
    switch (cmd) {
    case 1: return 0x100 | (FindNext(text, (flags & 1) != 0, (flags & 2) != 0) ? 1 : 0);
    case 2: return 0x100 | (SelectModule(text) ? 1 : 0);
    case 3: return 0x10000000 + static_cast<LRESULT>(m_nodes.size());
    case 4: return 0x100 | (m_job.active ? 1 : 0);
    case 5: return 0x10000000 + static_cast<LRESULT>(m_preorder.size());
    case 6:
        if (flags & 4) {
            if (m_ctrl.m_hWnd && (m_ctrl.GetStyle() & WS_VISIBLE))
                m_paintStale = true;   // as ShowTree(false) after a slice that changed no visible row
        } else if (flags & 2) {
            if (m_job.active)
                RunExpandSlice();
        } else {
            m_testPaused = (flags & 1) != 0;
        }
        return 0x100 | (m_job.active ? 1 : 0);
    case 7: {
        LRESULT bits = (m_job.active ? 1 : 0) | (m_treeHidden ? 2 : 0) | (m_paintStale ? 4 : 0) |
            (m_paintPending ? 8 : 0) | (m_fullPaintQueued ? 0x10 : 0) |
            ((m_ctrl.m_hWnd && (m_ctrl.GetStyle() & WS_VISIBLE)) ? 0x20 : 0) | (m_testPaused ? 0x40 : 0) |
            (PictureStale() ? 0x80 : 0) | (m_snap.valid ? 0x100 : 0);
        return 0x10000000 + bits;
    }
    case 8:
        return 0x10000000 + (static_cast<LRESULT>(m_testInputRepaints & 0xFFF) << 12) + (m_testSwallowed & 0xFFF);
    default: return 0;
    }
}
#endif  // _DEBUG
