// LoadTest.h - isolated-process load test (T15). Core layer: no ATL/WTL, compiled into the GUI and the command-line test tool.
//
// The parent never loads the target. It starts a child copy of Dependencies.exe of the target's bitness:
//     Dependencies.exe --loadtest "<full target path>" h:<inherited pipe write handle, decimal>
// The child (ChildMain, called from App.cpp before any UI init) registers LdrRegisterDllNotification (resolved
// with GetProcAddress, ntdll is never linked statically), calls LoadLibraryExW(target, LOAD_WITH_ALTERED_SEARCH_PATH),
// streams the result over the pipe and ends itself with TerminateProcess (no DllMain DETACH, no CRT exit).
//
// Protocol v1 (child -> parent): UTF-8, one record per line ("TAG" or "TAG <value>", '\n'-terminated; a file path
// cannot contain '\n', so no escaping is needed). Each record is written with ONE WriteFile, so after a kill or a
// crash the parent still has every complete record that was sent. Unknown tags are ignored (forward compatible);
// a different version number on the first line is a protocol error.
//     DW32LOADTEST 1          first line, always
//     PID <n>  ARCH <x64|x86>  TARGET <path>  MODE <dll|exe>  NOTIFY <0|1>   (child facts)
//     BEGIN                   written right before LoadLibraryExW
//     LOAD <path> / UNLOAD <path>        DLL notifications, in the order the loader reported them
//     IMPORT_OK <path>[\t<name>]  EXE mode only: the mapped EXE itself, then every import DLL (path, TAB, name in
//                             the import table) that loaded and whose functions all resolved (also those the child
//                             had loaded before: no LOAD for them)
//     IMPORT_FAIL <dll>       EXE mode only: the import that could not be loaded (see ChildMain)
//     SYMBOL_FAIL <dll>!<sym> EXE mode only: the imported function / ordinal that was not found
//     SHADOWED <name>\t<expected path>\t<used path>\t<dir|import>
//                             (rework 1) a DLL the test process had loaded BEFORE the test (the host's own imports,
//                             e.g. VERSION.dll / UxTheme.dll / comctl32 v6) has the same name as a DLL in the
//                             target's directory ("dir") or in the target's import table ("import"), but the file that
//                             a normal process start would use is a different one. The loader reuses the already
//                             loaded module by name, so the result may be inaccurate. Written before NOTIFY/BEGIN;
//                             the import names come from mapping the target as an image resource (no code runs).
//     RESULT <0|1> <win32 error> <module handle hex>
//     END
// Parent-side hardening (rework 1): the child runs target code, so everything it sends is untrusted. The parent
// reads at most kMaxOutputBytes in total (kDrainRoundBytes per round; more -> the child is killed, outcome NoResult,
// protocolError "output too large"), keeps at most kMaxEvents events, takes the first well-formed RESULT only, ignores
// everything after END and never takes the PID from the protocol (the PID of CreateProcess is authoritative).
//
// T29b "break at the tested DLL's entry point" (RunOptions::breakOnEntry; off by default). Only when it is on, the
// child command line gets two more arguments and the child may write the records below (all optional, still protocol
// version 1: an older parent ignores them as unknown tags; an older child ignores the extra arguments and sends none).
// With the option off, the command line, the records, the report and the command-line test tool's output are exactly as before.
//     Dependencies.exe --loadtest "<target>" h:<handle> --break-entry <wait seconds 0..kMaxWaitDebuggerSec>
//     WAITDBG <pid> <seconds>   the child waits (before BEGIN / LoadLibrary) up to <seconds> for a debugger to attach
//                               (polls IsDebuggerPresent every 50 ms); also sent with OutputDebugStringW
//     DBGWAIT_END <0|1> <ms>    the wait ended: 1 = a debugger is attached, <ms> = time waited
//     BREAK_ARMED <int3 hex> <original entry hex>
//                               written from the LOADED notification of the tested DLL: its LDR entry point now points
//                               to a private stub "if (reason == DLL_PROCESS_ATTACH) { ++hits; int3 }; jmp <original>"
//                               (RX page, never freed). Also sent with OutputDebugStringW as
//                               "DW32LOADTEST BREAK_ARMED int3=0x<hex> entry=0x<hex> ..." for the debugger's output
//                               window (and for the minimal debugger used by the regression tests). The image's code bytes and the file
//                               are never changed. A VEH skips the int3 (IP = int3 + 1) when no debugger handles it.
//     BREAK_SKIP <code>\t<text> the break was not armed; nothing was changed. Codes written BEFORE BEGIN: exe (not
//                               applicable: the entry of an EXE is never called by Load Test), already-loaded,
//                               no-notify, stub-alloc. Codes written during / after the load (after BEGIN):
//                               not-notified (no LOADED notification for the tested file), not-matched (a module of
//                               the tested file's name was loaded but could not be identified as the tested file),
//                               bad-image, bitness, ldr-entry, no-entry-point (/NOENTRY), il-only (.NET),
//                               entry-mismatch, attach-called, protect
//     BREAK_HIT <stub hits> <veh hits>   after LoadLibrary returned (armed only): how often the stub's int3 ran for
//                               DLL_PROCESS_ATTACH, and how often the child's own VEH (no debugger took it) skipped it
// Order: header ... NOTIFY, [BREAK_SKIP exe|already-loaded|...], [WAITDBG, DBGWAIT_END], BEGIN, LOAD..., BREAK_ARMED or
// BREAK_SKIP (during the load), [BREAK_SKIP not-notified|not-matched], [BREAK_HIT], RESULT, END.
// Trust of the break records (T29f, review_T29 G1). Before BEGIN only Dependencies' own code has run in the child (the
// target is at most mapped as an image resource, no code); from BEGIN on the target's DllMains / TLS callbacks run and
// can write anything into the inherited pipe. So the parent (BreakScan while it runs and ParseOutput at the end apply
// the SAME checks, ApplyBreakRecord in LoadTest.cpp) accepts:
//     WAITDBG, DBGWAIT_END and the BREAK_SKIP codes listed as "before BEGIN" only before BEGIN; DBGWAIT_END only after
//     WAITDBG; BREAK_ARMED, BREAK_HIT and the other BREAK_SKIP codes only after BEGIN; BREAK_HIT only after BREAK_ARMED;
//     BREAK_ARMED and BREAK_SKIP exclude each other; the first well-formed record of each kind counts (numbers: strict
//     decimal / hex, single spaces, no trailing space, at most 19 / 16 digits; skip code: [a-z-]{1,32}).
// Everything else is ignored and noted (Result::protocolNotes). "A debugger is attached" - the condition that stops the
// timeout for good - is decided by the parent itself: CheckRemoteDebuggerPresent(child) (polled about every 50 ms
// while the child runs). DBGWAIT_END 1 (pre-BEGIN, so written by Dependencies' own code) only ends the wait window and
// is reported; the timeout keeps running until the parent's own check sees the debugger. If it never does and the
// child is killed (timeout / cancel), the claim counts as contradicted (Result::debuggerUnconfirmed, said in the
// report). A child that ends by itself is not judged: a debugger that continues at once can be gone (process exit)
// before the parent's next ~50 ms check. T29i (t29h P1): before that verdict (timeout kill / cancel) the parent checks
// again for ~100-250 ms - still its own CheckRemoteDebuggerPresent; a debugger seen then stops the timeout as usual.
// Without break on entry the break records are unknown tags (ignored silently, review_T29 B1). Residual risk: target code that starts a helper process
// which attaches as a debugger to the test process does stop the timeout (indistinguishable from a user's debugger);
// Cancel / Close still end it.
// Parent pre-check (T29f, t29d issues 1/2): before the launch the parent reads the target's PE headers from the file
// (nothing is loaded or run: BreakPrecheck). An EXE, a DLL without an entry point (AddressOfEntryPoint == 0, /NOENTRY)
// or an IL-only .NET image (COR header flag ILONLY) can never stop at its entry point: then the child gets
// "--break-entry 0" (no wait for a debugger), Result::breakPrecheckCode / Text say why and the progress snapshot carries
// the reason from its first call (no countdown in the GUI).
// Parent timeout with the option on: until WAITDBG arrives the normal timeout runs from the start; while the child
// waits (at most the requested seconds + kWaitGraceMs) it does not count; after DBGWAIT_END (or the end of that
// window) the full timeoutMs runs from that moment; once the parent has seen a debugger attached
// (CheckRemoteDebuggerPresent, at any time) it never counts again - only hCancel (or closing the job) ends the child.
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace loadtest {

constexpr int   kProtocolVersion = 1;
constexpr DWORD kDefaultTimeoutMs = 10000;
constexpr size_t kMaxOutputBytes = 4u * 1024 * 1024;   // total protocol bytes the parent accepts from one child
constexpr DWORD  kDrainRoundBytes = 64u * 1024;         // bytes read per drain round (then the wait/cancel check)
constexpr size_t kMaxEvents = 20000;                    // LOAD/UNLOAD/IMPORT_OK records kept (rest counted only)
constexpr size_t kMaxShadowed = 256;
constexpr DWORD kDefaultWaitDebuggerSec = 120;          // T29b/T30a: default wait for a debugger (break on entry)
constexpr DWORD kMaxWaitDebuggerSec = 3600;
constexpr DWORD kWaitGraceMs = 3000;                    // parent: extra time after the child's wait window

enum class Outcome {
    NotRun,         // Run() not called / argument error before launch
    Loaded,         // child reported RESULT 1
    LoadFailed,     // child reported RESULT 0 <error>
    Timeout,        // child killed after the timeout
    Cancelled,      // child killed because hCancel was signalled
    NoResult,       // child exited (crashed?) without a RESULT record, or protocol error
    LaunchFailed,   // CreatePipe / CreateProcess failed
};

struct Event {
    bool load = true;          // false = UNLOAD
    std::wstring path;
    bool importOk = false;     // IMPORT_OK record (EXE mode), not a loader notification
    std::wstring importName;   // IMPORT_OK: the name in the import table (e.g. an API set), "" for the EXE
};

// SHADOWED record: a host-preloaded module hides the same-name DLL the target would get in a normal process start.
struct Shadow {
    std::wstring name;         // base name, e.g. "VERSION.dll"
    std::wstring expected;     // the file a normal start of the target would use (target dir / system dir)
    std::wstring used;         // the file the test process actually has loaded
    bool fromImports = false;  // found through the target's import table ("import"), else through its directory
    // T33f: set by the parent (Run, after the child has ended; never taken from the protocol): 'expected' is a
    // readable PE file whose exports are ALL forwarders (an API-set forwarder DLL such as the Windows SDK's
    // redist copies; no code of its own) and, for a "dir" entry, lies in the target's directory. false when the file
    // cannot be read / is not a PE / has no export directory / has any real export, and for ParseOutput alone.
    bool expectedPureForwarder = false;
};

struct Result {
    Outcome outcome = Outcome::NotRun;
    std::wstring target;       // full path that was tested
    std::wstring childExe;
    DWORD timeoutMs = 0;
    DWORD childPid = 0;        // from CreateProcess (Run); never taken from the protocol
    DWORD childExitCode = 0;   // STILL_ACTIVE never stored; valid when childExited
    bool childExited = false;
    bool usedJob = false;      // child ran inside a kill-on-close job object
    bool jobBreakaway = false; // the child was created with CREATE_BREAKAWAY_FROM_JOB (we run inside a job)
    std::wstring jobError;     // why no job could be used (usedJob == false), "" otherwise
    bool outputOverflow = false;   // the child sent more than kMaxOutputBytes: killed, outcome NoResult
    size_t outputBytes = 0;    // protocol bytes received
    DWORD elapsedMs = 0;
    DWORD launchError = 0;     // Win32 error of the failed launch step (LaunchFailed)
    std::wstring launchStep;   // which step failed

    // parsed from the protocol
    bool sawHeader = false;
    int version = 0;
    std::wstring childArch;
    std::wstring mode;         // "dll" / "exe"
    bool notifyAvailable = false;
    bool sawBegin = false;
    bool sawResult = false;
    bool loadOk = false;
    DWORD loadError = 0;
    uint64_t moduleHandle = 0;
    std::wstring failedImport;
    std::wstring failedSymbol;
    bool sawEnd = false;
    std::wstring protocolError;
    std::vector<Event> events;
    size_t droppedEvents = 0;           // events beyond kMaxEvents (not stored)
    DWORD reportedPid = 0;              // PID record (informational; a mismatch with childPid is noted)
    std::vector<Shadow> shadowed;       // SHADOWED records (S4): results may be inaccurate
    std::vector<std::wstring> protocolNotes;   // ignored duplicates, records after END, PID mismatch, ...

    // T29b break on entry. breakRequested/waitDebuggerSec come from RunOptions (all others stay default when it is off;
    // FormatReport adds lines only when breakRequested). The values from records are reported by the child (untrusted).
    bool breakRequested = false;
    DWORD waitDebuggerSec = 0;          // RunOptions::waitDebuggerSec (clamped)
    bool sawWaitDbg = false;            // WAITDBG
    DWORD waitDbgSeconds = 0;
    bool sawWaitEnd = false;            // DBGWAIT_END
    bool debuggerAttached = false;      // DBGWAIT_END 1: the child saw a debugger before the load (its claim)
    DWORD waitedMs = 0;
    bool debuggerSeenByParent = false;  // CheckRemoteDebuggerPresent(child) was TRUE at some point (parent's own view)
    bool debuggerUnconfirmed = false;   // DBGWAIT_END 1, but the parent never saw a debugger and killed the child
    std::wstring breakPrecheckCode;     // T29f: the parent's PE pre-check found no break possible ("" = it may be)
    std::wstring breakPrecheckText;
    bool breakArmed = false;            // BREAK_ARMED
    uint64_t breakInt3 = 0;             // address of the stub's int3
    uint64_t breakEntry = 0;            // original entry point
    std::wstring breakSkipCode;         // BREAK_SKIP code ("" = none)
    std::wstring breakSkipText;
    bool sawBreakHit = false;           // BREAK_HIT
    DWORD breakHits = 0;                // stub int3 executed (DLL_PROCESS_ATTACH)
    DWORD breakVehHits = 0;             // ... of which the child's VEH skipped (no debugger handled it)

    std::wstring LastLoaded() const;   // path of the last LOAD / IMPORT_OK event, "" if none
    size_t LoadCount() const;          // LOAD notifications only (modules newly loaded by the test)
};

// T29b: live state of a break-on-entry run, for a UI. Passed BY VALUE (a full snapshot) to RunOptions::onProgress.
struct BreakProgress {
    DWORD childPid = 0;              // from CreateProcess, set from the first call on
    DWORD waitSeconds = 0;           // the requested wait (RunOptions::waitDebuggerSec, clamped)
    bool waitingForDebugger = false; // WAITDBG seen and the wait has not ended yet
    DWORD waitStartTick = 0;         // GetTickCount() when WAITDBG arrived (for a countdown)
    bool waitEnded = false;          // DBGWAIT_END seen, or the parent's wait window (+kWaitGraceMs) is over
    bool debuggerAttached = false;   // the parent's CheckRemoteDebuggerPresent saw a debugger (DBGWAIT_END alone: no)
    bool timeoutCounting = true;     // the parent's timeout currently runs
    bool armed = false;              // BREAK_ARMED seen
    uint64_t int3Address = 0;
    uint64_t originalEntry = 0;
    std::wstring skipCode, skipText; // BREAK_SKIP seen ("" = no)
    bool finished = false;           // last call: the child has ended (Run is about to return)
};
// Progress callback contract (T29c): called only when RunOptions::breakOnEntry is set, on the thread that runs Run()
// (the UI's worker thread), once after the child was created and then whenever a field above changes, finally with
// finished = true. It must return quickly, must not throw, must not wait for the UI thread (use PostMessage, not
// SendMessage) and must not call Run(). The snapshot is a copy: it may be stored / handed over freely.
typedef void (*BreakProgressFn)(void* ctx, const BreakProgress& p);

struct RunOptions {
    bool breakOnEntry = false;                      // arm the break at the tested DLL's entry point (DLL mode only)
    DWORD waitDebuggerSec = kDefaultWaitDebuggerSec;   // child waits up to this for a debugger (0 = no wait); max
                                                       // kMaxWaitDebuggerSec
    BreakProgressFn onProgress = nullptr;
    void* progressCtx = nullptr;
};

// Child side options (from the extra command-line arguments).
struct ChildOptions {
    bool breakOnEntry = false;
    DWORD waitDebuggerSec = 0;
};
// Parses the arguments after "<file> <pipe>" ("--break-entry <seconds>"). false on anything unknown / malformed.
bool ParseChildOptions(int argc, wchar_t** argv, ChildOptions* o);

// Reads the PE machine and the IMAGE_FILE_DLL flag straight from the file headers (nothing is loaded).
bool ReadTargetInfo(const std::wstring& file, WORD* machine, bool* isDll, std::wstring* err);

// T29f: can the break on entry stop in this file at all, as far as its PE headers tell (read from the file, nothing is
// loaded)? false + code/text (the BREAK_SKIP code and text the child would send: exe, no-entry-point, il-only) when it
// cannot; true when it may (also when the file cannot be read: the child decides then).
bool BreakPrecheck(const std::wstring& file, std::wstring* code, std::wstring* text);

// Finds the Dependencies.exe that can load a target of 'targetMachine'.
//  sameBitnessExe: a Dependencies.exe of THIS process' bitness (the GUI passes its own path, the command-line test tool passes
//  the sibling Dependencies.exe). Other bitness, in this order:
//   1. dev layout  <bin>\<Win32|x64>\<Config>\Dependencies.exe, derived from sameBitnessExe's
//      ..\..\<OtherPlatform>\<Config>\ (falls back to Config=Release when that build is missing)
//   2. release layout  Dependencies_x86.exe / Dependencies_x64.exe next to sameBitnessExe
//  Every candidate must exist and carry the expected PE machine. Returns "" and sets *err on failure.
//  'tried' (optional) receives every path that was considered.
std::wstring LocateChildExe(WORD targetMachine, const std::wstring& sameBitnessExe,
                            std::vector<std::wstring>* tried, std::wstring* err);

// The check LocateChildExe applies to every candidate (also used for an explicit child exe given to the command-line test tool): the file exists,
// is a PE image of 'targetMachine' and is not a DLL.
bool CheckChildExe(const std::wstring& exe, WORD targetMachine, std::wstring* err);

// Launches the child, collects its output and waits for it (blocking; call from a worker thread in a UI).
// Kills the child (and anything it started: job object) after timeoutMs or as soon as hCancel (optional,
// manual- or auto-reset event) is signalled.
Result Run(const std::wstring& childExe, const std::wstring& target, DWORD timeoutMs, HANDLE hCancel);
// T29b: the same with options (break on entry; see the protocol notes above for the timeout rules). With default
// options it is exactly the 4-argument Run.
Result Run(const std::wstring& childExe, const std::wstring& target, DWORD timeoutMs, HANDLE hCancel,
           const RunOptions& opt);

// Protocol decoding (exposed for tests). Only complete ('\n'-terminated) lines are used. r->childPid is not
// changed (set it before the call to get the PID mismatch note).
void ParseOutput(const std::string& bytes, Result* r);

// Short warning shown in the report / dialog when r.shadowed holds an entry that IsApiSetForwarderShadow rejects.
std::wstring ShadowWarning();
// T33a: true for a shadowed API-set forwarder DLL (api-ms-win-* / ext-ms-win-*) that the test process had loaded from
// the system directory (System32 / SysWOW64) - e.g. the VC runtime's down-level thunks load
// api-ms-win-core-synch-l1-2-0.dll at start-up on Windows 7, where it is a real file, not an API set. Such forwarders
// only forward to system DLLs, so the report shows a note (ApiSetShadowNote) instead of the warning.
// T33f (review_T33 G1/S1): additionally the target-side file ('expected') must be a pure forwarder
// (s.expectedPureForwarder; an app-local shim with real code keeps the warning), and api-ms-win-crt-* never
// qualifies (they forward to ucrtbase.dll, which may itself be app-local).
bool IsApiSetForwarderShadow(const Shadow& s);
// T33f: 'file' is a readable PE image (PE32 or PE32+) with an export directory whose every non-empty export is a
// forwarder (its RVA points into the export directory) and at least one export exists. Reads the file only.
// T33i (review_T33 N2): every forwarder must also go to a system module: kernel32, kernelbase, ntdll, advapi32, user32,
// normaliz, ole32, shlwapi (".dll" optional, any case), or an api-ms-win-* / ext-ms-win-* name other than
// api-ms-win-crt-* that has no file of that name next to 'file'. Anything else (e.g. "mythunks.Fn") -> false.
// Run reads only the copies in the target's own directory (both record kinds), at most 16 per run, none once cancelled.
bool IsPureForwarderFile(const std::wstring& file);
bool HasInaccurateShadow(const Result& r);   // r.shadowed holds an entry that is not an API-set forwarder shadow
std::wstring ApiSetShadowNote();

std::wstring ErrorText(DWORD code);            // FormatMessageW, trimmed; "" if unknown
// T28b: what a load error usually means, for the common codes (1114, 126, 127, 193, 998, 14001); "" for others.
// ErrorHintShort: one short sentence for the dialog's status line. ErrorHint: report lines, each "  ..." + '\n'.
// T28e: exeMode (Result::mode == "exe"): the EXE's own code never runs in the test, so a 1114 comes from an imported
// DLL. depsListed: the report's module list holds modules other than the tested file. childExeName: base name of the
// test process exe (for the loader-snaps instructions; "" -> a placeholder).
std::wstring ErrorHintShort(DWORD code, bool exeMode = false);
std::wstring ErrorHint(DWORD code, bool exeMode = false, bool depsListed = true,
                       const std::wstring& childExeName = std::wstring());
const wchar_t* OutcomeName(Outcome o);         // "loaded", "failed", "timeout", ...
// Multi-line, '\n' line ends. T33a: one line per paragraph / list item (no hard wraps at a fixed width): a UI wraps
// the lines to its own width.
std::wstring FormatReport(const Result& r);

// Child side. pipeArg: "h:<decimal handle>" (inherited anonymous pipe) or "\\.\pipe\<name>".
// Returns 2 on bad arguments; otherwise the process is terminated from inside (0 loaded, 1 failed).
int ChildMain(const std::wstring& file, const std::wstring& pipeArg);
int ChildMain(const std::wstring& file, const std::wstring& pipeArg, const ChildOptions& opt);   // T29b

} // namespace loadtest
