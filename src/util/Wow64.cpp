// Wow64.cpp - see Wow64.h
#include "util/Wow64.h"

namespace util {

namespace {
typedef BOOL (WINAPI *PFN_IsWow64Process2)(HANDLE, USHORT*, USHORT*);
typedef BOOL (WINAPI *PFN_IsWow64Process)(HANDLE, PBOOL);
typedef BOOL (WINAPI *PFN_Disable)(PVOID*);
typedef BOOL (WINAPI *PFN_Revert)(PVOID);

HMODULE K32() { return GetModuleHandleW(L"kernel32.dll"); }   // always loaded; no search-path issue

struct Info { bool wow64; WORD native; };

Info Query()
{
#ifdef _WIN64
    Info r = { false, IMAGE_FILE_MACHINE_AMD64 };
#else
    Info r = { false, IMAGE_FILE_MACHINE_I386 };
#endif
    HMODULE k = K32();
    if (!k) return r;
    auto p2 = reinterpret_cast<PFN_IsWow64Process2>(reinterpret_cast<void*>(GetProcAddress(k, "IsWow64Process2")));
    if (p2) {
        USHORT proc = 0, native = 0;
        if (p2(GetCurrentProcess(), &proc, &native)) {
            r.wow64 = (proc != IMAGE_FILE_MACHINE_UNKNOWN);
            r.native = native;
            return r;
        }
    }
    // Win7 fallback
    auto p1 = reinterpret_cast<PFN_IsWow64Process>(reinterpret_cast<void*>(GetProcAddress(k, "IsWow64Process")));
    BOOL w = FALSE;
    if (p1 && p1(GetCurrentProcess(), &w) && w) {
        r.wow64 = true;
        r.native = IMAGE_FILE_MACHINE_AMD64;   // legacy API cannot tell ARM64; x64 is the only pre-Win10 case
    }
    return r;
}

const Info& Cached() { static const Info i = Query(); return i; }
} // namespace

bool IsWow64Process() { return Cached().wow64; }
bool OsIs64Bit()      { return SelfIs64Bit() || Cached().wow64; }
WORD NativeMachine()  { return Cached().native; }

Wow64FsRedirectGuard::Wow64FsRedirectGuard()
{
    if (!IsWow64Process()) return;
    HMODULE k = K32();
    auto fn = k ? reinterpret_cast<PFN_Disable>(reinterpret_cast<void*>(GetProcAddress(k, "Wow64DisableWow64FsRedirection"))) : nullptr;
    if (fn && fn(&m_old)) m_active = true;
}

Wow64FsRedirectGuard::~Wow64FsRedirectGuard()
{
    if (!m_active) return;
    HMODULE k = K32();
    auto fn = k ? reinterpret_cast<PFN_Revert>(reinterpret_cast<void*>(GetProcAddress(k, "Wow64RevertWow64FsRedirection"))) : nullptr;
    if (fn) fn(m_old);
}

} // namespace util
