// MonoFont.cpp - see MonoFont.h.
#include "MonoFont.h"
#include <wchar.h>

namespace {

// Fixed-pitch CJK font for the current system, nullptr when the system is not a CJK one. English family names (GDI
// matches them on every system language); the localized name is tried as well by FontInstalled.
struct CjkFont {
    const wchar_t* face;
    const wchar_t* localized;
};

const CjkFont kSimplified  = { L"NSimSun",   L"新宋体" };                     // 新宋体
const CjkFont kTraditional = { L"MingLiU",   L"細明體" };                     // 細明體
const CjkFont kJapanese    = { L"MS Gothic", L"ＭＳ ゴシック" };  // ＭＳ ゴシック
const CjkFont kKorean      = { L"GulimChe",  L"굴림체" };                     // 굴림체

const CjkFont* CjkFontForSystem()
{
    switch (::GetACP()) {
    case 936: return &kSimplified;
    case 950: return &kTraditional;
    case 932: return &kJapanese;
    case 949: return &kKorean;
    default: break;
    }
    const LANGID ui = ::GetUserDefaultUILanguage();
    switch (PRIMARYLANGID(ui)) {
    case LANG_CHINESE: {
        const WORD sub = SUBLANGID(ui);
        return (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU)
                   ? &kTraditional : &kSimplified;
    }
    case LANG_JAPANESE: return &kJapanese;
    case LANG_KOREAN: return &kKorean;
    default: return nullptr;
    }
}

int CALLBACK OnFontFamily(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp)
{
    *reinterpret_cast<bool*>(lp) = true;
    return 0;   // one is enough
}

bool FontInstalled(const wchar_t* face)
{
    HDC dc = ::GetDC(nullptr);
    if (!dc) return false;
    LOGFONTW lf = {};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(lf.lfFaceName, face);
    bool found = false;
    ::EnumFontFamiliesExW(dc, &lf, &OnFontFamily, reinterpret_cast<LPARAM>(&found), 0);
    ::ReleaseDC(nullptr, dc);
    return found;
}

}  // namespace

namespace ui {

HFONT CreateReportFont(HFONT dlgFont)
{
    if (!dlgFont) return nullptr;
    LOGFONTW lf = {};
    if (!::GetObjectW(dlgFont, sizeof(lf), &lf)) return nullptr;
    if (const CjkFont* cjk = CjkFontForSystem()) {
        const wchar_t* face = FontInstalled(cjk->face) ? cjk->face
                              : (FontInstalled(cjk->localized) ? cjk->localized : nullptr);
        if (face) {
            wcscpy_s(lf.lfFaceName, face);
            lf.lfCharSet = DEFAULT_CHARSET;
            lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
        }
        // else: the dialog font as it is (its face has font linking for the system's CJK font)
        return ::CreateFontIndirectW(&lf);
    }
    wcscpy_s(lf.lfFaceName, L"Consolas");
    lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    return ::CreateFontIndirectW(&lf);
}

}  // namespace ui
