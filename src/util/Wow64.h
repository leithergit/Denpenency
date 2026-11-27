// Wow64.h - WOW64 helpers (T2). Win7 SP1 compatible: IsWow64Process2 is looked up dynamically.
#pragma once
#include <windows.h>

namespace util {

// This process is a 32-bit process on a 64-bit OS.
bool IsWow64Process();
// The OS is 64-bit (true for any x64 build; for Win32 builds true only under WOW64).
bool OsIs64Bit();
// Native machine of the OS: IMAGE_FILE_MACHINE_AMD64 / ARM64 / I386 (uses IsWow64Process2 if present).
WORD NativeMachine();
// Machine type this binary was compiled for (I386 or AMD64).
constexpr WORD SelfMachine()
{
#ifdef _WIN64
    return IMAGE_FILE_MACHINE_AMD64;
#else
    return IMAGE_FILE_MACHINE_I386;
#endif
}
constexpr bool SelfIs64Bit()
{
#ifdef _WIN64
    return true;
#else
    return false;
#endif
}

// RAII: disables WOW64 file system redirection on the CURRENT THREAD for the guard's lifetime.
// No-op unless the process is a WOW64 process. Must be destroyed on the same thread that created it.
// Inside the scope ONLY CreateFileW, GetFileAttributesW and FileMap::Open are allowed. Do not call
// anything that may load a DLL (LoadLibrary, delay-load thunks, first use of a lazily loaded API such as
// dbghelp, Shell APIs, CRT facilities that load on demand): the load would be resolved against the
// 64-bit System32 and fail or pick the wrong bitness. Keep the scope as small as possible.
class Wow64FsRedirectGuard {
public:
    Wow64FsRedirectGuard();
    ~Wow64FsRedirectGuard();
    bool Active() const { return m_active; }   // redirection really got disabled
    Wow64FsRedirectGuard(const Wow64FsRedirectGuard&) = delete;
    Wow64FsRedirectGuard& operator=(const Wow64FsRedirectGuard&) = delete;
private:
    PVOID m_old = nullptr;
    bool  m_active = false;
};

} // namespace util
