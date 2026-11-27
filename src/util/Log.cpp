// Log.cpp - see Log.h
#include "util/Log.h"
#include "util/Str.h"
#include "util/Path.h"
#include <cstdarg>

namespace util {

namespace {
SRWLOCK g_lock = SRWLOCK_INIT;
HANDLE g_file = INVALID_HANDLE_VALUE;
volatile LONG g_min = static_cast<LONG>(LogLevel::Debug);   // read lock-free (see Log())

struct Guard {
    Guard() { AcquireSRWLockExclusive(&g_lock); }
    ~Guard() { ReleaseSRWLockExclusive(&g_lock); }
};

void CloseLocked()
{
    if (g_file != INVALID_HANDLE_VALUE) { CloseHandle(g_file); g_file = INVALID_HANDLE_VALUE; }
}
}

void LogSetMinLevel(LogLevel lvl) { InterlockedExchange(&g_min, static_cast<LONG>(lvl)); }

bool LogSetFile(const wchar_t* path)
{
    Guard g;
    CloseLocked();
    if (!path || !*path) return true;
    HANDLE h = CreateFileW(ToFileApiPath(path).c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart == 0) {
        static const BYTE bom[3] = { 0xEF, 0xBB, 0xBF };
        DWORD w = 0;
        WriteFile(h, bom, 3, &w, nullptr);
    }
    g_file = h;
    return true;
}

void LogClose() { Guard g; CloseLocked(); }

void Log(LogLevel lvl, const wchar_t* fmt, ...)
{
    // Filter first: suppressed messages cost one interlocked read, no formatting and no clock query.
    if (static_cast<LONG>(lvl) < InterlockedCompareExchange(&g_min, 0, 0)) return;

    va_list ap;
    va_start(ap, fmt);
    std::wstring msg = FormatV(fmt, ap);
    va_end(ap);

    static const wchar_t tag[] = { L'D', L'I', L'W', L'E' };
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::wstring line = Format(L"[%02u:%02u:%02u.%03u] [%c] [T%lu] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                               tag[static_cast<int>(lvl) & 3], GetCurrentThreadId());
    line += msg;
    line += L"\r\n";

    Guard g;
    OutputDebugStringW(line.c_str());
    if (g_file != INVALID_HANDLE_VALUE) {
        std::string u8 = WideToUtf8(line);
        DWORD w = 0;
        WriteFile(g_file, u8.data(), static_cast<DWORD>(u8.size()), &w, nullptr);
    }
}

} // namespace util
