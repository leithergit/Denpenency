// Log.h - tiny thread-safe logger (T2): OutputDebugStringW always, optional UTF-8 log file.
// Namespace: util. Safe to call before LogSetFile (debug output only) and from any thread.
#pragma once
#include <windows.h>

namespace util {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

void LogSetMinLevel(LogLevel lvl);                       // default: Debug
// Opens (append) a log file; nullptr or L"" closes it. New files get a UTF-8 BOM. Returns false on failure.
bool LogSetFile(const wchar_t* path);
void LogClose();                                         // closes the file (debug output keeps working)
void Log(LogLevel lvl, const wchar_t* fmt, ...);         // printf-style, wide format

} // namespace util

#define DW_LOGD(...) ::util::Log(::util::LogLevel::Debug, __VA_ARGS__)
#define DW_LOGI(...) ::util::Log(::util::LogLevel::Info,  __VA_ARGS__)
#define DW_LOGW(...) ::util::Log(::util::LogLevel::Warn,  __VA_ARGS__)
#define DW_LOGE(...) ::util::Log(::util::LogLevel::Error, __VA_ARGS__)
