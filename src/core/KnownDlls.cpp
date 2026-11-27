// KnownDlls.cpp - see KnownDlls.h (T5).
#include "core/KnownDlls.h"
#include "util/Path.h"
#include "util/Reg.h"
#include "util/Str.h"
#include "util/Wow64.h"
#include <winternl.h>
#include <algorithm>

namespace {

// ---- ntdll object directory API (dynamic, ntdll is never linked statically) ----
typedef struct _DW_OBJECT_DIRECTORY_INFORMATION {
    UNICODE_STRING Name;
    UNICODE_STRING TypeName;
} DW_OBJECT_DIRECTORY_INFORMATION;

typedef LONG(NTAPI* PFN_NtOpenDirectoryObject)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
typedef LONG(NTAPI* PFN_NtQueryDirectoryObject)(HANDLE, PVOID, ULONG, BOOLEAN, BOOLEAN, PULONG, PULONG);
typedef LONG(NTAPI* PFN_NtClose)(HANDLE);

constexpr ACCESS_MASK kDirectoryQuery = 0x0001;
constexpr ACCESS_MASK kDirectoryTraverse = 0x0002;
constexpr LONG kStatusNoMoreEntries = (LONG)0x8000001AL;
constexpr size_t kMaxEntries = 4096;
constexpr ULONG kBufBytes = 4096;

const wchar_t kRegKey[] = L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\KnownDLLs";

bool UsEqual(const UNICODE_STRING& us, const wchar_t* s)
{
    size_t n = wcslen(s);
    return us.Buffer && us.Length / sizeof(wchar_t) == n && util::EqualNoCase(std::wstring_view(us.Buffer, n), s);
}

void SortUnique(std::vector<std::wstring>* v)
{
    std::sort(v->begin(), v->end(), util::ILess());
    v->erase(std::unique(v->begin(), v->end(), util::IEqual()), v->end());
}

KnownDllList g_lists[2];   // [0] = 32-bit, [1] = 64-bit
INIT_ONCE g_once[2] = { INIT_ONCE_STATIC_INIT, INIT_ONCE_STATIC_INIT };

void Build(bool want64, KnownDllList* out)
{
    // The 64-bit list does not exist on a 32-bit OS.
    if (want64 && !util::OsIs64Bit()) {
        out->available = false;
        out->error = L"32-bit OS: no 64-bit KnownDLLs";
        return;
    }
    const wchar_t* dir = (!want64 && util::OsIs64Bit()) ? L"\\KnownDlls32" : L"\\KnownDlls";
    std::wstring err;
    std::vector<std::wstring> names;
    if (knowndlls::EnumObjectDirectory(dir, &names, &err) && !names.empty()) {
        out->names = std::move(names);
        out->objectDir = dir;
        out->available = true;
        return;
    }
    out->error = err.empty() ? std::wstring(L"object directory is empty") : err;
    std::wstring regErr;
    if (knowndlls::ReadRegistryList(&names, &regErr) && !names.empty()) {
        // The registry list is the 64-bit (native) list; the WOW64 list never contains the wow64 dlls.
        if (!want64 && util::OsIs64Bit()) {
            names.erase(std::remove_if(names.begin(), names.end(), [](const std::wstring& n) {
                return util::StartsWithNoCase(n, L"wow64");
            }), names.end());
        }
        out->names = std::move(names);
        out->fromRegistry = true;
        out->available = true;
        return;
    }
    out->error += L"; registry: " + regErr;
}

BOOL CALLBACK InitList(PINIT_ONCE, PVOID param, PVOID*)
{
    bool want64 = param != nullptr;
    KnownDllList& l = g_lists[want64 ? 1 : 0];
    // No C++ exception may unwind through this Win32 callback: on failure (bad_alloc) the list is left
    // empty and unavailable, and the init still completes (List() then returns that empty list).
    try {
        Build(want64, &l);
    } catch (...) {
        l = KnownDllList();   // move from a default-constructed object: no allocation
        try { l.error = L"KnownDLLs list could not be built (out of memory)"; } catch (...) {}
    }
    return TRUE;
}

} // namespace

namespace knowndlls {

bool EnumObjectDirectory(const wchar_t* dir, std::vector<std::wstring>* sections, std::wstring* err)
{
    sections->clear();
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) { if (err) *err = L"ntdll not loaded"; return false; }
    auto pOpen = (PFN_NtOpenDirectoryObject)(void*)GetProcAddress(ntdll, "NtOpenDirectoryObject");
    auto pQuery = (PFN_NtQueryDirectoryObject)(void*)GetProcAddress(ntdll, "NtQueryDirectoryObject");
    auto pClose = (PFN_NtClose)(void*)GetProcAddress(ntdll, "NtClose");
    if (!pOpen || !pQuery || !pClose) { if (err) *err = L"Nt directory API not available"; return false; }

    UNICODE_STRING us;
    size_t len = wcslen(dir);
    if (len == 0 || len > 256) { if (err) *err = L"bad directory name"; return false; }
    us.Buffer = const_cast<wchar_t*>(dir);
    us.Length = (USHORT)(len * sizeof(wchar_t));
    us.MaximumLength = us.Length;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
    HANDLE h = nullptr;
    LONG st = pOpen(&h, kDirectoryQuery | kDirectoryTraverse, &oa);
    if (st < 0 || !h) {
        if (err) *err = util::Format(L"NtOpenDirectoryObject(%s) failed: 0x%08X", dir, (unsigned)st);
        return false;
    }
    // Buffer of ULONG_PTR for alignment of the UNICODE_STRING members.
    std::vector<ULONG_PTR> buf(kBufBytes / sizeof(ULONG_PTR) + 1);
    ULONG ctx = 0;
    bool ok = true;
    for (size_t i = 0; i < kMaxEntries; ++i) {
        ULONG ret = 0;
        // ReturnSingleEntry = TRUE, RestartScan = (first call).
        st = pQuery(h, buf.data(), kBufBytes, TRUE, i == 0 ? TRUE : FALSE, &ctx, &ret);
        if (st == kStatusNoMoreEntries) break;
        if (st < 0) {
            if (err) *err = util::Format(L"NtQueryDirectoryObject(%s) failed: 0x%08X", dir, (unsigned)st);
            ok = false;
            break;
        }
        const auto* info = reinterpret_cast<const DW_OBJECT_DIRECTORY_INFORMATION*>(buf.data());
        const BYTE* lo = reinterpret_cast<const BYTE*>(buf.data());
        const BYTE* hi = lo + kBufBytes;
        auto inBuf = [&](const UNICODE_STRING& s) {
            const BYTE* b = reinterpret_cast<const BYTE*>(s.Buffer);
            return s.Buffer && b >= lo && b + s.Length <= hi && s.Length > 0 && s.Length % 2 == 0;
        };
        if (!inBuf(info->Name) || !inBuf(info->TypeName)) continue;
        if (!UsEqual(info->TypeName, L"Section")) continue;   // skips KnownDllPath (SymbolicLink)
        sections->emplace_back(info->Name.Buffer, info->Name.Length / sizeof(wchar_t));
    }
    pClose(h);
    if (!ok) return false;
    SortUnique(sections);
    return true;
}

bool ReadRegistryList(std::vector<std::wstring>* names, std::wstring* err)
{
    names->clear();
    std::vector<std::pair<std::wstring, std::wstring>> values;
    if (!util::RegEnumStringValues(HKEY_LOCAL_MACHINE, kRegKey, &values, KEY_WOW64_64KEY, false)) {
        if (err) *err = L"cannot read Session Manager\\KnownDLLs";
        return false;
    }
    for (auto& kv : values) {
        if (util::EqualNoCase(kv.first, L"DllDirectory") || util::EqualNoCase(kv.first, L"DllDirectory32")) continue;
        std::wstring n = util::Trim(kv.second);
        if (n.empty() || n.find_first_of(L"\\/:") != std::wstring::npos) continue;
        if (util::Extension(n).empty()) n += L".dll";
        names->push_back(n);
    }
    SortUnique(names);
    return true;
}

const KnownDllList& List(bool want64)
{
    int i = want64 ? 1 : 0;
    InitOnceExecuteOnce(&g_once[i], InitList, want64 ? (PVOID)1 : nullptr, nullptr);
    return g_lists[i];
}

const KnownDllList& ListForMachine(WORD machine)
{
    return List(machine != IMAGE_FILE_MACHINE_I386);
}

bool Contains(const KnownDllList& list, const std::wstring& name)
{
    if (name.empty() || name.find_first_of(L"\\/:") != std::wstring::npos) return false;
    return std::binary_search(list.names.begin(), list.names.end(), name, util::ILess());
}

bool IsKnownDll(const std::wstring& name, WORD machine)
{
    return Contains(ListForMachine(machine), name);
}

std::wstring Directory(bool want64, bool forDisplay)
{
    const std::wstring& win = util::WindowsDir();
    if (want64) {
        if (forDisplay) return util::Combine(win, L"System32");
        return util::SystemDirForMachine(IMAGE_FILE_MACHINE_AMD64);
    }
    return util::SystemDirForMachine(IMAGE_FILE_MACHINE_I386);
}

} // namespace knowndlls
