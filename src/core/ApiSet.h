// ApiSet.h - API Set schema parsing and resolution (T4). Pure Win32 + STL, no UI. Namespace: global (PLAN §1.3 contract).
//
// Sources of a schema:
//   * LoadFromProcess(): the schema the loader of THIS process uses (PEB->ApiSetMap).
//   * LoadFromFile():    the ".apiset" section of an apisetschema.dll.
//   * LoadFromBuffer():  raw schema bytes (unit tests / already extracted data).
// Supported layouts: v2 (Win7), v3 (Win8, best effort, treated like v2 - UNVERIFIED, no Win8 sample),
// v4 (Win8.1), v6 (Win10+).
// Every offset / count / length is bounds checked against the schema size; corrupted data makes the
// Load* call return false (the object is then empty, Version() == 0). Memory is bounded too: schema
// size <= 16 MB, <= 65536 contracts, total values <= min(size / 16, 131072) and the heap cost of all
// string copies (incl. index keys) <= 8 MB, so forged overlapping arrays fail fast and a parsed schema
// never takes more than ~32 MB (x64), whatever the input. LoadFromFile / LoadFromProcess also hold a
// temporary copy of the input (<= 16 MB) while parsing: measured peak ~47 MB (x64) / ~40 MB (Win32).
// Load* never throw (bad_alloc becomes a failed load). Nothing is kept pointing into
// foreign memory: the schema is copied and normalized into ApiSetEntry objects.
//
// Name matching (Resolve / Lookup / Find):
//   v6:    ".dll" is stripped, the name is cut before its LAST '-' and compared case-insensitively with
//          the first HashedLength chars of each contract (loader rule) -> "...-l1-2-0" == "...-l1-2-7".
//   v2-v4: contract names are stored WITHOUT the "api-"/"ext-" prefix; the prefix and ".dll" are
//          stripped and the rest is compared case-insensitively over its full length (loader rule).
//          Display names (ApiSetEntry::name) get the "api-" prefix added back when it is missing (a best
//          guess: the schema does not say whether "api-" or "ext-" was stripped; matching is unaffected).
//   Host selection: a value whose importer name equals the importer's base name wins (e.g. kernel32.dll
//   importing api-ms-win-core-appinit-l1-1-0 gets kernelbase.dll), otherwise the default (first) value.
//   A contract without values or with an empty default host (typical for ext-ms-*) is "NoHost".
//
// Thread safety: a loaded ApiSetSchema is immutable and may be read from any thread. Process() gives
// the lazily created (InitOnceExecuteOnce) process-wide schema.
#pragma once
#include <windows.h>
#include <string>
#include <unordered_map>
#include <vector>

struct ApiSetValue {
    std::wstring importer;   // empty = default value; otherwise the importing module ("kernel32.dll")
    std::wstring host;       // host dll ("kernelbase.dll"); may be empty
};

struct ApiSetEntry {
    std::wstring name;                 // display name without ".dll", e.g. "api-ms-win-core-synch-l1-2-0"
                                       // (v2-v4: "api-" prefix is a best guess, may really be "ext-")
    std::wstring rawName;              // name exactly as stored in the schema
    size_t       hashedLength = 0;     // v6: chars of 'name' used for matching; v2-v4: name.size()
    DWORD        flags = 0;            // v4/v6 entry flags (bit 0 = sealed), 0 for v2/v3
    std::vector<ApiSetValue> values;   // values[0] is the default value (importer usually empty)

    std::wstring HashedName() const { return name.substr(0, hashedLength); }
};

enum class ApiSetLookup {
    NotApiSet,   // name has no "api-"/"ext-" prefix (schema loaded)
    NotFound,    // looks like an API set but no contract matches
    NoHost,      // contract exists but has no (non-empty) host -> treat as absent ("ext-ms-*" benign)
    Resolved,    // host is valid
    NoSchema     // no schema loaded (IsLoaded() == false, see Error()): the name was NOT classified,
                 // callers must not treat api-ms-* names as ordinary DLLs / missing on this result
};

class ApiSetSchema {
public:
    ApiSetSchema() = default;

    bool LoadFromProcess();
    bool LoadFromFile(const std::wstring& apisetschemaDll);
    bool LoadFromBuffer(const void* data, size_t size);   // raw ".apiset"/ApiSetMap bytes

    // 0 = nothing loaded, otherwise the schema layout version (2, 3, 4 or 6).
    int Version() const { return m_version; }
    bool IsLoaded() const { return m_version != 0; }
    size_t Count() const { return m_entries.size(); }

    // Syntactic check used by the loader: "api-" or "ext-" prefix (case-insensitive). With a v2 schema
    // (Win7) only "api-" is redirected. Names containing a path ('\\', '/', ':') are never API sets.
    bool IsApiSetName(const std::wstring& name) const;

    // Loader-style resolution. 'importer' may be empty, a base name or a full path. Returns true only
    // for ApiSetLookup::Resolved; 'host' is then the host dll name (e.g. "kernelbase.dll").
    bool Resolve(const std::wstring& name, const std::wstring& importer, std::wstring& host) const;
    // Detailed variant. 'entry' (optional) receives the matched contract (NotFound/NotApiSet/NoSchema:
    // nullptr). Returns NoSchema when nothing is loaded; callers that want to degrade gracefully should
    // check IsLoaded() (and report Error()) before resolving, e.g. ApiSetSchema::Process().IsLoaded().
    ApiSetLookup Lookup(const std::wstring& name, const std::wstring& importer, std::wstring* host,
                        const ApiSetEntry** entry = nullptr) const;
    // Contract matching 'name' (same matching rules), or nullptr.
    const ApiSetEntry* Find(const std::wstring& name) const;

    // All contracts in schema order. Callback signature: void(const ApiSetEntry&).
    template <class F> void Enumerate(F&& fn) const { for (const ApiSetEntry& e : m_entries) fn(e); }
    const std::vector<ApiSetEntry>& Entries() const { return m_entries; }

    // Last load error (English, for diagnostics); empty after a successful load.
    const std::wstring& Error() const { return m_error; }

    // Process-wide schema (LoadFromProcess), created once, thread safe. Never null; check IsLoaded().
    static const ApiSetSchema& Process();

private:
    void Reset();
    bool Fail(const wchar_t* why);
    bool Parse(const BYTE* p, size_t size);
    bool ParseV2(const BYTE* p, size_t size);   // also v3
    bool ParseV4(const BYTE* p, size_t size);
    bool ParseV6(const BYTE* p, size_t size);
    void BuildIndex();
    std::wstring MatchKey(const std::wstring& name) const;   // normalized lookup key, empty = not api set

    int m_version = 0;
    std::vector<ApiSetEntry> m_entries;
    std::unordered_map<std::wstring, size_t> m_index;   // lowercase match key -> m_entries index
    std::wstring m_error;
};
