// Reg.h - read-only registry helpers (T2). Namespace: util. All functions return false on any error.
#pragma once
#include <windows.h>
#include <string>
#include <utility>
#include <vector>

namespace util {

// 'view' is OR-ed into the access mask: 0 (default view), KEY_WOW64_64KEY or KEY_WOW64_32KEY.
// REG_SZ / REG_EXPAND_SZ / REG_MULTI_SZ (first string) are accepted by RegReadString; with
// expandEnv=true REG_EXPAND_SZ values are expanded. REG_DWORD / REG_QWORD for the numeric readers.
bool RegReadString(HKEY root, const wchar_t* subKey, const wchar_t* valueName, std::wstring* out,
                   REGSAM view = 0, bool expandEnv = true);
bool RegReadDword(HKEY root, const wchar_t* subKey, const wchar_t* valueName, DWORD* out, REGSAM view = 0);
bool RegReadQword(HKEY root, const wchar_t* subKey, const wchar_t* valueName, unsigned long long* out, REGSAM view = 0);
bool RegKeyExists(HKEY root, const wchar_t* subKey, REGSAM view = 0);

// Enumerates all string values of a key as (name, data) pairs (e.g. Session Manager\KnownDLLs).
bool RegEnumStringValues(HKEY root, const wchar_t* subKey, std::vector<std::pair<std::wstring, std::wstring>>* out,
                         REGSAM view = 0, bool expandEnv = false);
bool RegEnumSubKeys(HKEY root, const wchar_t* subKey, std::vector<std::wstring>* out, REGSAM view = 0);

} // namespace util
