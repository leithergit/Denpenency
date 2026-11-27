// Document.h - the analysed-file model (T9): one DepGraph (T6) built on a worker thread. No ATL/WTL types here.
//
// ---- Threads (PLAN 1.4; frame side in FrameHost.h 6.) ----
//   * Every Document / WorkerReaper member function is UI-thread only (the thread that owns the frame window
//     and the owner window passed to Open()).
//   * Open() snapshots the analysis settings (AnalysisSettings::Current()), creates an AnalysisJob
//     {generation, path, BuildOptions, cancel flag} and starts ONE worker thread (CreateThread) that runs
//     DepGraph::Build. The worker touches no HWND / WTL object; it only PostMessage()s to the OWNER window
//     given to Open(hWndOwner, ...) = the document's DocView window (T18b2+; it forwards them to the frame):
//       WM_APP_ANALYSIS_PROGRESS  wParam = generation, lParam = modules parsed so far   (<= 10 per second)
//       WM_APP_ANALYSIS_DONE      wParam = generation, lParam = (LPARAM)DepGraph* (owned by the message; the
//                                 worker deletes it when PostMessage fails). A cancelled build also ends with
//                                 DONE: the partial graph (DepGraph::Cancelled()).
//       WM_APP_ANALYSIS_FAILED    wParam = generation, lParam = Win32 error code (ERROR_BAD_EXE_FORMAT: the
//                                 root is not a loadable PE; ERROR_NOT_ENOUGH_MEMORY; ERROR_UNHANDLED_EXCEPTION:
//                                 the worker's top-level catch(...) or its SEH guard, e.g. an access violation
//                                 in the parser). The text comes from OnAnalysisFailed.
//   * Generation() (T18b1, mdi_design 3.1-3): PROCESS-WIDE unique, never 0 (0 = "no document", e.g. Extras'
//     g_findGen), never reused. Every Document takes a fresh value at construction and on every Open / Close /
//     Shutdown / Retire / TakeModel (one process counter for all Documents; only ever compared for equality, so
//     two documents can never share a generation and Generation() - 1 is always a stale value). A message whose
//     generation is not the current one is stale: dropped (a stale DONE result is deleted). Superseded / closed
//     jobs get their cancel flag set and are joined lazily (reaped in Open / Close, joined in Shutdown, handed
//     to a WorkerReaper by Retire). Replaced / stale graphs are freed on a short-lived disposer thread (tracked
//     like a superseded worker), never on the UI thread before Shutdown / Retire.
//   * Shutdown(deadlineTick) (frame WM_DESTROY): closes the result channel (from then on no worker posts DONE /
//     FAILED; a worker finishing later frees its own result), cancels every job, waits for the workers until the
//     GetTickCount() value deadlineTick (shared budget: several Documents + a WorkerReaper may use one deadline;
//     the remaining time is computed only with docdetail::RemainingMs, GetTickCount wrap-around safe), deletes
//     the results already queued for the owner window, IsOpen() = false. Shutdown() = Shutdown(GetTickCount() +
//     kExitJoinBudgetMs) (5000 ms, the pre-T18 behaviour). BeginShutdown() does only the non-blocking first half
//     (close the channel + cancel), so a frame with N documents can let all workers stop in parallel before it
//     joins any of them (mdi_design 5.4). Returns false when a worker missed the deadline: it keeps its own job
//     reference and is STILL RUNNING (e.g. a pathological PE holding one parse step > 5 s). Then the process must
//     not run the CRT static teardown (the worker uses static tables: KnownDlls, ApiSet schema, Path
//     constants...): the frame records it (CMainFrame::WorkersAbandoned) and wWinMain ends with ExitProcess(0)
//     after the settings were saved in WM_DESTROY. Call Shutdown for EVERY document (no short-circuit: an
//     un-shut document keeps its channel open and its queued DONE results leak).
//   * Retire(reaper) (T18b1; closing ONE tab while the process goes on, mdi_design 5.2 step 4): the
//     NON-BLOCKING variant of Shutdown: closes the channel, cancels, drains the DONE results queued for the
//     owner window (freed on the reaper's disposer threads), hands every worker / disposer handle to the reaper
//     (which closes them once finished and joins them at exit), forgets the owner window (so ~Document never
//     drains a queue of a re-used HWND value) and KEEPS the model (panes may still reference it until their
//     windows are destroyed; take it afterwards with TakeModel() and give it to reaper.DisposeAsync). It never
//     waits, except the bounded join when the reaper cannot grow its handle list (out of memory). After
//     Retire + TakeModel the Document is inert and its destructor does nothing (no wait, no free).
//   * After BeginShutdown / Shutdown / Retire the Document cannot be opened again: Open fails WITHOUT any side effect
//     (T18b3, review_T18b1 suggestion 1: the gate is checked before Open's own Close(), so the kept model is not
//     freed). Close() must not be called after them either (it would free the kept model synchronously while panes
//     may still reference it; Debug: DW32_VERIFY). After Retire only TakeModel / LiveThreadCount / the destructor.
//   * Shutdown(deadline, &reaper) (T18b3, review_T18b1 suggestion 2) hands the DONE results it drains to the
//     reaper's disposer threads instead of freeing them on the UI thread; the caller joins them with
//     reaper.JoinAll(deadline) (the frame's exit, mdi_design 5.4). Without a reaper they are freed synchronously.
//   * PROGRESS is not posted any more once the channel is closed (T18b3, review_T18b1 suggestion 3).
//   * Debug test hook (Debug builds only; compiled out of Release): environment variable
//     DW32_TEST_WORKER_STALL_MS=N makes every worker sleep N ms after DepGraph::Build, ignoring the cancel flag
//     (N > 5000 forces the Shutdown timeout). T18b1 (mdi_design 7.2 / S9): with DW32_TEST_WORKER_STALL_MATCH=
//     <substring> set (non-empty) only an analysis whose root path contains that substring (ASCII
//     case-insensitive) stalls; the others run normally. Unset = every worker stalls (the old behaviour).
//     While stalled, a worker that sees the CRT destroy the statics of Document.cpp terminates the process with
//     exit code 3 (the race above happened). Debug only as well: DW32_TEST_NO_FAST_EXIT=1 makes wWinMain skip
//     the ExitProcess (negative control: exit code 3 expected). Covered by the GUI regression tests.
//     T34d (Debug only): DW32_TEST_WIN7_LOADER=1 makes the analysis use an empty API set schema
//     (SearchConfig::apiSetSchema) and this system's KnownDLLs without ucrtbase.dll (overrideKnownDlls), so
//     api-ms-win-crt-* names resolve to real files and ucrtbase.dll is searched for as on Windows 7.
//     Covered by the GUI regression tests.
//
// ---- Lifetime / pointer invalidation (for T10-T14) ----
//   * Graph() / FindModule() / Module pointers are valid from the Ready broadcast (kDocReady) until the next
//     Closing broadcast (kDocClosing): the frame always sends Closing BEFORE Open() / Close() replace or free
//     the graph. Drop every DepGraph* / ModuleInfo* / DepEdge* / PeFile* at Closing.
//   * While IsBusy() (analysis running) Graph() is nullptr even though IsOpen() is true.
//   * After a cancel (File > Cancel Analysis) the partial graph becomes the model: IsIncomplete() == true
//     (see DepGraph.h "Partial graph after a cancel"); the status bar says "(incomplete)".
//   * The graph is immutable: every accessor is const and may be used freely on the UI thread.
//
// ---- Module identity (FrameHost.h 1: the string the panes exchange via OnModuleSelected / SetModule) ----
//   Use DepModule::key (util::NormalizeKey(path) for a file, "?nf:" / "?mm:" / "?api:" + lower-case name for a
//   placeholder). FindModule() also accepts a full path (any case / form) or, as a last resort, a module name
//   (DepModule::name / base name of the path, case-insensitive; the first match in BFS order).
//
// ---- Settings -> SearchConfig / BuildOptions (AnalysisSettings) ----
//   Settings::Data: treeBuild (0 ChildOnly, 1 RecursiveOnlyOnDirectImports, 2 Recursive), workingDir (empty =
//   the analysed file's directory; environment variables expanded), searchFolders (expanded, at most 64).
//   INI [Options] extras (Settings::GetInt): UserFoldersFirst (0/1, default 0), MaxDepth (-1 unlimited, or
//   1..1000; default -1), ResolveForwarders (0/1, default 0). A settings change takes effect through a new
//   analysis (a new DepGraph): the frame calls Open(path) again when AnalysisSettingsChanged().
#pragma once
#include <windows.h>
#include <memory>
#include <string>
#include <vector>
#include "core/DepGraph.h"

using ModuleInfo = DepModule;   // T6 model type (PLAN 1.3)

// The settings an analysis depends on (snapshot taken by Document::Open).
struct AnalysisSettings {
    int treeBuild = 1;                     // Settings::TreeBuild
    std::wstring workingDir;               // as stored (unexpanded); empty = the file's directory
    std::vector<std::wstring> searchFolders;
    bool userFoldersFirst = false;
    int maxDepth = -1;
    bool resolveForwarders = false;

    static AnalysisSettings Current();     // Settings::Get() + the INI extras above
    BuildOptions ToBuildOptions(const std::wstring& rootFullPath) const;
    bool operator==(const AnalysisSettings& o) const;
    bool operator!=(const AnalysisSettings& o) const { return !(*this == o); }
};

namespace docdetail {
struct AnalysisJob;
struct PostGate;

// T18b1 (mdi_design 5.4 / S4): milliseconds left until the GetTickCount() value deadlineTick, 0 when it has
// passed. Signed difference, so it stays correct across the 49.7-day GetTickCount wrap-around (valid while the
// deadline is less than ~24.8 days away). THE only remaining-time computation used by Document::Shutdown,
// WorkerReaper::JoinAll and the bounded fallback joins.
inline DWORD RemainingMs(DWORD deadlineTick, DWORD nowTick) noexcept
{
    const LONG d = static_cast<LONG>(deadlineTick - nowTick);
    return d > 0 ? static_cast<DWORD>(d) : 0;
}
}  // namespace docdetail

// T18b1 (mdi_design 2.1 / 5.2 / 5.4): owns the handles of threads nobody waits for synchronously - the workers /
// disposers of retired Documents (Document::Retire) and the graph disposers it starts itself (DisposeAsync).
// The frame keeps one, calls Reap() when idle and JoinAll(deadline) at exit (same deadline as the Documents'
// Shutdown). UI thread only. Every member is noexcept: they are used on paths that must not throw (closing a
// tab in the idle executor, WM_DESTROY).
class WorkerReaper
{
public:
    WorkerReaper() = default;
    ~WorkerReaper();   // closes the handles still held WITHOUT waiting: call JoinAll first (frame WM_DESTROY)
    WorkerReaper(const WorkerReaper&) = delete;
    WorkerReaper& operator=(const WorkerReaper&) = delete;

    // Makes room for 'count' more handles, so the next 'count' Adopt calls cannot fail. false = out of memory.
    bool Reserve(size_t count) noexcept;
    // Takes ownership of a thread handle (nullptr is ignored). Call Reserve first. Without reserved room
    // (out of memory) the thread is joined here instead - bounded (5000 ms); one that does not end in time is
    // let go (handle closed) and Abandoned() turns true.
    void Adopt(HANDLE thread) noexcept;
    // Frees 'graph' on a short-lived disposer thread whose handle is adopted (freeing a big graph takes 100+ ms).
    // Synchronous when the handle cannot be tracked or no thread can be started.
    void DisposeAsync(std::unique_ptr<DepGraph> graph) noexcept;
    // Closes the handles of the threads that have ended (no waiting).
    void Reap() noexcept;
    // Waits for every held thread until the GetTickCount() value deadlineTick (docdetail::RemainingMs), closes
    // all handles. true = all of them ended; false = at least one is still running (Abandoned() turns true:
    // the process must end with ExitProcess, see Document.h "Threads").
    bool JoinAll(DWORD deadlineTick) noexcept;
    size_t Count() const noexcept { return m_threads.size(); }   // handles held (call Reap() first for "alive")
    // true once a thread was let go without a join (Adopt fallback, JoinAll miss, Document::Retire fallback).
    bool Abandoned() const noexcept { return m_abandoned; }
    void MarkAbandoned() noexcept { m_abandoned = true; }

private:
    std::vector<HANDLE> m_threads;
    bool m_abandoned = false;
};

class Document
{
public:
    // Join budget of Shutdown() without a deadline (and of the frame's exit, mdi_design 5.4).
    static constexpr DWORD kExitJoinBudgetMs = 5000;   // constexpr: may be ODR-used (std::min etc.)

    Document();    // takes a fresh process-wide generation
    ~Document();   // Shutdown() if the frame did not (does nothing after Shutdown, or after Retire + TakeModel)
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;

    // Starts opening 'path' (a full path): cancels the running job and frees the old model (Generation()
    // changes), then starts the analysis. Returns true when it started (IsOpen() && IsBusy() until the result
    // is applied); false with a user-presentable reason in *err (if err != nullptr) on a synchronous failure
    // (thread creation failed, or the Document was shut down / retired; the document is closed then).
    bool Open(HWND hWndOwner, const std::wstring& path, std::wstring* err);
    // Closes the model; cancels a running analysis (its late messages become stale). Generation() changes.
    void Close();
    // Requests the running analysis to stop. Its DONE still arrives (current generation) with the partial
    // graph, which becomes the model with IsIncomplete() == true. Returns false when nothing is running.
    bool Cancel();
    // First half of Shutdown, non-blocking and idempotent: close the result channel and set the cancel flag of
    // the running job (superseded jobs are cancelled already). The state is unchanged otherwise; call
    // Shutdown(deadline) or Retire afterwards. Lets the frame stop all workers in parallel (mdi_design 5.4).
    void BeginShutdown() noexcept;
    // Frame WM_DESTROY: close the result channel, cancel + join the workers until deadlineTick (GetTickCount()
    // value; see "Threads" above) and free undelivered results. IsOpen() = false; the model is kept (panes may
    // still reference it while their windows are destroyed; TakeModel() or the destructor frees it). Returns
    // true when every worker / disposer thread was joined; false = one is still running (see "Threads" above:
    // end the process with ExitProcess, skipping the CRT teardown). Idempotent.
    // reaper != nullptr: the drained DONE results go to reaper->DisposeAsync (the caller joins it before its deadline).
    bool Shutdown(DWORD deadlineTick, WorkerReaper* reaper = nullptr);
    bool Shutdown();   // = Shutdown(GetTickCount() + kExitJoinBudgetMs)
    // Closing one document while the process goes on (see "Threads" above): non-blocking Shutdown that hands
    // every thread handle (and the queued DONE results, for freeing) to 'reaper', sets the owner window to
    // nullptr and keeps the model. IsOpen() = false, Generation() changes. Call it BEFORE the owner window is
    // destroyed (the drain needs the window).
    void Retire(WorkerReaper& reaper) noexcept;
    // Hands the model to the caller (typically reaper.DisposeAsync(doc.TakeModel()) after Retire / Shutdown and
    // after the panes' windows are gone). Afterwards Graph() == nullptr, IsOpen() == false, Path() is empty and
    // Generation() has changed (a running job is cancelled; its late messages are stale).
    std::unique_ptr<DepGraph> TakeModel() noexcept;
    // Threads owned by this Document that are still running (current worker + superseded workers + disposers
    // not reaped yet). Debug / test aid (mdi_design 7.2 hook 16).
    int LiveThreadCount() const noexcept;
    // Frees a DONE result (lParam = DepGraph*) without applying it, off the UI thread (the frame's fallback
    // when it can neither defer nor re-post a DONE).
    void DiscardResult(LPARAM lParam);

    // ---- worker -> frame messages (FrameHost.h 6.). All return false for a stale generation. ----
    // Progress: sets *statusText (status-bar text) - return true to show it.
    bool OnAnalysisProgress(WPARAM wParam, LPARAM lParam, std::wstring* statusText);
    // Done: takes ownership of lParam (DepGraph*) in every case. true = the result is now the model (IsBusy()
    // turns false) and the frame must run its "ready" path.
    bool OnAnalysisDone(WPARAM wParam, LPARAM lParam);
    // Failed: true = the current analysis failed; the document is closed and *msg holds the reason.
    bool OnAnalysisFailed(WPARAM wParam, LPARAM lParam, std::wstring* msg);

    // ---- model (UI thread; see "Lifetime" above) ----
    const DepGraph* Graph() const { return (m_open && !m_busy) ? m_graph.get() : nullptr; }
    // The module string the panes exchange (OnModuleSelected / SetModule) -> model; see "Module identity".
    // nullptr when unknown, nothing is open or the analysis is still running.
    const ModuleInfo* FindModule(const std::wstring& module) const;
    // Settings used by the current model / running analysis, and whether Settings now differ from them.
    const AnalysisSettings& UsedSettings() const { return m_settings; }
    bool AnalysisSettingsChanged() const { return m_open && AnalysisSettings::Current() != m_settings; }

    bool IsOpen() const { return m_open; }
    bool IsBusy() const { return m_busy; }               // analysis running (model not usable yet)
    bool IsIncomplete() const { return m_incomplete; }   // the model is the partial graph of a cancelled run
    UINT Generation() const { return m_generation; }     // process-wide unique, != 0; see "Threads"
    const std::wstring& Path() const { return m_path; }
    int ModuleCount() const { return m_modules; }       // status bar "N modules"
    int ProblemCount() const { return m_problems; }     // status bar "M problems" (all, incl. benign)
    int BenignCount() const { return m_benign; }        // status bar "(K benign)"
    DWORD ElapsedMs() const { return m_elapsedMs; }      // status bar "X ms" (DepGraph::ElapsedMs)
    double ElapsedSeconds() const { return m_elapsedMs / 1000.0; }
    // "N modules[ (incomplete)], M problems (K benign), X ms" - empty while busy / closed.
    std::wstring SummaryText() const;

private:
    void ClearModel();
    void CancelCurrent();      // cancel flag of the running job; its thread goes to m_oldThreads
    void ReapThreads();        // close the handles of finished superseded workers / disposers
    // Frees a graph on a short-lived thread (a big graph takes 100+ ms to free: keeps the UI responsive); its
    // handle joins m_oldThreads. Synchronous after Shutdown() / Retire() or when no thread can be started.
    void DisposeGraph(std::unique_ptr<DepGraph> graph);

    HWND m_owner = nullptr;
    bool m_gateClosed = false;  // BeginShutdown ran (Shutdown / Retire do it): Open refuses from now on
    bool m_shutdown = false;    // Shutdown / Retire ran: no new disposer threads (graphs are freed synchronously)
    bool m_abandoned = false;   // a worker was let go without a join (Shutdown() returns false)
    bool m_open = false;
    bool m_busy = false;
    bool m_incomplete = false;
    UINT m_generation = 0;      // set by the constructor (process-wide NextGeneration(), never 0)
    std::wstring m_path;
    AnalysisSettings m_settings;
    std::unique_ptr<DepGraph> m_graph;
    int m_modules = 0;
    int m_problems = 0;
    int m_benign = 0;
    DWORD m_elapsedMs = 0;

    std::shared_ptr<docdetail::AnalysisJob> m_job;   // running (or last) job of the current generation
    HANDLE m_thread = nullptr;                       // its worker
    std::vector<HANDLE> m_oldThreads;                // cancelled workers / graph disposers not joined yet
    std::shared_ptr<docdetail::PostGate> m_gate;     // closed by Shutdown(); shared with every job
};
