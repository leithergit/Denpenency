// DepGraph.cpp - see DepGraph.h (T6).
#include "core/DepGraph.h"
#include "core/Sxs.h"
#include "util/Path.h"
#include "util/Str.h"
#include <deque>
#include <map>
#include <unordered_map>

const std::vector<PeImportFunc> DepGraph::s_noFuncs;
const DepModule DepGraph::s_noModule;

const wchar_t* DepProblemKindName(DepProblemKind k)
{
    switch (k) {
    case DepProblemKind::ModuleNotFound:  return L"MODULE_NOT_FOUND";
    case DepProblemKind::MachineMismatch: return L"MACHINE_MISMATCH";
    case DepProblemKind::ExportNotFound:  return L"EXPORT_NOT_FOUND";
    case DepProblemKind::ParseFailed:     return L"PARSE_FAILED";
    case DepProblemKind::ParseIncomplete: return L"PARSE_INCOMPLETE";
    }
    return L"?";
}

namespace {

// The bitness / machine predicates are the Resolver's own (Resolver::IsTarget64 / MachineCompatible, the single
// definition), so that a module the Resolver accepted is never flagged Mismatch here.
bool IsTarget64(WORD machine) { return ::Resolver::IsTarget64(machine); }
bool MachineCompatible(WORD target, WORD cand) { return ::Resolver::MachineCompatible(target, cand); }

bool TablesIncomplete(const PeFile& pe)
{
    return !pe.ImportsComplete() || !pe.DelayImportsComplete() || !pe.ExportsComplete();
}

std::wstring IncompleteDetail(const PeFile& pe)
{
    const std::vector<std::wstring>& errs = pe.Errors();
    std::wstring d;
    if (!pe.ImportsComplete()) d += L"imports";
    if (!pe.DelayImportsComplete()) { if (!d.empty()) d += L", "; d += L"delay imports"; }
    if (!pe.ExportsComplete()) { if (!d.empty()) d += L", "; d += L"exports"; }
    d += L" incomplete";
    if (!errs.empty()) {
        d += L": " + errs[0];
        if (errs.size() > 1) d += util::Format(L" (+%u more)", static_cast<unsigned>(errs.size() - 1));
    }
    return d;
}

} // namespace

// ------------------------------------------------------------------------------------------------
// pure helpers

namespace depgraph {

void ExportIndex::Build(const std::vector<PeExport>& exports, DWORD ordinalBase, DWORD numFuncs, bool exportsComplete)
{
    base = ordinalBase;
    count = numFuncs;
    complete = exportsComplete;
    byName.clear();
    byOrdinal.clear();
    byName.reserve(exports.size());
    byOrdinal.reserve(exports.size());
    for (size_t i = 0; i < exports.size(); ++i) {
        const PeExport& e = exports[i];
        if (e.rva != 0) byOrdinal.emplace(e.ordinal, static_cast<DWORD>(i));
        if (!e.name.empty()) byName.emplace(e.name, static_cast<DWORD>(i));   // first one wins
    }
}

int LookupSymbol(const ExportIndex& idx, const std::vector<PeExport>& exports, const PeImportFunc& f, std::string* fwd)
{
    if (fwd) fwd->clear();
    DWORD hit = 0xFFFFFFFFu;
    if (f.byOrdinal) {
        const DWORD ord = f.ordinal;
        if (ord >= idx.base && ord - idx.base < idx.count) {
            auto it = idx.byOrdinal.find(ord);
            if (it != idx.byOrdinal.end()) hit = it->second;
        }
    } else {
        if (f.name.empty()) return -1;                 // unreadable name in the importer: cannot tell
        auto it = idx.byName.find(f.name);
        if (it != idx.byName.end()) hit = it->second;
    }
    if (hit == 0xFFFFFFFFu) return idx.complete ? 0 : -1;
    if (fwd && hit < exports.size() && exports[hit].isForwarder) *fwd = exports[hit].forwarder;
    return 1;
}

void ValidateEdge(const ExportIndex& idx, const std::vector<PeExport>& exports,
                  const std::vector<PeImportFunc>& funcs, DepEdge* edge)
{
    edge->missing.clear();
    edge->forwards.clear();
    edge->unknownCount = 0;
    std::string fwd;
    for (size_t i = 0; i < funcs.size(); ++i) {
        int r = LookupSymbol(idx, exports, funcs[i], &fwd);
        if (r == 0) edge->missing.push_back(static_cast<DWORD>(i));
        else if (r < 0) ++edge->unknownCount;
        else if (!fwd.empty()) edge->forwards.emplace_back(static_cast<DWORD>(i), fwd);
    }
    edge->validated = true;
}

bool IsBenign(bool isDelayLoad, const std::wstring& importerPath)
{
    return isDelayLoad && !importerPath.empty() && util::IsUnderWindowsDir(importerPath);
}

bool SplitForwarder(const std::string& fwd, std::string* dll, PeImportFunc* func)
{
    size_t dot = fwd.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= fwd.size()) return false;
    *dll = fwd.substr(0, dot);
    std::string fn = fwd.substr(dot + 1);
    *func = PeImportFunc();
    if (fn[0] == '#') {
        if (fn.size() < 2 || fn.size() > 6) return false;
        unsigned long v = 0;
        for (size_t i = 1; i < fn.size(); ++i) {
            if (fn[i] < '0' || fn[i] > '9') return false;
            v = v * 10 + static_cast<unsigned long>(fn[i] - '0');
        }
        if (v > 0xFFFF) return false;
        func->byOrdinal = true;
        func->ordinal = static_cast<WORD>(v);
    } else {
        func->name = fn;
    }
    return true;
}

std::string SymbolText(const PeImportFunc& f)
{
    if (f.byOrdinal) {
        // "#<decimal>" formatted by hand (no A-suffixed / user32 formatting API in core)
        char digits[8];
        size_t n = 0;
        unsigned v = static_cast<unsigned>(f.ordinal);
        do { digits[n++] = static_cast<char>('0' + v % 10); v /= 10; } while (v != 0 && n < sizeof(digits));
        std::string s(1, '#');
        while (n > 0) s += digits[--n];
        return s;
    }
    return f.name;
}

} // namespace depgraph

// ------------------------------------------------------------------------------------------------

struct DepGraph::Ctx {
    std::shared_ptr<const SxsContext> rootSxs;
    std::deque<Pending> queue;
    std::vector<char> queued;
    int maxDepth = -1;
    const volatile LONG* cancel = nullptr;
    DepProgressFn progress = nullptr;
    void* progressCtx = nullptr;
    ULONGLONG lastTick = 0;
    DWORD parsed = 0;
    std::map<std::pair<int, std::wstring>, int> fwdEdges;   // (exporter, lower-case dll) -> edge
    // own activation context per module id (DLLs with RT_MANIFEST id 2); null entry = none / failed.
    // Released (with rootSxs) when Build returns.
    std::unordered_map<int, std::shared_ptr<const SxsContext>> ownSxs;
    // edge -> index into m_problems of its last EXPORT_NOT_FOUND problem (for the "N more" detail)
    std::unordered_map<int, size_t> lastSymProblem;

    bool Cancelled() const { return cancel && *cancel != 0; }
    void Progress(DWORD known, const std::wstring& cur, bool force)
    {
        if (!progress) return;
        ULONGLONG now = GetTickCount64();
        if (!force && now - lastTick < 100) return;
        lastTick = now;
        progress(progressCtx, parsed, known, cur.c_str());
    }
};

DepGraph::DepGraph() {}
DepGraph::~DepGraph() {}

int DepGraph::FindByPath(const std::wstring& path) const
{
    auto it = m_byKey.find(util::NormalizeKey(path));
    return it == m_byKey.end() ? -1 : it->second;
}

const std::vector<PeImportFunc>& DepGraph::Funcs(const DepEdge& e) const
{
    if (e.kind == EdgeKind::Forwarded) return e.fwdFuncs;
    const DepModule& m = Module(e.from);
    if (!m.pe || e.importIndex < 0 || static_cast<size_t>(e.importIndex) >= m.pe->Imports().size()) return s_noFuncs;
    return m.pe->Imports()[static_cast<size_t>(e.importIndex)].funcs;
}

int DepGraph::AddPlaceholder(const std::wstring& key, const std::wstring& name, DWORD flags, ResolveHow how, int level)
{
    auto it = m_byKey.find(key);
    if (it != m_byKey.end()) return it->second;
    std::unique_ptr<DepModule> m(new DepModule());
    m->id = static_cast<int>(m_modules.size());
    m->key = key;
    m->name = name;
    m->flags = flags;
    m->how = how;
    m->level = level;
    m_byKey.emplace(key, m->id);
    m_modules.push_back(std::move(m));
    m_exportIdx.emplace_back();
    return m_modules.back()->id;
}

int DepGraph::AddFoundModule(const std::wstring& path, const std::wstring& name, ResolveHow how, int level, Ctx& c)
{
    const std::wstring key = util::NormalizeKey(path);
    auto it = m_byKey.find(key);
    if (it != m_byKey.end()) return it->second;

    std::unique_ptr<DepModule> m(new DepModule());
    m->id = static_cast<int>(m_modules.size());
    m->key = key;
    m->path = path;
    m->name = name;
    m->how = how;
    m->level = level;
    if (how == ResolveHow::ApiSet) m->flags |= ModuleFlag::ApiSet;
    if (how == ResolveHow::KnownDll) m->flags |= ModuleFlag::KnownDll;
    if (how == ResolveHow::Sxs) m->flags |= ModuleFlag::Sxs;
    if (util::IsUnderWindowsDir(path)) m->flags |= ModuleFlag::System;

    std::unique_ptr<PeFile> pe(new PeFile());
    std::wstring err;
    if (!pe->Load(path, &err)) {
        m->flags |= ModuleFlag::ParseFailed;
        m->parseError = err.empty() ? pe->LastError() : err;
    } else {
        m->machine = pe->Info().machine;
        if (pe->Info().is64 != m_is64 || !MachineCompatible(m_machine, m->machine)) m->flags |= ModuleFlag::Mismatch;
        if (pe->HasErrors()) m->flags |= ModuleFlag::ParseWarnings;
        if (pe->Info().isDotNet) m->flags |= ModuleFlag::DotNet;
        m->pe = std::move(pe);
    }
    ++c.parsed;

    const int id = m->id;
    m_byKey.emplace(key, id);
    // same-base map: the loader matches loaded modules by base name, but not SxS-redirected ones
    if (how != ResolveHow::Sxs && !(m->flags & (ModuleFlag::Mismatch | ModuleFlag::ParseFailed)))
        m_byBase.emplace(util::ToLowerAscii(util::BaseName(path)), id);
    m_modules.push_back(std::move(m));
    m_exportIdx.emplace_back();
    c.Progress(static_cast<DWORD>(m_modules.size()), path, false);
    return id;
}

int DepGraph::ResolveEdge(int importer, const std::wstring& name, const SxsContext* sxs, ResolveHow* how,
                          bool* reused, int level, Ctx& c)
{
    *reused = false;
    const std::wstring& importerPath = m_modules[static_cast<size_t>(importer)]->path;
    std::wstring norm;
    const bool valid = Resolver::NormalizeName(name, &norm);
    const std::wstring lcName = util::ToLowerAscii(valid ? norm : name);

    int hit = -1;
    if (valid && norm.find_first_of(L"\\/") == std::wstring::npos &&
        !util::StartsWithNoCase(norm, L"api-") && !util::StartsWithNoCase(norm, L"ext-")) {
        std::wstring sxsPath;
        if (!(sxs && sxs->FindDll(norm, &sxsPath))) {
            auto it = m_byBase.find(lcName);
            if (it != m_byBase.end()) hit = it->second;
        }
    }

    ResolveResult rr = m_resolver->Resolve(name, importerPath, sxs);
    *how = rr.how;
    if (hit >= 0) {
        const DepModule& h = *m_modules[static_cast<size_t>(hit)];
        if (!rr.Found() || util::NormalizeKey(rr.path) != h.key) {
            *reused = true;
            *how = h.how;
        }
        return hit;
    }

    if (rr.how == ResolveHow::ApiSetNoHost || rr.how == ResolveHow::ApiSetUnknown)
        return AddPlaceholder(L"?api:" + lcName, name, ModuleFlag::ApiSet | ModuleFlag::ApiSetVirtual, rr.how, level);

    if (rr.IsMissing() || !rr.Found()) {
        const bool mm = !rr.rejectedPath.empty() && rr.rejectedMachine != 0;
        DWORD flags = ModuleFlag::NotFound | (mm ? ModuleFlag::Mismatch : 0u);
        if (!rr.apiSetHost.empty()) flags |= ModuleFlag::ApiSet;
        const std::wstring key = (mm ? L"?mm:" : L"?nf:") + lcName;
        const bool isNew = m_byKey.find(key) == m_byKey.end();
        int id = AddPlaceholder(key, name, flags, ResolveHow::NotFound, level);
        if (isNew) {
            DepModule& m = *m_modules[static_cast<size_t>(id)];
            m.rejectedPath = rr.rejectedPath;
            m.rejectedMachine = rr.rejectedMachine;
            m.apiSetHost = rr.apiSetHost;
            if (rr.invalidName) m.parseError = L"invalid module name";
        }
        return id;
    }
    int id = AddFoundModule(rr.path, name, rr.how, level, c);
    DepModule& m = *m_modules[static_cast<size_t>(id)];
    if (rr.how == ResolveHow::ApiSet) {
        m.flags |= ModuleFlag::ApiSet;
        if (m.apiSetHost.empty()) m.apiSetHost = rr.apiSetHost;
    }
    return id;
}

void DepGraph::AddModuleProblem(DepProblemKind kind, int edge, const std::wstring& detail)
{
    const DepEdge& e = m_edges[static_cast<size_t>(edge)];
    const DepModule& t = Module(e.to);
    const DepModule& imp = Module(e.from);
    const bool isDelay = e.kind == EdgeKind::Delay;
    const bool benign = depgraph::IsBenign(isDelay, imp.path);
    const std::wstring key = util::Format(L"%d|%d|%d|%d", static_cast<int>(kind), e.to, isDelay ? 1 : 0, benign ? 1 : 0);
    auto it = m_problemKey.find(key);
    if (it != m_problemKey.end()) {
        ++m_problems[it->second].occurrences;
        return;
    }
    DepProblem p;
    p.kind = kind;
    p.module = e.to;
    p.importer = e.from;
    p.edge = edge;
    p.name = e.importName;
    p.path = t.path.empty() ? t.rejectedPath : t.path;
    p.detail = detail;
    p.isDelayLoad = isDelay;
    p.benign = benign;
    m_problemKey.emplace(key, m_problems.size());
    m_problems.push_back(std::move(p));
}

void DepGraph::AddIncompleteProblem(int module, int edge)
{
    const DepModule& t = Module(module);
    if (!t.pe || !TablesIncomplete(*t.pe)) return;
    const bool isDelay = edge >= 0 && m_edges[static_cast<size_t>(edge)].kind == EdgeKind::Delay;
    const int importer = edge >= 0 ? m_edges[static_cast<size_t>(edge)].from : -1;
    const bool benign = importer >= 0 && depgraph::IsBenign(isDelay, Module(importer).path);
    const std::wstring key = util::Format(L"I|%d", module);
    auto it = m_problemKey.find(key);
    if (it != m_problemKey.end()) {
        DepProblem& old = m_problems[it->second];
        ++old.occurrences;
        if (old.benign && !benign) {   // a real (static / non-system) importer upgrades a benign report
            old.benign = false;
            old.importer = importer;
            old.edge = edge;
            old.isDelayLoad = isDelay;
            old.name = m_edges[static_cast<size_t>(edge)].importName;
        }
        return;
    }
    DepProblem p;
    p.kind = DepProblemKind::ParseIncomplete;
    p.module = module;
    p.importer = importer;
    p.edge = edge;
    p.name = edge >= 0 ? m_edges[static_cast<size_t>(edge)].importName : t.name;
    p.path = t.path;
    p.detail = IncompleteDetail(*t.pe);
    p.isDelayLoad = isDelay;
    p.benign = benign;
    m_problemKey.emplace(key, m_problems.size());
    m_problems.push_back(std::move(p));
}

const SxsContext* DepGraph::SxsFor(int id, Ctx& c)
{
    if (id == 0) return c.rootSxs.get();
    auto it = c.ownSxs.find(id);
    if (it == c.ownSxs.end()) {
        std::shared_ptr<const SxsContext> own;
        const DepModule& m = Module(id);
        if (m.pe && m.pe->Info().isDll && m.pe->Info().manifestId == 2)
            own = SxsContext::ForPe(m.path, m.pe->Manifest(), true, m.pe->Info().machine);
        it = c.ownSxs.emplace(id, std::move(own)).first;   // cache misses too
    }
    return it->second ? it->second.get() : c.rootSxs.get();
}

void DepGraph::ValidateAndReport(int edge, Ctx& c)
{
    const DepEdge& e0 = m_edges[static_cast<size_t>(edge)];
    const int to = e0.to;
    const DepModule& t = Module(to);

    if (t.flags & ModuleFlag::NotFound) {
        if (t.flags & ModuleFlag::Mismatch) {
            AddModuleProblem(DepProblemKind::MachineMismatch, edge,
                             util::Format(L"%s is %s, expected %s", t.rejectedPath.c_str(),
                                          PeFile::MachineName(t.rejectedMachine), PeFile::MachineName(m_machine)));
        } else {
            std::wstring d;
            if (!t.apiSetHost.empty()) d = L"api set host " + t.apiSetHost + L" not found";
            else if (!t.parseError.empty()) d = t.parseError;
            else if (!t.rejectedPath.empty()) d = L"candidate " + t.rejectedPath + L" is not a PE file";
            AddModuleProblem(DepProblemKind::ModuleNotFound, edge, d);
        }
        return;
    }
    if (t.flags & ModuleFlag::ApiSetVirtual) return;   // benign by definition (no host / no schema)
    if (t.flags & ModuleFlag::ParseFailed) {
        AddModuleProblem(DepProblemKind::ParseFailed, edge, t.parseError);
        return;
    }
    if (t.flags & ModuleFlag::Mismatch) {
        AddModuleProblem(DepProblemKind::MachineMismatch, edge,
                         util::Format(L"%s is %s, expected %s", t.path.c_str(), PeFile::MachineName(t.machine),
                                      PeFile::MachineName(m_machine)));
        return;
    }
    if (!t.pe) return;
    AddIncompleteProblem(to, edge);
    if (!m_opt.validateSymbols) return;

    std::unique_ptr<depgraph::ExportIndex>& idx = m_exportIdx[static_cast<size_t>(to)];
    if (!idx) {
        idx.reset(new depgraph::ExportIndex());
        idx->Build(t.pe->Exports(), t.pe->OrdinalBase(), t.pe->NumberOfExportFunctions(), t.pe->ExportsComplete());
    }
    const std::vector<PeImportFunc>& funcs = Funcs(e0);
    DepEdge& e = m_edges[static_cast<size_t>(edge)];
    // A Forwarded edge is validated again after new symbols were appended (Funcs() is append-only, so the
    // indices of the previous run stay valid): problems only for indices that were not missing before.
    std::vector<DWORD> before;
    if (e.validated) before.swap(e.missing);
    depgraph::ValidateEdge(*idx, t.pe->Exports(), funcs, &e);

    const bool isDelay = e.kind == EdgeKind::Delay;
    const bool benign = depgraph::IsBenign(isDelay, Module(e.from).path);
    size_t b = 0;   // both lists are ascending
    for (DWORD k : e.missing) {
        while (b < before.size() && before[b] < k) ++b;
        if (b < before.size() && before[b] == k) continue;   // already counted
        if (e.missingReported >= kMaxSymbolProblemsPerEdge) continue;
        DepProblem p;
        p.kind = DepProblemKind::ExportNotFound;
        p.module = to;
        p.importer = e.from;
        p.edge = edge;
        p.name = e.importName;
        p.path = t.path;
        p.symbol = depgraph::SymbolText(funcs[k]);
        p.isDelayLoad = isDelay;
        p.benign = benign;
        ++e.missingReported;
        c.lastSymProblem[edge] = m_problems.size();
        m_problems.push_back(std::move(p));
    }
    // the last listed problem of the edge carries the count of the unlisted ones (recomputed on re-validation)
    if (e.missing.size() > e.missingReported) {
        auto it = c.lastSymProblem.find(edge);
        if (it != c.lastSymProblem.end())
            m_problems[it->second].detail = util::Format(L"%u more missing symbol(s) in this import not listed",
                                                         static_cast<unsigned>(e.missing.size() - e.missingReported));
    }
}

bool DepGraph::AddForwardedEdges(int edge, Ctx& c)
{
    // group the forwarded symbols of this edge by target dll
    std::map<std::wstring, std::pair<std::wstring, std::vector<PeImportFunc>>> groups;
    {
        const DepEdge& e = m_edges[static_cast<size_t>(edge)];
        for (const auto& f : e.forwards) {
            std::string dll;
            PeImportFunc fn;
            if (!depgraph::SplitForwarder(f.second, &dll, &fn)) continue;
            std::wstring wdll = util::AcpToWide(dll);
            auto& g = groups[util::ToLowerAscii(wdll)];
            if (g.first.empty()) g.first = wdll;
            g.second.push_back(fn);
        }
    }
    const int exporter = m_edges[static_cast<size_t>(edge)].to;
    for (auto& g : groups) {
        if (c.Cancelled()) return false;
        int fe;
        auto it = c.fwdEdges.find(std::make_pair(exporter, g.first));
        if (it == c.fwdEdges.end()) {
            const SxsContext* sxs = SxsFor(exporter, c);
            ResolveHow how = ResolveHow::NotFound;
            bool reused = false;
            int to = ResolveEdge(exporter, g.second.first, sxs, &how, &reused, Module(exporter).level + 1, c);
            DepEdge ne;
            ne.from = exporter;
            ne.to = to;
            ne.kind = EdgeKind::Forwarded;
            ne.importName = g.second.first;
            ne.how = how;
            ne.sameBaseReused = reused;
            fe = static_cast<int>(m_edges.size());
            m_edges.push_back(std::move(ne));
            m_modules[static_cast<size_t>(exporter)]->outEdges.push_back(fe);
            DepModule& tm = *m_modules[static_cast<size_t>(to)];
            tm.inEdges.push_back(fe);
            if (tm.parentEdge < 0) tm.parentEdge = fe;
            if (reused) tm.flags |= ModuleFlag::SameBaseReused;
            c.fwdEdges.emplace(std::make_pair(exporter, g.first), fe);
        } else {
            fe = it->second;
        }
        // append the symbols not yet on the edge (append-only), then validate the whole edge once more;
        // ValidateAndReport only reports indices that were not missing before
        DepEdge& e = m_edges[static_cast<size_t>(fe)];
        const size_t before = e.fwdFuncs.size();
        for (const PeImportFunc& f : g.second.second) {
            bool dup = false;
            for (const PeImportFunc& x : e.fwdFuncs)
                if (x.byOrdinal == f.byOrdinal && x.ordinal == f.ordinal && x.name == f.name) { dup = true; break; }
            if (!dup) e.fwdFuncs.push_back(f);
        }
        if (before == 0 || e.fwdFuncs.size() > before) ValidateAndReport(fe, c);
    }
    return true;
}

bool DepGraph::ExpandModule(int id, int level, Ctx& c)
{
    DepModule& m = *m_modules[static_cast<size_t>(id)];
    if (!m.pe) {
        m.flags |= ModuleFlag::Expanded;
        return true;
    }
    const SxsContext* sxs = SxsFor(id, c);

    const std::vector<PeImportModule>& imps = m.pe->Imports();
    for (size_t i = 0; i < imps.size(); ++i) {
        if (c.Cancelled()) return false;   // partial outEdges, no Expanded (see DepGraph.h)
        const PeImportModule& imp = imps[i];
        if (imp.dllName.empty()) continue;   // unreadable name (corrupt import descriptor)
        const std::wstring name = util::AcpToWide(imp.dllName);

        ResolveHow how = ResolveHow::NotFound;
        bool reused = false;
        const int to = ResolveEdge(id, name, sxs, &how, &reused, level + 1, c);

        DepEdge e;
        e.from = id;
        e.to = to;
        e.kind = imp.delayLoad ? EdgeKind::Delay : EdgeKind::Static;
        e.importIndex = static_cast<int>(i);
        e.importName = name;
        e.how = how;
        e.sameBaseReused = reused;
        e.importIncomplete = imp.incomplete;
        const int eid = static_cast<int>(m_edges.size());
        m_edges.push_back(std::move(e));
        m.outEdges.push_back(eid);
        DepModule& t = *m_modules[static_cast<size_t>(to)];
        t.inEdges.push_back(eid);
        if (t.parentEdge < 0 && to != 0) t.parentEdge = eid;
        if (reused) t.flags |= ModuleFlag::SameBaseReused;

        ValidateAndReport(eid, c);
        if (m_opt.resolveForwarders && !m_edges[static_cast<size_t>(eid)].forwards.empty() && !AddForwardedEdges(eid, c))
            return false;

        // descend?
        const bool viaDelay = imp.delayLoad;
        if (m_opt.behaviour == TreeBuildBehaviour::RecursiveOnlyOnDirectImports && viaDelay) continue;
        if (c.maxDepth >= 0 && level + 1 >= c.maxDepth) continue;
        const DepModule& tt = *m_modules[static_cast<size_t>(to)];
        if (!tt.pe || (tt.flags & (ModuleFlag::Mismatch | ModuleFlag::ParseFailed))) continue;
        if (c.queued.size() < m_modules.size()) c.queued.resize(m_modules.size(), 0);
        if (c.queued[static_cast<size_t>(to)]) continue;
        c.queued[static_cast<size_t>(to)] = 1;
        m_edges[static_cast<size_t>(eid)].treeChild = true;   // cleared again if 'to' is never expanded
        c.queue.push_back(Pending{ to, level + 1 });
    }
    m_modules[static_cast<size_t>(id)]->flags |= ModuleFlag::Expanded;
    return true;
}

bool DepGraph::Build(const std::wstring& rootPath, const BuildOptions& opt, const volatile LONG* cancel,
                     DepProgressFn progress, void* progressCtx)
{
    const ULONGLONG t0 = GetTickCount64();
    m_opt = opt;
    m_resolver.reset();
    m_modules.clear();
    m_edges.clear();
    m_problems.clear();
    m_exportIdx.clear();
    m_byKey.clear();
    m_byBase.clear();
    m_problemKey.clear();
    m_machine = 0;
    m_is64 = false;
    m_cancelled = false;
    m_rootError.clear();
    m_elapsedMs = 0;

    Ctx c;
    c.cancel = cancel;
    c.progress = progress;
    c.progressCtx = progressCtx;
    c.maxDepth = opt.maxDepth < 0 ? -1 : opt.maxDepth;
    if (opt.behaviour == TreeBuildBehaviour::ChildOnly && (c.maxDepth < 0 || c.maxDepth > 1)) c.maxDepth = 1;

    std::wstring root = util::FullPath(rootPath);
    if (root.empty()) root = rootPath;

    std::unique_ptr<DepModule> rm(new DepModule());
    rm->id = 0;
    rm->key = util::NormalizeKey(root);
    rm->path = root;
    rm->name = util::BaseName(root);
    rm->flags = ModuleFlag::Root;
    rm->how = ResolveHow::Absolute;
    rm->level = 0;
    if (util::IsUnderWindowsDir(root)) rm->flags |= ModuleFlag::System;
    std::unique_ptr<PeFile> pe(new PeFile());
    std::wstring err;
    const bool loaded = pe->Load(root, &err);
    m_byKey.emplace(rm->key, 0);
    m_modules.push_back(std::move(rm));
    m_exportIdx.emplace_back();
    DepModule& r = *m_modules[0];
    if (!loaded) {
        r.flags |= ModuleFlag::ParseFailed;
        r.parseError = err.empty() ? pe->LastError() : err;
        m_rootError = r.parseError;
        DepProblem p;
        p.kind = DepProblemKind::ParseFailed;
        p.module = 0;
        p.name = r.name;
        p.path = root;
        p.detail = r.parseError;
        m_problems.push_back(std::move(p));
        m_elapsedMs = static_cast<DWORD>(GetTickCount64() - t0);
        return false;
    }
    m_machine = pe->Info().machine;
    // target bitness exactly as the Resolver derives it (Resolver::CheckCandidate: is64 != IsTarget64(machine)),
    // so that DepGraph and Resolver agree on every candidate
    m_is64 = IsTarget64(m_machine);
    r.machine = m_machine;
    if (pe->HasErrors()) r.flags |= ModuleFlag::ParseWarnings;
    if (pe->Info().isDotNet) r.flags |= ModuleFlag::DotNet;
    const PeInfo& info = pe->Info();
    const std::string manifest = info.manifestId == (info.isDll ? 2u : 1u) ? pe->Manifest() : std::string();
    r.pe = std::move(pe);
    c.parsed = 1;
    AddIncompleteProblem(0, -1);   // corrupt but loadable root: PARSE_INCOMPLETE, Build goes on

    SearchConfig cfg = opt.search;
    if (cfg.appDir.empty()) cfg.appDir = util::DirName(root);
    m_resolver.reset(new ::Resolver(cfg, m_machine));
    c.rootSxs = SxsContext::ForPe(root, manifest, r.pe->Info().isDll, m_machine);
    m_byBase.emplace(util::ToLowerAscii(util::BaseName(root)), 0);

    c.queued.assign(1, 1);
    c.queue.push_back(Pending{ 0, 0 });
    if (c.maxDepth == 0) c.queue.clear();   // depth 0 = root only
    bool interrupted = false;
    while (!c.queue.empty()) {
        if (c.Cancelled()) { interrupted = true; break; }
        Pending p = c.queue.front();
        c.queue.pop_front();
        if (!ExpandModule(p.module, p.level, c)) { interrupted = true; break; }
        c.Progress(static_cast<DWORD>(m_modules.size()), m_modules[static_cast<size_t>(p.module)]->path, false);
    }
    // a cancel that arrives after the queue drained does not make the (complete) graph "cancelled"
    m_cancelled = interrupted;
    if (m_cancelled) {
        // treeChild promises an expanded subtree: drop it on edges to modules that were never fully walked
        for (DepEdge& e : m_edges)
            if (e.treeChild && !(m_modules[static_cast<size_t>(e.to)]->flags & ModuleFlag::Expanded))
                e.treeChild = false;
    }
    m_exportIdx.clear();          // build-time only; the finished graph has no lazy state
    m_exportIdx.shrink_to_fit();
    c.ownSxs.clear();             // activation contexts are released before Build returns
    c.rootSxs.reset();
    c.Progress(static_cast<DWORD>(m_modules.size()), root, true);
    m_elapsedMs = static_cast<DWORD>(GetTickCount64() - t0);
    return !m_cancelled;
}
