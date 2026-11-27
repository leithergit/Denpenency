// FileMap.cpp - see FileMap.h
#include "util/FileMap.h"
#include "util/Path.h"

namespace util {

// ---- SEH helpers: tiny, no objects with destructors in these functions ----
// Only I/O faults on the mapped view are swallowed; anything else (stack overflow, ...) keeps propagating.
static int SehFilter(DWORD code)
{
    return (code == EXCEPTION_IN_PAGE_ERROR || code == EXCEPTION_ACCESS_VIOLATION)
               ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

bool SafeCopy(void* dst, const void* src, size_t n)
{
    __try {
        memcpy(dst, src, n);
        return true;
    } __except (SehFilter(GetExceptionCode())) {
        return false;
    }
}

bool SafeStrLenA(const char* p, size_t maxLen, size_t* outLen)
{
    __try {
        for (size_t i = 0; i < maxLen; ++i) {
            if (p[i] == '\0') { *outLen = i; return true; }
        }
        return false;
    } __except (SehFilter(GetExceptionCode())) {
        return false;
    }
}

bool SafeStrLenW(const wchar_t* p, size_t maxLen, size_t* outLen)
{
    __try {
        for (size_t i = 0; i < maxLen; ++i) {
            if (p[i] == L'\0') { *outLen = i; return true; }
        }
        return false;
    } __except (SehFilter(GetExceptionCode())) {
        return false;
    }
}

static bool SafeTouch(const BYTE* p, size_t n)
{
    __try {
        volatile BYTE sink = 0;
        // one read per page plus the last byte
        for (size_t i = 0; i < n; i += 4096) sink = sink ^ p[i];
        if (n) sink = sink ^ p[n - 1];
        return true;
    } __except (SehFilter(GetExceptionCode())) {
        return false;
    }
}

// ---- FileMap ----
bool FileMap::Open(const std::wstring& path)
{
    Close();
    m_path = path;
    if (path.empty()) { m_err = ERROR_INVALID_PARAMETER; return false; }

    HANDLE hFile = CreateFileW(ToFileApiPath(path).c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) { m_err = GetLastError(); return false; }

    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(hFile, &sz)) { m_err = GetLastError(); CloseHandle(hFile); return false; }
    if (sz.QuadPart <= 0) { m_err = ERROR_FILE_INVALID; CloseHandle(hFile); return false; }   // 0 bytes: unmappable
    if (static_cast<unsigned long long>(sz.QuadPart) > static_cast<unsigned long long>(~size_t(0)) / 2) {
        m_err = ERROR_FILE_TOO_LARGE; CloseHandle(hFile); return false;
    }

    HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hMap) { m_err = GetLastError(); CloseHandle(hFile); return false; }

    void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (!view) m_err = GetLastError();
    CloseHandle(hMap);       // the view keeps the section alive
    if (!view) { CloseHandle(hFile); return false; }

    // The file is open with FILE_SHARE_WRITE, so it may have been truncated between the first
    // GetFileSizeEx and the section creation (the section then has the smaller size). While the view
    // exists the file can no longer shrink below the section size, so the size read now is reliable.
    // Take the smallest of: size before mapping, size now, and the accessible size of the view.
    uint64_t size = static_cast<uint64_t>(sz.QuadPart);
    LARGE_INTEGER sz2 = {};
    bool ok = GetFileSizeEx(hFile, &sz2) != 0;
    DWORD err2 = ok ? 0 : GetLastError();
    CloseHandle(hFile);
    if (ok && sz2.QuadPart >= 0 && static_cast<uint64_t>(sz2.QuadPart) < size) size = static_cast<uint64_t>(sz2.QuadPart);
    if (ok) {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (VirtualQuery(view, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.RegionSize < size)
            size = static_cast<uint64_t>(mbi.RegionSize);
    }
    if (!ok || size == 0) {
        m_err = ok ? ERROR_FILE_INVALID : err2;
        UnmapViewOfFile(view);
        return false;
    }

    m_view = static_cast<const BYTE*>(view);
    m_size = size;
    m_err = 0;
    return true;
}

void FileMap::Close()
{
    if (m_view) UnmapViewOfFile(m_view);
    m_view = nullptr;
    m_size = 0;
}

bool FileMap::Read(uint64_t off, void* dst, size_t n) const
{
    if (n == 0) return true;
    if (!dst || !InRange(off, n)) return false;
    return SafeCopy(dst, m_view + static_cast<size_t>(off), n);
}

bool FileMap::Probe(uint64_t off, uint64_t n) const
{
    if (n == 0) return InRange(off, 0);
    if (!InRange(off, n)) return false;
    return SafeTouch(m_view + static_cast<size_t>(off), static_cast<size_t>(n));
}

bool FileMap::ReadCStrA(uint64_t off, size_t maxLen, std::string* out) const
{
    if (out) out->clear();
    if (!m_view || off >= m_size) return false;
    uint64_t avail = m_size - off;
    size_t lim = avail < maxLen ? static_cast<size_t>(avail) : maxLen;
    size_t len = 0;
    const char* p = reinterpret_cast<const char*>(m_view + static_cast<size_t>(off));
    if (!SafeStrLenA(p, lim, &len)) return false;
    if (out) {
        out->resize(len);
        if (len && !SafeCopy(&(*out)[0], p, len)) { out->clear(); return false; }
    }
    return true;
}

bool FileMap::ReadCStrW(uint64_t off, size_t maxLen, std::wstring* out) const
{
    if (out) out->clear();
    if (!m_view || off >= m_size) return false;
    uint64_t avail = (m_size - off) / sizeof(wchar_t);
    size_t lim = avail < maxLen ? static_cast<size_t>(avail) : maxLen;
    size_t len = 0;
    const wchar_t* p = reinterpret_cast<const wchar_t*>(m_view + static_cast<size_t>(off));   // may be unaligned on odd offsets; x86/x64 tolerate it
    if (!SafeStrLenW(p, lim, &len)) return false;
    if (out) {
        out->resize(len);
        if (len && !SafeCopy(&(*out)[0], p, len * sizeof(wchar_t))) { out->clear(); return false; }
    }
    return true;
}

} // namespace util
