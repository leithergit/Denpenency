// Dpi.cpp - see Dpi.h.
#include "Dpi.h"

namespace {

template <class Fn>
Fn Resolve(const char* name)
{
    HMODULE h = ::GetModuleHandleW(L"user32.dll");
    return h ? reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(h, name))) : nullptr;
}

typedef UINT(WINAPI* GetDpiForWindowFn)(HWND);
typedef int(WINAPI* GetSystemMetricsForDpiFn)(int, UINT);
typedef BOOL(WINAPI* SystemParametersInfoForDpiFn)(UINT, UINT, PVOID, UINT, UINT);

}  // namespace

namespace Dpi {

UINT ForSystem()
{
    static UINT s_dpi = 0;
    if (s_dpi == 0) {
        HDC dc = ::GetDC(nullptr);
        int v = dc ? ::GetDeviceCaps(dc, LOGPIXELSX) : 96;
        if (dc) ::ReleaseDC(nullptr, dc);
        s_dpi = v > 0 ? static_cast<UINT>(v) : 96;
    }
    return s_dpi;
}

UINT ForWindow(HWND hWnd)
{
    static GetDpiForWindowFn fn = Resolve<GetDpiForWindowFn>("GetDpiForWindow");
    if (fn && hWnd) {
        UINT d = fn(hWnd);
        if (d) return d;
    }
    return ForSystem();
}

int MetricForDpi(int index, UINT dpi)
{
    static GetSystemMetricsForDpiFn fn = Resolve<GetSystemMetricsForDpiFn>("GetSystemMetricsForDpi");
    if (fn) return fn(index, dpi);
    int v = ::GetSystemMetrics(index);
    UINT sys = ForSystem();
    return sys == dpi ? v : ::MulDiv(v, static_cast<int>(dpi), static_cast<int>(sys));
}

HFONT CreateUiFont(UINT dpi)
{
    static SystemParametersInfoForDpiFn fn = Resolve<SystemParametersInfoForDpiFn>("SystemParametersInfoForDpi");
    NONCLIENTMETRICSW ncm = {};
    ncm.cbSize = sizeof(ncm);
    bool ok = false;
    if (fn)
        ok = fn(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi) != FALSE;
    if (!ok) {
        ok = ::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0) != FALSE;
        if (ok) {
            UINT sys = ForSystem();
            if (sys != dpi)
                ncm.lfMessageFont.lfHeight = ::MulDiv(ncm.lfMessageFont.lfHeight, static_cast<int>(dpi), static_cast<int>(sys));
        }
    }
    LOGFONTW lf = {};
    if (ok) {
        lf = ncm.lfMessageFont;
    } else {
        lf.lfHeight = -::MulDiv(9, static_cast<int>(dpi), 72);
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        lstrcpyW(lf.lfFaceName, L"Segoe UI");
    }
    return ::CreateFontIndirectW(&lf);
}

int FontHeight(HFONT hFont)
{
    HDC dc = ::GetDC(nullptr);
    HGDIOBJ old = ::SelectObject(dc, hFont);
    TEXTMETRICW tm = {};
    ::GetTextMetricsW(dc, &tm);
    ::SelectObject(dc, old);
    ::ReleaseDC(nullptr, dc);
    return tm.tmHeight;
}

}  // namespace Dpi
