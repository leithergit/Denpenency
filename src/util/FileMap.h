// FileMap.h - RAII read-only file mapping with bounds-checked, SEH-protected access (T2).
// Namespace: util. No UI code.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>

namespace util {

// SEH-protected primitives (page-in errors on network/removable media, truncated files, ...).
// They never throw and never crash; they return false when the memory cannot be read.
bool SafeCopy(void* dst, const void* src, size_t n);
// Length of the NUL-terminated string at 'p' scanning at most 'maxLen' chars; false if no NUL found
// within maxLen or the memory is unreadable.
bool SafeStrLenA(const char* p, size_t maxLen, size_t* outLen);
bool SafeStrLenW(const wchar_t* p, size_t maxLen, size_t* outLen);

class FileMap {
public:
    FileMap() = default;
    ~FileMap() { Close(); }
    FileMap(const FileMap&) = delete;
    FileMap& operator=(const FileMap&) = delete;
    FileMap(FileMap&& o) noexcept { MoveFrom(o); }
    FileMap& operator=(FileMap&& o) noexcept { if (this != &o) { Close(); MoveFrom(o); } return *this; }

    // Maps the whole file read-only (share mode read|write|delete so the file is never locked against
    // other users). Returns false and sets LastError() on failure:
    //   missing file -> ERROR_FILE_NOT_FOUND / ERROR_PATH_NOT_FOUND, directory -> ERROR_ACCESS_DENIED,
    //   0-byte file  -> ERROR_FILE_INVALID (cannot be mapped), too big for this address space ->
    //   ERROR_FILE_TOO_LARGE. Long paths are handled (\\?\ added when necessary).
    bool Open(const std::wstring& path);
    // Unmaps the view. LastError() and Path() are intentionally kept (to query why an Open failed).
    void Close();

    bool IsOpen() const { return m_view != nullptr; }
    DWORD LastError() const { return m_err; }
    const std::wstring& Path() const { return m_path; }

    // Raw base of the view: NOT bounds checked, valid for exactly Size() bytes. Size() is the minimum of
    // the file size before mapping, after mapping and the accessible size of the view, so reading
    // [Data(), Data()+Size()) never runs past the view even if the file was truncated concurrently.
    // Prefer Ptr()/Read()/ReadAt(); the file may be rewritten by others while mapped (share-write),
    // so read each field once into a local instead of dereferencing the same location twice.
    const BYTE* Data() const { return m_view; }
    uint64_t Size() const { return m_size; }

    // Bounds check only: true when [off, off+n) lies inside the file (overflow safe).
    bool InRange(uint64_t off, uint64_t n) const { return m_view && off <= m_size && n <= m_size - off; }
    // Bounds-checked pointer into the view, nullptr when out of range. NOTE: dereferencing it can
    // still fault on I/O errors; use Read()/Probe() for untrusted regions or wrap in your own SEH.
    const BYTE* Ptr(uint64_t off, uint64_t n) const { return InRange(off, n) ? m_view + static_cast<size_t>(off) : nullptr; }

    // Copy out [off, off+n) with bounds + SEH protection.
    bool Read(uint64_t off, void* dst, size_t n) const;
    template <class T> bool ReadAt(uint64_t off, T* out) const { return Read(off, out, sizeof(T)); }
    // Touch the region to verify it is readable (SEH protected).
    bool Probe(uint64_t off, uint64_t n) const;
    // Read a NUL-terminated ANSI string starting at off (max maxLen chars, terminator must be inside
    // the file). Returns false on out of range / unterminated / unreadable.
    bool ReadCStrA(uint64_t off, size_t maxLen, std::string* out) const;
    bool ReadCStrW(uint64_t off, size_t maxLen, std::wstring* out) const;   // maxLen in wchar_t

private:
    void MoveFrom(FileMap& o)
    {
        m_view = o.m_view; m_size = o.m_size; m_err = o.m_err; m_path = std::move(o.m_path);
        o.m_view = nullptr; o.m_size = 0; o.m_err = 0;
    }
    const BYTE*  m_view = nullptr;
    uint64_t     m_size = 0;
    DWORD        m_err = 0;
    std::wstring m_path;
};

} // namespace util
