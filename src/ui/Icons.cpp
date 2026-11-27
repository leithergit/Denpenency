// Icons.cpp - toolbar / application icons (resources, T19) and the GDI-drawn tree images (T10). See Icons.h.
#include "Icons.h"
#include "Dpi.h"
#include "resource.h"
#include "toolbar/toolbar_ids.h"

namespace Icons {
namespace {

const COLORREF kMask = RGB(255, 0, 255);

struct Gdi {
    HDC dc;
    HPEN pen = nullptr;
    HBRUSH brush = nullptr;
    HGDIOBJ oldPen = nullptr, oldBrush = nullptr;
    explicit Gdi(HDC d) : dc(d) {}
    void Use(COLORREF line, int width, COLORREF fill, bool noFill = false)
    {
        Reset();
        pen = ::CreatePen(PS_SOLID, width, line);
        brush = noFill ? static_cast<HBRUSH>(::GetStockObject(NULL_BRUSH)) : ::CreateSolidBrush(fill);
        oldPen = ::SelectObject(dc, pen);
        oldBrush = ::SelectObject(dc, brush);
        owned = !noFill;
    }
    void Reset()
    {
        if (oldPen) { ::SelectObject(dc, oldPen); oldPen = nullptr; }
        if (oldBrush) { ::SelectObject(dc, oldBrush); oldBrush = nullptr; }
        if (pen) { ::DeleteObject(pen); pen = nullptr; }
        if (brush && owned) { ::DeleteObject(brush); }
        brush = nullptr;
    }
    ~Gdi() { Reset(); }
    bool owned = false;
};

// ---- tree glyphs (T10) ----
// Page outline shared by most tree glyphs: white sheet with a folded corner and a coloured band.
void DrawPage(HDC dc, int x0, int s, COLORREF band, COLORREF outline = RGB(110, 110, 110))
{
    Gdi g(dc);
    auto P = [&](int v) { return x0 + v * s / 16; };
    auto Q = [&](int v) { return v * s / 16; };
    g.Use(outline, 1, RGB(255, 255, 255));
    POINT page[5] = { {P(2), Q(1)}, {P(10), Q(1)}, {P(13), Q(4)}, {P(13), Q(15)}, {P(2), Q(15)} };
    ::Polygon(dc, page, 5);
    ::MoveToEx(dc, P(10), Q(1), nullptr); ::LineTo(dc, P(10), Q(4)); ::LineTo(dc, P(13), Q(4));
    g.Use(band, 1, band);
    ::Rectangle(dc, P(4), Q(6), P(12), Q(9));
    g.Use(RGB(170, 170, 170), 1, 0, true);
    ::MoveToEx(dc, P(4), Q(11), nullptr); ::LineTo(dc, P(12), Q(11));
    ::MoveToEx(dc, P(4), Q(13), nullptr); ::LineTo(dc, P(10), Q(13));
}

// Round badge in the lower right corner (8..16 grid) with a contrasting mark.
void DrawBadge(HDC dc, int x0, int s, COLORREF fill, COLORREF edge)
{
    Gdi g(dc);
    auto P = [&](int v) { return x0 + v * s / 16; };
    auto Q = [&](int v) { return v * s / 16; };
    g.Use(edge, 1, fill);
    ::Ellipse(dc, P(7), Q(7), P(16), Q(16));
}

void DrawTreeGlyph(HDC dc, int idx, int x0, int s)
{
    Gdi g(dc);
    auto P = [&](int v) { return x0 + v * s / 16; };
    auto Q = [&](int v) { return v * s / 16; };
    const int w = s / 16 > 1 ? s / 16 : 1;
    switch (idx) {
    case kTreeDll:
        DrawPage(dc, x0, s, RGB(40, 110, 210));
        break;
    case kTreeExe: {
        g.Use(RGB(60, 60, 60), 1, RGB(255, 255, 255));
        ::Rectangle(dc, P(1), Q(2), P(15), Q(14));
        g.Use(RGB(40, 90, 180), 1, RGB(40, 110, 210));
        ::Rectangle(dc, P(1), Q(2), P(15), Q(5));
        g.Use(RGB(170, 170, 170), 1, 0, true);
        ::MoveToEx(dc, P(3), Q(8), nullptr); ::LineTo(dc, P(12), Q(8));
        ::MoveToEx(dc, P(3), Q(11), nullptr); ::LineTo(dc, P(9), Q(11));
        break;
    }
    case kTreeMissing: {
        DrawPage(dc, x0, s, RGB(200, 200, 200), RGB(160, 160, 160));
        DrawBadge(dc, x0, s, RGB(210, 30, 30), RGB(150, 10, 10));
        g.Use(RGB(255, 255, 255), w + 1, 0, true);
        ::MoveToEx(dc, P(9) + 1, Q(9) + 1, nullptr); ::LineTo(dc, P(14), Q(14));
        ::MoveToEx(dc, P(14) - 1, Q(9) + 1, nullptr); ::LineTo(dc, P(9), Q(14));
        break;
    }
    case kTreeMismatch: {
        DrawPage(dc, x0, s, RGB(230, 130, 20));
        DrawBadge(dc, x0, s, RGB(240, 140, 0), RGB(170, 90, 0));
        g.Use(RGB(255, 255, 255), w + 1, 0, true);
        ::MoveToEx(dc, P(11) + w / 2, Q(9), nullptr); ::LineTo(dc, P(11) + w / 2, Q(12) + 1);
        ::MoveToEx(dc, P(11) + w / 2, Q(13) + 1, nullptr); ::LineTo(dc, P(11) + w / 2, Q(14));
        break;
    }
    case kTreeParseFailed: {
        DrawPage(dc, x0, s, RGB(160, 160, 160));
        g.Use(RGB(160, 120, 0), 1, RGB(255, 205, 0));
        POINT tri[3] = { {P(11) + w / 2, Q(7)}, {P(16) - 1, Q(16) - 1}, {P(6), Q(16) - 1} };
        ::Polygon(dc, tri, 3);
        g.Use(RGB(30, 30, 30), w, 0, true);
        ::MoveToEx(dc, P(11) + w / 2, Q(10), nullptr); ::LineTo(dc, P(11) + w / 2, Q(13));
        break;
    }
    case kTreeApiSet: {
        DrawPage(dc, x0, s, RGB(0, 150, 150), RGB(0, 120, 120));
        g.Use(RGB(0, 120, 120), w + 1, 0, true);
        ::MoveToEx(dc, P(4), Q(12), nullptr); ::LineTo(dc, P(11), Q(12));
        g.Use(RGB(0, 120, 120), 1, RGB(0, 120, 120));
        POINT tri[3] = { {P(10), Q(10)}, {P(13), Q(12)}, {P(10), Q(14)} };
        ::Polygon(dc, tri, 3);
        break;
    }
    case kTreeKnownDll:
        DrawPage(dc, x0, s, RGB(30, 150, 60));
        break;
    case kTreeSxs: {
        g.Use(RGB(150, 120, 60), 1, RGB(250, 235, 200));
        ::Rectangle(dc, P(4), Q(0), P(15), Q(12));
        DrawPage(dc, x0 - s / 16, s, RGB(190, 140, 40));
        break;
    }
    case kTreeDotNet:
        DrawPage(dc, x0, s, RGB(120, 60, 180));
        break;
    case kTreeCycle: {
        g.Use(RGB(220, 110, 0), w + 1, 0, true);
        ::Arc(dc, P(2), Q(2), P(14), Q(14), P(14), Q(6), P(8), Q(2));
        g.Use(RGB(220, 110, 0), 1, RGB(220, 110, 0));
        POINT tri[3] = { {P(10), Q(0)}, {P(10), Q(6)}, {P(5), Q(2)} };
        ::Polygon(dc, tri, 3);
        break;
    }
    default:
        break;
    }
}

// Delay-load overlay: small clock in the lower left corner (0..8 grid), the rest stays transparent.
void DrawDelayOverlay(HDC dc, int x0, int s)
{
    Gdi g(dc);
    auto P = [&](int v) { return x0 + v * s / 16; };
    auto Q = [&](int v) { return v * s / 16; };
    g.Use(RGB(20, 70, 160), 1, RGB(255, 255, 255));
    ::Ellipse(dc, P(0), Q(8), P(8) + 1, Q(16));
    g.Use(RGB(20, 70, 160), 1, 0, true);
    ::MoveToEx(dc, P(4), Q(10), nullptr); ::LineTo(dc, P(4), Q(12));
    ::LineTo(dc, P(6), Q(12));
}

}  // namespace

HIMAGELIST CreateTreeImages(UINT dpi)
{
    int s = Dpi::Scale(16, dpi);
    if (s < 16) s = 16;
    const int count = 2 * kTreeBaseCount + 1;
    const int width = s * count;

    HDC screen = ::GetDC(nullptr);
    HDC dc = ::CreateCompatibleDC(screen);
    if (!dc) {   // GDI exhausted: the caller keeps its previous image list
        if (screen) ::ReleaseDC(nullptr, screen);
        return nullptr;
    }
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -s;   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP color = ::CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ::ReleaseDC(nullptr, screen);
    if (!color || !bits) {
        if (color) ::DeleteObject(color);
        ::DeleteDC(dc);
        return nullptr;
    }
    HGDIOBJ old = ::SelectObject(dc, color);
    HBRUSH bg = ::CreateSolidBrush(kMask);
    RECT all = { 0, 0, width, s };
    ::FillRect(dc, &all, bg);
    ::DeleteObject(bg);
    for (int i = 0; i < kTreeBaseCount; ++i) {
        DrawTreeGlyph(dc, i, i * s, s);
        DrawTreeGlyph(dc, i, (i + kTreeSeenOffset) * s, s);
    }
    DrawDelayOverlay(dc, (count - 1) * s, s);
    ::GdiFlush();
    ::SelectObject(dc, old);
    ::DeleteDC(dc);

    // Key colour -> transparent (premultiplied 0); everything else opaque. The second half becomes the gray
    // "already seen" variants (luminance, lightened).
    BYTE* p = static_cast<BYTE*>(bits);
    const size_t stride = ((static_cast<size_t>(width) + 15) / 16) * 2;   // 1 bpp rows, WORD aligned
    BYTE* maskBits = static_cast<BYTE*>(::HeapAlloc(::GetProcessHeap(), HEAP_ZERO_MEMORY, stride * static_cast<size_t>(s)));
    for (int y = 0; y < s; ++y) {
        for (int x = 0; x < width; ++x) {
            BYTE* px = p + (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
            const bool key = px[0] == ((kMask >> 16) & 0xFF) && px[1] == ((kMask >> 8) & 0xFF) && px[2] == (kMask & 0xFF);
            if (key) {
                px[0] = px[1] = px[2] = px[3] = 0;
                if (maskBits)
                    maskBits[static_cast<size_t>(y) * stride + static_cast<size_t>(x / 8)] |= static_cast<BYTE>(0x80 >> (x % 8));
                continue;
            }
            px[3] = 0xFF;
            const int slot = x / s;
            if (slot >= kTreeSeenOffset && slot < 2 * kTreeBaseCount) {
                const int lum = (px[2] * 30 + px[1] * 59 + px[0] * 11) / 100;
                const BYTE gray = static_cast<BYTE>(150 + lum * 105 / 255 - (lum < 128 ? 20 : 0));
                px[0] = px[1] = px[2] = gray;
            }
        }
    }
    HBITMAP mask = maskBits ? ::CreateBitmap(width, s, 1, 1, maskBits) : nullptr;
    if (maskBits) ::HeapFree(::GetProcessHeap(), 0, maskBits);

    HIMAGELIST il = ::ImageList_Create(s, s, ILC_COLOR32 | ILC_MASK, count, 0);
    if (il) {
        if (::ImageList_Add(il, color, mask) < 0) {
            ::ImageList_Destroy(il);
            il = nullptr;
        } else {
            ::ImageList_SetOverlayImage(il, count - 1, kTreeDelayOverlay);
        }
    }
    if (mask) ::DeleteObject(mask);
    ::DeleteObject(color);
    return il;
}

// ---- toolbar / application icons (T19): pre-rendered .ico resources (tools\gen_icons.ps1) ----

int ToolbarIconPx(UINT dpi)
{
    // Frames of the toolbar icons (res\toolbar\*.ico): 16 / 20 / 24 / 32 / 40 / 48 px = 100 / 125 / 150 / 200 / 250 / 300 %.
    // Wanted size = round(16 * dpi / 96); the smallest frame that is not smaller (<= 96 dpi -> 16, >= 288 dpi -> 48).
    static const int kFrames[] = { 16, 20, 24, 32, 40, 48 };
    const int want = static_cast<int>((16ull * dpi + 48) / 96);
    for (int f : kFrames) {
        if (f >= want)
            return f;
    }
    return kFrames[sizeof(kFrames) / sizeof(kFrames[0]) - 1];
}

namespace {

// Neutral grey square (opaque body, transparent corners): stands in for an icon that could not be loaded, so the
// image list always keeps one image per ToolImage index.
HICON CreatePlaceholderIcon(int px)
{
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = px;
    bi.bmiHeader.biHeight = -px;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = ::GetDC(nullptr);
    HBITMAP color = ::CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screen)
        ::ReleaseDC(nullptr, screen);
    if (!color || !bits) {
        if (color)
            ::DeleteObject(color);
        return nullptr;
    }
    BYTE* p = static_cast<BYTE*>(bits);
    for (int y = 0; y < px; ++y) {
        for (int x = 0; x < px; ++x) {
            const bool edge = x == 0 || y == 0 || x == px - 1 || y == px - 1;
            const bool corner = (x == 0 || x == px - 1) && (y == 0 || y == px - 1);
            BYTE* q = p + (static_cast<size_t>(y) * static_cast<size_t>(px) + static_cast<size_t>(x)) * 4;
            if (corner) {
                q[0] = q[1] = q[2] = q[3] = 0;
            } else {
                q[0] = q[1] = q[2] = edge ? 0x70 : 0xB4;   // premultiplied == straight at alpha 255
                q[3] = 0xFF;
            }
        }
    }
    const size_t stride = ((static_cast<size_t>(px) + 15) / 16) * 2;
    BYTE* zero = static_cast<BYTE*>(::HeapAlloc(::GetProcessHeap(), HEAP_ZERO_MEMORY, stride * static_cast<size_t>(px)));
    HBITMAP mask = zero ? ::CreateBitmap(px, px, 1, 1, zero) : nullptr;
    if (zero)
        ::HeapFree(::GetProcessHeap(), 0, zero);
    HICON icon = nullptr;
    if (mask) {
        ICONINFO ii = {};
        ii.fIcon = TRUE;
        ii.hbmColor = color;
        ii.hbmMask = mask;
        icon = ::CreateIconIndirect(&ii);
        ::DeleteObject(mask);
    }
    ::DeleteObject(color);
    return icon;
}

}  // namespace

HICON LoadAppIcon(int px)
{
    if (px < 16)
        px = 16;
    // Exactly one frame is selected (app.ico: 16..64 and 256); sizes in between are scaled by the system. Not LR_SHARED:
    // the caller destroys it.
    return static_cast<HICON>(::LoadImageW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, px, px,
                                           LR_DEFAULTCOLOR));
}

HIMAGELIST CreateToolbarImages(UINT dpi)
{
    static_assert(IDI_TB_LAST - IDI_TB_FIRST + 1 == kImgCount, "one icon resource per ToolImage index (toolbar_ids.h)");
    // review_T19b O2: the count alone would not notice a reordered $IconNames in tools\gen_icons.ps1 (images silently
    // swapped); pin every ToolImage to its resource id.
    static_assert(IDI_TB_OPEN - IDI_TB_FIRST == kImgOpen, "IDI_TB_OPEN <-> kImgOpen");
    static_assert(IDI_TB_REFRESH - IDI_TB_FIRST == kImgRefresh, "IDI_TB_REFRESH <-> kImgRefresh");
    static_assert(IDI_TB_CLOSE_DOC - IDI_TB_FIRST == kImgClose, "IDI_TB_CLOSE_DOC <-> kImgClose");
    static_assert(IDI_TB_EXPAND_ALL - IDI_TB_FIRST == kImgExpandAll, "IDI_TB_EXPAND_ALL <-> kImgExpandAll");
    static_assert(IDI_TB_COLLAPSE_ALL - IDI_TB_FIRST == kImgCollapseAll, "IDI_TB_COLLAPSE_ALL <-> kImgCollapseAll");
    static_assert(IDI_TB_FIND - IDI_TB_FIRST == kImgFind, "IDI_TB_FIND <-> kImgFind");
    static_assert(IDI_TB_FULL_PATHS - IDI_TB_FIRST == kImgFullPaths, "IDI_TB_FULL_PATHS <-> kImgFullPaths");
    static_assert(IDI_TB_UNDECORATE - IDI_TB_FIRST == kImgUndecorate, "IDI_TB_UNDECORATE <-> kImgUndecorate");
    static_assert(IDI_TB_PROBLEMS - IDI_TB_FIRST == kImgProblems, "IDI_TB_PROBLEMS <-> kImgProblems");
    static_assert(IDI_TB_COPY_LIBRARY - IDI_TB_FIRST == kImgCopyLibrary, "IDI_TB_COPY_LIBRARY <-> kImgCopyLibrary");
    static_assert(IDI_TB_COPY_DEPS - IDI_TB_FIRST == kImgCopyDeps, "IDI_TB_COPY_DEPS <-> kImgCopyDeps");
    static_assert(IDI_TB_LOAD_TEST - IDI_TB_FIRST == kImgLoadTest, "IDI_TB_LOAD_TEST <-> kImgLoadTest");
    static_assert(IDI_TB_EXPORT - IDI_TB_FIRST == kImgExport, "IDI_TB_EXPORT <-> kImgExport");
    static_assert(IDI_TB_SETTINGS - IDI_TB_FIRST == kImgSettings, "IDI_TB_SETTINGS <-> kImgSettings");
    const int px = ToolbarIconPx(dpi);
    HIMAGELIST il = ::ImageList_Create(px, px, ILC_COLOR32, kImgCount, 0);
    if (!il)
        return nullptr;
    HINSTANCE inst = ::GetModuleHandleW(nullptr);
    for (int i = 0; i < kImgCount; ++i) {
        HICON icon = static_cast<HICON>(::LoadImageW(inst, MAKEINTRESOURCEW(IDI_TB_FIRST + i), IMAGE_ICON, px, px,
                                                     LR_DEFAULTCOLOR));
        if (!icon)
            icon = CreatePlaceholderIcon(px);
        const int at = icon ? ::ImageList_ReplaceIcon(il, -1, icon) : -1;
        if (icon)
            ::DestroyIcon(icon);
        if (at != i) {   // out of GDI / USER memory: no half-filled list (the indices must match ToolImage)
            ::ImageList_Destroy(il);
            return nullptr;
        }
    }
    return il;
}

}  // namespace Icons
