// DocView.h - one document view = one tab (T18b2 / T18b3, internal design notes 1.4 / 2.1 / 2.2 / 2.4 / 3.1):
// the Document, the three splitters, the four panes (ModuleTree, SymbolList x2, ModuleList) and an explanation
// page (DocMessagePage) of ONE analysed file, in one child window of class DW32.DocView. The frame (CMainFrame)
// owns one DocView per tab (std::vector<std::unique_ptr<DocView>>); the views are the pages of the tab view
// (CDocTabView, DocTabs.h) and are created / destroyed ONLY by the frame's idle executor (and its WM_DESTROY).
//
// Responsibilities (frame = CMainFrame):
//   * DocView owns the Document (by value) and the panes. Document::Open is given the DocView HWND, so the worker
//     posts WM_APP_ANALYSIS_PROGRESS / DONE / FAILED here; the view forwards every one of them to
//     CMainFrame::OnViewAnalysisMsg(*this, ...) - the open / ready / failed logic (broadcasts, MRU, title, status,
//     tab text, deferral during a broadcast, concurrency limit) stays in the frame.
//   * DocView implements IFrameHost and is the Host() of its four panes (mdi_design 2.2, left column). Per-view
//     state lives here: SelectedModule (m_selected), the running Refresh path (m_refreshPath), the "analysis
//     result lost" flag (T17b1 R1-2), the view state machine (ViewState, mdi_design 2.4), the path / same-file key /
//     file identity of the tab, the last status text of the view (m_status: shown again when the tab becomes active)
//     and the focus memory. Frame-wide services (RequestOpen, status bar, modeless windows, FrameWindow, frame
//     commands) are forwarded to the frame. The frame keeps implementing IFrameHost for GetFrameHost() (the
//     "published view" facade: Extras / Dialogs / modeless viewers).
//   * Display: the splitters while the view has a model (Ready / Incomplete) or re-analyses one; the explanation
//     page (DW32.DocMessage) while Queued, during the first analysis, after a failure and when a queued analysis
//     was cancelled (mdi_design 1.4).
//   * Dispatch counting (mdi_design 1.4, M1 / I11): every message the DocView or one of its panes processes is
//     counted (DispatchScope). DispatchDepth() = this view + its panes, TotalDispatchDepth() = all views. The pane
//     wrapper Counted<P> overrides the virtual ProcessWindowMessage (ATL's WindowProc and CContainedWindow reach a
//     pane only through it), so the pane sources are unchanged. Splitters, the message page and the panes'
//     TreeView / ListView controls are not counted. Release builds keep the counters (the frame's guards use them);
//     Debug builds expose them as WM_APP_TEST 22 and check them with DW32_VERIFY (FrameHost.h; WM_APP_TEST 23).
//   * A pane must not rely on the parent chain for WM_COMMAND / WM_NOTIFY to the frame: the splitters forward them
//     up to this view, which drops them (review_T18b2 O2). Use Host() (PostDocCommand for frame commands).
#pragma once
#include "Wtl.h"
#include "FrameHost.h"
#include "Document.h"
#include "ModuleTree.h"
#include "SymbolList.h"
#include "ModuleList.h"
#include <string>

namespace Settings { struct Data; }
class CMainFrame;

// Message-dispatch depth of one view (the view window + its four panes) and of all views together.
// UI thread only (no atomics needed).
struct DispatchCounter {
    int depth = 0;         // this view + its panes
    static int s_total;    // every view (DocView::TotalDispatchDepth)
};

// RAII: counts one message dispatch (constructed on entry to ProcessWindowMessage, released on every exit path).
class DispatchScope
{
public:
    explicit DispatchScope(DispatchCounter& c) noexcept : m_c(c) { ++m_c.depth; ++DispatchCounter::s_total; }
    ~DispatchScope() { --m_c.depth; --DispatchCounter::s_total; }
    DispatchScope(const DispatchScope&) = delete;
    DispatchScope& operator=(const DispatchScope&) = delete;

private:
    DispatchCounter& m_c;
};

// Pane wrapper (mdi_design 1.4): counts every message the pane's message map processes. P is ModuleTree,
// SymbolList or ModuleList; their sources are not touched.
template <class P>
class Counted final : public P
{
public:
    explicit Counted(DispatchCounter& c) noexcept : m_counter(c) {}

    BOOL ProcessWindowMessage(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, LRESULT& lResult,
                              DWORD dwMsgMapID = 0) override
    {
        DispatchScope scope(m_counter);
        return P::ProcessWindowMessage(hWnd, uMsg, wParam, lParam, lResult, dwMsgMapID);
    }

private:
    DispatchCounter& m_counter;
};

// File identity used by the "same file is already open" check (mdi_design 6.4 step 5). usable only on NTFS with a
// non-zero 64-bit file index; otherwise the check is by path only.
struct FileIdent {
    DWORD volume = 0;
    ULONGLONG index = 0;
    ULONGLONG size = 0;
    ULONGLONG lastWrite = 0;
    bool usable = false;
};
// Reads the identity of an existing file (CreateFileW FILE_READ_ATTRIBUTES + GetFileInformationByHandle +
// GetVolumeInformationByHandleW, all Vista+ kernel32). false = could not be read (then 'out->usable' is false).
bool QueryFileIdent(const std::wstring& path, FileIdent* out) noexcept;

// The explanation page of a view (mdi_design 1.4): centred text, shown instead of the splitters while the view is
// queued, analysing for the first time, failed or cancelled. Class name differs from DW32.WelcomeView (tests).
class DocMessagePage : public ATL::CWindowImpl<DocMessagePage>
{
public:
    DECLARE_WND_CLASS_EX(L"DW32.DocMessage", CS_HREDRAW | CS_VREDRAW, COLOR_WINDOW)

    BEGIN_MSG_MAP(DocMessagePage)
        MESSAGE_HANDLER(WM_PAINT, OnPaint)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBkgnd)
    END_MSG_MAP()

    void SetFont(HFONT hFont);                 // not owned (the frame's UI font)
    void SetText(const std::wstring& text);    // may throw std::bad_alloc

private:
    LRESULT OnPaint(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL& bHandled);

    HFONT m_font = nullptr;
    std::wstring m_text;
};

// mdi_design 2.4. The numeric values are WM_APP_TEST 15's answer.
enum class ViewState : int {
    None = 0,         // created, nothing started yet
    Queued = 1,       // waiting for an analysis slot (MaxConcurrentAnalyses)
    Analyzing = 2,
    Ready = 3,
    Incomplete = 4,   // cancelled while analysing: the partial graph is the model
    Failed = 5,
    Cancelled = 6,    // cancelled while queued (never started; F5 queues it again)
};

class DocView : public ATL::CWindowImpl<DocView, ATL::CWindow,
                    ATL::CWinTraits<WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0> >,
                public IFrameHost
{
    friend class CMainFrame;   // the frame drives the per-view state below (open / finish / fail / refresh)

public:
    // Class name: a contract with the GUI tests (mdi_design 7.1).
    DECLARE_WND_CLASS_EX(L"DW32.DocView", 0, COLOR_WINDOW)

    DocView(CMainFrame& frame, UINT id);
    ~DocView();
    DocView(const DocView&) = delete;
    DocView& operator=(const DocView&) = delete;

    // Creates the (hidden) view window as a child of hParent (the tab view), the three splitters, the four panes
    // (layout: m_hSplitMain( m_vSplit( m_tree | m_hSplitSym( m_imports / m_exports ) ) / m_modules )) and the
    // message page. The splitter ratios (permille) are applied by the splitters on their first non-empty WM_SIZE.
    // false = a window could not be created (the caller destroys the view; nothing was started).
    bool CreateView(HWND hParent, UINT dpi, int splitMainPermille, int splitTreePermille, int splitSymPermille);

    // ---- pane hooks for the whole view (FrameHost.h 3. / 4.) ----
    void ApplyFont(HFONT listFont);
    void SetUiFont(HFONT uiFont);   // the message page
    void OnSettingsChanged();
    void OnDpiChanged(UINT dpi);
    void SetupSplitterMetrics(UINT dpi);
    void SaveRatios(Settings::Data& s) const;   // splitter ratios (permille) of a laid-out view (no allocation)
    // Ratios (permille) of a laid-out view; false = never laid out (keep the caller's defaults).
    bool GetRatios(int* splitMain, int* splitTree, int* splitSym) const;
    // FrameHost.h 2a, part (a): this view's four panes, in the order tree, imports, exports, modules.
    void NotifyPanes(DocChange phase, Document* doc);
    void ShowDocumentInPanes();   // tree / module list rebuild from the analysed document (FinishOpen)
    void ClearPanes();            // drop every pane's reference to the document

    // ---- display (mdi_design 1.4) ----
    void ShowSplitters();                          // hides the message page
    void ShowMessage(const std::wstring& text);    // shows the message page with 'text'; may throw std::bad_alloc
    bool ShowsSplitters() const { return m_showSplitters; }
    // Focus memory (mdi_design 1.4): remembers the focused child before the tab is deactivated; WM_SETFOCUS gives
    // the focus back to it (default: the splitter chain, as before T18b3).
    void RememberFocus() noexcept;

    // ---- identity / state (read by the frame and the tab view) ----
    UINT Id() const { return m_id; }
    ViewState State() const { return m_state; }
    bool IsBusy() const { return m_state == ViewState::Queued || m_state == ViewState::Analyzing; }
    bool HasModel() const { return m_state == ViewState::Ready || m_state == ViewState::Incomplete; }
    const std::wstring& Path() const { return m_path; }        // full path of the tab's file (also while queued)
    const std::wstring& TabTooltip() const { return m_path; }  // CDocTabView tooltip (lives as long as the view)
    const std::wstring& StatusText() const { return m_status; }

    // ---- dispatch counting (see the header comment) ----
    int DispatchDepth() const { return m_dispatch.depth; }
    static int TotalDispatchDepth() { return DispatchCounter::s_total; }

    // ---- IFrameHost: the Host() of this view's panes (mdi_design 2.2, left column) ----
    Document* CurrentDocument() override { return (m_doc.IsOpen() && !m_doc.IsBusy()) ? &m_doc : nullptr; }
    void OnModuleSelected(const std::wstring& module, ModuleSource source) override;
    void RequestSelectInTree(const std::wstring& module) override;
    void RequestOpen(const std::wstring& path) override;   // -> the frame (queued: new tab or switch)
    void SetStatus(const std::wstring& text) override;      // this view's status; the status bar while active
    const std::wstring& SelectedModule() const override { return m_selected; }
    void AddModeless(HWND hDlg) override;                   // -> the frame
    void RemoveModeless(HWND hDlg) override;                // -> the frame
    HWND FrameWindow() const override;                      // the frame (dialog owner, CLOSE CONTRACT)
    ModuleTree* ActiveTree() override { return &m_tree; }
    void PostDocCommand(UINT cmd) override;                 // WM_APP_TAB_COMMAND(cmd, m_id) to the frame

    // The view's message map, counted (DispatchScope). Written out instead of BEGIN_MSG_MAP so that the count
    // wraps every handler (review_T18b2 D1: new handlers go into this switch): WM_SIZE / WM_SETFOCUS /
    // WM_ERASEBKGND and the three analysis messages (forwarded to CMainFrame::OnViewAnalysisMsg).
    BOOL ProcessWindowMessage(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, LRESULT& lResult,
                              DWORD dwMsgMapID = 0) override;

    // ---- model and panes ----
    Document m_doc;

private:
    CMainFrame& m_frame;
    const UINT m_id;              // process-unique, never reused (mdi_design 2.1): messages / requests use it
    DispatchCounter m_dispatch;   // declared before the panes: they keep a reference to it

public:
    Counted<ModuleTree> m_tree{ m_dispatch };
    Counted<SymbolList> m_imports{ m_dispatch };
    Counted<SymbolList> m_exports{ m_dispatch };
    Counted<ModuleList> m_modules{ m_dispatch };

private:
    void LayoutChildren();

    WTL::CHorSplitterWindow m_hSplitMain;   // top: m_vSplit, bottom: m_modules
    WTL::CSplitterWindow m_vSplit;          // left: m_tree, right: m_hSplitSym
    WTL::CHorSplitterWindow m_hSplitSym;    // top: m_imports, bottom: m_exports
    DocMessagePage m_message;
    bool m_showSplitters = false;
    HWND m_lastFocus = nullptr;   // RememberFocus

    // ---- per-view state driven by the frame ----
    ViewState m_state = ViewState::None;
    std::wstring m_path;          // full path given to Document::Open (title / tooltip / status)
    std::wstring m_key;           // same-file key: util::NormalizeKey(GetLongPathNameW(path)) (mdi_design 6.4)
    FileIdent m_fileId;           // identity when the tab was opened (file-ID candidate test, mdi_design 6.4)
    std::wstring m_status;        // last status text of this view
    std::wstring m_selected;      // SelectedModule()
    std::wstring m_refreshPath;   // path of a running Refresh ("Refreshed: " status when done)
    // T17b1 R1-2: a DONE / FAILED of the current analysis could neither be deferred nor re-posted
    // (CMainFrame::DeferAnalysisMsg); the frame's idle executor closes the stuck "busy" document.
    bool m_analysisLost = false;
    UINT m_lostGeneration = 0;    // Document generation at that moment
};
