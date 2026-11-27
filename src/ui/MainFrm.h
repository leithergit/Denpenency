// MainFrm.h - the main frame window (T8): menu / rebar+toolbar / 4-pane status bar / tab view with one document
// view per tab (T18b3) / welcome view / DPI / drag&drop / MRU / UpdateUI / placement persistence.
//
// Notes for T10-T15 (none of them needs to edit this file. T9 implemented Document.* and the frame side of the
// asynchronous analysis - messages, generation check, busy UI, Shutdown, FrameHost.h 6. - and added here:
// File > Cancel Analysis (Ctrl+Break), analysis messages deferred during a broadcast, settings-change
// re-analysis, the "N modules, M problems (K benign), X ms" panes, the Shutdown-timeout exit path
// (WorkersAbandoned + App.cpp); ratified in DECISIONS 2026-11-13):
//  * Panes (ModuleTree, SymbolList x2, ModuleList) are self-contained container windows that own their
//    TreeView / ListView child and handle their own WM_NOTIFY. Nobody forwards notifications to the frame.
//  * Panes / dialogs report their own state; a false return means cancelled (the frame shows no message; T17b1).
//  * Context-menu commands (IDM_TREE_*, IDM_LIST_*) are handled by the pane that shows the popup: pass the
//    pane's own HWND to TrackPopupMenu so the WM_COMMAND arrives in the pane's message map.
//  * Events between panes, dialogs and the frame go through IFrameHost (FrameHost.h, the contract is documented
//    there).
//
// T18b3 (multi-tab, internal design notes):
//  * One DocView (DocView.h: Document + splitters + panes + message page) per tab, owned by m_views; the tab
//    strip is m_tabs (CDocTabView, DocTabs.h). m_active = the visible tab (always in sync with the tab strip, I12);
//    m_published = the view the GetFrameHost() facade and the modeless windows currently follow (changes only in
//    the idle executor, after a (b) Closing; FrameHost.h 2a, I13).
//  * Structural work - opening tabs, closing tabs, starting queued analyses, publishing - is only REQUESTED by
//    handlers (RequestCloseView, EnqueueOpen, DeferRefresh, MarkStartQueued, OnTabActivated, RequestIdleWork: all
//    noexcept) and EXECUTED by RunPendingWork(), whose only caller is OnIdle (I1 / I11, FrameHost.h 5.).
//  * Closing a tab never blocks (Document::Retire + m_reaper); the exit shares one 5000 ms budget (OnDestroy).
#pragma once
#include "Wtl.h"
#include "resource.h"
#include "FrameHost.h"
#include "Document.h"
#include "DocView.h"
#include "DocTabs.h"
#include "WelcomeView.h"
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

// Recent-file list bound to the "Open Recent" submenu. Persistence goes through Settings (INI), never the
// registry (ReadFromRegistry / WriteToRegistry are not used).
class CRecentFiles : public WTL::CRecentDocumentListBase<CRecentFiles, 1024, IDM_FILE_RECENT_FIRST, IDM_FILE_RECENT_LAST>
{
public:
    // Index in m_arrDocs (oldest first) for a menu id; -1 if out of range.
    int IndexFromId(int id) const
    {
        int idx = m_arrDocs.GetSize() - (id - IDM_FILE_RECENT_FIRST) - 1;
        return (idx >= 0 && idx < m_arrDocs.GetSize()) ? idx : -1;
    }
    // RemoveFromList() has no bounds check in WTL: guard it.
    bool RemoveById(int id)
    {
        return IndexFromId(id) >= 0 && RemoveFromList(id) != FALSE;
    }
};

class CMainFrame : public WTL::CFrameWindowImpl<CMainFrame>,
                   public WTL::CUpdateUI<CMainFrame>,
                   public WTL::CMessageFilter,
                   public WTL::CIdleHandler,
                   public IFrameHost
{
    friend class CDocTabView;   // its TCN_SELCHANGING / middle-click handlers use the guards and requests below

public:
    // Window class name is a contract with tools\smoke_gui.ps1. Menu / accelerator / title are loaded in
    // CreateFrame() (resource id 0 = no implicit LoadMenu/LoadString/LoadIcon by WTL).
    DECLARE_FRAME_WND_CLASS_EX(L"Dependencies.MainWnd", 0, CS_HREDRAW | CS_VREDRAW, COLOR_WINDOW)

    typedef WTL::CFrameWindowImpl<CMainFrame> BaseFrame;

    CMainFrame();

    // Creates and shows the frame. 'initialFiles' (command line, may be empty) are queued right after the window
    // is up (at most kMaxBatchOpen).
    HWND CreateFrame(int nCmdShow, const std::vector<std::wstring>& initialFiles);

    // T9-fix (review_T9 general-1): true after WM_DESTROY when a Document / the reaper could not join an analysis
    // or disposer thread (still running). wWinMain then ends with ExitProcess(0), skipping the CRT static teardown.
    bool WorkersAbandoned() const { return m_workersAbandoned; }

    // ---- IFrameHost (see FrameHost.h for the contract): the facade of GetFrameHost() (mdi_design 2.2, right
    // column): the published view.
    Document* CurrentDocument() override { return m_published ? m_published->CurrentDocument() : nullptr; }
    void OnModuleSelected(const std::wstring& module, ModuleSource source) override;
    void RequestSelectInTree(const std::wstring& module) override;
    void RequestOpen(const std::wstring& path) noexcept override;   // queued (EnqueueOpen)
    void SetStatus(const std::wstring& text) override;   // status bar (+ the active view's status text)
    const std::wstring& SelectedModule() const override;
    void AddModeless(HWND hDlg) override;
    void RemoveModeless(HWND hDlg) override;
    HWND FrameWindow() const override { return m_hWnd; }
    ModuleTree* ActiveTree() override { return m_published ? &m_published->m_tree : nullptr; }
    void PostDocCommand(UINT cmd) override;

    // A view's status text changed (DocView::SetStatus): shown when it is the active tab.
    void ViewStatusChanged(DocView& v);

    BOOL PreTranslateMessage(MSG* pMsg) override;
    BOOL OnIdle() override;

    BEGIN_UPDATE_UI_MAP(CMainFrame)
        UPDATE_ELEMENT(IDM_VIEW_STATUSBAR, UPDUI_MENUPOPUP)
        UPDATE_ELEMENT(IDM_VIEW_FULLPATHS, UPDUI_MENUPOPUP | UPDUI_TOOLBAR)
        UPDATE_ELEMENT(IDM_VIEW_UNDECORATE, UPDUI_MENUPOPUP | UPDUI_TOOLBAR)
        UPDATE_ELEMENT(IDM_OPT_TREE_CHILDONLY, UPDUI_MENUPOPUP)
        UPDATE_ELEMENT(IDM_OPT_TREE_DIRECTRECURSIVE, UPDUI_MENUPOPUP)
        UPDATE_ELEMENT(IDM_OPT_TREE_RECURSIVE, UPDUI_MENUPOPUP)
        // disabled while the active tab is busy (UpdateDocUi); handlers re-check for accelerators
        UPDATE_ELEMENT(IDM_FILE_REFRESH, UPDUI_MENUPOPUP | UPDUI_TOOLBAR)
        UPDATE_ELEMENT(IDM_FILE_CANCEL, UPDUI_MENUPOPUP)   // T9: enabled only WHILE the active tab is busy
        UPDATE_ELEMENT(IDM_FILE_EXPORT, UPDUI_MENUPOPUP | UPDUI_TOOLBAR)   // T19: toolbar button too
        UPDATE_ELEMENT(IDM_VIEW_PROBLEMS, UPDUI_MENUPOPUP | UPDUI_TOOLBAR)
        UPDATE_ELEMENT(IDM_VIEW_MANIFEST, UPDUI_MENUPOPUP)
        UPDATE_ELEMENT(IDM_FILE_CLOSE_ALL, UPDUI_MENUPOPUP)   // T18b3: >= 1 tab
        UPDATE_ELEMENT(IDM_VIEW_NEXT_TAB, UPDUI_MENUPOPUP)    // T18b3: >= 2 tabs
        UPDATE_ELEMENT(IDM_VIEW_PREV_TAB, UPDUI_MENUPOPUP)
        // T21 (UpdateCopyUi): Copy Deps = the active tab has a finished document; Copy Library = its tree's selected module
        // has a file (the same rule as the tree's context menu item)
        UPDATE_ELEMENT(IDM_DOC_COPY_DEPS, UPDUI_MENUPOPUP | UPDUI_TOOLBAR)
        UPDATE_ELEMENT(IDM_TREE_COPY_LIBRARY, UPDUI_TOOLBAR)
    END_UPDATE_UI_MAP()

    enum { kTabsCtrlId = 0xE910 };   // the tab view's control id (WM_NOTIFY TBVN_*)

    BEGIN_MSG_MAP(CMainFrame)
        MESSAGE_HANDLER(WM_CREATE, OnCreate)
        // WM_DESTROY MUST be handled here, BEFORE the chains: WTL's own OnDestroy calls PostQuitMessage(1)
        // for top-level windows (exit code 1 would fail the smoke test).
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        // T-EXIT: WM_CLOSE while a modal dialog of this thread is up is deferred (OnClose).
        MESSAGE_HANDLER(WM_CLOSE, OnClose)
        MESSAGE_HANDLER(WM_TIMER, OnTimer)
        MESSAGE_HANDLER(WM_ENDSESSION, OnEndSession)   // T17b1 (review_TEXIT O2): SaveState on log-off / shutdown
        MESSAGE_HANDLER(WM_DPICHANGED, OnDpiChanged)
        MESSAGE_HANDLER(WM_SYSCOLORCHANGE, OnSysColorChange)   // T22a: repaint the owner-drawn tab strip
        MESSAGE_HANDLER(WM_SETTINGCHANGE, OnSysColorChange)    //        (high contrast on / off)
        MESSAGE_HANDLER(WM_DROPFILES, OnDropFiles)
        MESSAGE_HANDLER(WM_ENABLE, OnEnable)
        MESSAGE_HANDLER(WM_APP_OPENINITIAL, OnOpenInitial)
        MESSAGE_HANDLER(WM_APP_OPEN_REQUEST, OnOpenRequest)   // T18b3: kept number, does nothing (idle message)
        MESSAGE_HANDLER(WM_APP_IDLE_WAKE, OnIdleWake)
        MESSAGE_HANDLER(WM_APP_CLOSE_TAB, OnCloseTabMsg)
        MESSAGE_HANDLER(WM_APP_TAB_COMMAND, OnTabCommand)
        MESSAGE_HANDLER(WM_APP_OPEN_ERRORS, OnOpenErrors)
        MESSAGE_HANDLER(WM_APP_ADD_MODELESS, OnAddModelessMsg)
        MESSAGE_HANDLER(WM_APP_REMOVE_MODELESS, OnRemoveModelessMsg)
        MESSAGE_HANDLER(WM_APP_SETTINGS_CHANGED, OnSettingsChangedMsg)
#ifdef _DEBUG
        MESSAGE_HANDLER(WM_APP_TEST, OnAppTest)
#endif
        // TBVN_*: idFrom is the PAGE index (CTabViewImpl), so match by code and check hwndFrom == m_tabs
        NOTIFY_CODE_HANDLER(TBVN_PAGEACTIVATED, OnTabPageActivated)
        NOTIFY_CODE_HANDLER(TBVN_CONTEXTMENU, OnTabContextMenu)
        COMMAND_ID_HANDLER(IDM_FILE_OPEN, OnFileOpen)
        COMMAND_ID_HANDLER(IDM_FILE_REFRESH, OnFileRefresh)
        COMMAND_ID_HANDLER(IDM_FILE_CANCEL, OnFileCancel)
        COMMAND_ID_HANDLER(IDM_FILE_CLOSE, OnFileClose)
        COMMAND_ID_HANDLER(IDM_FILE_CLOSE_ALL, OnFileCloseAll)
        COMMAND_ID_HANDLER(IDM_FILE_EXPORT, OnFileExport)
        COMMAND_ID_HANDLER(IDM_DOC_COPY_DEPS, OnDocCopyDeps)            // T21: File menu / toolbar (active tab)
        COMMAND_ID_HANDLER(IDM_TREE_COPY_LIBRARY, OnToolCopyLibrary)    // T21: toolbar -> the active tab's tree pane
        COMMAND_ID_HANDLER(IDM_FILE_EXIT, OnFileExit)
        COMMAND_RANGE_HANDLER(IDM_FILE_RECENT_FIRST, IDM_FILE_RECENT_LAST, OnFileRecent)
        COMMAND_ID_HANDLER(IDM_VIEW_STATUSBAR, OnViewStatusBar)
        COMMAND_ID_HANDLER(IDM_VIEW_FULLPATHS, OnViewFullPaths)
        COMMAND_ID_HANDLER(IDM_VIEW_UNDECORATE, OnViewUndecorate)
        COMMAND_ID_HANDLER(IDM_VIEW_EXPAND_ALL, OnViewExpandAll)
        COMMAND_ID_HANDLER(IDM_VIEW_COLLAPSE_ALL, OnViewCollapseAll)
        COMMAND_ID_HANDLER(IDM_VIEW_FIND, OnViewFind)
        COMMAND_ID_HANDLER(IDM_VIEW_FIND_NEXT, OnViewFindNext)
        COMMAND_ID_HANDLER(IDM_VIEW_PROBLEMS, OnViewProblems)
        COMMAND_ID_HANDLER(IDM_VIEW_MANIFEST, OnViewManifest)
        COMMAND_ID_HANDLER(IDM_VIEW_APISETS, OnViewApiSets)
        COMMAND_ID_HANDLER(IDM_VIEW_KNOWNDLLS, OnViewKnownDlls)
        COMMAND_ID_HANDLER(IDM_VIEW_NEXT_TAB, OnViewNextTab)
        COMMAND_ID_HANDLER(IDM_VIEW_PREV_TAB, OnViewNextTab)
        COMMAND_RANGE_HANDLER(IDM_OPT_TREE_CHILDONLY, IDM_OPT_TREE_RECURSIVE, OnTreeBuild)
        COMMAND_ID_HANDLER(IDM_OPT_SEARCHFOLDERS, OnOptSearchFolders)
        COMMAND_ID_HANDLER(IDM_OPT_SETTINGS, OnOptSettings)
        COMMAND_ID_HANDLER(IDM_OPT_LOADTEST, OnOptLoadTest)
        COMMAND_ID_HANDLER(IDM_HELP_ABOUT, OnHelpAbout)
        CHAIN_MSG_MAP(WTL::CUpdateUI<CMainFrame>)
        CHAIN_MSG_MAP(BaseFrame)
    END_MSG_MAP()

    LRESULT OnCreate(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnClose(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnEndSession(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnTimer(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnDpiChanged(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnDropFiles(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnSysColorChange(UINT, WPARAM, LPARAM, BOOL& bHandled)
    {
        m_tabs.OnSystemColorsChanged();   // invalidation only (colours are read on every paint)
        bHandled = FALSE;                 // the rest of the chain / DefWindowProc as before
        return 0;
    }
    LRESULT OnOpenInitial(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnIdleWake(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnOpenRequest(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnCloseTabMsg(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnTabCommand(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnOpenErrors(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnEnable(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnAddModelessMsg(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnRemoveModelessMsg(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnSettingsChangedMsg(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnTabPageActivated(int, LPNMHDR pnmh, BOOL&);
    LRESULT OnTabContextMenu(int, LPNMHDR pnmh, BOOL&);
    // WM_APP_ANALYSIS_PROGRESS / DONE / FAILED of view v (posted by its worker to the DocView window, which
    // forwards them here; FrameHost.h 6.): generation check through v.m_doc, deferral during a broadcast or the
    // executor, FinishOpen / FailOpen. Runs with v's message handler on the stack: never closes / opens anything.
    LRESULT OnViewAnalysisMsg(DocView& v, UINT msg, WPARAM wParam, LPARAM lParam);
#ifdef _DEBUG
    LRESULT OnAppTest(UINT, WPARAM, LPARAM, BOOL& bHandled);   // automation hook, see FrameHost.h
#endif

    LRESULT OnFileOpen(WORD, WORD, HWND, BOOL&);
    LRESULT OnFileRefresh(WORD, WORD, HWND, BOOL&);
    LRESULT OnFileCancel(WORD, WORD, HWND, BOOL&);
    LRESULT OnFileClose(WORD, WORD, HWND, BOOL&);
    LRESULT OnFileCloseAll(WORD, WORD, HWND, BOOL&);
    LRESULT OnFileExport(WORD, WORD, HWND, BOOL&);
    LRESULT OnDocCopyDeps(WORD, WORD, HWND, BOOL&);
    LRESULT OnToolCopyLibrary(WORD, WORD, HWND, BOOL&);
    LRESULT OnFileExit(WORD, WORD, HWND, BOOL&);
    LRESULT OnFileRecent(WORD, WORD wID, HWND, BOOL&);
    LRESULT OnViewStatusBar(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewFullPaths(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewUndecorate(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewExpandAll(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewCollapseAll(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewFind(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewFindNext(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewProblems(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewManifest(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewApiSets(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewKnownDlls(WORD, WORD, HWND, BOOL&);
    LRESULT OnViewNextTab(WORD, WORD wID, HWND, BOOL&);
    LRESULT OnTreeBuild(WORD, WORD wID, HWND, BOOL&);
    LRESULT OnOptSearchFolders(WORD, WORD, HWND, BOOL&);
    LRESULT OnOptSettings(WORD, WORD, HWND, BOOL&);
    LRESULT OnOptLoadTest(WORD, WORD, HWND, BOOL&);
    LRESULT OnHelpAbout(WORD, WORD, HWND, BOOL&);

    static constexpr size_t kMaxBatchOpen = 64;   // mdi_design 4: one drop / command line / batch

private:
    enum class OpenSource { Open, Mru, Drop, CmdLine, Request };
    struct OpenRequest { std::wstring path; OpenSource source; };
    enum class RefreshKind { Refresh, Settings, Force };   // F5 / settings changed / search folders changed
    struct PendingRefresh { UINT id; RefreshKind kind; };

    // ---- requests (any context; only queue; noexcept, mdi_design 5.1 G5) ----
    bool RequestCloseView(UINT id) noexcept;
    bool EnqueueOpen(const std::wstring& path, OpenSource source) noexcept;
    bool DeferRefresh(UINT id, RefreshKind kind) noexcept;
    void OnTabActivated(int page) noexcept;   // TBVN_PAGEACTIVATED: never refuses (I12)
    void MarkStartQueued() noexcept;
    void RequestIdleWork() noexcept;
    void StopIdleTimer() noexcept;
    bool HasPendingWork() const noexcept;
    // ---- guards ----
    bool InSafeState() const noexcept;   // the executor's entry condition (mdi_design 5.1)
    bool CanActNow() const noexcept { return InSafeState() && !m_executing; }   // "do it now" in a handler
    bool CanSwitchTab() const noexcept { return CanActNow(); }

    // ---- the idle executor (ONLY caller: OnIdle) ----
    void RunPendingWork();
    void HandleLostAnalysis();       // step 1
    void ExecutePendingCloses();     // step 2 (-> CloseViewsNow)
    // md 5.2; 'modeless' = snapshot of m_modeless taken before anything changed (no allocation inside).
    void CloseViewsNow(const std::vector<DocView*>& set, const std::vector<HWND>& modeless, bool closeNoDoc);
    void ProcessOpenQueue();         // step 3 (one time-budgeted slice of the queue, T18d)
    void OpenOne(const OpenRequest& req);   // only inside a ProcessOpenQueue slice
    void EndOpenSlice() noexcept;    // the slice's one activation + one label pass (every exit path, RAII)
    void ShowOpenFailure(const std::wstring& path);   // "Cannot open: <path>" into the status bar only (OpenOne)
    // T18d fix1 (review_T18d S1 / O1): a batch is still being opened - a slice ended with files left in the queue,
    // whatever stopped it (time budget, !InSafeState(), bad_alloc). Until its last slice: no publication (step 6), no
    // (b) end from FinishOpen / FailOpen (step 6's NeedPublishEnd sends it), no "Cannot open" box. A pending close
    // drops the queue (step 3), so it never counts as running.
    bool OpenBatchRunning() const noexcept { return m_openBatchCut && !m_openQueue.empty() && !m_closePending; }
    void ProcessPendingRefresh();    // step 4
    void StartQueuedAnalyses();      // step 5
    void CompleteActivation();       // step 6: the only place an executor run sends a (b) end

    // ---- document state changes of one view ----
    // (a) Closing (+ (b) Closing if v is published and no Closing is open), clear panes, then start or queue the
    // analysis of v.m_path. Never closes / destroys anything; may be called from a handler when CanActNow().
    void StartAnalysis(DocView& v, RefreshKind kind, bool isRefresh);
    bool DoStart(DocView& v, bool keepSplitters);   // Document::Open (false: FailOpen ran)
    void FinishOpen(DocView& v);          // v's analysis done: panes, MRU, tab, status, (a) Ready (+ (b) Ready)
    void FailOpen(DocView& v, const std::wstring& reason);   // (a) Closed (+ (b) Closed); tab "[failed]"
    void CancelQueued(DocView& v);        // Ctrl+Break on a queued tab -> Cancelled
    bool RefreshView(DocView& v, RefreshKind kind, const wchar_t* reason);   // F5 / settings / folders
    void ReanalyzeActiveIfSettingsChanged(const wchar_t* reason);

    // ---- notifications (FrameHost.h 2a): (a) then (b), one broadcast-depth guard ----
    enum PubAction { kPubNone = -1 };
    // paneView != nullptr: (a) panePhase to its panes; pubPhase >= 0: (b) to the modeless windows (kDocClosing via
    // EmitPubClosing semantics, Ready / Closed via EmitPubEnd semantics). Then flush the deferred analysis messages
    // and wake the executor if work is pending.
    void Broadcast(DocView* paneView, DocChange panePhase, int pubPhase);
    void EmitPubClosing() { Broadcast(nullptr, kDocClosing, kDocClosing); }
    void EmitPubEnd(DocChange phase) { Broadcast(nullptr, kDocClosing, static_cast<int>(phase)); }
    bool NeedPublishEnd() const noexcept
    {
        return m_pubClosingSent && !(m_published && m_published->IsBusy());
    }

    // ---- helpers ----
    DocView* FindView(UINT id) const noexcept;
    // md 6.4: the view showing the same file, or nullptr. *idOut = the new file's identity (when it was read).
    DocView* FindSameFile(const std::wstring& key, const std::wstring& longPath, FileIdent* idOut) const;
    int RunningCount(const DocView* except = nullptr) const noexcept;
    void RemoveFromRunQueue(UINT id) noexcept;
    void UpdateDocUi() noexcept;          // UIEnable for the active tab's state (no allocation, H2)
    void RefreshTabLabels();              // tab texts (file name + state suffix, duplicates disambiguated)
    // T19b (review_T18b3 O7): 'qualifier' empty = bare name; otherwise the shortest tail of the folder path that tells
    // this file from the other tabs with the same file name (see MainFrm.cpp). The name and the qualifier are cut separately.
    static std::wstring TabLabel(const DocView& v, std::wstring_view qualifier);
    void ShowViewStatus(const DocView& v) noexcept;   // its m_status into the status bar (no allocation)
    void SetViewStatus(DocView& v, const std::wstring& text);   // v.m_status (+ the bar when active)
    bool DeferAnalysisMsg(DocView& v, UINT msg, WPARAM wParam, LPARAM lParam);   // never loses a DONE result
    void FlushDeferredAnalysis();         // re-post analysis messages deferred during a broadcast (no work)
    void RebuildListFont();               // Settings list font at m_dpi -> m_listFont
    // Settings changed: UpdateUI, status bar, OnSettingsChanged() on every view's panes. analysisSettings = false
    // for the View toggles (status bar / full paths / undecorate): no re-analysis.
    void ApplySettings(bool analysisSettings = true);
    void DetachFromThread();              // message filter / idle handler / GetFrameHost() / modeless list
    void BuildToolbar();                  // (re)creates the image list and the rebar band
    void UpdateAppIcons();                // T19b: WM_SETICON big + small icon for m_dpi (frames picked by size)
    void ApplyDpi(UINT dpi);              // fonts, toolbar images, status panes, splitter sizes
    void ApplyFonts();
    void SyncUiState();                   // Settings -> CUpdateUI check/radio states
    void ShowDocumentView(bool hasTabs);  // tab view (>= 1 tab) or welcome view as the client
    void UpdatePanes() noexcept;          // module / problem / elapsed status panes (active tab; no allocation)
    void UpdateTitle();                   // base title [+ " - " + published document path]
    void FindRecentMenu();
    void SaveMru();
    void SaveState();                     // placement + splitter ratios + Settings::Save()
    void TabContextCommand(UINT cmd, UINT viewId);
    // T21 (mdi_design 5.3 option A): CanActNow() or "busy - try again"; the file list from v's own document on the UI
    // thread; CopyDepsDlg::Run inside a ModalScope; a straggler worker goes to m_reaper (exit join budget).
    void CopyDependencies(DocView& v);
    void UpdateCopyUi() noexcept;         // UIEnable of IDM_DOC_COPY_DEPS / IDM_TREE_COPY_LIBRARY (no allocation)

    WTL::CMultiPaneStatusBarCtrl m_status;
    WTL::CToolBarCtrl m_tb;
    CWelcomeView m_welcome;
    CDocTabView m_tabs;
    CRecentFiles m_mru;
    HFONT m_font = nullptr;               // UI font: status bar, welcome view, tab strip, message pages
    HFONT m_listFont = nullptr;           // tree / list font (Settings listFontFace/Size), panes' ApplyFont
    HIMAGELIST m_imgs = nullptr;
    HICON m_iconBig = nullptr;            // T19b: owned (DestroyIcon in OnDestroy / when replaced)
    HICON m_iconSmall = nullptr;
    UINT m_dpi = 96;
    std::wstring m_baseTitle;
    std::vector<std::wstring> m_initialFiles;
    bool m_created = false;               // OnCreate succeeded: only then may OnDestroy write the settings
    std::vector<HWND> m_modeless;         // registered modeless dialogs (PreTranslateMessage)
    int m_broadcasting = 0;               // Broadcast nesting depth (> 0: inside one)
    bool m_workersAbandoned = false;      // WorkersAbandoned()
    Document m_noDoc;                     // never opened: the target of Export / Problems / Manifest without a tab
    // Facade OnModuleSelected / SelectedModule while no view is published (before T18b3 the one resident view kept
    // it even without a file; t8_fix_auto M1). Cleared whenever the published view changes.
    std::wstring m_noViewSelected;

    // ---- views (mdi_design 2.1) ----
    std::vector<std::unique_ptr<DocView>> m_views;   // owner; order meaningless (tab order = m_tabs)
    DocView* m_active = nullptr;          // = m_tabs' active page (I12)
    DocView* m_published = nullptr;       // the facade's view; changes only in the executor (I13)
    bool m_pubClosingSent = false;        // a (b) Closing was sent and its end not yet (G3)
    bool m_closeNoDoc = false;            // File > Close without a tab: Closing(null) + Closed from the executor
    bool m_activationPending = false;     // m_active changed: the executor publishes it
    bool m_startQueued = false;           // a slot may be free: start queued analyses
    UINT m_nextViewId = 0;
    int m_maxConcurrent = 4;              // INI [Options] MaxConcurrentAnalyses (1..16)
    WorkerReaper m_reaper;                // retired workers + disposer threads
    std::deque<OpenRequest> m_openQueue;
    std::vector<UINT> m_pendingCloses;
    std::vector<PendingRefresh> m_pendingRefresh;
    std::vector<UINT> m_runQueue;         // views waiting for an analysis slot (FIFO; the active one first)
    std::vector<std::wstring> m_openErrors;   // synchronous open failures -> one summary box (WM_APP_OPEN_ERRORS)
    bool m_openErrorsPosted = false;
    // T18d (mdi_design 6.3 / 7.3 item 12): step 3 opens the queue in slices of about kOpenSliceMs, so a batch of 64
    // files never blocks the message loop for seconds (creating one view costs 40-60 ms of window creation alone).
    // Inside a slice new pages are inserted quietly (no activation, no repaint) and the tab labels are refreshed once at
    // its end (EndOpenSlice), where the tab of the last processed file is activated (quietly). While the queue still
    // holds files of a cut batch (OpenBatchRunning), step 6 does not publish and FinishOpen / FailOpen send no (b) end
    // (S14: one (b) Closing + one end per batch).
    static constexpr DWORD kOpenSliceMs = 200;
    bool m_openSlice = false;             // a slice is running: RefreshTabLabels only marks m_labelsDirty
    bool m_labelsDirty = false;           // RefreshTabLabels was skipped during the slice
    bool m_sliceInserted = false;         // the slice inserted at least one page
    DocView* m_sliceTarget = nullptr;     // the tab to activate when the slice ends (last processed file)
    std::wstring m_sliceFailText;         // "Cannot open: <path>" when the slice's last processed file failed
    bool m_openBatchCut = false;          // the last slice left files queued (set by EndOpenSlice): see OpenBatchRunning
    bool m_executing = false;             // RunPendingWork is running
    bool m_destroying = false;            // WM_DESTROY started
    bool m_wakePosted = false;            // WM_APP_IDLE_WAKE in the queue
    bool m_idleTimerOn = false;           // kIdleWorkTimer running
#ifdef _DEBUG
    int m_dbgExecClosings = 0;            // (b) Closing / end sent during the current executor run (I13 checks)
    int m_dbgExecEnds = 0;
    bool m_dbgInStep6 = false;
#endif

    // T9: WM_APP_ANALYSIS_DONE / _FAILED dispatched while m_broadcasting / m_executing would nest a Ready / Closed
    // broadcast inside the running one: they wait here and are re-posted to the view window they were posted to
    // when the broadcast ends (FlushDeferredAnalysis; retried from OnIdle if the queue is full; entries of a view
    // that is being closed are dropped first; freed in OnDestroy).
    struct DeferredAnalysisMsg { HWND target; UINT msg; WPARAM wParam; LPARAM lParam; };
    std::vector<DeferredAnalysisMsg> m_deferredAnalysis;
    // T-EXIT: a WM_CLOSE that arrives while a modal dialog runs (e.g. dispatched by the nested message loop of
    // GetOpenFileNameW's WM_INITDIALOG) must not destroy the frame - and with it the dialog - under the dialog
    // code still on the stack. CloseBlocked() asks the innermost ready dialog to close and tells whether one
    // is still up; OnClose / OnTimer retry until none is left, then the default WM_CLOSE handling runs. T18b3:
    // also blocked while the executor / a broadcast runs or a DocView / pane handler is on the stack.
    bool CloseBlocked();
    int m_modalDepth = 0;                 // > 0: inside a modal call made by a frame command (ModalScope)
    bool m_closePending = false;          // WM_CLOSE deferred, retry timer running
    struct CloseSent { HWND h; wchar_t cancelText[64]; };   // fixed buffer: no allocation in the WndProc
    std::vector<CloseSent> m_closeSent;   // dialogs that got our WM_CLOSE, with the Cancel caption then (see CloseBlocked)
    bool m_closeRestored = false;         // the minimised frame was already restored for this pending close
#ifdef _DEBUG
    HWND m_testWnd = nullptr;
    int m_staleDropped = 0;               // WM_APP_TEST 11
    HFONT m_dbgTabFont = nullptr;         // WM_APP_TEST 38: a large tab font (freed in OnDestroy / by the next hook 38)
#endif
};
