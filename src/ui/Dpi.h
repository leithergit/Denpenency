// Dpi.h - Win7-safe DPI helpers. Win10-only APIs (GetDpiForWindow, GetSystemMetricsForDpi,
// SystemParametersInfoForDpi) are resolved with GetProcAddress and fall back to GetDeviceCaps /
// the plain APIs, so the exe has no import of them (check_deps blacklist).
// Not a WTL/ATL header: usable from any UI file without Wtl.h.
#pragma once
#include <windows.h>

namespace Dpi {

// DPI of the monitor the window is on (PerMonitorV2: current monitor DPI; Win7/8: system DPI).
UINT ForWindow(HWND hWnd);
// System DPI (GetDeviceCaps(LOGPIXELSX) of the screen DC).
UINT ForSystem();

// Scale a 96-dpi pixel value to 'dpi' (rounded).
inline int Scale(int px, UINT dpi) { return ::MulDiv(px, static_cast<int>(dpi), 96); }

// GetSystemMetricsForDpi with a fallback to GetSystemMetrics (scaled when dpi != system dpi).
int MetricForDpi(int index, UINT dpi);

// Creates the message font (the normal UI font, "Segoe UI 9pt" on Win7+) for 'dpi'. Caller owns the HFONT.
HFONT CreateUiFont(UINT dpi);

// Returns the suggested-rect-aware height of a font in pixels (tmHeight), for layout decisions.
int FontHeight(HFONT hFont);

}  // namespace Dpi
