// DepGraph.h - dependency graph of one root PE (T6): module discovery, symbol validation, problems.
// Pure Win32 + STL (no UI, no ATL). Builds on PeFile (T3), Resolver / SxsContext (T5).
//
// Build (iterative BFS by level, never recursive):
//   * every module is one DepModule, cached by util::NormalizeKey(path); unresolved names get one
//     placeholder per lower-case name ("?nf:" missing, "?mm:" only a wrong-machine candidate exists,
//     "?api:" api set without host / unknown api set - NOT missing);
//   * every import descriptor of an expanded module is one DepEdge (Static / Delay); with
//     BuildOptions::resolveForwarders also Forwarded edges (exporter -> DLL named by a forwarder that one
//     of the importer's symbols resolves to; those edges are not descended into further);
//   * same-base-name reuse (loader: an already loaded module of the same base name wins): before calling
//     Resolver::Resolve() the lower-case base name is looked up in a map of the modules found so far
//     (root included; modules found through SxS are not entered, and names the importer's activation
//     context redirects, api-/ext- names and names with a path are never looked up). A hit reuses that
//     module; when the search order would have found another file, edge.sameBaseReused is set and the
//     module gets ModuleFlag::SameBaseReused. Resolve() is still called (cached) for diagnostics.
//   * SxS: an importer DLL with its own RT_MANIFEST id 2 uses SxsContext::ForPe(path, manifest, true, m);
//     every other importer uses the root's context (manifest only when manifestId == (isDll ? 2 : 1)).
//   * every found target is parsed (PeFile, even beyond maxDepth) so its edge can be validated; a target the
//     Resolver would reject for the root (PE32/PE32+ differs from the root's target bitness, i.e. AMD64/
//     ARM64/IA64 = 64-bit, or a different machine when the root is I386/AMD64/ARM64/ARMNT/IA64 - the same
//     predicate as Resolver::CheckCandidate) gets Mismatch
//     (+ MACHINE_MISMATCH) and is never descended into.
//   * known approximation: every found, parsed module of the right machine enters the same-base map, also
//     one reached only through a delay-load edge, a Forwarded edge or beyond maxDepth (the real loader
//     knows such a module only once it is actually loaded). Covered by the regression tests.
//   * expansion: a module's imports are walked when level < maxDepth (-1 = unlimited) and it was reached
//     through an edge the behaviour allows (RecursiveOnlyOnDirectImports: not through Delay edges;
//     ChildOnly: only the root is walked). level = shortest distance from the root (root = 0).
//   * no file stays open after Build (PeFile/Resolver/SxsContext close everything).
//
// Symbol validation (per edge, against the target's export table):
//   by name: exact, case-sensitive match among named exports; by ordinal: Base <= ord < Base + n and an
//   export with that ordinal and RVA != 0. When the target's ExportsComplete() == false a symbol that is
//   not found counts as "unknown" (DepEdge::unknownCount), never as EXPORT_NOT_FOUND. The importer's
//   PeImportModule::incomplete is copied to DepEdge::importIncomplete. Forwarded exports are recorded in
//   DepEdge::forwards (symbol index -> "DLL.Func").
//
// Problems (DepProblem): MODULE_NOT_FOUND only for Resolver IsMissing() (ApiSetNoHost / ApiSetUnknown are
// never problems); MACHINE_MISMATCH from ResolveResult::rejectedPath/rejectedMachine or a found file of
// another machine; EXPORT_NOT_FOUND with the symbol (at most kMaxSymbolProblemsPerEdge per edge, the last
// one says how many more; DepEdge::missing always holds the full list); PARSE_FAILED when PeFile::Load
// fails; PARSE_INCOMPLETE (once per module) when Load succeeded but the import, delay-import or export table
// could not be read completely (PeFile::ImportsComplete/DelayImportsComplete/ExportsComplete() == false;
// detail = first PeFile::Errors() entry) - for the root importer/edge are -1 and Build still succeeds.
// isDelayLoad = the edge is a delay-load
// import; benign = isDelayLoad && the importer lies under %windir% (Windows' own optional delay loads).
// MODULE_NOT_FOUND / MACHINE_MISMATCH are reported once per (kind, target, isDelayLoad, benign) with
// DepProblem::occurrences counting the importers.
//
// Threading / lifetime (T9): Build() runs on a worker thread and fills the object; afterwards the graph is
// immutable and may be handed to the UI thread (all accessors are const, no lazy state). One DepGraph per
// analysis; to re-analyse create a new one. DepGraph is neither copyable nor movable (it owns PeFile
// objects and is referenced by id): create it with new / unique_ptr on the worker and hand the pointer over.
// Cancel: set *cancel != 0 (InterlockedExchange); Build checks it per module and per import. Cancelled()
// is true (and Build returns false) only when work was actually skipped; a cancel request that arrives after
// the last module was expanded leaves a complete graph (Cancelled() == false). Partial graph after a cancel:
//   * ModuleFlag::Expanded is set only on modules whose import loop ran to the end (all outEdges present);
//     the module being walked when the cancel hit may keep a partial outEdges list without Expanded, and
//     queued-but-unwalked modules have no outEdges;
//   * DepEdge::treeChild is true only when 'to' has Expanded (cleared on edges to unwalked modules), so a
//     tree built from treeChild never shows a truncated subtree as complete;
//   * T9 must still label a Cancelled() graph as incomplete.
//
// Consumers:
//   T9  Document: BuildOptions from settings (search = SearchConfig as described in Resolver.h,
//       behaviour/maxDepth from settings), Build(root, opt, &m_cancel, Progress, this) on the worker.
//   T10 ModuleTree: root = Module(0); children of m = its Static / Delay outEdges (Forwarded hidden). The
//       tree does NOT use treeChild: it computes its own BFS "primary occurrence" layout over Static / Delay
//       edges (expandable = ModuleFlag::Expanded + has such edges; see ModuleTree.h), so the edge under which
//       a module shows its full subtree may differ from the treeChild edge, and modules reachable only via
//       Forwarded edges are not in the tree. Icons from DepModule::flags / DepEdge::kind.
//       treeChild remains for other consumers / reports. Either way, do NOT use DepModule::parentEdge for a
//       tree: it is the first edge that reached the module, which may be a Delay edge under
//       RecursiveOnlyOnDirectImports, an edge cut by maxDepth or a Forwarded edge.
//   T11 SymbolList: Module(id).pe (null when not parsed) -> Imports()/Exports(); edge.missing /
//       edge.forwards / edge.unknownCount mark imported symbols of an edge.
//   T12 ModuleList: ModuleCount() + Module(i) (one row per module, flags/how/path), FindByPath().
//   T14 Extras: Problems(), Edges() (cycles / "who imports X" = Module(x).inEdges), GetResolver() (null when
//       the root failed to parse).
#pragma once
#include <windows.h>
#include <cassert>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "core/PeFile.h"
#include "core/Resolver.h"

class SxsContext;

enum class TreeBuildBehaviour {
    ChildOnly,                       // only the root's imports
    RecursiveOnlyOnDirectImports,    // recurse, but not into modules reached only through delay-load edges
    Recursive,                       // recurse into everything (C# Dependencies CLI -chain)
};

namespace ModuleFlag {
enum : DWORD {
    Root           = 0x0001,
    NotFound       = 0x0002,   // placeholder: no file (Resolver IsMissing)
    Mismatch       = 0x0004,   // wrong machine (found file, or the only candidate - then NotFound too)
    ParseFailed    = 0x0008,   // PeFile::Load failed (pe == null)
    ApiSet         = 0x0010,   // reached through an api set name (also set on the host module)
    KnownDll       = 0x0020,
    Sxs            = 0x0040,
    System         = 0x0080,   // path under %windir%
    SameBaseReused = 0x0100,   // reused by base name although the search order would find another file
    ApiSetVirtual  = 0x0200,   // placeholder for ApiSetNoHost / ApiSetUnknown (not missing)
    ParseWarnings  = 0x0400,   // loaded, but PeFile::HasErrors() (partial tables)
    Expanded       = 0x0800,   // its imports were walked completely (see "Partial graph after a cancel")
    DotNet         = 0x1000,
};
}

enum class EdgeKind { Static, Delay, Forwarded };

enum class DepProblemKind { ModuleNotFound, MachineMismatch, ExportNotFound, ParseFailed, ParseIncomplete };
const wchar_t* DepProblemKindName(DepProblemKind k);   // "MODULE_NOT_FOUND", ... (LoaderDiagnostics names)

struct DepEdge {
    int from = -1, to = -1;           // module ids
    EdgeKind kind = EdgeKind::Static;
    int importIndex = -1;             // index into Module(from).pe->Imports(); -1 for Forwarded edges
    std::wstring importName;          // name as written by the importer (Forwarded: "<dll>" of "dll.func")
    ResolveHow how = ResolveHow::NotFound;   // how this name resolved for this importer
    bool sameBaseReused = false;
    bool treeChild = false;           // 'to' was expanded under this edge (once per module; 'to' has Expanded)
    // symbol validation
    std::vector<PeImportFunc> fwdFuncs;      // Forwarded edges: the forwarded symbols
    std::vector<DWORD> missing;              // ALL indices into Funcs() not exported by the target (uncapped)
    DWORD missingReported = 0;               // EXPORT_NOT_FOUND problems emitted for this edge (<= 16)
    std::vector<std::pair<DWORD, std::string>> forwards;   // index into Funcs() -> forwarder string
    DWORD unknownCount = 0;           // not found, but the target's export table is incomplete
    bool importIncomplete = false;    // PeImportModule::incomplete
    bool validated = false;           // false: target not parsed (missing / parse failed / mismatch)
};

struct DepModule {
    int id = -1;
    std::wstring key;                 // NormalizeKey(path) or "?nf:"/"?mm:"/"?api:" + lower-case name
    std::wstring path;                // full path; empty for placeholders
    std::wstring name;                // first import name that reached it (root: base name)
    DWORD flags = 0;
    ResolveHow how = ResolveHow::NotFound;   // how it was first resolved (root: Absolute)
    WORD machine = 0;
    int level = -1;                   // shortest distance from the root (root 0)
    int parentEdge = -1;              // edge that first reached it (-1 root); NOT necessarily the treeChild
                                      // edge (may be Delay / depth-cut / Forwarded) - trees use treeChild
    std::unique_ptr<PeFile> pe;       // parsed file (null for placeholders / parse failure)
    std::wstring parseError;
    std::wstring rejectedPath;        // wrong-machine / not-a-PE candidate (placeholders)
    WORD rejectedMachine = 0;
    std::wstring apiSetHost;
    std::vector<int> outEdges, inEdges;

    bool IsMissing() const { return (flags & ModuleFlag::NotFound) != 0; }
};

struct DepProblem {
    DepProblemKind kind = DepProblemKind::ModuleNotFound;
    int module = -1;                  // target module id
    int importer = -1;                // module id of the (first) importer; -1 for PARSE_FAILED / PARSE_INCOMPLETE
                                      // of the root (edge -1 too)
    int edge = -1;
    std::wstring name;                // module name as imported (PARSE_FAILED: module name)
    std::wstring path;                // target path / rejected candidate
    std::string symbol;               // EXPORT_NOT_FOUND: "Func" or "#123"
    std::wstring detail;
    bool isDelayLoad = false;
    bool benign = false;
    DWORD occurrences = 1;
};

// Progress: modulesDone = modules parsed, modulesKnown = modules discovered so far, current = path.
// Called at most every ~100 ms from the Build thread, plus once at the end.
typedef void (*DepProgressFn)(void* ctx, DWORD modulesDone, DWORD modulesKnown, const wchar_t* current);

struct BuildOptions {
    SearchConfig search;              // appDir empty -> directory of the root
    TreeBuildBehaviour behaviour = TreeBuildBehaviour::Recursive;
    int maxDepth = -1;                // -1 unlimited; 1 = direct imports of the root only
    bool resolveForwarders = false;   // add Forwarded edges (+ modules) for forwarded symbols
    bool validateSymbols = true;
};

// Pure helpers (public for selftest-depgraph).
namespace depgraph {
struct ExportIndex {
    DWORD base = 0, count = 0;        // ordinal range [base, base + count)
    bool complete = true;
    std::unordered_map<std::string, DWORD> byName;   // name -> index into exports
    std::unordered_map<DWORD, DWORD> byOrdinal;      // ordinal (rva != 0) -> index into exports
    void Build(const std::vector<PeExport>& exports, DWORD ordinalBase, DWORD numFuncs, bool exportsComplete);
};
// 1 = found (fwd set to the forwarder string, or ""), 0 = not exported, -1 = unknown (index incomplete)
int LookupSymbol(const ExportIndex& idx, const std::vector<PeExport>& exports, const PeImportFunc& f,
                 std::string* fwd);
// Validates 'funcs' and fills edge->missing / forwards / unknownCount.
void ValidateEdge(const ExportIndex& idx, const std::vector<PeExport>& exports,
                  const std::vector<PeImportFunc>& funcs, DepEdge* edge);
bool IsBenign(bool isDelayLoad, const std::wstring& importerPath);
// "DLL.Func" / "DLL.#12" -> dll ("DLL") and func; false when malformed.
bool SplitForwarder(const std::string& fwd, std::string* dll, PeImportFunc* func);
std::string SymbolText(const PeImportFunc& f);   // "Func" or "#12"
}

class DepGraph {
public:
    static const DWORD kMaxSymbolProblemsPerEdge = 16;

    DepGraph();
    ~DepGraph();
    DepGraph(const DepGraph&) = delete;
    DepGraph& operator=(const DepGraph&) = delete;

    // false: root could not be parsed (RootError(), module 0 has ParseFailed) or cancelled (Cancelled()).
    bool Build(const std::wstring& rootPath, const BuildOptions& opt, const volatile LONG* cancel = nullptr,
               DepProgressFn progress = nullptr, void* progressCtx = nullptr);

    bool Cancelled() const { return m_cancelled; }
    const std::wstring& RootError() const { return m_rootError; }
    WORD Machine() const { return m_machine; }
    DWORD ElapsedMs() const { return m_elapsedMs; }
    const BuildOptions& Options() const { return m_opt; }

    size_t ModuleCount() const { return m_modules.size(); }
    // Precondition: 0 <= id < ModuleCount() (ids come from edges / problems / FindByPath). An invalid id
    // asserts in debug builds and returns an empty placeholder module (id -1, no flags) in release builds.
    const DepModule& Module(int id) const
    {
        const bool ok = id >= 0 && static_cast<size_t>(id) < m_modules.size();
        assert(ok);
        return ok ? *m_modules[static_cast<size_t>(id)] : s_noModule;
    }
    const DepModule& Root() const { return Module(0); }   // valid after any Build() (also a failed one)
    const std::vector<DepEdge>& Edges() const { return m_edges; }
    const std::vector<DepProblem>& Problems() const { return m_problems; }
    int FindByPath(const std::wstring& path) const;   // module id or -1
    // Symbol list of an edge (importer's import descriptor, or fwdFuncs for Forwarded edges).
    const std::vector<PeImportFunc>& Funcs(const DepEdge& e) const;
    // The resolver used for the build; null when the root failed to parse (or before Build).
    const ::Resolver* GetResolver() const { return m_resolver.get(); }

private:
    struct Pending { int module; int level; };
    struct Ctx;
    int AddFoundModule(const std::wstring& path, const std::wstring& name, ResolveHow how, int level, Ctx& c);
    int AddPlaceholder(const std::wstring& key, const std::wstring& name, DWORD flags, ResolveHow how, int level);
    bool ExpandModule(int id, int level, Ctx& c);          // false: interrupted by a cancel
    int ResolveEdge(int importer, const std::wstring& name, const SxsContext* sxs, ResolveHow* how, bool* reused,
                    int level, Ctx& c);
    const SxsContext* SxsFor(int id, Ctx& c);              // activation context used for id's imports (cached)
    void AddModuleProblem(DepProblemKind kind, int edge, const std::wstring& detail);
    void AddIncompleteProblem(int module, int edge);       // PARSE_INCOMPLETE once per module (edge -1: root)
    void ValidateAndReport(int edge, Ctx& c);
    bool AddForwardedEdges(int edge, Ctx& c);              // false: interrupted by a cancel

    BuildOptions m_opt;
    std::unique_ptr<::Resolver> m_resolver;
    std::vector<std::unique_ptr<DepModule>> m_modules;
    std::vector<DepEdge> m_edges;
    std::vector<DepProblem> m_problems;
    std::vector<std::unique_ptr<depgraph::ExportIndex>> m_exportIdx;   // per module (null = not built)
    std::unordered_map<std::wstring, int> m_byKey;
    std::unordered_map<std::wstring, int> m_byBase;                    // lower-case base name -> module
    std::unordered_map<std::wstring, size_t> m_problemKey;
    WORD m_machine = 0;
    bool m_is64 = false;              // target is 64-bit (from the root machine, as Resolver derives it)
    bool m_cancelled = false;
    std::wstring m_rootError;
    DWORD m_elapsedMs = 0;
    static const std::vector<PeImportFunc> s_noFuncs;
    static const DepModule s_noModule;
};
