// Report.cpp - see Report.h.
#include "core/Report.h"
#include "util/Path.h"
#include "util/Str.h"
#include <string>
#include <vector>

namespace report {
namespace {

// ---------------------------------------------------------------------------------------------- helpers

bool Is64(WORD m) { return m == 0x8664 || m == 0xAA64 || m == 0x0200; }   // AMD64, ARM64, IA64

bool EdgeFound(const DepGraph& g, const DepEdge& e)
{
    const DepModule& t = g.Module(e.to);
    return !t.path.empty() && !(t.flags & (ModuleFlag::NotFound | ModuleFlag::ApiSetVirtual | ModuleFlag::Mismatch));
}

bool AnyMissingIn(const DepGraph& g, const DepModule& m)
{
    for (int ei : m.inEdges) {
        const DepEdge& e = g.Edges()[static_cast<size_t>(ei)];
        if (!e.missing.empty()) return true;
    }
    return false;
}

size_t MissingTotalIn(const DepGraph& g, const DepModule& m)
{
    size_t n = 0;
    for (int ei : m.inEdges) n += g.Edges()[static_cast<size_t>(ei)].missing.size();
    return n;
}

// Status of the edge's target as seen through that one edge (a symbol problem of this importer counts).
const wchar_t* EdgeStatus(const DepGraph& g, const DepEdge& e)
{
    const DepModule& t = g.Module(e.to);
    if (t.flags & ModuleFlag::Mismatch) return L"MISMATCH";
    if (t.flags & ModuleFlag::ParseFailed) return L"PARSE-FAILED";
    if (t.flags & ModuleFlag::NotFound) return L"MISSING";
    if (t.flags & ModuleFlag::ApiSetVirtual) return L"API-SET";
    if (!e.missing.empty() || (t.flags & ModuleFlag::ParseWarnings)) return L"WARN";
    return L"OK";
}

std::wstring MachineText(WORD m)
{
    if (m == 0) return std::wstring();
    return PeFile::MachineName(m);
}

// machineType of the JSON report: the same strings as the predecessor tool's PEParser::GetMachineType (x86 / x64 with the
// bit width, "ARM", "ARM64", otherwise "Unknown (<decimal machine value>)"). ARMNT (the Windows ARM machine) is
// reported as "ARM" as well. "" = not found / no machine.
std::wstring JsonMachineText(WORD m)
{
    switch (m) {
    case 0:                        return std::wstring();
    case IMAGE_FILE_MACHINE_I386:  return L"x86 (32-bit)";
    case IMAGE_FILE_MACHINE_AMD64: return L"x64 (64-bit)";
    case IMAGE_FILE_MACHINE_ARM:
    case IMAGE_FILE_MACHINE_ARMNT: return L"ARM";
    case 0xAA64:                   return L"ARM64";
    default:                       return util::Format(L"Unknown (%u)", static_cast<unsigned>(m));
    }
}

std::wstring SymbolList(const DepGraph& g, const DepEdge& e, size_t maxShown)
{
    std::wstring s;
    const std::vector<PeImportFunc>& funcs = g.Funcs(e);
    size_t shown = 0;
    for (DWORD idx : e.missing) {
        if (idx >= funcs.size()) continue;
        if (shown >= maxShown) {
            s += util::Format(L", +%u more", static_cast<unsigned>(e.missing.size() - shown));
            break;
        }
        if (shown) s += L", ";
        s += util::AcpToWide(depgraph::SymbolText(funcs[idx]));
        ++shown;
    }
    return s;
}

// Next Static / Delay out-edge of a module (Forwarded edges are not part of the tree), or nullptr.
const DepEdge* NextTreeEdge(const DepGraph& g, int mod, size_t* next)
{
    const std::vector<int>& oe = g.Module(mod).outEdges;
    while (*next < oe.size()) {
        const DepEdge& e = g.Edges()[static_cast<size_t>(oe[(*next)++])];
        if (e.kind != EdgeKind::Forwarded) return &e;
    }
    return nullptr;
}

bool IsRepeated(const DepGraph& g, const DepEdge& e)
{
    // Includes an edge that points back to the root (a cycle): the root is Expanded as well.
    return !e.treeChild && (g.Module(e.to).flags & ModuleFlag::Expanded) != 0;
}

std::wstring ModuleError(const DepModule& t)
{
    if (t.flags & ModuleFlag::Mismatch) {
        std::wstring s = L"machine mismatch";
        if (!t.rejectedPath.empty()) s += L": " + t.rejectedPath;
        return s;
    }
    if (t.flags & ModuleFlag::ParseFailed) return L"parse failed: " + t.parseError;
    if (t.flags & ModuleFlag::NotFound) return L"not found";
    if (t.flags & ModuleFlag::ApiSetVirtual) return L"api set without host";
    if (t.flags & ModuleFlag::ParseWarnings) return L"partial tables";
    return std::wstring();
}

// ------------------------------------------------------------------------------------------------- JSON

void JsonStr(std::wstring* out, const std::wstring& s)
{
    out->push_back(L'"');
    for (wchar_t ch : s) {
        switch (ch) {
        case L'"':  out->append(L"\\\""); break;
        case L'\\': out->append(L"\\\\"); break;
        case L'\n': out->append(L"\\n"); break;
        case L'\r': out->append(L"\\r"); break;
        case L'\t': out->append(L"\\t"); break;
        default:
            if (ch < 0x20) out->append(util::Format(L"\\u%04x", static_cast<unsigned>(ch)));
            else out->push_back(ch);
        }
    }
    out->push_back(L'"');
}

void Ind(std::wstring* out, int level) { out->append(static_cast<size_t>(level) * 2, L' '); }

// Writes a node up to (and including) the "dependencies": [ opener. e == nullptr: the root.
void JsonNodeHead(std::wstring* out, const DepGraph& g, const DepEdge* e, int indent)
{
    const DepModule& m = e ? g.Module(e->to) : g.Root();
    const bool found = e ? EdgeFound(g, *e) : (m.flags & ModuleFlag::ParseFailed) == 0;
    const std::wstring machine = found ? JsonMachineText(m.machine) : std::wstring();
    const std::wstring error = ModuleError(m);
    Ind(out, indent); out->append(L"{\n");
    Ind(out, indent + 1); out->append(L"\"name\": "); JsonStr(out, e ? e->importName : m.name); out->append(L",\n");
    Ind(out, indent + 1); out->append(util::Format(L"\"id\": %d,\n", m.id));
    Ind(out, indent + 1); out->append(L"\"path\": "); JsonStr(out, found ? m.path : std::wstring()); out->append(L",\n");
    Ind(out, indent + 1); out->append(found ? L"\"found\": true,\n" : L"\"found\": false,\n");
    Ind(out, indent + 1); out->append((found && Is64(m.machine)) ? L"\"is64Bit\": true,\n" : L"\"is64Bit\": false,\n");
    Ind(out, indent + 1); out->append(L"\"machineType\": "); JsonStr(out, machine); out->append(L",\n");
    Ind(out, indent + 1); out->append((e && e->kind == EdgeKind::Delay) ? L"\"isDelayLoad\": true,\n" : L"\"isDelayLoad\": false,\n");
    if (!error.empty()) {
        Ind(out, indent + 1); out->append(L"\"error\": "); JsonStr(out, error); out->append(L",\n");
    }
    Ind(out, indent + 1); out->append(L"\"resolvedBy\": ");
    JsonStr(out, ResolveHowName(e ? (found ? e->how : m.how) : m.how)); out->append(L",\n");
    if (e && IsRepeated(g, *e)) { Ind(out, indent + 1); out->append(L"\"repeated\": true,\n"); }
    if (!e && g.Cancelled()) { Ind(out, indent + 1); out->append(L"\"incomplete\": true,\n"); }
    Ind(out, indent + 1); out->append(L"\"missingFunctions\": [");
    if (e) {
        const std::vector<PeImportFunc>& funcs = g.Funcs(*e);
        bool first = true;
        for (DWORD idx : e->missing) {
            if (idx >= funcs.size()) continue;
            if (!first) out->append(L", ");
            first = false;
            JsonStr(out, util::AcpToWide(depgraph::SymbolText(funcs[idx])));
        }
    }
    out->append(L"],\n");
    Ind(out, indent + 1); out->append(L"\"dependencies\": [");
}

std::wstring BuildJson(const DepGraph& g)
{
    std::wstring out;
    out.reserve(1 << 16);
    struct Frame { int mod; int indent; bool any; size_t next; };
    JsonNodeHead(&out, g, nullptr, 0);
    std::vector<Frame> stack;
    stack.push_back(Frame{ 0, 0, false, 0 });
    while (!stack.empty()) {
        Frame& f = stack.back();
        const DepEdge* e = NextTreeEdge(g, f.mod, &f.next);
        if (!e) {
            if (f.any) { out.push_back(L'\n'); Ind(&out, f.indent + 1); }
            out.append(L"]\n");
            Ind(&out, f.indent);
            out.push_back(L'}');
            stack.pop_back();
            continue;
        }
        out.append(f.any ? L",\n" : L"\n");
        f.any = true;
        const int childIndent = f.indent + 2;
        JsonNodeHead(&out, g, e, childIndent);
        if (e->treeChild) {
            stack.push_back(Frame{ e->to, childIndent, false, 0 });   // invalidates f
        } else {
            out.append(L"]\n");
            Ind(&out, childIndent);
            out.push_back(L'}');
        }
    }
    out.push_back(L'\n');
    return out;
}

// -------------------------------------------------------------------------------------------------- CSV

// RFC 4180 quoting plus protection against CSV / formula injection (names come from untrusted PE files): a value that
// starts with = + - @ TAB or CR gets a leading apostrophe so that Excel shows it as text instead of evaluating it.
void CsvFieldAppend(std::wstring* out, const std::wstring& value)
{
    std::wstring s;
    if (!value.empty() && (value[0] == L'=' || value[0] == L'+' || value[0] == L'-' || value[0] == L'@' ||
                           value[0] == L'\t' || value[0] == L'\r')) {
        s.reserve(value.size() + 1);
        s.push_back(L'\'');
        s += value;
    } else {
        s = value;
    }
    bool quote = false;
    for (wchar_t c : s) if (c == L',' || c == L'"' || c == L'\r' || c == L'\n') { quote = true; break; }
    if (!quote) { out->append(s); return; }
    out->push_back(L'"');
    for (wchar_t c : s) { if (c == L'"') out->push_back(L'"'); out->push_back(c); }
    out->push_back(L'"');
}

std::wstring FlagWords(DWORD f)
{
    static const struct { DWORD bit; const wchar_t* name; } kBits[] = {
        { ModuleFlag::Root, L"Root" }, { ModuleFlag::NotFound, L"NotFound" }, { ModuleFlag::Mismatch, L"Mismatch" },
        { ModuleFlag::ParseFailed, L"ParseFailed" }, { ModuleFlag::ApiSet, L"ApiSet" }, { ModuleFlag::KnownDll, L"KnownDll" },
        { ModuleFlag::Sxs, L"Sxs" }, { ModuleFlag::System, L"System" }, { ModuleFlag::SameBaseReused, L"SameBaseReused" },
        { ModuleFlag::ApiSetVirtual, L"ApiSetVirtual" }, { ModuleFlag::ParseWarnings, L"ParseWarnings" },
        { ModuleFlag::Expanded, L"Expanded" }, { ModuleFlag::DotNet, L"DotNet" },
    };
    std::wstring s;
    for (const auto& b : kBits) {
        if (!(f & b.bit)) continue;
        if (!s.empty()) s.push_back(L';');
        s += b.name;
    }
    return s;
}

std::wstring BuildCsv(const DepGraph& g)
{
    std::wstring out = L"Id,Name,Path,Status,Machine,Level,ResolvedBy,Flags,ImportedBy,Imports,MissingSymbols,Problems\r\n";
    std::vector<DWORD> problems(g.ModuleCount(), 0);
    for (const DepProblem& p : g.Problems())
        if (p.module >= 0 && static_cast<size_t>(p.module) < problems.size()) ++problems[static_cast<size_t>(p.module)];
    for (size_t i = 0; i < g.ModuleCount(); ++i) {
        const DepModule& m = g.Module(static_cast<int>(i));
        size_t imports = 0;
        for (int ei : m.outEdges)
            if (g.Edges()[static_cast<size_t>(ei)].kind != EdgeKind::Forwarded) ++imports;
        out.append(util::Format(L"%d,", m.id));
        CsvFieldAppend(&out, m.name); out.push_back(L',');
        CsvFieldAppend(&out, m.path); out.push_back(L',');
        out.append(ModuleStatus(g, m)); out.push_back(L',');
        CsvFieldAppend(&out, MachineText(m.machine));
        out.append(util::Format(L",%d,", m.level));
        out.append(ResolveHowName(m.how)); out.push_back(L',');
        out.append(FlagWords(m.flags));
        out.append(util::Format(L",%u,%u,%u,%u\r\n", static_cast<unsigned>(m.inEdges.size()), static_cast<unsigned>(imports),
                                static_cast<unsigned>(MissingTotalIn(g, m)), static_cast<unsigned>(problems[i])));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------- text

std::wstring BuildText(const DepGraph& g)
{
    const DepModule& root = g.Root();
    DWORD benign = 0;
    for (const DepProblem& p : g.Problems()) if (p.benign) ++benign;
    std::wstring out;
    out.reserve(1 << 16);
    out.append(L"Dependencies report\r\n");
    out.append(L"File:     " + root.path + L"\r\n");
    out.append(L"Machine:  " + MachineText(g.Machine()) + L"\r\n");
    out.append(util::Format(L"Modules:  %u   Edges: %u   Problems: %u (%u benign)   Analysis time: %u ms\r\n",
                            static_cast<unsigned>(g.ModuleCount()), static_cast<unsigned>(g.Edges().size()),
                            static_cast<unsigned>(g.Problems().size()), static_cast<unsigned>(benign),
                            static_cast<unsigned>(g.ElapsedMs())));
    const int depth = g.Options().maxDepth;
    out.append(depth < 0 ? L"Depth:    unlimited\r\n" : util::Format(L"Depth:    %d\r\n", depth).c_str());
    out.append(g.Cancelled() ? L"Analysis: INCOMPLETE (cancelled, partial graph)\r\n" : L"Analysis: complete\r\n");
    out.append(L"\r\nLegend: [OK] found, [WARN] imported symbols missing / partial tables, [MISSING] not found,\r\n"
               L"        [MISMATCH] wrong machine, [PARSE-FAILED] not a readable PE, [API-SET] API set without host.\r\n"
               L"        \"(repeated, see above)\" = the module's own imports are listed under its first occurrence.\r\n\r\n");

    out.append(util::Format(L"%s  [%s]  %s", root.name.c_str(), ModuleStatus(g, root), root.path.c_str()));
    if (root.machine) out.append(L"  (" + MachineText(root.machine) + L")");
    out.append(L"\r\n");

    struct Frame { int mod; size_t next; };
    std::vector<Frame> stack;
    stack.push_back(Frame{ 0, 0 });
    while (!stack.empty()) {
        Frame& f = stack.back();
        const DepEdge* e = NextTreeEdge(g, f.mod, &f.next);
        if (!e) { stack.pop_back(); continue; }
        const DepModule& t = g.Module(e->to);
        out.append(stack.size() * 2, L' ');
        out.append(util::Format(L"%s  [%s]", e->importName.c_str(), EdgeStatus(g, *e)));
        if (EdgeFound(g, *e)) {
            out.append(L"  " + t.path);
            if (t.machine) out.append(L"  (" + MachineText(t.machine) + L")");
        } else if (!t.rejectedPath.empty()) {
            out.append(L"  rejected: " + t.rejectedPath);
        } else if (t.flags & ModuleFlag::ParseFailed) {
            out.append(L"  " + t.path + L"  " + t.parseError);
        }
        if (e->kind == EdgeKind::Delay) out.append(L"  (delay-load)");
        if (IsRepeated(g, *e)) out.append(L"  (repeated, see above)");
        if (e->sameBaseReused) out.append(L"  (reused by base name)");
        if (!e->missing.empty()) out.append(L"  missing: " + SymbolList(g, *e, 8));
        if (e->unknownCount) out.append(util::Format(L"  (%u unverifiable)", static_cast<unsigned>(e->unknownCount)));
        out.append(L"\r\n");
        if (e->treeChild) stack.push_back(Frame{ e->to, 0 });   // invalidates f
    }

    out.append(L"\r\nProblems\r\n--------\r\n");
    if (g.Problems().empty()) out.append(L"(none)\r\n");
    for (const DepProblem& p : g.Problems()) out.append(ProblemLine(g, p) + L"\r\n");
    return out;
}

// Replaces lone surrogates by U+FFFD so that the UTF-8 conversion cannot fail.
std::wstring Sanitize(const std::wstring& s)
{
    bool bad = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const wchar_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) { ++i; continue; }
            bad = true; break;
        }
        if (c >= 0xDC00 && c <= 0xDFFF) { bad = true; break; }
    }
    if (!bad) return s;
    std::wstring r = s;
    for (size_t i = 0; i < r.size(); ++i) {
        const wchar_t c = r[i];
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1 < r.size() && r[i + 1] >= 0xDC00 && r[i + 1] <= 0xDFFF) { ++i; continue; }
            r[i] = 0xFFFD;
        } else if (c >= 0xDC00 && c <= 0xDFFF) {
            r[i] = 0xFFFD;
        }
    }
    return r;
}

}  // namespace

// ---------------------------------------------------------------------------------------------- public

const wchar_t* FormatName(Format f)
{
    switch (f) { case Format::Json: return L"JSON"; case Format::Csv: return L"CSV"; default: return L"Text"; }
}

const wchar_t* FormatExt(Format f)
{
    switch (f) { case Format::Json: return L"json"; case Format::Csv: return L"csv"; default: return L"txt"; }
}

std::wstring JsonString(const std::wstring& s)
{
    std::wstring o;
    JsonStr(&o, s);
    return o;
}

std::wstring CsvField(const std::wstring& s)
{
    std::wstring o;
    CsvFieldAppend(&o, s);
    return o;
}

const wchar_t* ModuleStatus(const DepGraph& g, const DepModule& m)
{
    if (m.flags & ModuleFlag::Mismatch) return L"MISMATCH";
    if (m.flags & ModuleFlag::ParseFailed) return L"PARSE-FAILED";
    if (m.flags & ModuleFlag::NotFound) return L"MISSING";
    if (m.flags & ModuleFlag::ApiSetVirtual) return L"API-SET";
    if ((m.flags & ModuleFlag::ParseWarnings) || AnyMissingIn(g, m)) return L"WARN";
    return L"OK";
}

std::wstring ProblemLine(const DepGraph& g, const DepProblem& p)
{
    std::wstring s = util::Format(L"%-17s %s", DepProblemKindName(p.kind), p.name.c_str());
    if (!p.symbol.empty()) s += L"!" + util::AcpToWide(p.symbol);
    if (p.importer >= 0) {
        const DepModule& imp = g.Module(p.importer);
        s += L"  <- " + (imp.path.empty() ? imp.name : util::BaseName(imp.path));
    }
    if (p.isDelayLoad) s += L"  [delay-load]";
    if (p.benign) s += L"  [benign]";
    if (p.occurrences > 1) s += util::Format(L"  x%u", static_cast<unsigned>(p.occurrences));
    if (!p.detail.empty()) s += L"  : " + p.detail;
    else if (!p.path.empty()) s += L"  : " + p.path;
    return s;
}

std::wstring Build(Format f, const DepGraph& g)
{
    switch (f) {
    case Format::Json: return BuildJson(g);
    case Format::Csv:  return BuildCsv(g);
    default:           return BuildText(g);
    }
}

std::string Encode(const std::wstring& text)
{
    std::string out("\xEF\xBB\xBF", 3);
    out += util::WideToUtf8(Sanitize(text));
    return out;
}

bool WriteBytes(const std::wstring& path, const std::string& bytes, DWORD* err)
{
    // Write a temporary file next to the target and replace the target with it: a failure half way (disk full,
    // network drive gone) leaves the previous report untouched.
    // The name is unique per process / call and created with CREATE_NEW (review T14 P1): a user file that happens
    // to carry the old fixed ".dw32tmp" name is never overwritten or deleted. Both names go through
    // ToFileApiPath, so a target of 240..259 characters (tmp name beyond 1024) works as well.
    static volatile LONG s_seq = 0;
    const std::wstring tmpPlain = util::Format(L"%s.dw32%lu_%ld.tmp", path.c_str(), GetCurrentProcessId(),
                                               static_cast<long>(InterlockedIncrement(&s_seq)));
    const std::wstring tmp = util::ToFileApiPath(tmpPlain);
    const std::wstring dest = util::ToFileApiPath(path);
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = GetLastError();
        return false;
    }
    bool ok = true;
    DWORD e = 0;
    size_t done = 0;
    while (done < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(bytes.size() - done > (1u << 20) ? (1u << 20) : bytes.size() - done);
        DWORD wrote = 0;
        if (!WriteFile(h, bytes.data() + done, chunk, &wrote, nullptr) || wrote == 0) { e = GetLastError(); ok = false; break; }
        done += wrote;
    }
    if (ok && !FlushFileBuffers(h)) { e = GetLastError(); ok = false; }
    if (!CloseHandle(h) && ok) { e = GetLastError(); ok = false; }
    if (ok && !MoveFileExW(tmp.c_str(), dest.c_str(),MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        e = GetLastError();
        ok = false;
    }
    if (!ok) {
        if (e == 0) e = ERROR_WRITE_FAULT;
        DeleteFileW(tmp.c_str());
    }
    if (err) *err = ok ? 0 : e;
    return ok;
}

bool WriteReport(const std::wstring& path, Format f, const DepGraph& g, DWORD* err)
{
    return WriteBytes(path, Encode(Build(f, g)), err);
}

}  // namespace report
