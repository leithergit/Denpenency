// Reg.cpp - see Reg.h
#include "util/Reg.h"
#include "util/Path.h"
#include <vector>

namespace util {

namespace {
struct KeyHolder {
    HKEY h = nullptr;
    ~KeyHolder() { if (h) RegCloseKey(h); }
    bool Open(HKEY root, const wchar_t* sub, REGSAM view)
    {
        return RegOpenKeyExW(root, sub, 0, KEY_READ | view, &h) == ERROR_SUCCESS;
    }
};

// Reads a value into a byte buffer; handles growth races. Returns false on error.
bool QueryRaw(HKEY h, const wchar_t* name, DWORD* type, std::vector<BYTE>* data)
{
    DWORD cb = 0;
    LONG r = RegQueryValueExW(h, name, nullptr, type, nullptr, &cb);
    if (r != ERROR_SUCCESS) return false;
    for (int i = 0; i < 4; ++i) {
        data->assign(static_cast<size_t>(cb) + sizeof(wchar_t) * 2, 0);   // slack for missing terminators
        DWORD got = cb;
        r = RegQueryValueExW(h, name, nullptr, type, data->data(), &got);
        if (r == ERROR_SUCCESS) { data->resize(got); return true; }
        if (r != ERROR_MORE_DATA) return false;
        cb = got > cb ? got : cb * 2;
    }
    return false;
}

bool DataToString(DWORD type, const std::vector<BYTE>& d, bool expandEnv, std::wstring* out)
{
    if (type != REG_SZ && type != REG_EXPAND_SZ && type != REG_MULTI_SZ) return false;
    size_t cch = d.size() / sizeof(wchar_t);
    const wchar_t* p = reinterpret_cast<const wchar_t*>(d.data());
    size_t len = 0;
    while (len < cch && p[len] != L'\0') ++len;      // value may or may not be NUL terminated
    std::wstring s(p, len);
    if (type == REG_EXPAND_SZ && expandEnv) s = ExpandEnv(s);
    *out = std::move(s);
    return true;
}
} // namespace

bool RegReadString(HKEY root, const wchar_t* subKey, const wchar_t* valueName, std::wstring* out, REGSAM view, bool expandEnv)
{
    if (!out) return false;
    KeyHolder k;
    if (!k.Open(root, subKey, view)) return false;
    DWORD type = 0;
    std::vector<BYTE> data;
    if (!QueryRaw(k.h, valueName, &type, &data)) return false;
    return DataToString(type, data, expandEnv, out);
}

bool RegReadDword(HKEY root, const wchar_t* subKey, const wchar_t* valueName, DWORD* out, REGSAM view)
{
    if (!out) return false;
    KeyHolder k;
    if (!k.Open(root, subKey, view)) return false;
    DWORD type = 0;
    std::vector<BYTE> data;
    if (!QueryRaw(k.h, valueName, &type, &data)) return false;
    if (type != REG_DWORD || data.size() < sizeof(DWORD)) return false;
    memcpy(out, data.data(), sizeof(DWORD));
    return true;
}

bool RegReadQword(HKEY root, const wchar_t* subKey, const wchar_t* valueName, unsigned long long* out, REGSAM view)
{
    if (!out) return false;
    KeyHolder k;
    if (!k.Open(root, subKey, view)) return false;
    DWORD type = 0;
    std::vector<BYTE> data;
    if (!QueryRaw(k.h, valueName, &type, &data)) return false;
    if (type == REG_QWORD && data.size() >= sizeof(unsigned long long)) { memcpy(out, data.data(), sizeof(unsigned long long)); return true; }
    if (type == REG_DWORD && data.size() >= sizeof(DWORD)) { DWORD v; memcpy(&v, data.data(), sizeof(v)); *out = v; return true; }
    return false;
}

bool RegKeyExists(HKEY root, const wchar_t* subKey, REGSAM view)
{
    KeyHolder k;
    return k.Open(root, subKey, view);
}

bool RegEnumStringValues(HKEY root, const wchar_t* subKey, std::vector<std::pair<std::wstring, std::wstring>>* out,
                         REGSAM view, bool expandEnv)
{
    if (!out) return false;
    out->clear();
    KeyHolder k;
    if (!k.Open(root, subKey, view)) return false;
    DWORD maxName = 0;
    if (RegQueryInfoKeyW(k.h, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &maxName, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
        return false;
    std::vector<wchar_t> name(static_cast<size_t>(maxName) + 2);
    for (DWORD i = 0;; ++i) {
        DWORD cch = static_cast<DWORD>(name.size());
        LONG r = RegEnumValueW(k.h, i, name.data(), &cch, nullptr, nullptr, nullptr, nullptr);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS) return false;
        std::wstring n(name.data(), cch);
        DWORD type = 0;
        std::vector<BYTE> data;
        std::wstring s;
        if (QueryRaw(k.h, n.c_str(), &type, &data) && DataToString(type, data, expandEnv, &s))
            out->emplace_back(std::move(n), std::move(s));
    }
    return true;
}

bool RegEnumSubKeys(HKEY root, const wchar_t* subKey, std::vector<std::wstring>* out, REGSAM view)
{
    if (!out) return false;
    out->clear();
    KeyHolder k;
    if (!k.Open(root, subKey, view)) return false;
    DWORD maxName = 0;
    if (RegQueryInfoKeyW(k.h, nullptr, nullptr, nullptr, nullptr, &maxName, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
        return false;
    std::vector<wchar_t> name(static_cast<size_t>(maxName) + 2);
    for (DWORD i = 0;; ++i) {
        DWORD cch = static_cast<DWORD>(name.size());
        LONG r = RegEnumKeyExW(k.h, i, name.data(), &cch, nullptr, nullptr, nullptr, nullptr);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS) return false;
        out->emplace_back(name.data(), cch);
    }
    return true;
}

} // namespace util
