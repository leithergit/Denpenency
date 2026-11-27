// MonoFont.h - T33l: the one fixed-pitch font for the text report boxes (Load Test report, Problems / Manifest viewers).
//
// Why not just "Consolas": Consolas has no CJK glyphs and on Windows 7 the EDIT control does no font fallback for it
// (there is no FontLink\SystemLink entry for Consolas either), so Chinese / Japanese / Korean system error texts, paths
// and file names showed as boxes (defect V1). Rule (same on every Windows version, so it can be checked on any machine):
//   * the ANSI code page (GetACP) is 936 / 950 / 932 / 949, or else the primary language of the user default UI language
//     is Chinese / Japanese / Korean: the fixed-pitch CJK font of that language - 936 / zh-CN, zh-SG: NSimSun;
//     950 / zh-TW, zh-HK, zh-MO: MingLiU; 932 / ja: MS Gothic; 949 / ko: GulimChe - when it is installed (checked with
//     EnumFontFamiliesExW); when it is not installed the dialog font itself (face, pitch and charset unchanged);
//   * any other system: Consolas, exactly as before T33l.
// The height (lfHeight) and all other LOGFONT fields are those of the dialog font. The CJK case sets
// lfCharSet = DEFAULT_CHARSET.
// Not a WTL/ATL header: usable from any UI file. Needs only gdi32 / user32 / kernel32.
#pragma once
#include <windows.h>

namespace ui {

// Fixed-pitch report font with the height of 'dlgFont' (see above). Caller owns the HFONT (DeleteObject).
// nullptr when dlgFont is null or the font could not be created.
HFONT CreateReportFont(HFONT dlgFont);

}  // namespace ui
