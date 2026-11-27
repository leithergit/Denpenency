// Document.cpp - analysed-file model + background analysis (T9). See Document.h for the contract.
#include "Document.h"
#include "FrameHost.h"
#include "Settings.h"
#include "core/KnownDlls.h"   // T34d Debug test switch DW32_TEST_WIN7_LOADER
#include "util/Path.h"
#include "util/Str.h"
#include <cwchar>
#include <new>

namespace docdetail {

// Closes the worker -> frame result channel (T9-fix, review_T9 suggestion 3). Shared by the Document and every
// job. A worker posts DONE / FAILED only while holding 'lock' shared and only if !closed; Shutdown() sets
// 'closed' under the exclusive lock BEFORE it joins / drains, so every result is either already in the frame's
// queue when the drain runs (freed there) or never posted (the worker frees it itself). SRWLOCK: Vista+, no
// destructor, no allocation.
struct PostGate {
    SRWLOCK lock = SRWLOCK_INIT;
    // Written only under the exclusive lock (BeginShutdown). Read under the shared lock by PostFinal, and without the
    // lock by ProgressThunk (T18b3, review_T18b1 suggestion 3: a PROGRESS after Retire is skipped; a racing one is
    // still harmless - stale generation - only the HWND it goes to may be a re-used value, so skip it when we can).
    volatile LONG closed = 0;
};

// One analysis run. Shared by the UI thread (Document::m_job) and the worker (its own reference), so a worker
// that outlives Shutdown()'s deadline never touches freed memory.
struct AnalysisJob {
    volatile LONG cancel = 0;     // DepGraph::Build cancel flag (set by the UI thread)
    volatile LONG finished = 0;   // 1 once the worker wrote 'error' and posted its last message
    volatile LONG known = 0;      // modules discovered so far (for the progress text)
    UINT generation = 0;
    HWND hwnd = nullptr;          // the owning DocView window (Document::Open's owner); used only with PostMessageW
    std::wstring path;
    BuildOptions options;
    std::shared_ptr<PostGate> gate;   // the Document's gate (see PostFinal)
#ifdef _DEBUG
    DWORD testStallMs = 0;        // DW32_TEST_WORKER_STALL_MS (+ _MATCH) (Document.h "Debug test hook")
#endif
    // worker-only (progress throttling)
    DWORD lastPostTick = 0;
    bool postedProgress = false;
    // written by the worker before 'finished' = 1, read by the UI thread only after it saw finished == 1
    std::wstring error;
};

}  // namespace docdetail

using docdetail::AnalysisJob;

namespace {

const DWORD kProgressIntervalMs = 100;   // <= 10 PROGRESS messages per second
// Bound of the synchronous fallback joins (a thread handle that cannot be tracked for lack of memory).
const DWORD kFallbackJoinMs = 5000;

// T18b1 (mdi_design 3.1-3): process-wide generation counter, UI thread only. Constant-initialised, no destructor.
UINT s_lastGeneration = 0;

// Next process-wide generation: unique, never 0 ("no document"). Wraps only after 2^32 - 1 documents/analyses.
UINT NextGeneration() noexcept
{
    if (++s_lastGeneration == 0)
        ++s_lastGeneration;
    return s_lastGeneration;
}

// Waits for thread 'h' until the GetTickCount() value deadlineTick. true = it has ended. The remaining time is
// computed only with docdetail::RemainingMs (Document.h; GetTickCount wrap-around safe).
bool WaitUntil(HANDLE h, DWORD deadlineTick) noexcept
{
    return ::WaitForSingleObject(h, docdetail::RemainingMs(deadlineTick, ::GetTickCount())) == WAIT_OBJECT_0;
}

bool HasEnded(HANDLE h) noexcept
{
    return ::WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
}

void ProgressThunk(void* ctx, DWORD modulesDone, DWORD modulesKnown, const wchar_t* /*current*/)
{
    AnalysisJob* job = static_cast<AnalysisJob*>(ctx);
    ::InterlockedExchange(&job->known, static_cast<LONG>(modulesKnown));
    // T18b3 (review_T18b1 suggestion 3): the channel is closed (Shutdown / Retire): the owner window may be gone and
    // its HWND value re-used by another window; do not post there any more.
    if (job->gate && ::InterlockedCompareExchange(&job->gate->closed, 0, 0) != 0)
        return;
    const DWORD now = ::GetTickCount();
    if (job->postedProgress && now - job->lastPostTick < kProgressIntervalMs)
        return;
    job->postedProgress = true;
    job->lastPostTick = now;
    ::PostMessageW(job->hwnd, WM_APP_ANALYSIS_PROGRESS, static_cast<WPARAM>(job->generation),
                   static_cast<LPARAM>(modulesDone));
}

// The worker's last message (DONE / FAILED). false = not posted (the gate is closed by Shutdown(), or the
// frame is gone): the caller still owns whatever lParam points to. No C++ objects with destructors here.
bool PostFinal(AnalysisJob* job, UINT msg, LPARAM lParam)
{
    docdetail::PostGate* g = job->gate.get();
    ::AcquireSRWLockShared(&g->lock);
    const bool posted = g->closed == 0 &&
        ::PostMessageW(job->hwnd, msg, static_cast<WPARAM>(job->generation), lParam) != FALSE;
    ::ReleaseSRWLockShared(&g->lock);
    return posted;
}

#ifdef _DEBUG
// ---- Debug test hook (Document.h "Debug test hook"): proves the Shutdown() timeout exit path. ----
// g_staticsGone turns 1 when the CRT runs this file's static destructors (exit() after WinMain returned). A
// stalled worker that sees it terminates the process with kStaticsGoneExitCode: "a worker was still running
// while the CRT tore the statics down" - exactly the review_T9 general-1 race the frame / App.cpp now avoid.
volatile LONG g_stallActive = 0;
volatile LONG g_staticsGone = 0;
const UINT kStaticsGoneExitCode = 3;
struct StaticTeardownProbe {
    ~StaticTeardownProbe()
    {
        ::InterlockedExchange(&g_staticsGone, 1);
        if (::InterlockedCompareExchange(&g_stallActive, 0, 0))
            ::Sleep(500);   // give the stalled worker (polls every 20 ms) time to observe it
    }
} g_staticTeardownProbe;

void TestStall(const AnalysisJob* job)
{
    if (!job->testStallMs)
        return;
    ::InterlockedExchange(&g_stallActive, 1);
    const DWORD start = ::GetTickCount();
    while (::GetTickCount() - start < job->testStallMs) {   // ignores the cancel flag on purpose
        if (::InterlockedCompareExchange(&g_staticsGone, 0, 0))
            ::TerminateProcess(::GetCurrentProcess(), kStaticsGoneExitCode);
        ::Sleep(20);
    }
    ::InterlockedExchange(&g_stallActive, 0);
}

// The stall for an analysis of 'rootPath': DW32_TEST_WORKER_STALL_MS, restricted by DW32_TEST_WORKER_STALL_MATCH
// (T18b1, mdi_design 7.2 / S9): when that is set (non-empty) only a root path containing it (ASCII
// case-insensitive) stalls. May throw std::bad_alloc (Open catches it).
DWORD TestStallMsFor(const std::wstring& rootPath)
{
    wchar_t stall[16] = {};
    if (::GetEnvironmentVariableW(L"DW32_TEST_WORKER_STALL_MS", stall, 16) - 1u >= 15u)
        return 0;   // unset, empty or too long
    const DWORD ms = static_cast<DWORD>(wcstoul(stall, nullptr, 10));
    if (!ms)
        return 0;
    const DWORD need = ::GetEnvironmentVariableW(L"DW32_TEST_WORKER_STALL_MATCH", nullptr, 0);
    if (need <= 1)
        return ms;   // unset (0) or empty: every worker stalls (pre-T18b1 behaviour)
    std::wstring match(need, L'\0');
    const DWORD got = ::GetEnvironmentVariableW(L"DW32_TEST_WORKER_STALL_MATCH", &match[0], need);
    if (got == 0 || got >= need)
        return ms;   // vanished / grew meanwhile (another thread changed it): treat as unset
    match.resize(got);
    return util::ToLowerAscii(rootPath).find(util::ToLowerAscii(match)) != std::wstring::npos ? ms : 0;
}
#endif

// Build + post DONE (C++ part of the worker). Returns 0 when the run ended with DONE (posted, or freed because
// the gate is closed / the frame is gone), else the FAILED code (job->error may hold the detail).
LPARAM BuildAndPost(AnalysisJob* job)
{
    try {
        std::unique_ptr<DepGraph> graph(new DepGraph());
        graph->Build(job->path, job->options, &job->cancel, &ProgressThunk, job);
#ifdef _DEBUG
        TestStall(job);
#endif
        if (!graph->RootError().empty()) {
            job->error = graph->RootError();
            return ERROR_BAD_EXE_FORMAT;
        }
        ::InterlockedExchange(&job->finished, 1);
        if (PostFinal(job, WM_APP_ANALYSIS_DONE, reinterpret_cast<LPARAM>(graph.get())))
            graph.release();   // owned by the message now
        // else: Shutdown() closed the gate (or the frame is gone): nobody else will free it - unique_ptr does
        return 0;
    } catch (const std::bad_alloc&) {
        return ERROR_NOT_ENOUGH_MEMORY;
    } catch (...) {
        return ERROR_UNHANDLED_EXCEPTION;
    }
}

// SEH guard (review_T9 suggestion 4): an access violation in the parser (a mapped PE file that is truncated
// while it is read - EXCEPTION_IN_PAGE_ERROR - or a bad pointer from a corrupt file) becomes FAILED /
// ERROR_UNHANDLED_EXCEPTION instead of killing the process. __try cannot share a function with C++ objects that
// need unwinding, hence this separate frame without any. Under /EHsc the C++ frames between the fault and here
// are not unwound (their objects leak) - acceptable for a should-never-happen path.
// T17b1 (review_T9 re-review 1 R1-3): only these two codes are handled. Everything else (stack overflow,
// heap corruption 0xC0000374, fail-fast 0xC0000409, illegal instruction, C++ exceptions 0xE06D7363 - those are
// caught in BuildAndPost anyway) is NOT ours to swallow: the process state is unknown, let the OS report it.
static int WorkerExceptionFilter(DWORD code)
{
    return (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) ? EXCEPTION_EXECUTE_HANDLER
                                                                                  : EXCEPTION_CONTINUE_SEARCH;
}

void RunGuarded(AnalysisJob* job)
{
    LPARAM failure = 0;
    __try {
        failure = BuildAndPost(job);
    } __except (WorkerExceptionFilter(GetExceptionCode())) {
        failure = ERROR_UNHANDLED_EXCEPTION;
    }
    if (failure) {
        ::InterlockedExchange(&job->finished, 1);
        PostFinal(job, WM_APP_ANALYSIS_FAILED, failure);
    }
}

// Worker thread. Touches no window / WTL object: PostMessageW only.
DWORD WINAPI AnalysisThread(void* param)
{
    std::shared_ptr<AnalysisJob> job;
    {
        std::shared_ptr<AnalysisJob>* p = static_cast<std::shared_ptr<AnalysisJob>*>(param);
        job.swap(*p);
        delete p;
    }
    RunGuarded(job.get());
    return 0;
}

// Graph disposer thread: freeing a full graph (hundreds of PeFiles, export indexes, strings) takes 100+ ms.
DWORD WINAPI DisposeThread(void* param)
{
    delete static_cast<DepGraph*>(param);
    return 0;
}

std::wstring FailureText(LPARAM code)
{
    switch (code) {
    case ERROR_BAD_EXE_FORMAT: return L"not a valid PE file";
    case ERROR_NOT_ENOUGH_MEMORY: return L"out of memory";
    case ERROR_UNHANDLED_EXCEPTION: return L"internal error";
    default: return L"error " + std::to_wstring(static_cast<long long>(code));
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// AnalysisSettings

AnalysisSettings AnalysisSettings::Current()
{
    AnalysisSettings s;
    const Settings::Data& d = Settings::Get();
    s.treeBuild = d.treeBuild;
    s.workingDir = d.workingDir;
    for (const std::wstring& f : d.searchFolders) {
        if (s.searchFolders.size() >= static_cast<size_t>(Settings::kMaxSearchFolders))
            break;
        if (!f.empty())
            s.searchFolders.push_back(f);
    }
    s.userFoldersFirst = Settings::GetInt(L"Options", L"UserFoldersFirst", 0, 0, 1) != 0;
    s.maxDepth = Settings::GetInt(L"Options", L"MaxDepth", -1, -1, 1000);
    if (s.maxDepth == 0)
        s.maxDepth = -1;
    s.resolveForwarders = Settings::GetInt(L"Options", L"ResolveForwarders", 0, 0, 1) != 0;
    return s;
}

BuildOptions AnalysisSettings::ToBuildOptions(const std::wstring& rootFullPath) const
{
    BuildOptions o;
    o.search.appDir = util::DirName(rootFullPath);
    o.search.workingDir = workingDir.empty() ? o.search.appDir : util::ExpandEnv(workingDir);
    for (const std::wstring& f : searchFolders) {
        std::wstring e = util::ExpandEnv(f);
        if (!e.empty())
            o.search.userFolders.push_back(e);
    }
    o.search.userFoldersFirst = userFoldersFirst;
    switch (treeBuild) {
    case Settings::kChildOnly: o.behaviour = TreeBuildBehaviour::ChildOnly; break;
    case Settings::kRecursive: o.behaviour = TreeBuildBehaviour::Recursive; break;
    default: o.behaviour = TreeBuildBehaviour::RecursiveOnlyOnDirectImports; break;
    }
    o.maxDepth = maxDepth;
    o.resolveForwarders = resolveForwarders;
    o.validateSymbols = true;
    return o;
}

// T9-fix (review_T9 suggestion 6): compares what ToBuildOptions() feeds the resolver - the EXPANDED working
// directory / search folders (empty expansions dropped, order significant: it is the search order) -
// case-insensitively (Windows file names are; the resolver probes with case-insensitive file APIs). So editing
// only the case or the %VAR% spelling of an equivalent path does not trigger a spurious re-analysis, while
// any change that can alter a resolution result still does.
namespace {
std::vector<std::wstring> ExpandedFolders(const std::vector<std::wstring>& folders)
{
    std::vector<std::wstring> v;
    for (const std::wstring& f : folders) {
        std::wstring e = util::ExpandEnv(f);
        if (!e.empty())
            v.push_back(std::move(e));
    }
    return v;
}
}  // namespace

bool AnalysisSettings::operator==(const AnalysisSettings& o) const
{
    if (treeBuild != o.treeBuild || userFoldersFirst != o.userFoldersFirst || maxDepth != o.maxDepth ||
        resolveForwarders != o.resolveForwarders || workingDir.empty() != o.workingDir.empty())
        return false;   // empty working directory = the file's directory (not comparable to a fixed one)
    if (!workingDir.empty() && !util::EqualNoCase(util::ExpandEnv(workingDir), util::ExpandEnv(o.workingDir)))
        return false;
    const std::vector<std::wstring> a = ExpandedFolders(searchFolders);
    const std::vector<std::wstring> b = ExpandedFolders(o.searchFolders);
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!util::EqualNoCase(a[i], b[i]))
            return false;
    return true;
}

// ---------------------------------------------------------------------------------------------------------
// WorkerReaper (T18b1)

WorkerReaper::~WorkerReaper()
{
    for (HANDLE h : m_threads)
        ::CloseHandle(h);   // no wait: the frame joined them in WM_DESTROY (JoinAll)
}

bool WorkerReaper::Reserve(size_t count) noexcept
{
    try {
        m_threads.reserve(m_threads.size() + count);
        return true;
    } catch (...) {   // std::bad_alloc / std::length_error
        return false;
    }
}

void WorkerReaper::Adopt(HANDLE thread) noexcept
{
    if (!thread)
        return;
    if (m_threads.size() < m_threads.capacity()) {
        m_threads.push_back(thread);   // room reserved: no allocation, cannot throw
        return;
    }
    // Not reserved (out of memory): join here, bounded; a thread still running is let go.
    if (!WaitUntil(thread, ::GetTickCount() + kFallbackJoinMs))
        m_abandoned = true;
    ::CloseHandle(thread);
}

void WorkerReaper::DisposeAsync(std::unique_ptr<DepGraph> graph) noexcept
{
    if (!graph || !Reserve(1))
        return;   // freed here (synchronously) by the unique_ptr
    HANDLE h = ::CreateThread(nullptr, 0, &DisposeThread, graph.get(), 0, nullptr);
    if (!h)
        return;   // likewise
    graph.release();   // owned by the disposer now
    Adopt(h);          // room reserved above
}

void WorkerReaper::Reap() noexcept
{
    size_t keep = 0;
    for (size_t i = 0; i < m_threads.size(); ++i) {
        if (HasEnded(m_threads[i]))
            ::CloseHandle(m_threads[i]);
        else
            m_threads[keep++] = m_threads[i];
    }
    m_threads.resize(keep);   // shrinking: no allocation
}

bool WorkerReaper::JoinAll(DWORD deadlineTick) noexcept
{
    bool all = true;
    for (HANDLE h : m_threads) {
        if (!WaitUntil(h, deadlineTick))
            all = false;
        ::CloseHandle(h);
    }
    m_threads.clear();
    if (!all)
        m_abandoned = true;
    return all;
}

// ---------------------------------------------------------------------------------------------------------
// Document

Document::Document() : m_generation(NextGeneration()) {}

Document::~Document()
{
    Shutdown();   // idempotent; joins workers the frame did not join (nothing to do after Shutdown / Retire)
}

void Document::DisposeGraph(std::unique_ptr<DepGraph> graph)
{
    if (!graph || m_shutdown)
        return;   // freed here (synchronously)
    try {
        m_oldThreads.reserve(m_oldThreads.size() + 1);   // the push_back below cannot throw
    } catch (const std::bad_alloc&) {
        return;
    }
    HANDLE h = ::CreateThread(nullptr, 0, &DisposeThread, graph.get(), 0, nullptr);
    if (!h)
        return;
    graph.release();   // owned by the disposer now
    m_oldThreads.push_back(h);
}

void Document::ClearModel()
{
    DisposeGraph(std::move(m_graph));
    m_incomplete = false;
    m_modules = 0;
    m_problems = 0;
    m_benign = 0;
    m_elapsedMs = 0;
}

void Document::CancelCurrent()
{
    if (m_job)
        ::InterlockedExchange(&m_job->cancel, 1);
    m_job.reset();
    if (!m_thread)
        return;
    try {
        m_oldThreads.reserve(m_oldThreads.size() + 1);   // review_T9 suggestion 1: the push_back cannot throw
    } catch (const std::bad_alloc&) {
        // Cannot track it: join it here (bounded; it is cancelled), else let it go and tell Shutdown().
        if (!WaitUntil(m_thread, ::GetTickCount() + kFallbackJoinMs))
            m_abandoned = true;
        ::CloseHandle(m_thread);
        m_thread = nullptr;
        return;
    }
    m_oldThreads.push_back(m_thread);
    m_thread = nullptr;
}

void Document::ReapThreads()
{
    for (size_t i = 0; i < m_oldThreads.size();) {
        if (::WaitForSingleObject(m_oldThreads[i], 0) == WAIT_OBJECT_0) {
            ::CloseHandle(m_oldThreads[i]);
            m_oldThreads.erase(m_oldThreads.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

bool Document::Open(HWND hWndOwner, const std::wstring& path, std::wstring* err)
{
    // T18b3 (review_T18b1 suggestion 1): checked BEFORE Close(). After BeginShutdown / Shutdown / Retire the job
    // could never deliver its result, and Close() would free the model that is kept for TakeModel() - synchronously
    // (m_shutdown) and while panes may still reference it. So the call is refused without any side effect.
    if (m_gateClosed) {
        DW32_VERIFY(!m_gateClosed);   // no caller does this (Document.h "Threads"); Debug trip-wire
        if (err) *err = L"The document is being closed";
        return false;
    }
    Close();   // new generation, cancels the running job: anything still queued for it becomes stale
    if (path.empty()) {
        if (err) *err = L"Empty path";
        return false;
    }
    std::shared_ptr<AnalysisJob>* param = nullptr;
    try {
        m_owner = hWndOwner;
        m_settings = AnalysisSettings::Current();
        if (!m_gate)
            m_gate = std::make_shared<docdetail::PostGate>();
        std::shared_ptr<AnalysisJob> job = std::make_shared<AnalysisJob>();
        job->generation = m_generation;
        job->hwnd = hWndOwner;
        job->path = path;
        job->options = m_settings.ToBuildOptions(path);
        job->gate = m_gate;
#ifdef _DEBUG
        job->testStallMs = TestStallMsFor(path);
        {   // T34d: DW32_TEST_WIN7_LOADER=1 - an empty API set schema (Windows 7: no api-ms-win-crt-* sets) and this
            // system's KnownDLLs without ucrtbase.dll (not a KnownDLL on Windows 7)
            wchar_t v[4] = {};
            if (::GetEnvironmentVariableW(L"DW32_TEST_WIN7_LOADER", v, 4) == 1 && v[0] == L'1') {
                static const ApiSetSchema* const s_noSchema = new ApiSetSchema();   // never freed (no exit-time dtor)
                job->options.search.apiSetSchema = s_noSchema;
                WORD machine = 0;
                bool is64 = false;
                if (Resolver::ProbePe(path, &machine, &is64) == 1) {
                    job->options.search.overrideKnownDlls = true;
                    for (const std::wstring& k : knowndlls::ListForMachine(machine).names)
                        if (!util::EqualNoCase(k, L"ucrtbase.dll"))
                            job->options.search.knownDlls.push_back(k);
                }
            }
        }
#endif
        param = new std::shared_ptr<AnalysisJob>(job);
        HANDLE h = ::CreateThread(nullptr, 0, &AnalysisThread, param, 0, nullptr);
        if (!h) {
            const DWORD e = ::GetLastError();
            delete param;
            Close();
            if (err) *err = L"Cannot start the analysis thread (error " + std::to_wstring(e) + L")";
            return false;
        }
        m_job = job;
        m_thread = h;
        m_open = true;
        m_busy = true;
        m_path = path;
        return true;
    } catch (const std::bad_alloc&) {
        Close();
        if (err) *err = L"Cannot start the analysis: out of memory";
        return false;
    }
}

void Document::Close()
{
    DW32_VERIFY(!m_gateClosed);   // T18b3: Close after BeginShutdown / Shutdown / Retire is not allowed (Document.h)
    m_generation = NextGeneration();
    CancelCurrent();
    ClearModel();
    m_open = false;
    m_busy = false;
    m_path.clear();
    ReapThreads();
}

bool Document::Cancel()
{
    if (!m_busy || !m_job)
        return false;
    ::InterlockedExchange(&m_job->cancel, 1);
    return true;
}

void Document::BeginShutdown() noexcept
{
    m_gateClosed = true;   // Open refuses from now on (a new job could never deliver its result)
    // Close the result channel first (see docdetail::PostGate): from now on no worker can post DONE / FAILED
    // (a worker that finishes later - even after any deadline - frees its own result), so a drain after this
    // sees every result that was ever posted.
    if (m_gate) {
        ::AcquireSRWLockExclusive(&m_gate->lock);
        ::InterlockedExchange(&m_gate->closed, 1);
        ::ReleaseSRWLockExclusive(&m_gate->lock);
    }
    if (m_job)
        ::InterlockedExchange(&m_job->cancel, 1);   // superseded jobs were cancelled when they were superseded
}

bool Document::Shutdown()
{
    return Shutdown(::GetTickCount() + kExitJoinBudgetMs);
}

bool Document::Shutdown(DWORD deadlineTick, WorkerReaper* reaper)
{
    BeginShutdown();   // idempotent: gate closed, current job cancelled
    m_generation = NextGeneration();
    m_shutdown = true;   // graphs are freed synchronously from now on (nothing joins a later disposer)
    m_open = false;
    m_busy = false;
    m_job.reset();
    // Join until deadlineTick (shared with the other Documents / the frame's WorkerReaper at exit). A worker that
    // misses it keeps its own job reference and keeps running; the caller must then end the process without the
    // CRT static teardown (Document.h). The current worker is joined directly (not moved to m_oldThreads, which
    // could need memory and fall back to a join outside the deadline).
    bool allJoined = !m_abandoned;
    if (m_thread) {
        if (!WaitUntil(m_thread, deadlineTick))
            allJoined = false;
        ::CloseHandle(m_thread);
        m_thread = nullptr;
    }
    for (HANDLE h : m_oldThreads) {
        if (!WaitUntil(h, deadlineTick))
            allJoined = false;
        ::CloseHandle(h);
    }
    m_oldThreads.clear();
    m_abandoned = !allJoined;   // sticky: a second Shutdown() (from ~Document) reports it again
    // Results queued for the owner window before the gate closed are never dispatched now: free them. T18b3
    // (review_T18b1 suggestion 2): with a reaper (the frame's exit) on its disposer threads - joined by the
    // caller's reaper.JoinAll(deadline), so N queued graphs cost the UI thread nothing and stay within the budget;
    // without one (~Document, single-document callers) synchronously as before.
    if (m_owner && ::IsWindow(m_owner)) {
        MSG msg;
        while (::PeekMessageW(&msg, m_owner, WM_APP_ANALYSIS_DONE, WM_APP_ANALYSIS_DONE, PM_REMOVE | PM_NOYIELD)) {
            std::unique_ptr<DepGraph> g(reinterpret_cast<DepGraph*>(msg.lParam));
            if (reaper)
                reaper->DisposeAsync(std::move(g));   // noexcept; synchronous when it cannot start a thread
        }
    }
    // The gate is closed, so nothing can be queued for it any more: a second Shutdown (~Document) must not
    // drain a queue of a window that re-used this HWND value.
    m_owner = nullptr;
    // m_graph stays alive until TakeModel() / the destructor: panes may still reference it while the owner's
    // child windows are destroyed (Graph() already returns nullptr).
    return allJoined;
}

void Document::Retire(WorkerReaper& reaper) noexcept
{
    BeginShutdown();   // gate closed BEFORE the drain below, current job cancelled
    m_generation = NextGeneration();
    m_shutdown = true;   // no disposer thread of our own from now on: ~Document has nothing to join
    m_open = false;
    m_busy = false;
    m_job.reset();
    // DONE results queued for the owner window before the gate closed: freed on the reaper's disposer threads.
    // (PeekMessage also dispatches cross-thread sent messages, mdi_design 5.2 O2.)
    if (m_owner && ::IsWindow(m_owner)) {
        MSG msg;
        while (::PeekMessageW(&msg, m_owner, WM_APP_ANALYSIS_DONE, WM_APP_ANALYSIS_DONE, PM_REMOVE | PM_NOYIELD))
            reaper.DisposeAsync(std::unique_ptr<DepGraph>(reinterpret_cast<DepGraph*>(msg.lParam)));
    }
    m_owner = nullptr;   // ~Document / a later Shutdown never drain a re-used HWND value
    // Hand the thread handles over without waiting. Only when the reaper cannot make room (out of memory): the
    // bounded fallback join (one shared deadline), a thread still running then is let go (abandoned).
    const size_t count = (m_thread ? 1u : 0u) + m_oldThreads.size();
    if (count && reaper.Reserve(count)) {
        reaper.Adopt(m_thread);   // nullptr is ignored
        for (HANDLE h : m_oldThreads)
            reaper.Adopt(h);
    } else if (count) {
        const DWORD deadlineTick = ::GetTickCount() + kFallbackJoinMs;
        if (m_thread) {
            if (!WaitUntil(m_thread, deadlineTick))
                m_abandoned = true;
            ::CloseHandle(m_thread);
        }
        for (HANDLE h : m_oldThreads) {
            if (!WaitUntil(h, deadlineTick))
                m_abandoned = true;
            ::CloseHandle(h);
        }
    }
    m_thread = nullptr;
    m_oldThreads.clear();   // no deallocation, cannot throw
    if (m_abandoned)
        reaper.MarkAbandoned();   // the frame's exit must take the ExitProcess path
    // The model (m_graph) is kept: TakeModel() after the owner's windows are destroyed (mdi_design O1).
}

std::unique_ptr<DepGraph> Document::TakeModel() noexcept
{
    m_generation = NextGeneration();   // any late message of a running job is stale now
    if (m_job)
        ::InterlockedExchange(&m_job->cancel, 1);   // its thread stays in m_thread: joined / handed over later
    m_job.reset();
    m_open = false;
    m_busy = false;
    m_incomplete = false;
    m_modules = 0;
    m_problems = 0;
    m_benign = 0;
    m_elapsedMs = 0;
    m_path.clear();   // T18b3 (review_T18b1 minor note): Path() is empty once the model is gone (no allocation)
    return std::move(m_graph);
}

int Document::LiveThreadCount() const noexcept
{
    int n = (m_thread && !HasEnded(m_thread)) ? 1 : 0;
    for (HANDLE h : m_oldThreads)
        if (!HasEnded(h))
            ++n;
    return n;
}

void Document::DiscardResult(LPARAM lParam)
{
    DisposeGraph(std::unique_ptr<DepGraph>(reinterpret_cast<DepGraph*>(lParam)));
    ReapThreads();
}

bool Document::OnAnalysisProgress(WPARAM wParam, LPARAM lParam, std::wstring* statusText)
{
    if (!m_busy || static_cast<UINT>(wParam) != m_generation)
        return false;
    if (statusText) {
        const LONG known = m_job ? ::InterlockedCompareExchange(&m_job->known, 0, 0) : 0;
        *statusText = L"Analyzing... " + std::to_wstring(static_cast<long long>(lParam));
        if (known > 0)
            *statusText += L" of " + std::to_wstring(known);
        *statusText += L" modules  (Ctrl+Break to cancel)";
    }
    return true;
}

bool Document::OnAnalysisDone(WPARAM wParam, LPARAM lParam)
{
    std::unique_ptr<DepGraph> graph(reinterpret_cast<DepGraph*>(lParam));   // owned here in every case
    if (!m_busy || static_cast<UINT>(wParam) != m_generation || !graph) {
        DisposeGraph(std::move(graph));   // stale (or a result-less DONE): dropped / freed off the UI thread
        ReapThreads();
        return false;
    }
    DisposeGraph(std::move(m_graph));   // normally already null (Open cleared the model)
    m_graph = std::move(graph);
    m_busy = false;
    m_incomplete = m_graph->Cancelled();
    m_modules = static_cast<int>(m_graph->ModuleCount());
    m_problems = static_cast<int>(m_graph->Problems().size());
    m_benign = 0;
    for (const DepProblem& p : m_graph->Problems())
        if (p.benign)
            ++m_benign;
    m_elapsedMs = m_graph->ElapsedMs();
    return true;
}

bool Document::OnAnalysisFailed(WPARAM wParam, LPARAM lParam, std::wstring* msg)
{
    if (!m_busy || static_cast<UINT>(wParam) != m_generation)
        return false;
    if (msg) {
        std::wstring detail;
        if (m_job && ::InterlockedCompareExchange(&m_job->finished, 0, 0) == 1)
            detail = m_job->error;
        *msg = L"Analysis failed: " + FailureText(lParam);
        if (!detail.empty())
            *msg += L" - " + detail;
    }
    Close();
    return true;
}

const ModuleInfo* Document::FindModule(const std::wstring& module) const
{
    const DepGraph* g = Graph();
    if (!g || module.empty())
        return nullptr;
    const int n = static_cast<int>(g->ModuleCount());
    if (module[0] == L'?') {   // placeholder key
        for (int i = 0; i < n; ++i)
            if (util::EqualNoCase(g->Module(i).key, module))
                return &g->Module(i);
        return nullptr;
    }
    if (module.find_first_of(L"\\/:") != std::wstring::npos) {   // a path (key or any full-path form)
        const int id = g->FindByPath(module);
        return id >= 0 ? &g->Module(id) : nullptr;
    }
    for (int i = 0; i < n; ++i) {   // a bare module name
        const DepModule& m = g->Module(i);
        if (util::EqualNoCase(m.name, module) || (!m.path.empty() && util::EqualNoCase(util::BaseName(m.path), module)))
            return &m;
    }
    // T17b1 (test_T10 O1): the name a tree row shows is the import name written by the importer - for an api set
    // that is "api-ms-win-...dll" while DepModule::name / the host path carry the first name that reached the
    // host ("kernel32.dll"). Match the edges' import names last (a real module name always wins above).
    for (const DepEdge& e : g->Edges()) {
        if (e.to >= 0 && e.to < n && !e.importName.empty() && util::EqualNoCase(e.importName, module))
            return &g->Module(e.to);
    }
    return nullptr;
}

std::wstring Document::SummaryText() const
{
    if (!m_open || m_busy)
        return std::wstring();
    std::wstring s = std::to_wstring(m_modules) + L" modules";
    if (m_incomplete)
        s += L" (incomplete)";
    s += L", " + std::to_wstring(m_problems) + L" problems (" + std::to_wstring(m_benign) + L" benign), " +
         std::to_wstring(static_cast<unsigned long>(m_elapsedMs)) + L" ms";
    return s;
}
