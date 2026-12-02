// CopyDepsDlg.h - "Copy All Dependencies to Folder" (T21, internal design notes 5.3 option A). No ATL/WTL types.
//
// Flow (CMainFrame::CopyDependencies, MainFrm.cpp): the frame checks CanActNow(), builds the SourceList from the VIEW's
// own document on the UI thread (BuildSourceList; the worker never reads the DepGraph), then calls Run() inside a
// ModalScope. Run shows ONE modal dialog: options (destination folder, filters, conflict policy, live preview) -> copy on a
// worker thread (progress, Cancel) -> summary (counts by category, failure reasons, "Copy Report"). The worker is joined
// before Run returns (or, when it does not stop within a short grace time after a cancel, handed back as a straggler
// thread that the caller adopts into its WorkerReaper - the exit join budget, mdi_design 5.4).
//
// Classification (BuildSourceList; the same rules are re-computed from the command-line test tool's -chain -json output by the regression tests
// - except the "UCRT forwarder target" entries below (fwdTarget / fwdDep), which that tool does not model: they never occur on
// Windows 10+, but on Windows 7 / 8.1 t21's re-computed lists do not match the GUI's (not a regression, review_T34 S3)):
//   * one entry per FILE: modules that have a path and are neither a "not found" placeholder (NotFound) nor an API-set
//     placeholder (ApiSetVirtual), de-duplicated by util::NormalizeKey(path), in module-id order (the root first);
//   * system    = path under %WINDIR% (util::IsUnderWindowsDir) or ModuleFlag System / KnownDll / ApiSet (reached through an
//                 API set name: the host DLL);
//   * delayOnly = NOT reachable from the root through Static / Forwarded edges, i.e. every path from the root to it uses
//                 at least one Delay edge (a module reached both ways is a normal dependency); for a vcRuntime file (below)
//                 the same, but on the application walk only (T32d, review_T32 G1: Static / Forwarded edges, never THROUGH
//                 a non-runtime system module) - a runtime that only a delay-loaded plugin needs is delay-only even when
//                 Windows' own DLLs load it statically (gdi32full -> ucrtbase);
//   * missing   = number of NotFound placeholders (one per name; this includes "only a wrong-machine candidate" "?mm:");
//                 API-set placeholders without a host are not counted anywhere.
//   * vcRuntime = (T32a, DECISIONS 2026-11-26) the FILE NAME is on the VC/MFC/UCRT whitelist (IsVcRuntimeName below; the
//                 directory does not matter: System32 / SysWOW64 / WinSxS / the application folder alike) AND the module
//                 is reachable from the root (any edge kind) without passing THROUGH a system module that is not itself
//                 on the whitelist - e.g. the ucrtbase.dll that only Windows' own gdi32full.dll imports is not the
//                 application's runtime and keeps the system rule (otherwise every /MT program would get the UCRT);
//                 wrongBitness = a vcRuntime file whose PE Machine (DepModule::machine) differs from the root's;
//                 sxs = path below "\WinSxS\" (VC 2005/2008 side-by-side assemblies: summary note).
//   * UCRT      = when the list holds the system's Release UCRT (a vcRuntime "ucrtbase.dll" of the right bitness that is
//                 'system' as above, also when reached through api-ms-win-crt-* API sets; an application-local
//                 ucrtbase.dll is copied as it is - T32d), the Windows 10 SDK app-local UCRT folder for the root's machine
//                 (FindUcrtRedistDir: KitsRoot10 from HKLM\SOFTWARE\Microsoft\Windows Kits\Installed Roots, 64- and
//                 32-bit registry views, else %ProgramFiles(x86)%\Windows Kits\10 / %ProgramFiles%\...; then
//                 Redist\<highest 10.x version over all roots>\ucrt\DLLs\<x86|x64|arm64>, else the old
//                 Redist\ucrt\DLLs\<x86|x64|arm64|arm>; its ucrtbase.dll must have the root's Machine) REPLACES it when
//                 it is copied: ucrtbase.dll + every api-ms-win-*.dll of that folder are inserted right after that
//                 ucrtbase entry (redist = vcRuntime = true, delayOnly of that entry); that entry and every other non-root
//                 entry with one of these names stay in the list, marked sdkReplaced. Select uses the SDK files instead
//                 of the sdkReplaced ones only when that ucrtbase entry itself would be chosen; otherwise it ignores the
//                 SDK files and decides the graph's own files (so "not selected" counts the application's real files).
//                 No usable SDK folder, or listing it failed (ucrtRedistUnreadable): the graph's ucrtbase.dll stays and
//                 SourceList::ucrtRedistMissing is set (a note). A root Machine without an SDK architecture (not
//                 x86 / x64 / ARM64 / ARM): no replacement, no note. The Debug UCRT (ucrtbased.dll) is never replaced.
//   * UCRT forwarder target (T34d, defect D1) = Windows 7 / 8.1 have no api-ms-win-crt-* API sets: those names resolve
//                 to REAL forwarder DLLs (System32 from KB2999226, or files next to the program) whose exports forward
//                 to ucrtbase.dll - a forwarder, not an import, so the graph has no ucrtbase node. When the list holds
//                 such a file (a non-root vcRuntime "api-ms-win-crt-*.dll" of the right bitness) and the graph has no
//                 module named ucrtbase.dll at all (found or not; a placeholder's import name is compared after
//                 Resolver::NormalizeName, so "ucrtbase" from a forwarder string counts), "ucrtbase.dll" is resolved with the graph's own
//                 Resolver (DepGraph::GetResolver; importer = the first such file that is not delay-only, else the
//                 first one; its activation context as DepGraph::SxsFor picks it) and appended as one more vcRuntime
//                 entry (fwdTarget): system / wrongBitness / sxs / version / Windows 7 check as for a graph module,
//                 delayOnly only when every such api-ms-win-crt entry is delay-only. Then the "UCRT" rule above applies
//                 to it unchanged (system -> SDK suite or the missing-SDK note; application-local -> copied as is).
//                 Its imports (T34f, defect D2) - unless the SDK suite replaces it (that suite has its own forwarders):
//                 the added ucrtbase.dll is treated like a graph module. Its static and delay-load imports are resolved
//                 recursively with the same Resolver (importer = that file, its activation context as above); a result
//                 that is a system file (%WINDIR%, KnownDll, API set host) or not found is not added and not followed
//                 (not counted: the "not found" count stays the graph's, as in the main window / the command-line test tool); a file that
//                 is already in the list (same path, or same file name) is not added again; at most kMaxFwdDeps files.
//                 Each other one is appended (fwdDep; vcRuntime by IsVcRuntimeName with wrongBitness / Windows 7 check;
//                 delayOnly = the importer's delayOnly or a delay-load import, cleared when it is also reached
//                 statically) - e.g. the program folder's api-ms-win-core-*.dll that an application-local Windows 11
//                 SDK ucrtbase.dll imports. Select: fwdDep files only when the fwdTarget entry is chosen (else left
//                 out, not counted), then the normal rules.
//                 Not found (review_T34 G1): nothing is added and nothing is counted (the "not found" count is the
//                 graph's); SourceList::ucrtFwdTargetMissing is set (preview line + summary note when such an
//                 api-ms-win-crt-* file is chosen / copied). Windows 10+: api-ms-win-crt-* are API sets (the module
//                 is the host ucrtbase.dll), so this never happens there. Only ucrtbase; other forwarder targets are
//                 not followed. Debug-only test switches: DW32_TEST_WIN7_LOADER=1 (Document.cpp: the analysis uses an
//                 empty API set schema and KnownDLLs without ucrtbase.dll, like Windows 7), DW32_TEST_NO_UCRT_REDIST=1
//                 (FindUcrtRedistDir finds no SDK folder), DW32_TEST_NO_UCRT_TARGET=1 (the ucrtbase.dll lookup above
//                 finds nothing). Covered by the GUI regression tests.
//   * Debug UCRT (T33b) = for the first vcRuntime "ucrtbased.dll" of the right bitness (system or application-local:
//                 the forwarders are version-independent), every api-ms-win-*.dll it imports (static or delay) that
//                 exists in the SDK app-local UCRT folder of the root's machine (FindUcrtRedistDir, same folder as
//                 above) is inserted right after it (ucrtdFwd = vcRuntime = true, delayOnly of that entry) - Windows 7 /
//                 8.1 do not have e.g. api-ms-win-core-sysinfo-l1-2-0.dll. No SDK folder (machine with an SDK
//                 architecture): SourceList::ucrtdFwdMissing (a note). Select: chosen exactly when that ucrtbased entry
//                 is chosen (else left out, not counted); a name that the chosen Release SDK files already have is
//                 left out, not counted.
//   * Windows 7 check (T33b) = every graph runtime file (vcRuntime, not an SDK file): Win8PlusFunction hits and
//                 api-ms-win-core-* names newer than Windows 7 among its imports (SourceFile::win8Funcs /
//                 newerApiSets). Preview and summary warn for the CHOSEN / copied files only; an API set name counts
//                 only when no chosen file has that name (e.g. the SDK forwarder is copied too). Only a warning.
//   * VC++ runtime choice = the VC++ 14.x runtime family (IsVc14RuntimeName) has one file name for every toolset from
//                 VS 2015 to VS 2026, so this computer may have several versions of it (the program folder, System32 /
//                 SysWOW64, the Redist folders of every Visual Studio installation). When the copy starts with the
//                 VCRuntime option on and the chosen files contain family files, the candidate sets are collected and
//                 checked (VcRuntimeSets.h); when two or more usable sets of different versions exist, a modal dialog
//                 asks which one to copy (Release and Debug runtimes separately) and the chosen set's files replace the
//                 graph's files of the family (SourceFile::vcSetReplaced / vcSetAdded). Otherwise nothing changes.
// Selection (Select): the root only with Options::root (never counted as skipped otherwise); a vcRuntime file is decided
// by Options::vcRuntime ONLY (the system rule never applies to it): off -> vcExcluded; on -> wrong bitness ->
// vcWrongBitness; then delay-only (when !delay) -> delayExcluded; else chosen. Other files are excluded first as system
// (when !system), then as delay-only (when !delay). First (T32d): when SourceList::ucrtIndex would be chosen, the
// sdkReplaced files are left out without being counted; otherwise the redist files are (see "UCRT" above). The ucrtdFwd
// files: see "Debug UCRT" above; the fwdDep files: see "UCRT forwarder target" above.
//
// Conflicts, decided per file by the worker in list order (target = <folder>\<file name>):
//   * the target IS a file of the list (e.g. the folder is the application's own folder) -> skipped, never overwritten;
//     checked by path (util::NormalizeKey) and, when the target exists, by file identity (volume serial number + file
//     index, GetFileInformationByHandle: 8.3 names, subst / mapped drives, junctions, hard links; review_T21 O4);
//   * a file of that name exists in the folder, or an earlier file of THIS list already took the name (two different
//     files with the same name, e.g. System32\COMCTL32.dll and the WinSxS comctl32.dll) -> the policy:
//       Skip      = skipped ("already in the folder" / "same name as an earlier file of this list");
//       Overwrite = copied over it (also over the earlier file of this list: the later one wins) - through a temporary
//                   file "~dw32-<pid>-<run>-<index>.tmp" of the folder (<run>: per-process run number) +
//                   MoveFileExW(REPLACE_EXISTING): a cancel or a failure keeps the old file and removes the temporary
//                   file, a read-only one included (review_T21 O2, S-R1) - except when the program exits while the copy
//                   is blocked (ExitProcess kills the straggler; a "~dw32-*.tmp" may stay, the old file is intact); a
//                   read-only old file -> Failed (access denied).
//                   A replace, not an in-place write (review_T21 O-R5): the old file must allow deletion (one held open
//                   without FILE_SHARE_DELETE, e.g. a loaded DLL -> Failed, old file intact); the new file gets the
//                   folder's inherited ACL (an explicit ACL and alternate data streams of the old file are not kept); a
//                   hard link to the old file is broken, its other names keep the old data;
//       Rename    = "<stem> (k)<ext>" with the smallest k >= 2 that is free on disk and in this list ("comctl32 (2).dll";
//                   no extension: "name (2)"; the stem is everything before the LAST '.').
// WOW64 (32-bit build): the sources are read through ui::FileAccessPath (Clipboard.h) with redirection ON - no
// Wow64FsRedirectGuard (review_T21 M1); the destination is used as typed.
// Debug-only test switches (environment, read when a copy starts): DW32_TEST_COPY_DELAY_MS (wait before each file),
// DW32_TEST_COPY_CHUNK_DELAY_MS (wait in every progress callback) - both end at once on a cancel;
// DW32_TEST_COPY_STALL_MS (one Sleep in the first progress callback of the THIRD file that a cancel does NOT end: a copy
// blocked in the file system -> grace time -> Abandon -> straggler); DW32_TEST_FOLDER_PICKER=legacy. Release ignores them.
#pragma once
#include <windows.h>
#include <string>
#include <string_view>
#include <vector>

class DepGraph;
class PeFile;

namespace CopyDepsDlg {

// VC/MFC runtime file name whitelist (T32a, DECISIONS 2026-11-26). 'path' may be a full path or a file name; only the
// file name counts, compared case-insensitively. Runtime = one of (all with ".dll"; <N> = 2 or 3 digits, value >= 70,
// i.e. VC 7.0 and later: 70 71 80 90 100 110 120 140 ...):
//   vcruntime<N>[_1|_threads][d]
//   msvcp<N>[d][_1|_2|_atomic_wait|_codecvt_ids][d]   (at most one 'd': msvcp140d, msvcp140_1d, msvcp140d_atomic_wait)
//   msvcr<N>[d]  msvcm<N>[d]  concrt<N>[d]  vcomp<N>[d]  vcamp<N>[d]  vccorlib<N>[d]
//   mfc<N>[u][d]  mfc<N><3 letters> (MFC language DLL, e.g. mfc140enu)  mfcm<N>[u][d]  atl<N>
//   ucrtbase  ucrtbased  api-ms-win-crt-<anything>
// NOT runtime (Windows components, they keep the system rule): msvcrt, msvcrt20, msvcrt40, msvcp60 (N < 70),
// msvcp_win, msvcp110_win, mfc40* / mfc42* (N < 70), atl.dll, atlthunk.dll, any name containing "_clr0400" or
// "_enclave", and every other name (kernel32, ntdll, user32, ...).
inline bool IsVcRuntimeName(std::wstring_view path)
{
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring s(slash == std::wstring_view::npos ? path : path.substr(slash + 1));
    for (wchar_t& c : s)
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
    if (s.size() <= 4 || s.compare(s.size() - 4, 4, L".dll") != 0)
        return false;
    s.resize(s.size() - 4);
    if (s.find(L"_clr0400") != std::wstring::npos || s.find(L"_enclave") != std::wstring::npos)
        return false;
    if (s == L"ucrtbase" || s == L"ucrtbased")
        return true;
    if (s.size() > 15 && s.compare(0, 15, L"api-ms-win-crt-") == 0)
        return true;
    // kind: 0 vcruntime, 1 msvcp, 2 "[d]" families, 3 mfcm, 4 mfc, 5 atl
    static const struct { const wchar_t* prefix; size_t len; int kind; } kFamilies[] = {
        { L"vcruntime", 9, 0 }, { L"msvcp", 5, 1 }, { L"msvcr", 5, 2 }, { L"msvcm", 5, 2 }, { L"concrt", 6, 2 },
        { L"vcomp", 5, 2 }, { L"vcamp", 5, 2 }, { L"vccorlib", 8, 2 }, { L"mfcm", 4, 3 }, { L"mfc", 3, 4 }, { L"atl", 3, 5 },
    };
    for (const auto& fam : kFamilies) {
        if (s.size() <= fam.len || s.compare(0, fam.len, fam.prefix) != 0)
            continue;
        size_t p = fam.len, digits = 0;
        unsigned ver = 0;
        while (p < s.size() && s[p] >= L'0' && s[p] <= L'9') {
            ver = ver * 10 + static_cast<unsigned>(s[p] - L'0');
            ++p;
            ++digits;
        }
        if (digits == 0)
            continue;   // e.g. "mfcm..." is not "mfc<N>"; "msvcrt" has no version
        if (digits > 3 || ver < 70)
            return false;
        const std::wstring r = s.substr(p);
        switch (fam.kind) {
        case 0:
            return r.empty() || r == L"d" || r == L"_1" || r == L"_1d" || r == L"_threads" || r == L"_threadsd";
        case 1: {
            size_t q = 0;
            const bool dFirst = !r.empty() && r[0] == L'd';
            if (dFirst)
                q = 1;
            static const wchar_t* const kSuffixes[] = { L"_1", L"_2", L"_atomic_wait", L"_codecvt_ids" };
            for (const wchar_t* sfx : kSuffixes) {
                const size_t n = std::char_traits<wchar_t>::length(sfx);
                if (r.compare(q, n, sfx) == 0 && (q + n == r.size() || r[q + n] == L'd')) {
                    q += n;
                    break;
                }
            }
            if (!dFirst && q < r.size() && r[q] == L'd')
                ++q;
            return q == r.size();
        }
        case 2:
            return r.empty() || r == L"d";
        case 3:
            return r.empty() || r == L"u" || r == L"d" || r == L"ud";
        case 4:
            if (r.empty() || r == L"u" || r == L"d" || r == L"ud")
                return true;
            return r.size() == 3 && r[0] >= L'a' && r[0] <= L'z' && r[1] >= L'a' && r[1] <= L'z' && r[2] >= L'a' &&
                   r[2] <= L'z';
        default:
            return r.empty();
        }
    }
    return false;
}

// A file of the VC++ 14.x runtime family (one name for VS 2015 - VS 2026 and later, so several versions of the same file
// name may exist on one computer): IsVcRuntimeName and the name starts with vcruntime140, msvcp140, concrt140, vcomp140,
// vcamp140, vccorlib140, mfc140 or mfcm140 (Release and Debug names, MFC language DLLs included). The UCRT (ucrtbase,
// api-ms-win-crt-*) and the older runtimes (msvcr100, msvcp120, VC 2005/2008 WinSxS, ...) are not part of it.
inline bool IsVc14RuntimeName(std::wstring_view path)
{
    if (!IsVcRuntimeName(path))
        return false;
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring_view s = slash == std::wstring_view::npos ? path : path.substr(slash + 1);
    static const wchar_t* const kPrefixes[] = { L"vcruntime140", L"msvcp140", L"concrt140", L"vcomp140",
                                                L"vcamp140",     L"vccorlib140", L"mfc140", L"mfcm140" };
    for (const wchar_t* p : kPrefixes) {
        const size_t n = std::char_traits<wchar_t>::length(p);
        if (s.size() <= n || (s[n] >= L'0' && s[n] <= L'9'))
            continue;
        bool same = true;
        for (size_t i = 0; i < n && same; ++i) {
            wchar_t c = s[i];
            if (c >= L'A' && c <= L'Z')
                c = static_cast<wchar_t>(c - L'A' + L'a');
            same = c == p[i];
        }
        if (same)
            return true;
    }
    return false;
}

// What the application's own modules (the root and every non-system, non-runtime module of the graph that the
// application reaches) import from one VC++ 14.x runtime file (IsVc14RuntimeName). Used to check that a candidate
// runtime set exports everything the application needs (VcRuntimeSets.h).
struct VcImport {
    std::wstring dll;                 // lower-case file name, e.g. "msvcp140.dll"
    std::vector<std::string> names;   // functions imported by name (sorted, unique)
    std::vector<WORD> ordinals;       // functions imported by ordinal (sorted, unique)
};

struct SourceFile {
    std::wstring path;        // full path as stored in the graph (redist: the SDK file)
    bool root = false;        // the analysed file itself
    bool system = false;      // see above
    bool delayOnly = false;   // see above
    bool vcRuntime = false;   // see above (IsVcRuntimeName, or a file of the SDK UCRT folder)
    bool wrongBitness = false;   // vcRuntime with a PE Machine other than the root's
    bool redist = false;      // a file of the Windows SDK app-local UCRT folder (replaces the graph's ucrtbase.dll)
    bool sdkReplaced = false; // a graph file that the SDK files replace when the UCRT is copied (see "UCRT" above)
    bool sxs = false;         // path below "\WinSxS\"
    bool ucrtdFwd = false;    // T33b: an api-ms-win-*.dll of the SDK UCRT folder that the Debug UCRT imports (see "Debug UCRT")
    bool fwdTarget = false;   // T34d: ucrtbase.dll added as the forwarder target of api-ms-win-crt-* files ("UCRT forwarder target")
    bool fwdDep = false;      // T34f: a file that the fwdTarget ucrtbase.dll needs (directly or not), see "UCRT forwarder target"
    // T33b ("Windows 7 check", graph runtime files only, not the SDK files): the file version ("14.51.36231.0", "" = none)
    // and what the file imports that Windows 7 SP1 does not have - Win8PlusFunction hits ("Name (Windows 8+)") and
    // api-ms-win-core-* names newer than l1-1-0 (IsApiSetNewerThanWin7). Static and delay-load imports.
    std::wstring version;
    std::vector<std::wstring> win8Funcs;
    std::vector<std::wstring> newerApiSets;
    // T33g (review_T33 S3): which hits are load-time imports. win8FuncStatic = a win8Funcs entry is a static import;
    // newerApiSetStatic[k] = newerApiSets[k] is imported statically (not only delay-loaded). The "will not run" / "may
    // fail" choice is made on the hits that remain after the suppressed API set names (Win7Hits in the .cpp).
    bool win8FuncStatic = false;
    std::vector<unsigned char> newerApiSetStatic;
    // VC++ runtime choice (VcRuntimeSets.h): vcSetReplaced = the file was taken from the set chosen in the runtime dialog
    // instead of the graph's file (path / version / Windows 7 check are those of the new file); vcSetAdded = a file the
    // chosen set needs that the graph's files did not (e.g. vcruntime140_1.dll imported by the set's msvcp140.dll).
    bool vcSetReplaced = false;
    bool vcSetAdded = false;
};

struct SourceList {
    std::wstring rootPath;
    std::vector<SourceFile> files;   // distinct files, module order (root first)
    size_t missing = 0;              // modules not found (placeholders)
    bool incomplete = false;         // the analysis was cancelled: the graph may be partial
    std::wstring ucrtRedistDir;      // the SDK app-local UCRT folder used ("" = none)
    bool ucrtRedistMissing = false;  // Release UCRT in the list, but no SDK folder: the graph's ucrtbase.dll is used
    bool ucrtRedistUnreadable = false;   // with ucrtRedistMissing: an SDK folder was found, but listing it failed
    size_t ucrtIndex = static_cast<size_t>(-1);   // the graph's ucrtbase entry the SDK files replace (-1 = none)
    // T34f (review_T34 G1): api-ms-win-crt-* forwarder files are in the list, but their ucrtbase.dll was not found
    bool ucrtFwdTargetMissing = false;
    std::wstring ucrtFwdTargetRejected;   // with it: the only (wrong-bitness) candidate ("" = none)
    std::wstring ucrtFwdSdkDir;           // with it: the Windows SDK app-local UCRT folder of this computer ("" = none)
    // T33b: the Debug UCRT (see "Debug UCRT" above)
    size_t ucrtdIndex = static_cast<size_t>(-1);  // the ucrtbased.dll entry the ucrtdFwd files belong to (-1 = none)
    std::wstring ucrtdFwdDir;                     // the SDK folder of the ucrtdFwd files ("" = none)
    bool ucrtdFwdMissing = false;                 // a Debug UCRT is in the list, but no usable SDK folder was found
    // T33b / T33g: the v143 toolset (MSVC 14.30 - 14.49) runtime folders of this computer for the root's machine
    // ("" = not found; only shown, never copied): Microsoft.VC143.CRT / .MFC (same <ver>\<arch> folder) and the
    // debug_nonredist Microsoft.VC143.DebugCRT / .DebugMFC. See FindVc143 in the .cpp for the search.
    std::wstring vc143Dir, vc143MfcDir, vc143DebugDir, vc143DebugMfcDir;
    // T33j (review_T33 N3): the <ver> folder name (e.g. "14.44.35112") of vc143Dir / vc143DebugDir, shown as the label
    std::wstring vc143Ver, vc143DebugVer;
    // VC++ 14.x runtime choice (VcRuntimeSets.h): the root's PE Machine, the imports of the application's own modules
    // from the runtime family (by DLL, sorted by name) and the highest MSVC linker version (major * 100 + minor, e.g.
    // 1444; 0 = unknown) among those modules that import a family file - the toolset the application was built with.
    WORD rootMachine = 0;
    std::vector<VcImport> vcImports;
    unsigned appLinker = 0;
};

// T33b: Windows 7 check of the runtime files (BuildSourceList). Win8PlusFunction: the first Windows version that has
// 'name' as a kernel32 / kernelbase / api-ms-win-core-* export, for a small list of functions that Windows 7 SP1 (with
// every update) does not have; nullptr for every other name (the list is not complete - see the .cpp for the sources).
const wchar_t* Win8PlusFunction(const char* name);
// "api-ms-win-core-<x>-l<a>-<b>-<c>.dll" with (a, b, c) > (1, 1, 0): the Windows 7 API set schema has only "-l1-1-0"
// names (the Windows SDK's app-local UCRT ships forwarders for the newer ones, e.g. sysinfo-l1-2-0, file-l2-1-0).
// An approximation (review_T33 S2): Windows 7 may still have such a file (the UCRT update KB2999226 installs some, see
// IsApiSetFromKb2999226; or a forwarder DLL next to the program), so the summary words it as "may be missing".
bool IsApiSetNewerThanWin7(std::wstring_view dllName);
// T33g: one of the newer-than-l1-1-0 api-ms-win-core names that a Windows 7 SP1 with the UCRT update KB2999226 has as
// real files in System32 (seen loaded from C:\Windows\system32 on the tested Windows 7 SP1 in a field test; the
// same machine did NOT have api-ms-win-core-sysinfo-l1-2-0.dll): file-l1-2-0, file-l2-1-0, localization-l1-2-0,
// processthreads-l1-1-1, synch-l1-2-0. Lower or mixed case "....dll" names.
bool IsApiSetFromKb2999226(std::wstring_view dllName);

// Builds the list from a finished graph (UI thread; reads the registry and the SDK folder, see above). May throw
// std::bad_alloc.
SourceList BuildSourceList(const DepGraph& graph, bool incomplete);

// The Windows SDK app-local UCRT folder for 'machine' (I386 / AMD64 / ARM64 / ARMNT) whose ucrtbase.dll has that Machine,
// or "": the highest Redist\<version> over every Kits root first, the old version-less layout only after that.
std::wstring FindUcrtRedistDir(WORD machine);
// The SDK folder name for 'machine' ("x86", "x64", "arm64", "arm" (ARMNT, old layout)) or nullptr (no SDK UCRT).
const wchar_t* UcrtRedistArch(WORD machine);

enum class Conflict { Skip = 0, Overwrite = 1, Rename = 2 };

struct Options {
    bool system = false;   // DECISIONS 2026-11-14 Q4: system libraries off, main file off, delay-load on
    bool root = false;
    bool delay = true;
    bool vcRuntime = true;   // DECISIONS 2026-11-26 (T32a): VC/MFC/UCRT runtime libraries on
    Conflict conflict = Conflict::Skip;   // Q5
};

struct Selection {
    std::vector<size_t> chosen;    // indices into SourceList::files, in list order
    size_t systemExcluded = 0;
    size_t delayExcluded = 0;
    size_t vcExcluded = 0;         // runtime files left out because !Options::vcRuntime
    size_t vcWrongBitness = 0;     // runtime files left out: PE Machine != the root's (only counted with vcRuntime on)
    size_t vcChosen = 0;           // runtime files among 'chosen'
    size_t sameName = 0;           // chosen files that share their file name (case-insensitive) with another chosen one
                                   // (a pair counts 2, as in Clipboard.h)
};
Selection Select(const SourceList& list, const Options& opt);   // may throw std::bad_alloc

// "name.dll", 2 -> "name (2).dll"; "name", 3 -> "name (3)". May throw std::bad_alloc.
std::wstring RenamedName(const std::wstring& fileName, unsigned k);

// Helpers of CopyDepsDlg.cpp that VcRuntimeSets.cpp shares (UI thread; read-only file system access; may throw
// std::bad_alloc):
//   VisualStudioRoots  - the Visual Studio installation folders of this computer (see the .cpp; Debug builds: the
//                        test switch DW32_TEST_VS_ROOTS, VcRuntimeSets.h);
//   ListDirs           - the sub-folder names of a folder ("." / ".." excluded);
//   FileVersionText    - "14.44.35211.0" from VS_FIXEDFILEINFO ("" = none);
//   CheckWin7          - the "Windows 7 check" above, into f.win8Funcs / f.newerApiSets (+ the *Static flags);
//   IsDebugRuntimeName - ucrtbased, msvcp140d, vcruntime140_1d, mfc140ud, ... (not mfc140deu).
std::vector<std::wstring> VisualStudioRoots();
std::vector<std::wstring> ListDirs(const std::wstring& dir);
std::wstring FileVersionText(const std::wstring& path);
void CheckWin7(const PeFile& pe, SourceFile& f);
bool IsDebugRuntimeName(const std::wstring& path);

struct Outcome {
    bool ran = false;          // the copy was started (false: the dialog was closed before)
    bool cancelled = false;
    size_t copied = 0;
    size_t skipped = 0;        // all categories, the missing modules and the not selected system / delay files included
    size_t failed = 0;
    HANDLE straggler = nullptr;   // non-null: the worker did not end in time; the CALLER owns the handle (WorkerReaper)
};

// The modal dialog (see above). closePending (the frame's m_closePending): nothing is started when the frame is already
// closing; it also shortens the grace time after a cancel. Never throws.
Outcome Run(HWND owner, const SourceList& list, const bool* closePending) noexcept;

}  // namespace CopyDepsDlg
