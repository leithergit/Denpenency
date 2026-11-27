// KnownDlls.h - KnownDLLs lists (T5). Pure Win32 + STL, no UI. Namespace: global (PLAN §1.3).
//
// Source of the lists (in this order):
//   1. the kernel object directories the loader really uses, enumerated with NtOpenDirectoryObject +
//      NtQueryDirectoryObject (looked up with GetProcAddress, ntdll is never linked statically):
//        \KnownDlls    64-bit list on a 64-bit OS (x64 / ARM64 targets), the only list on a 32-bit OS
//        \KnownDlls32  32-bit list on a 64-bit OS (x86 targets under WOW64). Exists on Win7 too.
//      Only objects of type "Section" are taken (the "KnownDllPath" symbolic link is skipped).
//   2. fallback when the object directory cannot be opened / read: the registry value list
//      HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\KnownDLLs (DllDirectory / DllDirectory32
//      skipped, ".dll" appended when missing). The same names are used for both bitnesses then
//      (the real 32-bit list is a little shorter: no wow64*.dll), see KnownDllList::fromRegistry.
//
// Thread safety: both lists are created once per process (InitOnceExecuteOnce) and immutable afterwards;
// all functions may be called from any thread.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

struct KnownDllList {
    std::vector<std::wstring> names;   // file names as stored by the OS (original case), sorted case-insensitively
    bool fromRegistry = false;         // true = object directory not readable, registry fallback used
    bool available = false;            // false = no list at all (e.g. 64-bit list on a 32-bit OS)
    std::wstring objectDir;            // "\\KnownDlls" / "\\KnownDlls32" (empty for the registry fallback)
    std::wstring error;                // why the object directory could not be used (diagnostics)
};

namespace knowndlls {

// List for the given bitness of the TARGET (not of this process). want64 == true -> 64-bit list.
const KnownDllList& List(bool want64);
// List that applies to a target machine (IMAGE_FILE_MACHINE_*): I386 -> 32-bit list, others -> 64-bit list.
const KnownDllList& ListForMachine(WORD machine);
// Case-insensitive membership test. 'name' must be a plain file name ("kernel32.dll"); names with a path
// never match. A name without extension does not match (callers append ".dll" first, like the loader).
bool Contains(const KnownDllList& list, const std::wstring& name);
bool IsKnownDll(const std::wstring& name, WORD machine);

// Display / resolution directory of a list: 64-bit list -> %windir%\System32 (Sysnative in a 32-bit
// process: the path must be usable by this process), 32-bit list -> %windir%\SysWOW64 on a 64-bit OS.
// 'forDisplay' == true always gives %windir%\System32 for the 64-bit list (what the user / C# tool shows).
std::wstring Directory(bool want64, bool forDisplay = false);

// Low level, for tests / diagnostics: enumerates one object directory (e.g. L"\\KnownDlls").
bool EnumObjectDirectory(const wchar_t* dir, std::vector<std::wstring>* sections, std::wstring* err);
bool ReadRegistryList(std::vector<std::wstring>* names, std::wstring* err);

} // namespace knowndlls
