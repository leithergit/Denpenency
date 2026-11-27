// Undecorate.cpp - see Undecorate.h.
#include "Undecorate.h"
#include "util/Str.h"
#include <windows.h>
#include <new>
#include <unordered_map>

namespace undecorate {
namespace {

const DWORD kUndnameComplete = 0;          // UNDNAME_COMPLETE
const size_t kMaxCacheEntries = 200000;    // flush the cache beyond this ...
const size_t kMaxCacheBytes = 16u << 20;   // ... or when its approximate heap use reaches 16 MB (review T11 S4:
                                           // 200000 long C++ names alone could be 50-120 MB)
// Output buffer sizes (chars) tried in turn. dbghelp truncates silently: a result of true length <= cap - 2 is
// returned exactly, a longer one is cut to cap - 2 chars and the return value is cap - 2 (measured on Win11
// dbghelp: "?foo@@YAXXZ" (22 chars) at cap 22/23/24 -> 20/21/22). So len == cap - 2 is ambiguous and only
// len + 2 < cap (len <= cap - 3) is accepted; otherwise retry with the next size, and when even the last one
// is not enough the result is rejected (the original name is shown and cached).
const DWORD kBufSizes[] = { 4096, 16384, 65536 };

typedef DWORD (WINAPI *UnDecorateW_t)(PCWSTR, PWSTR, DWORD, DWORD);
typedef DWORD (WINAPI *UnDecorateA_t)(PCSTR, PSTR, DWORD, DWORD);

struct State {
    CRITICAL_SECTION cs;               // serialises dbghelp calls and the cache
    bool loaded = false;               // load attempted
    UnDecorateW_t fnW = nullptr;
    UnDecorateA_t fnA = nullptr;
    std::unordered_map<std::string, std::pair<bool, std::wstring>> cache;   // name -> (changed, result)
    size_t cacheBytes = 0;             // approximate heap use of the cache entries
};

// Heap state that is never destroyed: no static-destruction order problems at process exit.
State* GetState()
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static State* s = nullptr;
    struct Init {
        static BOOL CALLBACK Run(PINIT_ONCE, PVOID, PVOID*)
        {
            State* st = nullptr;
            try { st = new (std::nothrow) State(); } catch (...) { st = nullptr; }   // the map ctor may throw
            if (!st)
                return FALSE;   // GetState() returns nullptr; every caller degrades to the original name
            ::InitializeCriticalSection(&st->cs);
            s = st;
            return TRUE;
        }
    };
    if (!::InitOnceExecuteOnce(&once, &Init::Run, nullptr, nullptr))
        return nullptr;
    return s;
}

struct Lock {
    CRITICAL_SECTION* cs;
    explicit Lock(CRITICAL_SECTION* c) : cs(c) { ::EnterCriticalSection(cs); }
    ~Lock() { ::LeaveCriticalSection(cs); }
};

// Caller holds the lock.
void EnsureLoaded(State* st)
{
    if (st->loaded)
        return;
    st->loaded = true;
    wchar_t dir[1024] = L"";
    UINT n = ::GetSystemDirectoryW(dir, 1024);
    if (n == 0 || n >= 1024)
        return;
    std::wstring path(dir, n);
    path += L"\\dbghelp.dll";
    // Absolute path + LOAD_WITH_ALTERED_SEARCH_PATH: the search for dbghelp's OWN dependents starts in System32
    // (the directory of the loaded module) instead of the exe directory / cwd. Never unloaded.
    HMODULE h = ::LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h)
        return;
    st->fnW = reinterpret_cast<UnDecorateW_t>(::GetProcAddress(h, "UnDecorateSymbolNameW"));
    st->fnA = reinterpret_cast<UnDecorateA_t>(::GetProcAddress(h, "UnDecorateSymbolName"));
}

}  // namespace

bool Available()
{
    State* st = GetState();
    if (!st)
        return false;
    Lock lk(&st->cs);
    EnsureLoaded(st);
    return st->fnW != nullptr || st->fnA != nullptr;
}

bool LooksDecorated(const std::string& name)
{
    return name.size() > 1 && name[0] == '?';
}

bool TryUndecorate(const std::string& name, std::wstring* out)
{
    if (!LooksDecorated(name)) {
        if (out) *out = util::Utf8ToWide(name);
        return false;
    }
    State* st = GetState();
    if (!st) {
        if (out) *out = util::Utf8ToWide(name);
        return false;
    }
    Lock lk(&st->cs);
    auto it = st->cache.find(name);
    if (it != st->cache.end()) {
        if (out) *out = it->second.second;
        return it->second.first;
    }
    EnsureLoaded(st);

    bool changed = false;
    std::wstring result;
    if (st->fnW) {
        // The decorated name is plain ASCII in every real binary; widen byte-wise-safe through UTF-8.
        std::wstring wide = util::Utf8ToWide(name);
        for (DWORD cap : kBufSizes) {
            std::wstring buf(cap, L'\0');
            DWORD len = st->fnW(wide.c_str(), &buf[0], cap, kUndnameComplete);
            if (len == 0)
                break;
            if (len + 2 < cap) {   // len == cap - 2 may be a cut-off result
                buf.resize(len);
                result = std::move(buf);
                changed = true;
                break;
            }
            // len >= cap - 2: possibly truncated, retry with a bigger buffer
        }
    } else if (st->fnA) {
        for (DWORD cap : kBufSizes) {
            std::string buf(cap, '\0');
            DWORD len = st->fnA(name.c_str(), &buf[0], cap, kUndnameComplete);
            if (len == 0)
                break;
            if (len + 2 < cap) {   // len == cap - 2 may be a cut-off result
                buf.resize(len);
                result = util::AcpToWide(buf);
                changed = true;
                break;
            }
        }
    }
    if (!changed)
        result = util::Utf8ToWide(name);
    else if (result == util::Utf8ToWide(name))
        changed = false;

    // approximate: key + result characters plus a fixed per-node overhead (node, bucket slot, string headers)
    const size_t entryBytes = name.size() + result.size() * sizeof(wchar_t) + 96;
    if (st->cache.size() >= kMaxCacheEntries || st->cacheBytes + entryBytes > kMaxCacheBytes) {
        st->cache.clear();
        st->cacheBytes = 0;
    }
    // emplace builds the node first: if it throws (bad_alloc) nothing is inserted and cacheBytes stays unchanged
    st->cache.emplace(name, std::make_pair(changed, result));
    st->cacheBytes += entryBytes;
    if (out) *out = std::move(result);
    return changed;
}

std::wstring Name(const std::string& name)
{
    std::wstring r;
    TryUndecorate(name, &r);
    return r;
}

std::wstring Name(const std::wstring& name)
{
    return Name(util::WideToUtf8(name));
}

size_t CacheSize()
{
    State* st = GetState();
    if (!st)
        return 0;
    Lock lk(&st->cs);
    return st->cache.size();
}

}  // namespace undecorate
