// Resolver.h - where would the Windows loader find a DLL? (T5). Pure Win32 + STL, no UI, no ui\Settings.
//
// Search order for one import name (first hit wins; steps marked * are skipped for relative names
// that contain a path separator, e.g. "sub\x.dll", which are only appended to the directories):
//    1. absolute path ("C:\x\y.dll")                           -> Absolute
//    2.*API Set schema (ApiSetSchema::Process().Lookup)         -> ApiSet (path = host path)
//    3.*SxS: the activation context of the importer             -> Sxs   (see Sxs.h)
//    4.*KnownDLLs of the target bitness (KnownDlls.h)           -> KnownDll (system dir of the target)
//       ntdll / kernel32 / kernelbase always come from the system dir of the target (never app dir)
//   (4b. user folders when SearchConfig::userFoldersFirst)     -> UserFolder
//    5. application directory (SearchConfig::appDir)           -> AppDir
//    6. system directory of the TARGET bitness                 -> SystemDir
//         x86 target on a 64-bit OS: %windir%\SysWOW64 (any tool bitness)
//         x64 target, 32-bit tool:   %windir%\Sysnative;  otherwise %windir%\System32
//    7. 16-bit system directory %windir%\System               -> System16Dir
//    8. Windows directory                                      -> WindowsDir
//    9. working directory (SearchConfig::workingDir)           -> WorkingDir
//   10. %PATH% (snapshot taken when the Resolver is created)   -> PathEnv
//   11. user folders (SearchConfig::userFolders, default last) -> UserFolder
// A candidate file of the wrong bitness (PE32 vs PE32+) or of another machine (strict: AMD64 and ARM64
// never accept each other; ARM64EC / ARM64X are not modelled, see MachineCompatible in Resolver.cpp) is
// skipped like the loader does; the first skipped one is reported in ResolveResult::rejectedPath /
// rejectedMachine. A candidate that is not a PE at all (no MZ/PE header) is skipped too and reported with
// rejectedMachine == 0 - an approximation: the real loader may fail the load there
// (STATUS_INVALID_IMAGE_NOT_MZ) instead of searching on.
// Candidates are only opened with CreateFileW (full sharing) and the first 4 KB are read; nothing is
// mapped, loaded or kept open (no file locking). WOW64 file system redirection is never changed: paths
// below %windir%\System32 are rewritten for the TARGET instead (x86 target -> %windir%\SysWOW64; 64-bit
// target analysed by a 32-bit tool -> %windir%\Sysnative), see MapForTarget in Resolver.cpp.
//
// API sets:  Resolved -> the host is resolved with steps 3-11 (how = ApiSet, path = host path; a host
//            that is not found gives NotFound with apiSetHost set);
//            NoHost   -> how = ApiSetNoHost (benign, typical for ext-ms-*; NOT missing);
//            NotFound -> ordinary file search (NotFound when absent);
//            NoSchema -> ordinary file search; when absent an "api-"/"ext-" name gives ApiSetUnknown
//                        (no schema available: NOT reported as missing).
// Invalid names (empty, > 255 chars, control chars or <>"|?*, device names CON/NUL/COM1.., UNC / \\.\ /
// \\?\ / drive-relative forms) never touch the file system: NotFound + invalidName.
// Name normalization like the loader: "foo" -> "foo.dll", "foo." -> "foo".
//
// How T9 (Document) fills SearchConfig from ui\Settings (core must not include ui\Settings.h):
//     SearchConfig cfg;
//     cfg.appDir      = util::DirName(util::FullPath(rootPath));       // directory of the analysed root
//     cfg.workingDir  = settings.workingDir.empty() ? cfg.appDir         // Settings::workingDir, expanded
//                                                   : util::ExpandEnv(settings.workingDir);
//     for (auto& f : settings.searchFolders) cfg.userFolders.push_back(util::ExpandEnv(f));   // <= 64
//     cfg.userFoldersFirst = <settings option, default false>;           // "search user folders first"
//     auto sxs = SxsContext::ForPe(rootPath, pe.Manifest() /*if manifestId == 1*/, pe.Info().isDll, machine);
//     Resolver r(cfg, pe.Info().machine);   // one Resolver per document / root; recreate it when the
//                                           // settings change (it caches results and snapshots %PATH%)
//     ResolveResult rr = r.Resolve(importName, importerFullPath, sxsOfImporter.get());
//   sxsOfImporter: the SxsContext of the importing module if that DLL has its own RT_MANIFEST id 2,
//   otherwise the root's context (process default activation context of the EXE).
//
// Same-base-name reuse (PLAN section 5, router decision 2026-11-13) is NOT done here: Resolver is stateless
// per graph and resolves every name through the search order above. T6 DepGraph owns it: it keeps a map
// lower-case base name -> already resolved module of the same graph, looks a name up there BEFORE calling
// Resolve(), reuses that module (the loader returns an already loaded module of the same base name) and
// marks the node as reused in the module list.
//
// Thread safety: Resolve() is const and may be called concurrently from several threads (internal cache
// guarded by an SRWLOCK). Configuration is immutable after construction.
#pragma once
#include <windows.h>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/ApiSet.h"

class SxsContext;

enum class ResolveHow {
    NotFound,       // missing (see invalidName / apiSet / apiSetHost / rejectedPath for details)
    Absolute,
    ApiSet,
    Sxs,
    KnownDll,
    AppDir,
    SystemDir,
    System16Dir,
    WindowsDir,
    WorkingDir,
    PathEnv,
    UserFolder,
    ApiSetNoHost,   // api set contract without host - benign, not missing
    ApiSetUnknown,  // api-/ext- name, no schema available and no file - not missing
};

// Label used by the command-line test tool's -modules output (C# Dependencies SearchStrategy names where they exist).
const wchar_t* ResolveHowName(ResolveHow how);

struct ResolveResult {
    std::wstring name;            // normalized name that was searched ("foo.dll")
    std::wstring path;            // full path; empty when not found
    ResolveHow how = ResolveHow::NotFound;
    ApiSetLookup apiSet = ApiSetLookup::NotApiSet;
    std::wstring apiSetHost;      // host dll for an api set (also when the host itself is missing)
    std::wstring rejectedPath;    // first candidate skipped because of bitness / not a PE
    WORD rejectedMachine = 0;     // its machine (0 = not a PE)
    bool invalidName = false;
    WORD machine = 0;             // machine of the found file (0 for KnownDll / not checked)

    bool Found() const { return !path.empty(); }
    bool IsMissing() const { return how == ResolveHow::NotFound; }
};

struct SearchConfig {
    std::wstring appDir;                       // directory of the root EXE (or root DLL)
    std::wstring workingDir;                   // empty: step skipped
    std::vector<std::wstring> userFolders;     // extra folders (already expanded)
    bool userFoldersFirst = false;             // false: last (step 11), true: right after KnownDLLs
    bool usePathEnv = true;
    std::vector<std::wstring> pathDirs;        // empty: snapshot of %PATH% at construction

    // ---- test hooks (selftest-resolve); leave defaults in production code ----
    const ApiSetSchema* apiSetSchema = nullptr;     // nullptr: ApiSetSchema::Process()
    bool overrideKnownDlls = false;
    std::vector<std::wstring> knownDlls;            // used when overrideKnownDlls
    std::wstring systemDir;                         // non-empty: replaces the target system dir
    std::wstring windowsDir;                        // non-empty: replaces %windir% (16-bit dir = <it>\System)
};

class Resolver {
public:
    Resolver(const SearchConfig& cfg, WORD targetMachine);
    ~Resolver();
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;

    // dllName: import name as written in the importer; importerPath: full path of the importing module
    // (used for API set host selection); sxs: activation context that applies to the importer (or null).
    ResolveResult Resolve(const std::wstring& dllName, const std::wstring& importerPath,
                          const SxsContext* sxs = nullptr) const;

    WORD Machine() const { return m_machine; }
    bool Target64() const { return m_target64; }
    const std::wstring& SystemDir() const { return m_systemDir; }
    void ClearCache();

    // Helpers (public for tests / T6): loader-like name normalization; false = invalid name.
    static bool NormalizeName(const std::wstring& in, std::wstring* out);
    // Reads the PE header of a file: 1 = PE (machine/is64 set), 0 = missing/unreadable, -1 = not a PE.
    static int ProbePe(const std::wstring& path, WORD* machine, bool* is64);
    // Target bitness as the Resolver derives it from the COFF machine (AMD64 / ARM64 / IA64 = 64-bit), and
    // the machine check for a candidate whose bitness already matches (see Resolver.cpp). Shared with DepGraph
    // so that a module the Resolver accepted is never flagged Mismatch there.
    static bool IsTarget64(WORD machine);
    static bool MachineCompatible(WORD target, WORD cand);

private:
    struct Dir { std::wstring path; ResolveHow how; };
    ResolveResult SearchFile(const std::wstring& name, bool relativeWithDir, const SxsContext* sxs) const;
    bool CheckCandidate(const std::wstring& path, ResolveResult* r) const;
    bool IsKnown(const std::wstring& name) const;

    SearchConfig m_cfg;
    WORD m_machine;
    bool m_target64;
    std::wstring m_systemDir;
    std::wstring m_windowsDir;
    std::vector<Dir> m_dirsBefore;   // user folders when first
    std::vector<Dir> m_dirs;         // app .. user folders
    std::vector<std::wstring> m_knownSorted;

    mutable SRWLOCK m_lock = SRWLOCK_INIT;
    mutable std::unordered_map<std::wstring, ResolveResult> m_cache;   // key: lower-case normalized name
};
