// Path.h - path helpers (T2). Hand written (no PathCch*/shlwapi), Win7 SP1 compatible. Namespace: util.
// Separators: both '\' and '/' are accepted on input; outputs of the string-only helpers keep the
// input separators, FullPath()/NormalizeKey() produce '\'.
#pragma once
#include <windows.h>
#include <string>
#include <string_view>
#include <vector>

namespace util {

// ---- pure string operations (no file system access) ----
std::wstring BaseName(std::wstring_view path);       // "C:\a\b.dll" -> "b.dll"; "C:\a\" -> ""
std::wstring DirName(std::wstring_view path);        // "C:\a\b.dll" -> "C:\a"; "C:\b.dll" -> "C:\"; "b.dll" -> ""
std::wstring Extension(std::wstring_view path);      // ".dll" (with dot) or "" (taken from the base name)
std::wstring StripExtension(std::wstring_view path); // "C:\a\b.dll" -> "C:\a\b"
bool IsAbsolute(std::wstring_view path);             // "X:\..", "X:/..", "\\server\.." or "\\?\.."; NOT "\foo" / "C:foo"
std::wstring Combine(std::wstring_view dir, std::wstring_view name);   // joins with one '\'; absolute 'name' wins

// ---- "\\?\" handling ----
// "\\?\C:\x" -> "C:\x", "\\?\UNC\s\sh\x" -> "\\s\sh\x", NT form "\??\C:\x" -> "C:\x". Other forms unchanged.
std::wstring StripLongPrefix(std::wstring_view path);
// Adds "\\?\" (or "\\?\UNC\") to an ABSOLUTE, already normalized path. No-op if already prefixed.
std::wstring AddLongPrefix(std::wstring_view path);
// Full path (GetFullPathNameW) and add "\\?\" when the path is too long for legacy APIs.
// Use this when opening files that may have long names.
std::wstring ToFileApiPath(const std::wstring& path);

// ---- file system aware ----
// NOTE: relative paths are resolved against the PROCESS-WIDE current directory at call time, which other
// threads (e.g. UI file dialogs without OFN_NOCHANGEDIR) may change. Worker threads should be given
// absolute paths. NormalizeKey does not expand 8.3 short names ("PROGRA~1" and "Program Files" differ).
std::wstring FullPath(const std::wstring& path);     // GetFullPathNameW; "" on failure
// Canonical dictionary key: FullPath + StripLongPrefix + ASCII lower case.
std::wstring NormalizeKey(const std::wstring& path);
bool FileExists(const std::wstring& path);           // exists and is not a directory
bool DirExists(const std::wstring& path);

// ---- environment ----
std::wstring GetEnvVar(const wchar_t* name);          // "" if not set
std::wstring ExpandEnv(const std::wstring& s);        // ExpandEnvironmentStringsW
// Splits a PATH-like list on ';' (double quotes protect ';' and are removed; empty items and
// surrounding blanks are dropped).
std::vector<std::wstring> SplitPathList(std::wstring_view list);
std::vector<std::wstring> GetPathDirs();              // SplitPathList(%PATH%)

// ---- system directories ----
const std::wstring& WindowsDir();                     // e.g. "C:\Windows" (no trailing '\')
const std::wstring& System32Dir();                    // GetSystemDirectoryW; for a Win32 process on x64 this is the
                                                      // redirected (SysWOW64) view of "C:\Windows\System32"
// True if 'path' is strictly below the Windows directory (case-insensitive, long prefix tolerated).
bool IsUnderWindowsDir(const std::wstring& path);

// Directory that holds the system DLLs of a given target machine, as seen by THIS process.
// The result does not depend on the calling thread's WOW64 file system redirection state:
//   64-bit OS, x86 target (IMAGE_FILE_MACHINE_I386), any tool bitness -> %windir%\SysWOW64 (always)
//   64-bit OS, non-x86 target (AMD64, ARM64, ...), 64-bit tool        -> %windir%\System32
//   64-bit OS, non-x86 target, 32-bit tool (WOW64)                    -> %windir%\Sysnative
//   32-bit OS                                                         -> %windir%\System32
// 'machine' is an IMAGE_FILE_MACHINE_* value (I386 0x14c, AMD64 0x8664, ARM64 0xAA64, ...).
// Sysnative is a virtual alias that only exists for 32-bit processes and only while redirection is
// enabled on the calling thread; do not use it inside a Wow64FsRedirectGuard scope.
std::wstring SystemDirForMachine(WORD machine);
// Pure version for tests / what-if use (no OS queries except nothing; all inputs explicit).
std::wstring SystemDirFor(WORD machine, bool toolIs64Bit, bool osIs64Bit, const std::wstring& windir);

} // namespace util
