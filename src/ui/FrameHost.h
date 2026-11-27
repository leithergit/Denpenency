// FrameHost.h - the contract between the main frame (CMainFrame, T8), the document views (DocView, one per tab,
// T18b) and everything that lives inside or next to them: the content panes of a view (ModuleTree, SymbolList x2,
// ModuleList) and the modeless dialogs (Problems / Find / Manifest ..., T14). Not an ATL/WTL header: no Wtl.h
// needed to include it.
//
// WHY: T10-T15 must not edit MainFrm.*, so every path that crosses a pane/dialog boundary is defined here.
// (T9 did edit MainFrm.* / resource.h / app.rc for the asynchronous analysis and File > Cancel Analysis;
// ratified in DECISIONS 2026-11-13.) T18 (internal design notes) made the frame a single-window multi-tab
// application: one DocView (Document + 3 splitters + 4 panes) per tab.
//
// CLOSE CONTRACT (T-EXIT / T-EXITb, MainFrm.cpp CloseBlocked, internal design notes): a WM_CLOSE that
// reaches the frame while a modal dialog of the UI thread is up is deferred until the dialog is gone (destroying
// the frame under a running GetOpenFileNameW crashes in system code). Rules for new code:
//   - every NEW FRAME COMMAND that runs modal UI (file dialogs, DoModal, MessageBox, ShellExecuteW, ...) must wrap
//     its body in a ModalScope (MainFrm.cpp) - it covers the moments when the dialog window does not exist yet /
//     anymore;
//   - every NEW MODELESS WINDOW of class #32770 owned by the frame must be registered with AddModeless() and
//     removed with RemoveModeless() (see 2.): an unregistered modeless dialog is taken for a blocking modal one
//     and receives a WM_CLOSE when the app closes.
//   - (T17b1, review_TEXIT C1) the close logic dedupes by HWND plus the text of the dialog's Cancel button: a
//     dialog gets ONE WM_CLOSE per "Cancel is usable" state. A dialog that swallows the WM_CLOSE in place (it
//     turns it into "stop what I am doing" and stays open to show a result) and can be closed later by another
//     WM_CLOSE MUST change its IDCANCEL caption when it reaches that second state (LoadTestDlg: "Cancel" ->
//     "Close"), or the frame never asks it again and the close stays pending for good.
//   - (T18b3) the close is ALSO deferred while the idle executor runs, while a document broadcast runs, or while
//     any DocView / pane message handler is on the stack (DocView::TotalDispatchDepth() > 0: e.g. a pane's
//     DoModal, MessageBox or ShellExecuteW nested pump). Those conditions are appended to CloseBlocked's result, so
//     the owned dialogs still get their WM_CLOSE first.
//   - (T18b3, mdi_design 5.1) NOTHING outside the idle executor closes, opens or destroys a tab: closing / opening
//     is always a request (queued; see 5.). Never destroy a view, its Document or its panes from a handler.
//
// ---------------------------------------------------------------------------------------------------
// 1. Pane -> host -> pane events, through IFrameHost (UI thread only). TWO implementations (mdi_design 2.2):
//    - DocView = the Host() of ITS OWN four panes (PaneImpl::Host(), never null once the view created the pane).
//      Works on that view only: its document, its selection, its tree. The view is the mediator between its panes
//      (panes never talk to each other directly); frame-wide services are forwarded to the frame.
//    - CMainFrame = GetFrameHost() (below), the "published view" facade used by Extras / modeless viewers (NOT by
//      Dialogs: since T20 / I9 ShowProperties and ResolveModule use the calling pane's Host()):
//      CurrentDocument() etc. answer for the PUBLISHED view (the tab whose document the modeless windows
//      were last told about, see 2a). It equals the active (visible) tab except for the moment between a tab
//      switch and the next idle run.
//
//    Module identity: a "module" is identified by the std::wstring the tree / lists already use
//    (SymbolList::SetModule, ModuleTree::SelectModule). T9 defined it: DepModule::key (Document.h "Module
//    identity"); hosts only pass it through.
//
//    Event                       Who calls                          What the host does (DocView; facade: same on
//                                                                    the published view; without one the facade
//                                                                    only keeps OnModuleSelected's m for
//                                                                    SelectedModule(), the rest is a no-op)
//    --------------------------  ---------------------------------  -----------------------------------
//    OnModuleSelected(m, src)    ModuleTree on TVN_SELCHANGED        remembers m (SelectedModule()), then
//                                (src = Tree); ModuleList on a       m_imports.SetModule(m) and
//                                click/selection change              m_exports.SetModule(m) of THAT view.
//                                (src = ModuleList)                  Synchronous. ("" = nothing selected.)
//    RequestSelectInTree(m)      ModuleList on double-click          m_tree.SelectModule(m) of that view; the
//                                                                    tree then fires OnModuleSelected(m, Tree).
//    RequestOpen(path)           any pane, e.g. the context menu     forwarded to the frame: queued (never run
//                                "Analyze This Module"               inside the caller's handler); the idle
//                                                                    executor opens it in a NEW TAB, or switches
//                                                                    to the tab that already shows that file
//                                                                    (re-analysing it if it is Incomplete /
//                                                                    Failed / Cancelled; mdi_design 6.4).
//    SetStatus(text)             anyone                              DocView: that view's status text, shown in
//                                                                    the status bar while it is the active tab
//                                                                    (restored when it becomes active again).
//                                                                    Facade: the status bar (+ active view).
//    SelectedModule()            Properties (IDM_TREE_PROPERTIES,    returns the last module passed to
//                                T13 dialog) etc.                    OnModuleSelected ("" if none/closed).
//    CurrentDocument()           panes (SymbolList::SetModule ...),  the analysed document, or nullptr (see
//                                modeless viewers, dialogs (via the  "Reaching the document" below).
//                                pane's Host(), I9)
//    ActiveTree()  (T18b3)       Extras Find (through the facade)    DocView: its tree. Facade: the published
//                                                                    view's tree, nullptr without tabs. Fetch it
//                                                                    for every use; never keep the pointer.
//    PostDocCommand(cmd) (T18b3) a pane that needs a FRAME command   posts WM_APP_TAB_COMMAND(cmd, viewId) to the
//                                for its own document (T21: Copy     frame (by view id, never by HWND / page
//                                Dependencies)                       index); the frame finds the view or ignores
//                                                                    it. Facade: for the active tab.
//    AddModeless/RemoveModeless  modeless dialogs (see 2.)           forwarded to the frame
//    FrameWindow()               anyone                              HWND of the main frame (dialog owner).
//
//    Context-menu commands (IDM_TREE_*, IDM_LIST_*) stay in the pane that shows the popup (pass the pane's
//    own HWND to TrackPopupMenu).
//    T18b3 (review_T18b2 O2): a pane must NOT rely on its parent chain to carry WM_COMMAND / WM_NOTIFY /
//    WM_CTLCOLOR* to the frame: the WTL splitters forward them, but the chain ends at the pane's DocView (which
//    drops them). Talk to the frame through Host() (PostDocCommand for frame commands).
//
//    Reaching the document (THE primary data path for every pane / dialog / viewer):
//      Document* doc = Host()->CurrentDocument();     // pane: its own view
//      Document* doc = GetFrameHost()->CurrentDocument();   // modeless viewer: the published view
//                                                           // (a modal dialog gets the pane's Host() passed in, I9)
//    - nullptr when no file is open, while an analysis is still running / queued, or after it failed.
//    - UI thread only. Validity: for a pane, until the next pane hook OnDocumentChanged(kDocClosing) of ITS view;
//      for the facade, until the next WM_APP_DOCUMENT_CHANGED notification (see 2a). Fetch it again whenever it is
//      needed, never keep it across a notification. During a phase-0 ("Closing") notification it still returns
//      the OLD document (last chance to read it).
//    - Module lookup: T9's Document provides
//          const ModuleInfo* Document::FindModule(const std::wstring& module) const;   // nullptr = unknown
//      which maps the module string of OnModuleSelected / SetModule (see above) to the T6 model object.
//      Example (T11): SymbolList::SetModule(m) { Document* d = Host()->CurrentDocument();
//                                                const ModuleInfo* mi = d ? d->FindModule(m) : nullptr; ... }
//    - ModuleTree::SetDocument(Document*) / ModuleList::SetDocument(Document*) remain the "rebuild now /
//      clear now" triggers; T18b2+ the pane's DocView calls them (ShowDocumentInPanes with &doc when ready,
//      ClearPanes with nullptr when closing); they receive the same pointer Host()->CurrentDocument() returns.
//
// 2. Modeless dialogs (T14: Problems, Find ...)
//    Create the dialog with the frame as owner, then call host->AddModeless(hDlg). The frame's
//    PreTranslateMessage then calls ::IsDialogMessage(hDlg, msg) for every registered dialog BEFORE the
//    accelerators (Tab / Esc / Enter / mnemonics work). Call host->RemoveModeless(hDlg) when the dialog
//    is destroyed (OnDestroy / OnFinalMessage). Destroyed windows are also dropped lazily. The frame does
//    not destroy modeless dialogs on exit; being owned by the frame they die with it.
//    Code that only has the owner HWND (the Extras:: / Dialogs:: function signatures) can use the
//    messages instead: ::SendMessage(hOwnerFrame, WM_APP_ADD_MODELESS, 0, (LPARAM)hDlg) and
//    WM_APP_REMOVE_MODELESS, or GetFrameHost() below. Modeless windows FOLLOW THE PUBLISHED VIEW (they hold copied
//    data only and reload from GetFrameHost()->CurrentDocument() on Ready).
//
// 2a. Document change notifications (T18b3: two kinds, mdi_design 3.2).
//    Phases (DocChange): Closing (0) -> BEFORE a document is closed or replaced: drop every Document* /
//                        ModuleInfo* / cached data. CurrentDocument() still returns the old document (or nullptr).
//                        Ready (1)   -> a new analysis result is in place: CurrentDocument() != nullptr; reload.
//                     or Closed (2)  -> no document (closed, failed, cancelled before it started, no tab).
//    (a) PANE HOOKS, per view: OnDocumentChanged(DocChange, Document*) (PaneBase.h) on the four panes of the ONE
//        view whose document changed: Closing before its first open / refresh / re-analysis and before its tab is
//        closed, Ready when its result arrives, Closed when it failed. Switching tabs does NOT notify panes (their
//        state - expansion, scroll, filter, selection, sort - is kept).
//    (b) MODELESS WINDOWS, about the PUBLISHED document (= GetFrameHost()->CurrentDocument()): every registered
//        modeless window gets ::SendMessage(hDlg, WM_APP_DOCUMENT_CHANGED, phase, generation) (lParam = the
//        published Document's generation, process-wide unique, informational). A dialog that does not care just
//        ignores it (DefWindowProc / FALSE). Modeless windows therefore must not use WM_APP+6 for a private
//        message. Publication rules (the frame, MainFrm.cpp EmitPubClosing / EmitPubEnd):
//        - every (b) end (Ready / Closed) is preceded by a (b) Closing since the previous end;
//        - the published view changes only in the idle executor (5.), always AFTER a (b) Closing was sent (sent
//          while CurrentDocument() still returns the old document);
//        - opening a tab, switching tabs, closing tabs: Closing once, then ONE end for the new published view
//          (Ready if it has a model, Closed if it failed / there is no tab, or later - when its analysis ends -
//          if it is still queued / analysing). A batch of N opens gives ONE pair, not N;
//        - refresh / re-analysis of the published view: Closing, then Ready / Closed when its result arrives;
//        - a background view's result notifies only its own panes (a).
//        Resulting hook-9 digit strings (test hook 9): open from nothing 14, open a second file 24, close 25,
//        refresh 24, switch between two analysed tabs 24, switch to a failed tab 25, close the last tab 25,
//        File > Close without a tab 15.
//    ORDER: when one change involves both, (a) the view's panes FIRST, then (b) the modeless windows, both inside
//    the same broadcast-depth guard.
//    The frame iterates over a snapshot and checks IsWindow(): a recipient MAY call RemoveModeless() and/or
//    DestroyWindow() on itself (or another modeless window) while handling it. A recipient must NOT open or
//    close a document synchronously from inside the notification (requests are queued anyway: RequestOpen,
//    File > Close, tab close). A recipient that pumps messages (message box) is safe: requests made meanwhile
//    are queued, tab switches are refused, a WM_CLOSE is deferred.
//    Asynchronous analysis (T9): a DONE / FAILED that arrives while a broadcast runs (a recipient pumped messages)
//    or while the idle executor runs is NOT applied there (it would nest a Ready / Closed broadcast inside the
//    running one): the frame keeps it and re-posts it, in arrival order, to the VIEW WINDOW it was posted to
//    when the outermost broadcast ends (see 6.). Entries of a view that is being closed are dropped first (a DONE
//    result is freed).
//
// 3. Settings changes (T13)
//    When Dialogs::ShowSettings() returns true the frame calls ApplySettings(): refreshes the UpdateUI
//    check marks, shows/hides the status bar (Settings::Get().statusBar) and calls the pane hook
//    OnSettingsChanged() on the four panes of EVERY view (hidden tabs too; through DocView::OnSettingsChanged).
//    The same happens when anything posts/sends WM_APP_SETTINGS_CHANGED to the frame (e.g. an "Apply" button of
//    a modeless options dialog). The dialog must have written Settings::Get() BEFORE returning/sending. Panes read
//    Settings::Get() in OnSettingsChanged (full paths, undecorate ...). Analysis settings (tree build mode,
//    working directory, search folders, INI extras UserFoldersFirst / MaxDepth / ResolveForwarders - see
//    Document.h): when they differ from the ones a document was analysed with (Document::AnalysisSettingsChanged)
//    the frame re-analyses the ACTIVE tab at once (also restarting a running analysis; when called from inside a
//    modal UI - e.g. the Settings dialog command - right after it, from the idle executor); every other tab is
//    re-analysed when it is activated (published) next (DECISIONS 2026-11-14). A queued analysis uses the
//    settings of the moment it starts. The View toggles (status bar / full paths / undecorate) never re-analyse.
//    Search folders: when Dialogs::ShowSearchFolders() returns true (folders changed) the frame re-analyses the
//    active tab through the Refresh path (nothing happens when no file is open); the other tabs as above. The
//    dialog must have stored the new folder list (Settings) BEFORE returning true.
//    List font: Settings::Data::listFontFace / listFontSize (empty face = the system UI font). The frame
//    builds ONE list font from them and the monitor DPI, and rebuilds it in ApplySettings() and on
//    WM_DPICHANGED; it reaches the panes of every view through ApplyFont() (see 4.). T13 only edits the two fields.
//
// 4. Pane hooks (non-virtual, CRTP: the concrete pane class may HIDE them, see PaneBase.h). T18b2+: the DocView
//    calls them on its own panes (DocView::ApplyFont / OnSettingsChanged / OnDpiChanged / NotifyPanes); the frame
//    drives every view, the hidden tabs included.
//    ApplyFont(HFONT)   - the list font (owned by the frame; panes never create their own list font).
//                         Called after creation, after a settings change and after a DPI change. A pane
//                         that measures rows / columns from the font hides it (call the base, then measure).
//    OnSettingsChanged()- see 3. Runs AFTER ApplyFont() when both happen.
//    OnDpiChanged(UINT) - after WM_DPICHANGED, once the frame replaced its fonts and ApplyFont() ran: rescale
//                         column widths, the tree's image list etc. NOT called at start-up: panes read
//                         Dpi::ForWindow(m_hWnd) in OnCtrlCreated.
//    OnDocumentChanged(DocChange, Document*) - see 2a part (a) (Document* == Host()->CurrentDocument() then).
//    SetDocument(Document*) / SetModule(...) as declared in the pane headers.
//
// 5. Requests and the idle executor (T18b3, mdi_design 5.1): opening a file (File > Open, MRU, drag & drop,
//    command line, RequestOpen), closing a tab (File > Close / Close All, tab close button, middle click, tab
//    context menu, WM_APP_CLOSE_TAB), starting a queued analysis and publishing the active tab (2a) are REQUESTS:
//    they are queued and executed only by CMainFrame::RunPendingWork(), whose ONLY caller is CMainFrame::OnIdle
//    (WTL calls idle handlers only from the top-level message loop, never from a nested pump: no window procedure
//    of a view / pane / dialog is on the stack there). A request made inside a nested pump (modal dialog, menu,
//    broadcast recipient's message box) waits until the pump ends. Switching tabs (click, Ctrl+Tab) is refused
//    while that is not safe (modal UI, menu, a view's handler on the stack, the executor running). Refresh and the
//    settings re-analysis run at once when safe, otherwise from the executor. Duplicate opens are merged; an
//    analysis started while another runs in the same tab supersedes it (Document::Open cancels the old job; its
//    late result is dropped).
//
// 6. Asynchronous analysis (T9; PLAN 1.4; Document.h "Threads" has the details):
//    - Document::Open(hWnd, path, &err) closes the old model (new generation), starts the job and returns
//      true; IsBusy() is true until the result is applied. A synchronous failure returns false (+ err).
//    - At most MaxConcurrentAnalyses analyses run at the same time (INI [Options] MaxConcurrentAnalyses, 1..16,
//      default 4); further tabs wait as "[queued]" (FIFO; the active tab first).
//    - The worker posts to the Document's owner window = its DocView (never touches any HWND otherwise):
//        WM_APP_ANALYSIS_PROGRESS  wParam = generation, lParam = modules so far (throttle to <= 10/s)
//        WM_APP_ANALYSIS_DONE      wParam = generation, lParam = (LPARAM)DepGraph* (never 0; ownership passes
//                                  with the message; if PostMessage fails the WORKER deletes it). A cancelled
//                                  run also ends with DONE (partial graph, Document::IsIncomplete()).
//        WM_APP_ANALYSIS_FAILED    wParam = generation, lParam = Win32 error code (ERROR_BAD_EXE_FORMAT,
//                                  ERROR_NOT_ENOUGH_MEMORY, ERROR_UNHANDLED_EXCEPTION: C++ exception or SEH
//                                  exception such as an access violation in the worker)
//      The frame window never receives them (no producer posts them there).
//    - The DocView forwards them to CMainFrame::OnViewAnalysisMsg, which calls the view's Document::
//      OnAnalysisProgress / OnAnalysisDone / OnAnalysisFailed; those compare the generation: a stale message
//      returns false (OnAnalysisDone still takes ownership and frees a stale result) and is ignored. A current
//      DONE -> FinishOpen(view) (its panes, Ready broadcast (2a), MRU, tab text, status), a current FAILED ->
//      FailOpen(view): the tab stays, marked "[failed]", with an explanation page (F5 retries, Ctrl+W closes) - no
//      message box (mdi_design D10). A DONE / FAILED dispatched during a broadcast is deferred (2a); a DONE result
//      is never leaked, also not on bad_alloc.
//    - While the ACTIVE tab is busy (queued / analysing): Refresh / Export Report / Problems / Manifest are
//      disabled (UIEnable; their handlers also refuse, because accelerators bypass the lazy popup state). Open /
//      Close / Exit stay enabled. File > Cancel Analysis (IDM_FILE_CANCEL, Ctrl+Break) is enabled ONLY while the
//      active tab is busy: Document::Cancel() stops the worker, whose DONE then carries the partial graph; a
//      queued tab becomes "[cancelled]" (F5 queues it again).
//    - Closing a tab (idle executor): Closing to its panes (and to the modeless windows if it is published),
//      Document::Retire (gate closed, cancelled, queued DONE results freed off the UI thread, thread handles handed
//      to the frame's WorkerReaper - no waiting), tab removed, view window destroyed, model freed on a disposer
//      thread.
//    - Exit (frame WM_DESTROY): BeginShutdown on every document (all workers stop in parallel), then
//      Document::Shutdown(deadline) for EVERY document (no short-circuit), the panes' windows are destroyed, the
//      models are handed to disposer threads, and WorkerReaper::JoinAll(deadline) - ONE 5000 ms budget for
//      everything. When a thread missed the deadline the frame reports WorkersAbandoned() and wWinMain ends with
//      ExitProcess(0) after the settings were saved, skipping the CRT static teardown the running worker would
//      race (App.cpp).
//
// 7. Limits: paths go through GetFullPathNameW into a MAX_PATH*4 buffer (open dialog likewise); the MRU keeps
//    only paths shorter than 1024 characters (INI line / WTL list limit). One drag & drop / command line / batch
//    opens at most 64 files (the rest is reported in the status bar).
//
// 8. Private frame messages (WM_APP range). WM_APP+0x17 and WM_APP+0x20 .. +0x3E are still free for later tasks;
//    WM_APP+0x18 .. +0x1F are reserved for WM_APP_TASK_* (mdi_design 5.3 option B).
//    Pane-private (posted to the pane's own HWND only, never broadcast): WM_APP+0x31 / +0x32 = ModuleTree
//    WM_TREE_SELECT_ROOT / WM_TREE_SHOW (ModuleTree.h); do not reuse them for frame messages.
#pragma once
#include <windows.h>
#include <string>

enum : UINT {
    WM_APP_OPENINITIAL      = WM_APP + 1,   // command-line files (internal): queued for the idle executor
    WM_APP_OPEN_REQUEST     = WM_APP + 2,   // internal, kept for compatibility: only wakes the idle executor
                                            // (use IFrameHost::RequestOpen)
    WM_APP_ADD_MODELESS     = WM_APP + 3,   // lParam = HWND of a modeless dialog
    WM_APP_REMOVE_MODELESS  = WM_APP + 4,   // lParam = HWND
    WM_APP_SETTINGS_CHANGED = WM_APP + 5,   // settings were modified: run ApplySettings()
    WM_APP_DOCUMENT_CHANGED = WM_APP + 6,   // wParam = DocChange, lParam = generation (see 2a part (b))
    WM_APP_FIRST_TASK_MSG   = WM_APP + 0x10,
    // Analysis worker -> the document's DocView window (see 6.), which forwards them to the frame.
    // wParam = generation for all three.
    WM_APP_ANALYSIS_PROGRESS = WM_APP_FIRST_TASK_MSG + 0,   // lParam = modules found so far
    WM_APP_ANALYSIS_DONE     = WM_APP_FIRST_TASK_MSG + 1,   // lParam = DepGraph* (owned by the message)
    WM_APP_ANALYSIS_FAILED   = WM_APP_FIRST_TASK_MSG + 2,   // lParam = error code
    // T18b3 (mdi_design 2.3), frame window:
    WM_APP_IDLE_WAKE        = WM_APP + 0x13,   // internal: only wakes the idle executor (does no work itself)
    WM_APP_CLOSE_TAB        = WM_APP + 0x14,   // wParam = view id (0 = the active tab): queued close request
    WM_APP_TAB_COMMAND      = WM_APP + 0x15,   // wParam = command id, lParam = view id (tab context menu,
                                               // IFrameHost::PostDocCommand)
    WM_APP_OPEN_ERRORS      = WM_APP + 0x16,   // internal: show the "Cannot open" summary box (ModalScope)
    // WM_APP + 0x18 .. 0x1F: reserved for WM_APP_TASK_* (mdi_design 5.3 option B)
};

// wParam of WM_APP_DOCUMENT_CHANGED / argument of the pane hook OnDocumentChanged.
enum DocChange : UINT {
    kDocClosing = 0,   // about to close / replace: drop every pointer into the document
    kDocReady   = 1,   // a new document is ready: CurrentDocument() != nullptr
    kDocClosed  = 2,   // no document (closed, or the open / analysis failed)
};

// ---- DW32_VERIFY (mdi_design 5.1 "Debug 断言"; T18b2, moved here by T18b3 so that MainFrm-independent code such
// as Document.cpp can use it): Debug-only invariant check. A failed check increments g_invariantFailures
// (WM_APP_TEST 23), writes "file(line): DW32_VERIFY failed: expr" with OutputDebugStringW and breaks into an attached
// debugger; it never aborts (the GUI tests read the counter). Release: compiled out (the condition is not evaluated).
// Defined in DocView.cpp.
#ifdef _DEBUG
extern long g_invariantFailures;
void Dw32VerifyFailed(const wchar_t* file, int line, const wchar_t* expr) noexcept;
#define DW32_VERIFY(cond) ((cond) ? (void)0 : Dw32VerifyFailed(_CRT_WIDE(__FILE__), __LINE__, _CRT_WIDE(#cond)))
#else
#define DW32_VERIFY(cond) ((void)0)
#endif

#ifdef _DEBUG
// Debug-build-only test hook used by the automation scripts (compiled out of Release). wParam = command; "page" =
// tab index (0-based, tab-strip order), "active" = the visible tab, "published" = see 2a:
//   1 = flip Settings statusBar/fullPaths and run the "settings dialog returned true" path (ApplySettings)
//   2 = create a test modeless window (two edit boxes) and register it; returns HWND of edit #1. The window
//       records every WM_APP_DOCUMENT_CHANGED it receives (log cleared on creation; hook 21 disarmed)
//   3 = unregister + destroy the test modeless window (also disarms hook 10 and hook 21)
//   4 = host->RequestOpen(<System32>\cmd.exe) (a new tab, or a switch to the tab that shows it)
//   5 = host->OnModuleSelected(L"test.dll", Tree) through GetFrameHost() (the published view; without one the facade
//       keeps the value itself, as before T18b3); returns 1 when SelectedModule() == L"test.dll"
//   6 = returns the number of registered modeless windows
//   7 = CurrentDocument() through GetFrameHost(): 0 = nullptr, 1 = non-null, it is the published view's Document
//       and its Path() matches the title, 2 = non-null but inconsistent
//   8 = post stale (generation - 1) WM_APP_ANALYSIS_PROGRESS / DONE / FAILED to the ACTIVE view's window. lParam
//       != 0: post them with the current generation and then start a Refresh of the active tab, so they arrive
//       stale WHILE the analysis runs; returns 1 when the refresh left the active document busy
//   9 = the test window's notification log as a base-10 number, one digit per notification (oldest first):
//       digit = 1 + phase*2 + (CurrentDocument() != nullptr during the notification ? 1 : 0)
//       e.g. open from nothing = 14, close = 25, re-open / refresh = 24 (see 2a). -1 when no test window was
//       created yet (the log survives the window's destruction until the next 2)
//  10 = arm: the test window calls RemoveModeless + DestroyWindow on ITSELF in its next notification
//  11 = number of stale analysis messages the frame dropped so far
//  12 = 1 while the ACTIVE tab is busy (queued / analysing) or an open / refresh request is still queued, else 0
//  13 = number of tabs
//  14 = active page (-1 = no tab)
//  15 = state of page lParam: 0 none / invalid page, 1 Queued, 2 Analyzing, 3 Ready, 4 Incomplete, 5 Failed,
//       6 Cancelled
//  16 = live analysis / disposer threads: sum of Document::LiveThreadCount() + the frame's WorkerReaper count
//       (after Reap)
//  17 = activate page lParam through the tab-switch guard (CanSwitchTab): 1 = it is the active tab now, 0 = refused
//       (or invalid page). Publishing happens in the next idle run (poll hook 7 / the title)
//  18 = request to close page lParam (queued only): 1 = the page index was valid
//  19 = length of the run queue (tabs waiting for an analysis slot)
//  20 = HWND of the DocView of page lParam (lParam = -1: the active page); 0 = none
//  21 = arm the test window (hook 2): in the next WM_APP_DOCUMENT_CHANGED whose phase matches lParam it shows
//       MessageBoxW(test window, L"notify", L"DW32 test notify box", MB_OK) (a broadcast recipient that pumps
//       messages). lParam = 0: any phase; 1 = Closing; 2 = Ready; 3 = Closed (lParam == 1 + phase). Notifications
//       of another phase are logged (hook 9) and do not consume the arming; the matching one disarms it
//       (one-shot). Returns 1 = armed, 0 = no test window / invalid lParam
//  22 = DocView::TotalDispatchDepth(): message-dispatch depth of all DocViews + their panes (0 at the top level;
//       >= 1 while e.g. a pane's DoModal or a FinishOpen broadcast recipient's message box runs)
//  23 = number of failed DW32_VERIFY checks so far (g_invariantFailures; must stay 0)
//  24 = number of queued close requests (m_pendingCloses)
//  25 = number of tabs whose analysis is running now (atomic snapshot taken on the UI thread)
//  26 = queue the first lParam (1..8) of kernel32, user32, gdi32, advapi32, ole32, shell32, comctl32, msvcrt .dll
//       (<System32>\...) as ONE batch (the drag & drop path); returns the number queued
//  27 = positive control of hook 23 (review_T18b2 S1): runs DW32_VERIFY(false) once; returns the new hook-23 count
//  28 = (T19b) the toolbar's image list as ONE number: icon size in pixels | bits per pixel << 8 | image count << 16;
//       0 = no toolbar / no image list
//  29 = (T19b) toolbar button at index lParam: its command id, 0 = separator, -1 = no such button
//  30 = (T19b) image index (iBitmap) of the toolbar button at index lParam; -1 = separator / no such button
//  31 = (T19b) Icons::CreateToolbarImages(dpi = lParam), packed like hook 28; the list is destroyed again; 0 = failed
//  32 = (T19b) one character of a toolbar button's tooltip, taken through a real TTN_GETDISPINFOW notification to the
//       frame: lParam = command id | char index << 16 (both 16 bit); returns the character code, -1 = index past the
//       end of the text (or >= 80) / no text
//  33 = (T19b) simulate a DPI change to lParam (no window move: fonts, toolbar images, band); returns the new DPI
//  34 = (T23a) tab switch cross-fade duration = lParam ms (0 = the default 150); returns the previous duration
//  35 = (T23a) tab animation state: number of fading tabs | 0x100 timer running | 0x200 animations enabled right now
//  36 = (T23a) "activeness" of tab page lParam x 1000 (0 inactive .. 1000 active, between = fading); -1 = no such page
//  37 = (T23a) tab strip force flags = lParam: bit 0 high contrast palette (system colours), bit 1 animations off (as
//       SPI_GETCLIENTAREAANIMATION FALSE); returns the previous flags
//  38 = (T23a rework 1) tab strip font = the frame's UI font with lfHeight = -lParam px (a large message font as with
//       Win7 advanced appearance / "Make text bigger"); 0 = back to the UI font. The strip is re-measured
//       (CalcTabHeight) and laid out; returns the tab control's new height in pixels
// (The ModuleList pane's own Debug hooks, e.g. its 14 = select rows lo..hi, are a separate number space: they go to the
// pane's window, not to the frame, and are documented in ModuleList.cpp.)
// Debug builds also honour the environment variable DW32_TEST_FAIL_CREATE=1: WM_CREATE fails after the
// Settings were loaded, to test that a failed creation does not overwrite settings.ini. Worker stalls:
// DW32_TEST_WORKER_STALL_MS / DW32_TEST_WORKER_STALL_MATCH (Document.h "Debug test hook"). T21 copy dialog (CopyDepsDlg.cpp):
// DW32_TEST_COPY_DELAY_MS (wait before each file), DW32_TEST_COPY_CHUNK_DELAY_MS (wait in every CopyFileExW progress
// callback; both end early on a cancel), DW32_TEST_COPY_STALL_MS (one Sleep in the first progress callback of the third
// file that a cancel does NOT end: grace time -> Abandon -> straggler), DW32_TEST_FOLDER_PICKER=legacy (Browse skips
// IFileDialog: SHBrowseForFolder). Details: CopyDepsDlg.h.
constexpr UINT WM_APP_TEST = WM_APP + 0x3F;
#endif

enum class ModuleSource { Tree, ModuleList, Other };

class Document;
class ModuleTree;

class IFrameHost
{
public:
    // The analysed document, or nullptr (nothing open / analysis running or queued / failed). UI thread only; valid
    // until the next notification (see 1. "Reaching the document").
    virtual Document* CurrentDocument() = 0;
    virtual void OnModuleSelected(const std::wstring& module, ModuleSource source) = 0;
    virtual void RequestSelectInTree(const std::wstring& module) = 0;
    virtual void RequestOpen(const std::wstring& path) = 0;
    virtual void SetStatus(const std::wstring& text) = 0;
    virtual const std::wstring& SelectedModule() const = 0;
    virtual void AddModeless(HWND hDlg) = 0;
    virtual void RemoveModeless(HWND hDlg) = 0;
    virtual HWND FrameWindow() const = 0;
    // T18b3 (see 1.): the module tree of this view (DocView) / of the published view (facade; nullptr = no tab).
    // Do not keep it: fetch it for every use.
    virtual ModuleTree* ActiveTree() = 0;
    // T18b3 (see 1., mdi_design 5.3): posts WM_APP_TAB_COMMAND(cmd, view id) to the frame for this view (facade:
    // the active tab; nothing without a tab).
    virtual void PostDocCommand(UINT cmd) = 0;

protected:
    ~IFrameHost() = default;   // never deleted through the interface
};

// The one main frame (nullptr before it is created / after it is destroyed). UI thread only.
IFrameHost* GetFrameHost();
