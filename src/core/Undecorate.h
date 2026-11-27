// Undecorate.h - C++ name undecoration through the SYSTEM dbghelp.dll, loaded at run time (T11).
//
//   * dbghelp is NEVER linked statically (check_deps.ps1 forbids it). It is loaded lazily, on the first request,
//     with LoadLibraryExW(GetSystemDirectoryW() + L"\dbghelp.dll", nullptr, LOAD_WITH_ALTERED_SEARCH_PATH): an
//     absolute System32 path (so a planted dbghelp.dll next to the exe or in the working directory is never
//     picked up), and with the altered search path the search for dbghelp's OWN dependent DLLs starts in System32
//     too (not in the exe directory). The library is never unloaded.
//   * UnDecorateSymbolNameW is used, UnDecorateSymbolName (ANSI) as a fallback; flags UNDNAME_COMPLETE (0).
//   * dbghelp is not thread-safe: every call is serialised by a process-wide lock (so any thread may call
//     this, the UI uses it from the UI thread). Results are cached (bounded; the cache is flushed when it
//     reaches kMaxCacheEntries entries or about 16 MB of heap (kMaxCacheBytes), whichever comes first).
//   * Degradation: when dbghelp (or both exports) is unavailable, or the name is not a decorated C++ name, or
//     the undecoration fails, the ORIGINAL name is returned and Available() says false for the first case.
//     dbghelp cuts a too-long result to cap-2 chars and returns cap-2, so an output with len >= cap-2 may be
//     truncated (only len <= cap-3 is accepted): it is retried with the bigger buffer (4096 -> 16384 -> 65536
//     chars) and finally rejected (original name); a truncated name is never returned or cached. Out of memory
//     in the one-time state creation degrades the same way (Available() false).
//   * Pure core code: no HWND, no ATL/WTL; usable from the command-line test tool.
#pragma once
#include <string>

namespace undecorate {

// True when dbghelp.dll could be loaded and exports an undecoration function (loads it on first use).
bool Available();

// True for names the C++ compiler decorated ("?" prefix; MSVC). Does not touch dbghelp.
bool LooksDecorated(const std::string& name);

// The undecorated name (UNDNAME_COMPLETE) of an MSVC-decorated export / import name, as UTF-16. Returns the
// original name (converted to UTF-16) when it is not decorated, when dbghelp is unavailable or when the
// undecoration fails. Thread-safe, cached.
std::wstring Name(const std::string& name);

// Same for a name that is already UTF-16.
std::wstring Name(const std::wstring& name);

// Like Name() but reports whether an undecoration really happened (the result differs from the input).
bool TryUndecorate(const std::string& name, std::wstring* out);

// Number of cached results (for tests).
size_t CacheSize();

}  // namespace undecorate
