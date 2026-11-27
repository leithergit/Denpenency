// Dialogs.cpp - Settings, Search Folders, Properties and About dialogs (T13). See Dialogs.h.
// Layouts live in res\dialogs.rc2 (dialog units only, so they scale with the DPI). The two dialogs that
// make sense resizable (Search Folders, Properties) use WTL::CDialogResize. Contract with the frame
// (FrameHost.h): Settings::Get() is written (and saved) BEFORE ShowSettings / ShowSearchFolders return true.
#include "Dialogs.h"
#include "Wtl.h"
#include "resource.h"
#include "dialogs_ids.h"
#include "Settings.h"
#include "util/Path.h"
#include "util/Str.h"
#include "Dpi.h"
#include "Icons.h"
#include "Clipboard.h"
#include "FrameHost.h"
#include "Document.h"
#include "core/PeFile.h"
#include <shlobj.h>
#include <commdlg.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <vector>

namespace Dialogs {
namespace {

const wchar_t kAppCaption[] = L"Dependencies";

// ------------------------------------------------------------------ small helpers

std::wstring Fmt(const wchar_t* fmt, ...)
{
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    return buf;
}

std::wstring WindowText(HWND hWnd)
{
    int n = ::GetWindowTextLengthW(hWnd);
    if (n <= 0) return L"";
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    int got = ::GetWindowTextW(hWnd, &s[0], n + 1);
    s.resize(got > 0 ? static_cast<size_t>(got) : 0);
    return s;
}

std::wstring Trim(const std::wstring& s)
{
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == L' ' || s[b] == L'\t')) ++b;
    while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t')) --e;
    return s.substr(b, e - b);
}

std::wstring Unquote(const std::wstring& in)
{
    std::wstring s = Trim(in);
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') s = Trim(s.substr(1, s.size() - 2));
    return s;
}

// Drops surrounding quotes and trailing backslashes (but keeps "C:\" and "\\").
std::wstring NormalizeFolder(const std::wstring& in)
{
    std::wstring s = Unquote(in);
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

// T17b1-fix1: compares the EXPANDED texts ("%WINDIR%\system32" == "C:\Windows\System32"), case-insensitively, like the
// analysis does (AnalysisSettings::operator==). The text itself is still stored as typed.
bool SameText(const std::wstring& a, const std::wstring& b)
{
    const std::wstring ea = util::ExpandEnv(a);
    const std::wstring eb = util::ExpandEnv(b);
    // T17 (review_T17b1 optional 3): ASCII folding, the same as AnalysisSettings::operator== (util::EqualNoCase), so the
    // dialog and the document snapshot agree on what counts as changed.
    return util::EqualNoCase(std::wstring_view(ea), std::wstring_view(eb));
}

bool SameList(const std::vector<std::wstring>& a, const std::vector<std::wstring>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!SameText(a[i], b[i])) return false;
    return true;
}

bool DirExists(const std::wstring& p)
{
    DWORD a = ::GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool FileExists(const std::wstring& p)
{
    DWORD a = ::GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void Warn(HWND owner, const std::wstring& text)
{
    ::MessageBoxW(owner, text.c_str(), kAppCaption, MB_OK | MB_ICONWARNING);
}

std::wstring AnsiToWide(const char* s)
{
    int n = ::MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w(static_cast<size_t>(n) - 1, L'\0');
    ::MultiByteToWideChar(CP_ACP, 0, s, -1, &w[0], n);
    return w;
}

int CALLBACK BrowseCallback(HWND hWnd, UINT msg, LPARAM, LPARAM data)
{
    if (msg == BFFM_INITIALIZED && data != 0)
        ::SendMessageW(hWnd, BFFM_SETSELECTIONW, TRUE, data);
    return 0;
}

// Folder picker (SHBrowseForFolder works on Win7 and later without any extra import).
bool BrowseFolder(HWND owner, const wchar_t* title, std::wstring& folder)
{
    HRESULT hrInit = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t display[1024] = L"";
    BROWSEINFOW bi = {};
    bi.hwndOwner = owner;
    bi.pszDisplayName = display;
    bi.lpszTitle = title;
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    bi.lpfn = BrowseCallback;
    bi.lParam = folder.empty() ? 0 : reinterpret_cast<LPARAM>(folder.c_str());
    PIDLIST_ABSOLUTE pidl = ::SHBrowseForFolderW(&bi);
    bool ok = false;
    if (pidl) {
        wchar_t path[1024] = L"";
        if (::SHGetPathFromIDListW(pidl, path) && path[0]) { folder = path; ok = true; }
        ::CoTaskMemFree(pidl);
    }
    if (SUCCEEDED(hrInit)) ::CoUninitialize();
    return ok;
}

bool BrowseFile(HWND owner, std::wstring& file)
{
    wchar_t buf[1024] = L"";
    if (file.size() < _countof(buf)) wcsncpy_s(buf, file.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Programs (*.exe)\0*.exe\0All files (*.*)\0*.*\0\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = _countof(buf);
    ofn.lpstrTitle = L"Select the PE viewer";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER;
    if (!::GetOpenFileNameW(&ofn)) return false;
    file = buf;
    return true;
}

std::wstring SaveFailText(const wchar_t* what)
{
    const std::wstring& ini = Settings::IniPath();
    return std::wstring(what) + L" could not be written to:\n" +
           (ini.empty() ? std::wstring(L"(no writable location)") : ini) + L"\n\nThey apply to this session only.";
}

// ------------------------------------------------------------------ Settings

class CSettingsDlg : public ATL::CDialogImpl<CSettingsDlg>
{
public:
    enum { IDD = IDD_SETTINGS };

    bool m_changed = false;

    BEGIN_MSG_MAP(CSettingsDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        COMMAND_ID_HANDLER(IDOK, OnOk)
        COMMAND_ID_HANDLER(IDCANCEL, OnCancel)
        COMMAND_ID_HANDLER(IDC_SET_FONT_CHOOSE, OnFontChoose)
        COMMAND_ID_HANDLER(IDC_SET_FONT_DEFAULT, OnFontDefault)
        COMMAND_ID_HANDLER(IDC_SET_VIEWER_BROWSE, OnViewerBrowse)
    END_MSG_MAP()

    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        const Settings::Data& s = Settings::Get();
        this->CenterWindow(this->GetParent());
        int id = IDC_SET_TREE_DIRECT;
        if (s.treeBuild == Settings::kChildOnly) id = IDC_SET_TREE_CHILD;
        else if (s.treeBuild == Settings::kRecursive) id = IDC_SET_TREE_RECURSIVE;
        this->CheckRadioButton(IDC_SET_TREE_CHILD, IDC_SET_TREE_RECURSIVE, id);
        this->CheckDlgButton(IDC_SET_UNDECORATE, s.undecorate ? BST_CHECKED : BST_UNCHECKED);
        this->CheckDlgButton(IDC_SET_FULLPATHS, s.fullPaths ? BST_CHECKED : BST_UNCHECKED);
        m_face = s.listFontFace;
        m_size = s.listFontSize;
        UpdateFontText();
        this->SetDlgItemText(IDC_SET_VIEWER_EDIT, s.peViewerPath.c_str());
        return TRUE;
    }

    LRESULT OnCancel(WORD, WORD, HWND, BOOL&)
    {
        this->EndDialog(IDCANCEL);
        return 0;
    }

    LRESULT OnFontChoose(WORD, WORD, HWND, BOOL&)
    {
        LOGFONTW lf = {};
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfWeight = FW_NORMAL;
        lf.lfHeight = -::MulDiv(m_size, static_cast<int>(Dpi::ForSystem()), 72);
        wcsncpy_s(lf.lfFaceName, m_face.empty() ? L"Segoe UI" : m_face.c_str(), _TRUNCATE);
        WTL::CFontDialog dlg(&lf, CF_SCREENFONTS | CF_NOVERTFONTS | CF_LIMITSIZE | CF_FORCEFONTEXIST, nullptr, m_hWnd);
        dlg.m_cf.nSizeMin = 6;
        dlg.m_cf.nSizeMax = 36;
        if (dlg.DoModal(m_hWnd) == IDOK) {
            std::wstring face = dlg.m_lf.lfFaceName;
            int pt = (dlg.m_cf.iPointSize + 5) / 10;
            if (!face.empty() && face.size() < LF_FACESIZE) {
                m_face = face;
                m_size = (std::min)(36, (std::max)(6, pt));
                UpdateFontText();
            }
        }
        return 0;
    }

    LRESULT OnFontDefault(WORD, WORD, HWND, BOOL&)
    {
        m_face.clear();
        m_size = 9;
        UpdateFontText();
        return 0;
    }

    LRESULT OnViewerBrowse(WORD, WORD, HWND, BOOL&)
    {
        std::wstring p = Unquote(WindowText(this->GetDlgItem(IDC_SET_VIEWER_EDIT)));
        if (BrowseFile(m_hWnd, p)) this->SetDlgItemText(IDC_SET_VIEWER_EDIT, p.c_str());
        return 0;
    }

    LRESULT OnOk(WORD, WORD, HWND, BOOL&)
    {
        std::wstring viewer = Unquote(WindowText(this->GetDlgItem(IDC_SET_VIEWER_EDIT)));
        if (viewer.size() >= Settings::kMaxPathText) {
            Warn(m_hWnd, L"The PE viewer path is too long.");
            ::SetFocus(this->GetDlgItem(IDC_SET_VIEWER_EDIT));
            return 0;
        }
        if (!viewer.empty() && !FileExists(viewer)) {
            Warn(m_hWnd, L"The PE viewer file does not exist:\n" + viewer);
            ::SetFocus(this->GetDlgItem(IDC_SET_VIEWER_EDIT));
            return 0;
        }

        int build = Settings::kRecursiveOnlyOnDirectImports;
        if (this->IsDlgButtonChecked(IDC_SET_TREE_CHILD) == BST_CHECKED) build = Settings::kChildOnly;
        else if (this->IsDlgButtonChecked(IDC_SET_TREE_RECURSIVE) == BST_CHECKED) build = Settings::kRecursive;
        bool undecorate = this->IsDlgButtonChecked(IDC_SET_UNDECORATE) == BST_CHECKED;
        bool fullPaths = this->IsDlgButtonChecked(IDC_SET_FULLPATHS) == BST_CHECKED;

        Settings::Data& s = Settings::Get();
        m_changed = s.treeBuild != build || s.undecorate != undecorate || s.fullPaths != fullPaths ||
                    s.listFontFace != m_face || s.listFontSize != m_size || s.peViewerPath != viewer;
        if (m_changed) {
            s.treeBuild = build;
            s.undecorate = undecorate;
            s.fullPaths = fullPaths;
            s.listFontFace = m_face;
            s.listFontSize = m_size;
            s.peViewerPath = viewer;
            if (!Settings::Save()) Warn(m_hWnd, SaveFailText(L"The settings"));
        }
        this->EndDialog(IDOK);
        return 0;
    }

private:
    void UpdateFontText()
    {
        std::wstring t = m_face.empty() ? std::wstring(L"System UI font (default)") : Fmt(L"%s, %d pt", m_face.c_str(), m_size);
        this->SetDlgItemText(IDC_SET_FONT_TEXT, t.c_str());
    }

    std::wstring m_face;
    int m_size = 9;
};

// ------------------------------------------------------------------ Search Folders

class CSearchFoldersDlg : public ATL::CDialogImpl<CSearchFoldersDlg>, public WTL::CDialogResize<CSearchFoldersDlg>
{
public:
    enum { IDD = IDD_SEARCHFOLDERS };

    bool m_changed = false;

    BEGIN_MSG_MAP(CSearchFoldersDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        COMMAND_ID_HANDLER(IDOK, OnOk)
        COMMAND_ID_HANDLER(IDCANCEL, OnCancel)
        COMMAND_HANDLER(IDC_SF_LIST, LBN_SELCHANGE, OnSelChange)
        COMMAND_ID_HANDLER(IDC_SF_ADD, OnAdd)
        COMMAND_ID_HANDLER(IDC_SF_REMOVE, OnRemove)
        COMMAND_ID_HANDLER(IDC_SF_UP, OnUp)
        COMMAND_ID_HANDLER(IDC_SF_DOWN, OnDown)
        COMMAND_ID_HANDLER(IDC_SF_WORKDIR_BROWSE, OnWorkBrowse)
        CHAIN_MSG_MAP(WTL::CDialogResize<CSearchFoldersDlg>)
    END_MSG_MAP()

    BEGIN_DLGRESIZE_MAP(CSearchFoldersDlg)
        DLGRESIZE_CONTROL(IDC_SF_HINT, DLSZ_SIZE_X)
        DLGRESIZE_CONTROL(IDC_SF_LIST, DLSZ_SIZE_X | DLSZ_SIZE_Y)
        DLGRESIZE_CONTROL(IDC_SF_ADD, DLSZ_MOVE_X)
        DLGRESIZE_CONTROL(IDC_SF_REMOVE, DLSZ_MOVE_X)
        DLGRESIZE_CONTROL(IDC_SF_UP, DLSZ_MOVE_X)
        DLGRESIZE_CONTROL(IDC_SF_DOWN, DLSZ_MOVE_X)
        DLGRESIZE_CONTROL(IDC_SF_WORKDIR_LABEL, DLSZ_SIZE_X | DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDC_SF_WORKDIR_EDIT, DLSZ_SIZE_X | DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDC_SF_WORKDIR_BROWSE, DLSZ_MOVE_X | DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDOK, DLSZ_MOVE_X | DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDCANCEL, DLSZ_MOVE_X | DLSZ_MOVE_Y)
    END_DLGRESIZE_MAP()

    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        const Settings::Data& s = Settings::Get();
        this->CenterWindow(this->GetParent());
        m_list = this->GetDlgItem(IDC_SF_LIST);
        m_folders = s.searchFolders;
        for (const std::wstring& f : m_folders) m_list.AddString(f.c_str());
        UpdateExtent();
        if (!m_folders.empty()) m_list.SetCurSel(0);
        this->SetDlgItemText(IDC_SF_WORKDIR_EDIT, s.workingDir.c_str());
        UpdateButtons();
        this->DlgResize_Init();
        return TRUE;
    }

    LRESULT OnCancel(WORD, WORD, HWND, BOOL&)
    {
        this->EndDialog(IDCANCEL);
        return 0;
    }

    LRESULT OnSelChange(WORD, WORD, HWND, BOOL&)
    {
        UpdateButtons();
        return 0;
    }

    LRESULT OnAdd(WORD, WORD, HWND, BOOL&)
    {
        std::wstring dir;
        if (!BrowseFolder(m_hWnd, L"Select a folder to search for dependencies", dir)) return 0;
        dir = NormalizeFolder(dir);
        if (dir.empty()) return 0;
        for (size_t i = 0; i < m_folders.size(); ++i) {
            if (SameText(m_folders[i], dir)) {   // already there: just select it
                m_list.SetCurSel(static_cast<int>(i));
                UpdateButtons();
                return 0;
            }
        }
        if (static_cast<int>(m_folders.size()) >= Settings::kMaxSearchFolders) {
            Warn(m_hWnd, Fmt(L"At most %d search folders are supported.", Settings::kMaxSearchFolders));
            return 0;
        }
        m_folders.push_back(dir);
        int idx = m_list.AddString(dir.c_str());
        m_list.SetCurSel(idx);
        UpdateExtent();
        UpdateButtons();
        return 0;
    }

    LRESULT OnRemove(WORD, WORD, HWND, BOOL&)
    {
        int i = m_list.GetCurSel();
        if (i < 0 || i >= static_cast<int>(m_folders.size())) return 0;
        m_folders.erase(m_folders.begin() + i);
        m_list.DeleteString(static_cast<UINT>(i));
        int n = static_cast<int>(m_folders.size());
        if (n > 0) m_list.SetCurSel(i < n ? i : n - 1);
        UpdateExtent();
        UpdateButtons();
        return 0;
    }

    LRESULT OnUp(WORD, WORD, HWND, BOOL&) { Move(-1); return 0; }
    LRESULT OnDown(WORD, WORD, HWND, BOOL&) { Move(+1); return 0; }

    LRESULT OnWorkBrowse(WORD, WORD, HWND, BOOL&)
    {
        std::wstring dir = NormalizeFolder(WindowText(this->GetDlgItem(IDC_SF_WORKDIR_EDIT)));
        if (BrowseFolder(m_hWnd, L"Select the working directory", dir))
            this->SetDlgItemText(IDC_SF_WORKDIR_EDIT, NormalizeFolder(dir).c_str());
        return 0;
    }

    LRESULT OnOk(WORD, WORD, HWND, BOOL&)
    {
        std::wstring work = NormalizeFolder(WindowText(this->GetDlgItem(IDC_SF_WORKDIR_EDIT)));
        // T17b1 (test_T9 M3): the text is stored as typed (%VAR% stays a variable), but %VAR% must be expanded
        // for the existence check - the consumers expand it as well.
        if (work.size() >= Settings::kMaxPathText || (!work.empty() && !DirExists(util::ExpandEnv(work)))) {
            Warn(m_hWnd, L"The working directory does not exist:\n" + work);
            ::SetFocus(this->GetDlgItem(IDC_SF_WORKDIR_EDIT));
            return 0;
        }
        Settings::Data& s = Settings::Get();
        // T17b1 (test_T9 M4): Windows paths are case-insensitive - "C:\Tools" -> "c:\tools" is not a change
        // (no needless re-analysis prompt); the new spelling is still stored.
        // T17b1-fix1: the comparison expands %VAR% (SameText), so a pure re-spelling is "not changed" for the frame, but
        // the new spelling is stored (and saved) as typed.
        m_changed = !SameList(s.searchFolders, m_folders) || !SameText(s.workingDir, work);
        if (s.searchFolders != m_folders || s.workingDir != work) {
            s.searchFolders = m_folders;
            s.workingDir = work;
            if (!Settings::Save()) Warn(m_hWnd, SaveFailText(L"The search folders"));
        }
        this->EndDialog(IDOK);
        return 0;
    }

private:
    void Move(int delta)
    {
        int i = m_list.GetCurSel();
        int j = i + delta;
        int n = static_cast<int>(m_folders.size());
        if (i < 0 || j < 0 || i >= n || j >= n) return;
        std::swap(m_folders[static_cast<size_t>(i)], m_folders[static_cast<size_t>(j)]);
        m_list.DeleteString(static_cast<UINT>(i));
        m_list.InsertString(j, m_folders[static_cast<size_t>(j)].c_str());
        m_list.SetCurSel(j);
        UpdateButtons();
    }

    void UpdateButtons()
    {
        int i = m_list.GetCurSel();
        int n = static_cast<int>(m_folders.size());
        bool sel = i >= 0 && i < n;
        ::EnableWindow(this->GetDlgItem(IDC_SF_REMOVE), sel);
        ::EnableWindow(this->GetDlgItem(IDC_SF_UP), sel && i > 0);
        ::EnableWindow(this->GetDlgItem(IDC_SF_DOWN), sel && i + 1 < n);
    }

    void UpdateExtent()   // horizontal scroll bar for long paths
    {
        HDC dc = ::GetDC(m_list);
        HFONT old = static_cast<HFONT>(::SelectObject(dc, m_list.GetFont()));
        int w = 0;
        for (const std::wstring& f : m_folders) {
            SIZE sz = {};
            ::GetTextExtentPoint32W(dc, f.c_str(), static_cast<int>(f.size()), &sz);
            w = (std::max)(w, static_cast<int>(sz.cx));
        }
        ::SelectObject(dc, old);
        ::ReleaseDC(m_list, dc);
        m_list.SetHorizontalExtent(w + 8);
    }

    WTL::CListBox m_list;
    std::vector<std::wstring> m_folders;
};

// ------------------------------------------------------------------ Properties

struct Row {
    std::wstring key, value;
};

std::wstring FormatLocalTime(const FILETIME& ft)
{
    FILETIME lt = {};
    SYSTEMTIME st = {};
    if (!::FileTimeToLocalFileTime(&ft, &lt) || !::FileTimeToSystemTime(&lt, &st)) return L"?";
    wchar_t d[64] = L"", t[64] = L"";
    ::GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr, d, _countof(d));
    ::GetTimeFormatW(LOCALE_USER_DEFAULT, 0, &st, nullptr, t, _countof(t));
    return std::wstring(d) + L" " + t;
}

std::wstring FormatUtcStamp(DWORD stamp)
{
    if (stamp == 0) return L"0";
    ULONGLONG ticks = static_cast<ULONGLONG>(stamp) * 10000000ULL + 116444736000000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFu);
    ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    SYSTEMTIME st = {};
    if (!::FileTimeToSystemTime(&ft, &st)) return Fmt(L"0x%08X", stamp);
    return Fmt(L"%04u-%02u-%02u %02u:%02u:%02u UTC (0x%08X)", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, stamp);
}

std::wstring FormatSize(ULONGLONG n)
{
    if (n < 1024) return Fmt(L"%llu bytes", n);
    return Fmt(L"%llu bytes (%.1f KB)", n, static_cast<double>(n) / 1024.0);
}

std::wstring AttrText(DWORD a)
{
    std::wstring s;
    if (a & FILE_ATTRIBUTE_READONLY) s += L"Read-only ";
    if (a & FILE_ATTRIBUTE_HIDDEN) s += L"Hidden ";
    if (a & FILE_ATTRIBUTE_SYSTEM) s += L"System ";
    if (a & FILE_ATTRIBUTE_ARCHIVE) s += L"Archive ";
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) s += L"Reparse-point ";
    if (a & FILE_ATTRIBUTE_COMPRESSED) s += L"Compressed ";
    if (a & FILE_ATTRIBUTE_ENCRYPTED) s += L"Encrypted ";
    return s.empty() ? std::wstring(L"Normal") : Trim(s);
}

std::wstring DllCharsText(WORD c)
{
    static const struct { WORD bit; const wchar_t* name; } kFlags[] = {
        { 0x0020, L"HighEntropyVA" }, { 0x0040, L"DynamicBase (ASLR)" }, { 0x0080, L"ForceIntegrity" },
        { 0x0100, L"NX compatible (DEP)" }, { 0x0200, L"NoIsolation" }, { 0x0400, L"NoSEH" }, { 0x0800, L"NoBind" },
        { 0x1000, L"AppContainer" }, { 0x2000, L"WDM driver" }, { 0x4000, L"Control Flow Guard" },
        { 0x8000, L"TerminalServerAware" },
    };
    std::wstring s = Fmt(L"0x%04X", c);
    std::wstring names;
    for (const auto& f : kFlags)
        if (c & f.bit) names += (names.empty() ? L"" : L", ") + std::wstring(f.name);
    return names.empty() ? s : s + L"  (" + names + L")";
}

std::wstring SectionFlagsText(DWORD c)
{
    std::wstring s;
    if (c & IMAGE_SCN_MEM_READ) s += L'R';
    if (c & IMAGE_SCN_MEM_WRITE) s += L'W';
    if (c & IMAGE_SCN_MEM_EXECUTE) s += L'X';
    if (c & IMAGE_SCN_CNT_CODE) s += L" code";
    if (c & IMAGE_SCN_CNT_INITIALIZED_DATA) s += L" data";
    if (c & IMAGE_SCN_CNT_UNINITIALIZED_DATA) s += L" bss";
    return s;
}

// Reads the VERSIONINFO resource of 'path' into rows (nothing is added when there is none).
void AddVersionRows(const std::wstring& path, std::vector<Row>& rows)
{
    DWORD dummy = 0;
    DWORD size = ::GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (size == 0 || size > (16u << 20)) return;
    std::vector<BYTE> buf(size);
    if (!::GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return;

    rows.push_back({ L"Version information", L"" });
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (::VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &len) && ffi && len >= sizeof(VS_FIXEDFILEINFO)) {
        rows.push_back({ L"File version", Fmt(L"%u.%u.%u.%u", HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                                              HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS)) });
        rows.push_back({ L"Product version", Fmt(L"%u.%u.%u.%u", HIWORD(ffi->dwProductVersionMS), LOWORD(ffi->dwProductVersionMS),
                                                 HIWORD(ffi->dwProductVersionLS), LOWORD(ffi->dwProductVersionLS)) });
    }

    struct Lang { WORD lang, cp; };
    std::vector<Lang> langs;
    WORD* tr = nullptr;
    if (::VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&tr), &len) && tr && len >= 4)
        langs.push_back({ tr[0], tr[1] });
    langs.push_back({ 0x0409, 0x04B0 });
    langs.push_back({ 0x0409, 0x04E4 });
    langs.push_back({ 0x0000, 0x04B0 });

    static const wchar_t* const kKeys[] = { L"CompanyName", L"FileDescription", L"FileVersion", L"InternalName", L"LegalCopyright",
                                            L"OriginalFilename", L"ProductName", L"ProductVersion", L"Comments" };
    for (const Lang& l : langs) {
        bool any = false;
        for (const wchar_t* key : kKeys) {
            wchar_t sub[96];
            _snwprintf_s(sub, _countof(sub), _TRUNCATE, L"\\StringFileInfo\\%04x%04x\\%s", l.lang, l.cp, key);
            wchar_t* val = nullptr;
            UINT vl = 0;
            if (::VerQueryValueW(buf.data(), sub, reinterpret_cast<LPVOID*>(&val), &vl) && val && vl > 0 && val[0]) {
                rows.push_back({ key, std::wstring(val, wcsnlen(val, vl)) });
                any = true;
            }
        }
        if (any) break;
    }
}

void AddPeRows(const std::wstring& path, std::vector<Row>& rows)
{
    PeFile pe;
    std::wstring err;
    rows.push_back({ L"PE headers", L"" });
    if (!pe.Load(path, &err)) {
        rows.push_back({ L"Status", err.empty() ? std::wstring(L"Not a valid PE file") : err });
        if (!pe.HeadersValid()) return;   // otherwise show what was parsed before the failure
    }
    const PeInfo& i = pe.Info();
    rows.push_back({ L"Machine", Fmt(L"%s (0x%04X)", PeFile::MachineName(i.machine), i.machine) });
    rows.push_back({ L"Format", Fmt(L"%s, %s%s", i.is64 ? L"PE32+ (64-bit)" : L"PE32 (32-bit)", i.isDll ? L"DLL" : L"EXE",
                                    i.isDotNet ? L", .NET (CLR)" : L"") });
    rows.push_back({ L"Subsystem", Fmt(L"%s (%u)", PeFile::SubsystemName(i.subsystem), static_cast<unsigned>(i.subsystem)) });
    rows.push_back({ L"Characteristics", Fmt(L"0x%04X", i.characteristics) });
    rows.push_back({ L"DLL characteristics", DllCharsText(i.dllCharacteristics) });
    rows.push_back({ L"Timestamp", FormatUtcStamp(i.timeDateStamp) });
    rows.push_back({ L"Image base", Fmt(L"0x%llX", i.imageBase) });
    rows.push_back({ L"Entry point (RVA)", Fmt(L"0x%08X", i.entryPoint) });
    rows.push_back({ L"Size of image", Fmt(L"0x%X (%u bytes)", i.sizeOfImage, i.sizeOfImage) });
    rows.push_back({ L"Checksum", Fmt(L"0x%08X", i.checksum) });
    rows.push_back({ L"Linker version", Fmt(L"%u.%u", static_cast<unsigned>(i.majorLinkerVersion), static_cast<unsigned>(i.minorLinkerVersion)) });
    rows.push_back({ L"OS version", Fmt(L"%u.%u", static_cast<unsigned>(i.majorOsVersion), static_cast<unsigned>(i.minorOsVersion)) });
    rows.push_back({ L"Image version", Fmt(L"%u.%u", static_cast<unsigned>(i.majorImageVersion), static_cast<unsigned>(i.minorImageVersion)) });
    rows.push_back({ L"Subsystem version", Fmt(L"%u.%u", static_cast<unsigned>(i.majorSubsystemVersion), static_cast<unsigned>(i.minorSubsystemVersion)) });
    if (i.isDotNet)
        rows.push_back({ L"CLR runtime", Fmt(L"%u.%u (flags 0x%X)", static_cast<unsigned>(i.clrMajorRuntime),
                                             static_cast<unsigned>(i.clrMinorRuntime), i.clrFlags) });
    if (!i.exportDllName.empty())
        rows.push_back({ L"Export name", AnsiToWide(i.exportDllName.c_str()) });

    size_t statics = 0, delays = 0;
    for (const PeImportModule& m : pe.Imports()) {
        if (m.delayLoad) ++delays; else ++statics;
    }
    rows.push_back({ L"Imported modules", Fmt(L"%zu static, %zu delay-load", statics, delays) });
    rows.push_back({ L"Exported functions", Fmt(L"%u (%zu stored entries)", pe.NumberOfExportFunctions(), pe.Exports().size()) });
    rows.push_back({ L"Embedded manifest", i.manifestId ? Fmt(L"yes (resource id %u)", i.manifestId) : std::wstring(L"no") });

    for (const PeSection& s : pe.Sections()) {
        rows.push_back({ L"Section " + AnsiToWide(s.name),
                         Fmt(L"VA 0x%X  VSize 0x%X  Raw 0x%X  Flags 0x%08X  %s", s.virtualAddress, s.virtualSize, s.sizeOfRawData,
                             s.characteristics, SectionFlagsText(s.characteristics).c_str()) });
    }
    std::wstring incomplete;
    auto flag = [&incomplete](bool complete, const wchar_t* what) {
        if (complete) return;
        if (!incomplete.empty()) incomplete += L", ";
        incomplete += what;
    };
    flag(pe.ImportsComplete(), L"imports");
    flag(pe.DelayImportsComplete(), L"delay imports");
    flag(pe.ExportsComplete(), L"exports");
    flag(pe.ResourcesComplete(), L"resources");
    flag(pe.ClrComplete(), L"CLR header");
    flag(pe.BoundImportsComplete(), L"bound imports");
    if (!incomplete.empty()) rows.push_back({ L"Incomplete", incomplete });
    size_t shown = 0;
    for (const std::wstring& e : pe.Errors()) {
        if (++shown > 8) { rows.push_back({ L"Parse problem", L"..." }); break; }
        rows.push_back({ L"Parse problem", e });
    }
}

// Finds the file for a module name: an existing path as given, else the analysed file's directory, the user
// search folders, then the default search order (application / system directories, PATH).
// T20 (I9 strict): the document is the one of the CALLER's view ('host' = the pane's Host(), i.e. its own DocView),
// never the published view of GetFrameHost(). A null 'host' (no pane context) uses no document at all.
std::wstring ResolveModule(IFrameHost* host, const std::wstring& module)
{
    if (module.empty()) return L"";
    // T17b1 (review_T13 #5 / #10): a module of the analysed graph is found through the model (full path, exactly the
    // file the analysis used - also a System32 / SysWOW64 file a 32-bit GUI on 64-bit Windows would not see through
    // SearchPathW's WOW64 redirection). Placeholders have no path and fall through to the search below.
    Document* const doc = host ? host->CurrentDocument() : nullptr;   // valid until the next kDocClosing; used right now
    if (doc) {
        if (const ModuleInfo* mi = doc->FindModule(module)) {
            if (!mi->path.empty() && FileExists(mi->path)) return mi->path;
        }
    }
    bool hasDir = module.find_first_of(L"\\/:") != std::wstring::npos;
    if (hasDir) return FileExists(module) ? module : L"";
    std::vector<std::wstring> dirs;
    if (doc) {
        const std::wstring& p = doc->Path();
        size_t pos = p.find_last_of(L"\\/");
        if (pos != std::wstring::npos) dirs.push_back(p.substr(0, pos));
    }
    // T17b1-fix1: a "%VAR%" search folder is stored as typed; the analysis expands it, so do the same here.
    for (const std::wstring& f : Settings::Get().searchFolders) dirs.push_back(util::ExpandEnv(f));
    for (const std::wstring& d : dirs) {
        std::wstring c = d + L"\\" + module;
        if (FileExists(c)) return c;
    }
    wchar_t buf[1024] = L"";
    DWORD n = ::SearchPathW(nullptr, module.c_str(), nullptr, _countof(buf), buf, nullptr);
    if (n > 0 && n < _countof(buf)) return buf;
    return L"";
}

class CPropertiesDlg : public ATL::CDialogImpl<CPropertiesDlg>, public WTL::CDialogResize<CPropertiesDlg>
{
public:
    enum { IDD = IDD_PROPERTIES };

    std::wstring m_module;   // module name or path as given by the caller
    IFrameHost* m_host = nullptr;   // the caller's view (for ResolveModule); used in WM_INITDIALOG, before any message pump

    BEGIN_MSG_MAP(CPropertiesDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        MESSAGE_HANDLER(WM_SIZE, OnSize)
        COMMAND_ID_HANDLER(IDOK, OnClose)
        COMMAND_ID_HANDLER(IDCANCEL, OnClose)
        COMMAND_ID_HANDLER(IDC_PROP_COPY, OnCopy)
        CHAIN_MSG_MAP(WTL::CDialogResize<CPropertiesDlg>)
    END_MSG_MAP()

    BEGIN_DLGRESIZE_MAP(CPropertiesDlg)
        DLGRESIZE_CONTROL(IDC_PROP_PATH, DLSZ_SIZE_X)
        DLGRESIZE_CONTROL(IDC_PROP_LIST, DLSZ_SIZE_X | DLSZ_SIZE_Y)
        DLGRESIZE_CONTROL(IDC_PROP_COPY, DLSZ_MOVE_Y)
        DLGRESIZE_CONTROL(IDOK, DLSZ_MOVE_X | DLSZ_MOVE_Y)
    END_DLGRESIZE_MAP()

    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        this->CenterWindow(this->GetParent());
        m_listCtl = this->GetDlgItem(IDC_PROP_LIST);
        m_listCtl.SetExtendedListViewStyle(LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        RECT rc = { 0, 0, 95, 10 };
        ::MapDialogRect(m_hWnd, &rc);
        m_listCtl.InsertColumn(0, L"Property", LVCFMT_LEFT, rc.right);
        m_listCtl.InsertColumn(1, L"Value", LVCFMT_LEFT, rc.right * 2);

        std::wstring path = ResolveModule(m_host, m_module);
        if (path.empty()) {
            this->SetWindowText((L"Properties - " + m_module).c_str());
            this->SetDlgItemText(IDC_PROP_PATH, m_module.c_str());
            m_rows.push_back({ L"Status", L"The file could not be found." });
        } else {
            size_t pos = path.find_last_of(L"\\/");
            std::wstring baseName = pos == std::wstring::npos ? path : path.substr(pos + 1);
            this->SetWindowText((L"Properties - " + baseName).c_str());
            this->SetDlgItemText(IDC_PROP_PATH, path.c_str());
            Collect(path, baseName, pos == std::wstring::npos ? std::wstring() : path.substr(0, pos));
        }
        int idx = 0;
        for (const Row& r : m_rows) {
            m_listCtl.InsertItem(idx, r.key.c_str());
            m_listCtl.SetItemText(idx, 1, r.value.c_str());
            ++idx;
        }
        m_listCtl.SetColumnWidth(1, LVSCW_AUTOSIZE_USEHEADER);
        this->DlgResize_Init();
        return TRUE;
    }

    LRESULT OnSize(UINT uMsg, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
    {
        // Let CDialogResize move/size the controls first, then fit the value column to the new list width.
        WTL::CDialogResize<CPropertiesDlg>::OnSize(uMsg, wParam, lParam, bHandled);
        if (m_listCtl.IsWindow() && wParam != SIZE_MINIMIZED) m_listCtl.SetColumnWidth(1, LVSCW_AUTOSIZE_USEHEADER);
        bHandled = TRUE;
        return 0;
    }

    LRESULT OnClose(WORD, WORD wID, HWND, BOOL&)
    {
        this->EndDialog(wID);
        return 0;
    }

    LRESULT OnCopy(WORD, WORD, HWND, BOOL&)
    {
        std::wstring text;
        try {   // T17: building the text can run out of memory too; no exception may escape the message handler
            for (const Row& r : m_rows) {
                text += r.key;
                if (!r.value.empty()) text += L"\t" + r.value;
                text += L"\r\n";
            }
        } catch (const std::bad_alloc&) {
            Warn(m_hWnd, L"Not enough memory to copy the text to the clipboard.");
            return 0;
        }
        // T17b1-fix1: shared helper (Clipboard.h): allocates before it touches the clipboard and retries a busy one.
        switch (ui::CopyTextToClipboardEx(m_hWnd, text)) {
        case ui::ClipResult::Ok: break;
        case ui::ClipResult::NoMemory: Warn(m_hWnd, L"Not enough memory to copy the text to the clipboard."); break;
        case ui::ClipResult::Busy: Warn(m_hWnd, L"The clipboard is in use by another program. Try again."); break;
        default: Warn(m_hWnd, L"The text could not be copied to the clipboard."); break;
        }
        return 0;
    }

private:
    void Collect(const std::wstring& path, const std::wstring& name, const std::wstring& dir)
    {
        m_rows.push_back({ L"File", L"" });
        m_rows.push_back({ L"Name", name });
        m_rows.push_back({ L"Location", dir });
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
            ULARGE_INTEGER sz;
            sz.LowPart = fad.nFileSizeLow;
            sz.HighPart = fad.nFileSizeHigh;
            m_rows.push_back({ L"Size", FormatSize(sz.QuadPart) });
            m_rows.push_back({ L"Created", FormatLocalTime(fad.ftCreationTime) });
            m_rows.push_back({ L"Modified", FormatLocalTime(fad.ftLastWriteTime) });
            m_rows.push_back({ L"Accessed", FormatLocalTime(fad.ftLastAccessTime) });
            m_rows.push_back({ L"Attributes", AttrText(fad.dwFileAttributes) });
        }
        AddVersionRows(path, m_rows);
        AddPeRows(path, m_rows);
    }

    WTL::CListViewCtrl m_listCtl;
    std::vector<Row> m_rows;
};

// ------------------------------------------------------------------ About

class CAboutDlg : public ATL::CDialogImpl<CAboutDlg>
{
public:
    enum { IDD = IDD_ABOUT };

    BEGIN_MSG_MAP(CAboutDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        MESSAGE_HANDLER(WM_DRAWITEM, OnDrawItem)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        COMMAND_ID_HANDLER(IDOK, OnClose)
        COMMAND_ID_HANDLER(IDCANCEL, OnClose)
    END_MSG_MAP()

    ~CAboutDlg()
    {
        if (m_treeImages)
            ::ImageList_Destroy(m_treeImages);
    }

    // T31a: the tree icon legend. Every IDC_ABOUT_LEG_* static is painted with the module tree's own image list
    // (Icons::CreateTreeImages, same DPI scaling as ModuleTree), so the legend always matches the tree.
    LRESULT OnDrawItem(UINT, WPARAM, LPARAM lParam, BOOL& bHandled)
    {
        const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        int image = -1;
        UINT overlay = 0;
        if (dis && dis->CtlType == ODT_STATIC) {
            switch (dis->CtlID) {
            case IDC_ABOUT_LEG_EXE:      image = Icons::kTreeExe; break;
            case IDC_ABOUT_LEG_DLL:      image = Icons::kTreeDll; break;
            case IDC_ABOUT_LEG_KNOWNDLL: image = Icons::kTreeKnownDll; break;
            case IDC_ABOUT_LEG_APISET:   image = Icons::kTreeApiSet; break;
            case IDC_ABOUT_LEG_SXS:      image = Icons::kTreeSxs; break;
            case IDC_ABOUT_LEG_DOTNET:   image = Icons::kTreeDotNet; break;
            case IDC_ABOUT_LEG_MISSING:  image = Icons::kTreeMissing; break;
            case IDC_ABOUT_LEG_MISMATCH: image = Icons::kTreeMismatch; break;
            case IDC_ABOUT_LEG_BADPE:    image = Icons::kTreeParseFailed; break;
            case IDC_ABOUT_LEG_CYCLE:    image = Icons::kTreeCycle; break;
            case IDC_ABOUT_LEG_SEEN:     image = Icons::kTreeDll + Icons::kTreeSeenOffset; break;
            case IDC_ABOUT_LEG_DELAY:
                image = Icons::kTreeDll;
                overlay = INDEXTOOVERLAYMASK(Icons::kTreeDelayOverlay);
                break;
            default: break;
            }
        }
        if (image < 0) {
            bHandled = FALSE;
            return FALSE;
        }
        const UINT dpi = Dpi::ForWindow(this->m_hWnd);
        if (!m_treeImages || dpi != m_treeDpi) {   // first paint, or the dialog moved to a monitor with another DPI
            HIMAGELIST il = Icons::CreateTreeImages(dpi);
            if (il) {
                if (m_treeImages)
                    ::ImageList_Destroy(m_treeImages);
                m_treeImages = il;
                m_treeDpi = dpi;
            }
        }
        ::FillRect(dis->hDC, &dis->rcItem, ::GetSysColorBrush(COLOR_BTNFACE));
        int cx = 0, cy = 0;
        if (m_treeImages && ::ImageList_GetIconSize(m_treeImages, &cx, &cy)) {
            const int x = dis->rcItem.left + (dis->rcItem.right - dis->rcItem.left - cx) / 2;
            const int y = dis->rcItem.top + (dis->rcItem.bottom - dis->rcItem.top - cy) / 2;
            ::ImageList_Draw(m_treeImages, image, dis->hDC, x, y, ILD_TRANSPARENT | overlay);
        }
        return TRUE;
    }

    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled)
    {
        if (m_treeImages) {
            ::ImageList_Destroy(m_treeImages);
            m_treeImages = nullptr;
        }
        bHandled = FALSE;
        return 0;
    }

    HIMAGELIST m_treeImages = nullptr;
    UINT m_treeDpi = 0;

    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        this->CenterWindow(this->GetParent());
        std::wstring version = L"1.0.0.0", copyright, desc;
        wchar_t exe[1024] = L"";
        DWORD n = ::GetModuleFileNameW(nullptr, exe, _countof(exe));
        if (n > 0 && n < _countof(exe)) {
            std::vector<Row> rows;
            AddVersionRows(exe, rows);
            for (const Row& r : rows) {
                if (r.key == L"File version") version = r.value;
                else if (r.key == L"LegalCopyright") copyright = r.value;
                else if (r.key == L"FileDescription") desc = r.value;
            }
        }
        this->SetDlgItemText(IDC_ABOUT_TITLE, kAppCaption);
        this->SetDlgItemText(IDC_ABOUT_VERSION, Fmt(L"Version %s (%s)", version.c_str(), sizeof(void*) == 8 ? L"x64" : L"x86").c_str());
        std::wstring info = (desc.empty() ? std::wstring(L"Native Win32 dependency walker") : desc) + L"\r\n" + copyright +
                            L"\r\nPure Win32 + WTL; only Windows system DLLs are used.";
        this->SetDlgItemText(IDC_ABOUT_INFO, info.c_str());
        // The settings file path goes into a read-only multi-line edit so that it wraps and is never clipped.
        this->SetDlgItemText(IDC_ABOUT_INI, Settings::IniPath().empty() ? L"(settings are not saved: no writable location)"
                                                                         : Settings::IniPath().c_str());
        ::SetFocus(this->GetDlgItem(IDOK));   // keep the default button focused, not the (selectable) path edit
        return FALSE;
    }

    LRESULT OnClose(WORD, WORD wID, HWND, BOOL&)
    {
        this->EndDialog(wID);
        return 0;
    }
};

}  // namespace

bool ShowSettings(HWND hWndOwner)
{
    CSettingsDlg dlg;
    return dlg.DoModal(hWndOwner) == IDOK && dlg.m_changed;
}

bool ShowSearchFolders(HWND hWndOwner)
{
    CSearchFoldersDlg dlg;
    return dlg.DoModal(hWndOwner) == IDOK && dlg.m_changed;
}

bool ShowProperties(HWND hWndOwner, const std::wstring& moduleName, IFrameHost* host)
{
    CPropertiesDlg dlg;
    dlg.m_module = moduleName;
    dlg.m_host = host;
    return dlg.DoModal(hWndOwner) != -1;
}

bool ShowAbout(HWND hWndOwner)
{
    CAboutDlg dlg;
    return dlg.DoModal(hWndOwner) != -1;
}

}  // namespace Dialogs
