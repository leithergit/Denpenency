// ApiSet.cpp - API Set schema parsing and resolution (T4). See ApiSet.h for the rules.
#include "core/ApiSet.h"
#include "util/FileMap.h"
#include "util/Str.h"
#include "util/Wow64.h"
#include <winternl.h>
#include <cstdint>
#include <cstring>
#include <new>

namespace {

// ---------------------------------------------------------------------------------------------------
// On-disk / in-memory layouts (all fields ULONG, offsets relative to the start of the schema).
//
// v2 (Win7) / v3 (Win8):
//   header  { Version, Count }                                          8 bytes, entries follow
//   entry   { NameOffset, NameLength, DataOffset }                      12 bytes
//   values  { Count } + value[Count]
//   value   { NameOffset, NameLength, ValueOffset, ValueLength }        16 bytes (ULONG lengths)
//   v3 is UNVERIFIED: no Win8 apisetschema.dll sample was available, it is parsed with the v2 layout
//   on the assumption that only the version number changed. A wrong guess makes the load fail with
//   an error (every field is bounds checked), it never yields silently misread data.
// v4 (Win8.1):
//   header  { Version, Size, Flags, Count }                             16 bytes, entries follow
//   entry   { Flags, NameOffset, NameLength, AliasOffset, AliasLength, DataOffset }   24 bytes
//   values  { Flags, Count } + value[Count]
//   value   { Flags, NameOffset, NameLength, ValueOffset, ValueLength } 20 bytes
// v6 (Win10+):
//   header  { Version, Size, Flags, Count, EntryOffset, HashOffset, HashFactor }      28 bytes
//   entry   { Flags, NameOffset, NameLength, HashedLength, ValueOffset, ValueCount }  24 bytes
//   value   { Flags, NameOffset, NameLength, ValueOffset, ValueLength } 20 bytes
// ---------------------------------------------------------------------------------------------------

// Real schemas (Win7 .. Win11): <= ~1000 contracts (largest known: a few thousand), < 2000 values,
// .apiset section ~100-200 KB, ~0.6 MB of charged string cost (see StrCost). Every limit below leaves
// >= 16x headroom over that and together they bound the parsed result to ~32 MB (x64 Release; less on
// Win32), whatever the input. selftest-apiset builds a schema that sits exactly on every limit at once
// and checks peak commit growth < 64 MB.
constexpr size_t kMaxSchemaSize  = 16u * 1024u * 1024u;   // sanity cap for the copied schema
constexpr DWORD  kMaxEntries     = 65536;
constexpr DWORD  kMaxValues      = 4096;                  // per contract
constexpr DWORD  kMaxStringBytes = 0xFFFE;                // UNICODE_STRING limit
// Whole-schema budgets. Entries/value arrays may legally overlap in memory, so per-item limits alone
// let a small forged schema expand into gigabytes. A value record takes >= 16 bytes, so non-overlapping
// data never has more than size / 16 values.
//   fixed part (bounded by the counts), x64:  entries 65536 * (sizeof(ApiSetEntry) 104 + values vector
//     block + index node + buckets) ~ 15 MB, values 131072 * sizeof(ApiSetValue) 64 = 8 MB;
//   heap strings (bounded by the string budget): <= kMaxTotalStringBytes (StrCost >= real heap usage).
constexpr size_t kMaxTotalValues      = 131072;
constexpr size_t kMaxTotalStringBytes = 8u * 1024u * 1024u;
// Charged heap cost of one std::wstring copy of 'bytes' UTF-16 bytes. MSVC keeps <= 7 chars inline
// (small string buffer, already part of the fixed per-entry/per-value cost); longer strings allocate
// capacity (len | 7) + 1 chars: <= len + 16 bytes, plus the heap block header and granularity (<= 32).
constexpr size_t kSsoMaxBytes  = 7 * sizeof(wchar_t);
constexpr size_t kStrHeapExtra = 48;
constexpr size_t StrCost(size_t bytes) { return bytes <= kSsoMaxBytes ? 0 : bytes + kStrHeapExtra; }
// An entry name is held three times after BuildIndex(): rawName, display name (v2-v4: "api-" + raw,
// 8 bytes longer) and the lowercase index key (<= the name).
constexpr size_t EntryNameCost(size_t bytes) { return 2 * StrCost(bytes) + StrCost(bytes + 8); }

// Running allocation budget of one parse (values and charged string cost).
struct ParseBudget {
    size_t values;
    size_t strBytes = kMaxTotalStringBytes;
    const wchar_t* exhausted = nullptr;   // set when a budget check failed (error text)

    explicit ParseBudget(size_t schemaSize)
        : values(schemaSize / 16 < kMaxTotalValues ? schemaSize / 16 : kMaxTotalValues) {}

    bool TakeValues(DWORD n)
    {
        if (n > values) { exhausted = L"schema value budget exceeded (overlapping value arrays?)"; return false; }
        values -= n;
        return true;
    }
    bool TakeStr(size_t cost)
    {
        if (cost > strBytes) { exhausted = L"schema string budget exceeded (overlapping strings?)"; return false; }
        strBytes -= cost;
        return true;
    }
};

// Bounds-checked little-endian ULONG read (overflow safe).
bool RdU32(const BYTE* p, size_t size, uint64_t off, DWORD* out)
{
    if (off > size || size - off < sizeof(DWORD)) return false;
    memcpy(out, p + static_cast<size_t>(off), sizeof(DWORD));
    return true;
}

// Error text of a failed parse step: the budget message wins when a budget was exhausted.
const wchar_t* Why(const ParseBudget& b, const wchar_t* why) { return b.exhausted ? b.exhausted : why; }

// Bounds-checked UTF-16 string read, charged against the parse budget. len is in bytes and must be
// even and <= 0xFFFE (a larger value is corruption, never masked); len == 0 -> empty string.
// entryName: the string is a contract name (charged for all copies BuildIndex() makes of it).
bool RdStr(const BYTE* p, size_t size, DWORD off, DWORD len, std::wstring* out, ParseBudget& b,
           bool entryName = false)
{
    out->clear();
    if (len == 0) return true;
    if ((len & 1) != 0 || len > kMaxStringBytes) return false;
    if (off > size || size - off < len) return false;
    if (!b.TakeStr(entryName ? EntryNameCost(len) : StrCost(len))) return false;
    out->resize(len / sizeof(wchar_t));
    memcpy(&(*out)[0], p + off, len);
    return true;
}

bool HasApiPrefix(std::wstring_view s) { return util::StartsWithNoCase(s, L"api-"); }
bool HasExtPrefix(std::wstring_view s) { return util::StartsWithNoCase(s, L"ext-"); }

std::wstring_view StripDll(std::wstring_view s)
{
    if (util::EndsWithNoCase(s, L".dll")) s.remove_suffix(4);
    return s;
}

std::wstring_view BaseNameOf(std::wstring_view s)
{
    size_t p = s.find_last_of(L"\\/");
    if (p != std::wstring_view::npos) s.remove_prefix(p + 1);
    return s;
}

// v6 entry: hashed length = chars before the last '-' (used only when the schema gives 0).
size_t HashedLenFallback(const std::wstring& name)
{
    size_t p = name.rfind(L'-');
    return p == std::wstring::npos ? name.size() : p;
}

INIT_ONCE     g_procOnce = INIT_ONCE_STATIC_INIT;
ApiSetSchema* g_procSchema = nullptr;

BOOL CALLBACK InitProcessSchema(PINIT_ONCE, PVOID, PVOID*)
{
    // Intentionally never freed: lives for the whole process, avoids static destruction order issues.
    g_procSchema = new (std::nothrow) ApiSetSchema();
    // No C++ exception may cross this system callback frame (LoadFromProcess handles bad_alloc itself;
    // this is the belt for anything else).
    try { if (g_procSchema) g_procSchema->LoadFromProcess(); } catch (...) {}
    return TRUE;
}

ApiSetSchema g_emptySchema;   // returned when even the allocation failed

} // namespace

// ---------------------------------------------------------------------------------------------------

void ApiSetSchema::Reset()
{
    m_version = 0;
    std::vector<ApiSetEntry>().swap(m_entries);   // also release the capacity (a failed load keeps none)
    m_index.clear();
    m_error.clear();
}

bool ApiSetSchema::Fail(const wchar_t* why)
{
    Reset();
    try { m_error = why; } catch (...) { m_error.clear(); }   // may allocate: never throw out of a failure path
    return false;
}

const ApiSetSchema& ApiSetSchema::Process()
{
    InitOnceExecuteOnce(&g_procOnce, InitProcessSchema, nullptr, nullptr);
    return g_procSchema ? *g_procSchema : g_emptySchema;
}

bool ApiSetSchema::LoadFromProcess()
{
    Reset();
    // PEB->ApiSetMap is not exposed by winternl.h (Reserved field): x86 PEB+0x38, x64 PEB+0x68.
    // The offsets are identical on Win7 .. Win11. In a WOW64 process the 32-bit PEB carries its own
    // (32-bit addressable) pointer to the same schema.
#ifdef _WIN64
    constexpr size_t kApiSetMapOffset = 0x68;
#else
    constexpr size_t kApiSetMapOffset = 0x38;
#endif
    const BYTE* peb = reinterpret_cast<const BYTE*>(NtCurrentTeb()->ProcessEnvironmentBlock);
    if (!peb) return Fail(L"no PEB");
    const BYTE* map = nullptr;
    if (!util::SafeCopy(&map, peb + kApiSetMapOffset, sizeof(map)) || !map)
        return Fail(L"PEB->ApiSetMap is null");

    // Bound the readable size with the committed region that contains the schema.
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(map, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
        return Fail(L"ApiSetMap memory is not readable");
    const BYTE* regionEnd = static_cast<const BYTE*>(mbi.BaseAddress) + mbi.RegionSize;
    if (regionEnd <= map) return Fail(L"ApiSetMap region is empty");
    size_t avail = static_cast<size_t>(regionEnd - map);

    DWORD hdr[2] = {};   // Version, (v4/v6) Size
    if (avail < sizeof(hdr) || !util::SafeCopy(hdr, map, sizeof(hdr)))
        return Fail(L"ApiSetMap header is not readable");
    size_t total = avail;
    if (hdr[0] >= 4) {
        // v4/v6 carry their own size; it may legitimately extend over following regions of the same
        // allocation (different protection). Clamp it to the committed, readable span of that
        // allocation so a damaged Size field never causes a large allocation before the copy fails.
        if (hdr[1] < 16) return Fail(L"ApiSetMap size field is invalid");
        total = hdr[1];
        if (total > kMaxSchemaSize) total = kMaxSchemaSize;
        size_t readable = avail;
        const BYTE* next = regionEnd;
        while (readable < total) {
            MEMORY_BASIC_INFORMATION nmbi = {};
            if (VirtualQuery(next, &nmbi, sizeof(nmbi)) != sizeof(nmbi) || nmbi.RegionSize == 0 ||
                nmbi.AllocationBase != mbi.AllocationBase || nmbi.State != MEM_COMMIT ||
                (nmbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
                break;
            readable += nmbi.RegionSize;
            next += nmbi.RegionSize;
        }
        if (total > readable) return Fail(L"ApiSetMap size field exceeds the committed region");
    }
    if (total > kMaxSchemaSize) total = kMaxSchemaSize;

    std::vector<BYTE> buf;
    try { buf.resize(total); } catch (const std::bad_alloc&) { return Fail(L"out of memory"); }
    if (!util::SafeCopy(buf.data(), map, total)) return Fail(L"ApiSetMap is not readable");
    return LoadFromBuffer(buf.data(), buf.size());
}

bool ApiSetSchema::LoadFromFile(const std::wstring& apisetschemaDll)
try {   // function-try-block: FileMap::Open copies the path (allocates), so bad_alloc must not escape either
    Reset();
    util::FileMap fm;
    if (!fm.Open(apisetschemaDll)) {
        // A 32-bit process on 64-bit Windows sees System32 as SysWOW64, which has no apisetschema.dll
        // on Win10+: retry once without file system redirection (the open handle outlives the guard).
        util::Wow64FsRedirectGuard noRedirect;
        if (!noRedirect.Active() || !fm.Open(apisetschemaDll)) return Fail(L"cannot open file");
    }

    IMAGE_DOS_HEADER dos = {};
    if (!fm.ReadAt(0, &dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0)
        return Fail(L"not a PE file (MZ)");
    const uint64_t nt = static_cast<uint64_t>(dos.e_lfanew);
    DWORD sig = 0;
    IMAGE_FILE_HEADER fh = {};
    if (!fm.ReadAt(nt, &sig) || sig != IMAGE_NT_SIGNATURE || !fm.ReadAt(nt + sizeof(DWORD), &fh))
        return Fail(L"not a PE file (PE signature)");
    if (fh.NumberOfSections == 0 || fh.NumberOfSections > 96) return Fail(L"bad section count");
    const uint64_t secTable = nt + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) + fh.SizeOfOptionalHeader;

    for (WORD i = 0; i < fh.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER sh = {};
        if (!fm.ReadAt(secTable + static_cast<uint64_t>(i) * sizeof(sh), &sh))
            return Fail(L"section table truncated");
        static const char kName[IMAGE_SIZEOF_SHORT_NAME] = { '.', 'a', 'p', 'i', 's', 'e', 't', '\0' };
        if (memcmp(sh.Name, kName, sizeof(kName)) != 0) continue;

        uint64_t raw = sh.PointerToRawData;
        uint64_t len = sh.SizeOfRawData;
        if (sh.Misc.VirtualSize != 0 && sh.Misc.VirtualSize < len) len = sh.Misc.VirtualSize;
        if (raw >= fm.Size() || len == 0) return Fail(L".apiset section has no data");
        if (len > fm.Size() - raw) len = fm.Size() - raw;   // tolerate truncated padding
        if (len > kMaxSchemaSize) len = kMaxSchemaSize;

        std::vector<BYTE> buf;
        try { buf.resize(static_cast<size_t>(len)); } catch (const std::bad_alloc&) { return Fail(L"out of memory"); }
        if (!fm.Read(raw, buf.data(), buf.size())) return Fail(L".apiset section is not readable");
        fm.Close();
        return LoadFromBuffer(buf.data(), buf.size());
    }
    return Fail(L"no .apiset section");
} catch (const std::bad_alloc&) {
    return Fail(L"out of memory");
}

bool ApiSetSchema::LoadFromBuffer(const void* data, size_t size)
{
    Reset();
    if (!data || size < 8) return Fail(L"schema too small");
    if (size > kMaxSchemaSize) size = kMaxSchemaSize;
    try {
        if (!Parse(static_cast<const BYTE*>(data), size)) return false;   // Fail() already called
        BuildIndex();   // allocates too (display names, keys, index nodes)
    } catch (const std::bad_alloc&) {
        return Fail(L"out of memory");   // Fail() -> Reset(): no half-built entries / index survive
    }
    return true;
}

bool ApiSetSchema::Parse(const BYTE* p, size_t size)
{
    DWORD version = 0;
    if (!RdU32(p, size, 0, &version)) return Fail(L"schema too small");
    switch (version) {
    case 2: case 3: return ParseV2(p, size);
    case 4:         return ParseV4(p, size);
    case 6:         return ParseV6(p, size);
    default:        return Fail(L"unsupported schema version");
    }
}

// v2 (Win7) and v3 (Win8, best effort - assumed to have the v2 layout, UNVERIFIED: no Win8 sample).
bool ApiSetSchema::ParseV2(const BYTE* p, size_t size)
{
    DWORD version = 0, count = 0;
    if (!RdU32(p, size, 0, &version) || !RdU32(p, size, 4, &count)) return Fail(L"v2: header truncated");
    if (count > kMaxEntries) return Fail(L"v2: too many entries");
    if (count > (size - 8) / 12) return Fail(L"v2: entry table truncated");   // before reserve()
    ParseBudget b(size);
    m_entries.reserve(count);
    for (DWORD i = 0; i < count; ++i) {
        const uint64_t eo = 8 + static_cast<uint64_t>(i) * 12;
        DWORD nameOff = 0, nameLen = 0, dataOff = 0;
        if (!RdU32(p, size, eo, &nameOff) || !RdU32(p, size, eo + 4, &nameLen) || !RdU32(p, size, eo + 8, &dataOff))
            return Fail(L"v2: entry table truncated");
        ApiSetEntry e;
        if (!RdStr(p, size, nameOff, nameLen, &e.rawName, b, true) || e.rawName.empty())
            return Fail(Why(b, L"v2: bad entry name"));
        DWORD vcount = 0;
        if (!RdU32(p, size, dataOff, &vcount) || vcount > kMaxValues) return Fail(L"v2: bad value array");
        if (vcount > (size - dataOff - 4) / 16) return Fail(L"v2: value array truncated");   // RdU32 ok: dataOff + 4 <= size
        if (!b.TakeValues(vcount)) return Fail(Why(b, L"v2: too many values"));
        e.values.reserve(vcount);
        for (DWORD j = 0; j < vcount; ++j) {
            const uint64_t vo = static_cast<uint64_t>(dataOff) + 4 + static_cast<uint64_t>(j) * 16;
            DWORD inOff = 0, inLen = 0, hOff = 0, hLen = 0;
            if (!RdU32(p, size, vo, &inOff) || !RdU32(p, size, vo + 4, &inLen) ||
                !RdU32(p, size, vo + 8, &hOff) || !RdU32(p, size, vo + 12, &hLen))
                return Fail(L"v2: value array truncated");
            // The lengths are ULONG (API_SET_VALUE_ENTRY_V2); a value above 0xFFFE is corruption and is
            // rejected by RdStr instead of being masked to its low 16 bits.
            ApiSetValue v;
            if (!RdStr(p, size, inOff, inLen, &v.importer, b) || !RdStr(p, size, hOff, hLen, &v.host, b))
                return Fail(Why(b, L"v2: bad value string"));
            e.values.push_back(std::move(v));
        }
        m_entries.push_back(std::move(e));
    }
    m_version = static_cast<int>(version);
    return true;
}

bool ApiSetSchema::ParseV4(const BYTE* p, size_t size)
{
    DWORD total = 0, count = 0;
    if (!RdU32(p, size, 4, &total) || !RdU32(p, size, 12, &count)) return Fail(L"v4: header truncated");
    if (total < 16 || total > size) return Fail(L"v4: size field out of range");
    size = total;
    if (count > kMaxEntries) return Fail(L"v4: too many entries");
    if (count > (size - 16) / 24) return Fail(L"v4: entry table truncated");   // before reserve()
    ParseBudget b(size);
    m_entries.reserve(count);
    for (DWORD i = 0; i < count; ++i) {
        const uint64_t eo = 16 + static_cast<uint64_t>(i) * 24;
        DWORD f[6] = {};   // Flags, NameOffset, NameLength, AliasOffset, AliasLength, DataOffset
        for (int k = 0; k < 6; ++k)
            if (!RdU32(p, size, eo + 4 * k, &f[k])) return Fail(L"v4: entry table truncated");
        ApiSetEntry e;
        e.flags = f[0];
        std::wstring alias;
        if (!RdStr(p, size, f[1], f[2], &e.rawName, b, true) || e.rawName.empty()) return Fail(Why(b, L"v4: bad entry name"));
        if (!RdStr(p, size, f[3], f[4], &alias, b)) return Fail(Why(b, L"v4: bad entry alias"));
        DWORD vcount = 0;
        if (!RdU32(p, size, static_cast<uint64_t>(f[5]) + 4, &vcount) || vcount > kMaxValues)
            return Fail(L"v4: bad value array");
        if (vcount > (size - f[5] - 8) / 20) return Fail(L"v4: value array truncated");   // RdU32 ok: f[5] + 8 <= size
        if (!b.TakeValues(vcount)) return Fail(Why(b, L"v4: too many values"));
        e.values.reserve(vcount);
        for (DWORD j = 0; j < vcount; ++j) {
            const uint64_t vo = static_cast<uint64_t>(f[5]) + 8 + static_cast<uint64_t>(j) * 20;
            DWORD v5[5] = {};   // Flags, NameOffset, NameLength, ValueOffset, ValueLength
            for (int k = 0; k < 5; ++k)
                if (!RdU32(p, size, vo + 4 * k, &v5[k])) return Fail(L"v4: value array truncated");
            ApiSetValue v;
            if (!RdStr(p, size, v5[1], v5[2], &v.importer, b) || !RdStr(p, size, v5[3], v5[4], &v.host, b))
                return Fail(Why(b, L"v4: bad value string"));
            e.values.push_back(std::move(v));
        }
        m_entries.push_back(std::move(e));
    }
    m_version = 4;
    return true;
}

// v6 (Win10+). The schema's hash table (HashOffset/HashFactor, sorted by hash for a binary search) is
// deliberately not read: BuildIndex() keys an unordered_map on the lowercase first HashedLength chars of
// each contract, which is exactly the string the loader hashes, so lookups give the same result.
bool ApiSetSchema::ParseV6(const BYTE* p, size_t size)
{
    DWORD h[7] = {};   // Version, Size, Flags, Count, EntryOffset, HashOffset, HashFactor
    for (int k = 0; k < 7; ++k)
        if (!RdU32(p, size, 4 * k, &h[k])) return Fail(L"v6: header truncated");
    if (h[1] < 28 || h[1] > size) return Fail(L"v6: size field out of range");
    size = h[1];
    const DWORD count = h[3], entryOff = h[4];
    if (count > kMaxEntries) return Fail(L"v6: too many entries");
    if (count && (entryOff > size || (size - entryOff) / 24 < count)) return Fail(L"v6: entry table out of range");
    ParseBudget b(size);
    m_entries.reserve(count);
    for (DWORD i = 0; i < count; ++i) {
        const uint64_t eo = static_cast<uint64_t>(entryOff) + static_cast<uint64_t>(i) * 24;
        DWORD f[6] = {};   // Flags, NameOffset, NameLength, HashedLength, ValueOffset, ValueCount
        for (int k = 0; k < 6; ++k)
            if (!RdU32(p, size, eo + 4 * k, &f[k])) return Fail(L"v6: entry table truncated");
        ApiSetEntry e;
        e.flags = f[0];
        if (!RdStr(p, size, f[1], f[2], &e.rawName, b, true) || e.rawName.empty()) return Fail(Why(b, L"v6: bad entry name"));
        if ((f[3] & 1) != 0 || f[3] > f[2]) return Fail(L"v6: bad hashed length");
        e.hashedLength = f[3] / sizeof(wchar_t);
        const DWORD vcount = f[5];
        if (vcount > kMaxValues) return Fail(L"v6: too many values");
        if (vcount && (f[4] > size || (size - f[4]) / 20 < vcount)) return Fail(L"v6: value array out of range");
        if (!b.TakeValues(vcount)) return Fail(Why(b, L"v6: too many values"));
        e.values.reserve(vcount);
        for (DWORD j = 0; j < vcount; ++j) {
            const uint64_t vo = static_cast<uint64_t>(f[4]) + static_cast<uint64_t>(j) * 20;
            DWORD v5[5] = {};   // Flags, NameOffset, NameLength, ValueOffset, ValueLength
            for (int k = 0; k < 5; ++k)
                if (!RdU32(p, size, vo + 4 * k, &v5[k])) return Fail(L"v6: value array truncated");
            ApiSetValue v;
            if (!RdStr(p, size, v5[1], v5[2], &v.importer, b) || !RdStr(p, size, v5[3], v5[4], &v.host, b))
                return Fail(Why(b, L"v6: bad value string"));
            e.values.push_back(std::move(v));
        }
        m_entries.push_back(std::move(e));
    }
    m_version = 6;
    return true;
}

void ApiSetSchema::BuildIndex()
{
    m_index.clear();
    m_index.reserve(m_entries.size());
    for (size_t i = 0; i < m_entries.size(); ++i) {
        ApiSetEntry& e = m_entries[i];
        std::wstring key;
        if (m_version == 6) {
            e.name = e.rawName;
            if (e.hashedLength == 0) e.hashedLength = HashedLenFallback(e.name);
            key = util::ToLowerAscii(std::wstring_view(e.name).substr(0, e.hashedLength));
        } else {
            // v2-v4 store the contract without "api-"/"ext-" (and never with ".dll"). The schema does not
            // record which prefix was stripped (v4 also holds ext-ms-* contracts), so "api-" in the
            // display name is a best guess; the match key never contains the prefix, so lookups of both
            // "api-..." and "ext-..." are unaffected.
            std::wstring_view raw = StripDll(e.rawName);
            if (HasApiPrefix(raw) || HasExtPrefix(raw)) {
                e.name.assign(raw);
                raw.remove_prefix(4);
            } else {
                e.name = L"api-";
                e.name.append(raw);
            }
            e.hashedLength = e.name.size();
            key = util::ToLowerAscii(raw);
        }
        m_index.emplace(std::move(key), i);   // first one wins on duplicates
    }
}

std::wstring ApiSetSchema::MatchKey(const std::wstring& name) const
{
    if (!IsApiSetName(name)) return std::wstring();
    std::wstring_view s = StripDll(name);
    if (m_version == 6) {
        size_t dash = s.rfind(L'-');
        if (dash == std::wstring_view::npos || dash < 4) return std::wstring();
        s = s.substr(0, dash);
    } else {
        s.remove_prefix(4);   // "api-" / "ext-"
    }
    if (s.empty()) return std::wstring();
    return util::ToLowerAscii(s);
}

bool ApiSetSchema::IsApiSetName(const std::wstring& name) const
{
    std::wstring_view s(name);
    if (s.size() <= 4 || s.find_first_of(L"\\/:") != std::wstring_view::npos) return false;
    if (HasApiPrefix(s)) return true;
    return m_version != 2 && HasExtPrefix(s);   // Win7 loader only redirects "api-"
}

const ApiSetEntry* ApiSetSchema::Find(const std::wstring& name) const
{
    if (m_entries.empty()) return nullptr;
    std::wstring key = MatchKey(name);
    if (key.empty()) return nullptr;
    auto it = m_index.find(key);
    return it == m_index.end() ? nullptr : &m_entries[it->second];
}

ApiSetLookup ApiSetSchema::Lookup(const std::wstring& name, const std::wstring& importer, std::wstring* host,
                                  const ApiSetEntry** entry) const
{
    if (host) host->clear();
    if (entry) *entry = nullptr;
    if (!IsLoaded()) return ApiSetLookup::NoSchema;
    if (!IsApiSetName(name)) return ApiSetLookup::NotApiSet;
    const ApiSetEntry* e = Find(name);
    if (!e) return ApiSetLookup::NotFound;
    if (entry) *entry = e;
    if (e->values.empty()) return ApiSetLookup::NoHost;

    // Importer specific value (loader: values[1..] searched by importer name), else the default value.
    const ApiSetValue* chosen = &e->values[0];
    std::wstring_view imp = BaseNameOf(importer);
    if (!imp.empty()) {
        for (const ApiSetValue& v : e->values) {
            if (v.importer.empty()) continue;
            if (util::EqualNoCase(std::wstring_view(v.importer), imp) ||
                util::EqualNoCase(StripDll(v.importer), StripDll(imp))) {
                chosen = &v;
                break;
            }
        }
    }
    if (chosen->host.empty()) return ApiSetLookup::NoHost;
    if (host) *host = chosen->host;
    return ApiSetLookup::Resolved;
}

bool ApiSetSchema::Resolve(const std::wstring& name, const std::wstring& importer, std::wstring& host) const
{
    return Lookup(name, importer, &host) == ApiSetLookup::Resolved;
}
