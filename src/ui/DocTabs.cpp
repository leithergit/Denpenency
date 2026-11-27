// DocTabs.cpp - T22a / T23a: the owner-painted tab strip of CDocTabView (see the header comment of DocTabs.h and
// internal design notes). GDI / USER / comctl32 only. Every paint builds its own 32-bit DIB back buffer and frees
// it (no cached GDI objects: system colours are read on every paint, so a colour / high contrast change only needs an
// invalidation). The tab shapes and the X glyphs are anti-aliased by supersampling straight into the DIB pixels.
#include "MainFrm.h"
#include "Dpi.h"
#include <cmath>
#include <cstdlib>

namespace {

// ---- T23a fixed palette, measured in a reference screenshot (C# Dependencies, 96 dpi) ----
// The only hard-coded colours of the strip; high contrast uses system colours instead (ReadPalette).
struct FixedColours {
    COLORREF strip;            // strip background (also the gap between two tabs' top corners)
    COLORREF border;           // tab outline and base line
    COLORREF inactiveTop;      // inactive fill, vertical gradient: top edge of the shape ..
    COLORREF inactiveBottom;   // .. bottom edge (rows measure EF EF EE EE .. E6 E6)
    COLORREF activeFill;       // active fill (also covers the base line under the active tab)
    COLORREF text;             // labels (active and inactive)
    COLORREF xDisc;            // X disc at rest, kXAlphaPct over the tab fill (2.png: BF inactive / C3 active)
    COLORREF xGlyph;           // X cross: at rest kXAlphaPct over the tab fill (FB / FF); hot / pressed opaque
    COLORREF xHot;             // hot X disc, opaque red (T25f, DECISIONS 2026-11-16)
    COLORREF xDown;            // pressed X disc, opaque dark red (T25f)
};
constexpr FixedColours kFixed = {
    RGB(0x5C, 0x8F, 0x88), RGB(0xAC, 0xAC, 0xAC), RGB(0xF0, 0xF0, 0xF0), RGB(0xE5, 0xE5, 0xE5),
    RGB(0xFF, 0xFF, 0xFF), RGB(0x00, 0x00, 0x00), RGB(0xB4, 0xB4, 0xB4), RGB(0xFF, 0xFF, 0xFF),
    RGB(0xE8, 0x11, 0x23), RGB(0xB1, 0x0E, 0x1C),
};
constexpr int kXAlphaPct = 80;   // opacity of the X at rest over the tab fill (2.png)
constexpr double kPi = 3.14159265358979323846;
constexpr double kTan20 = 0.36397023426620234;   // the tab sides lean 20 degrees (Dragablz Trapezoid)

// a + (b - a) * t, t in [0, 1]
COLORREF Lerp(COLORREF a, COLORREF b, double t) noexcept
{
    if (t <= 0.0)
        return a;
    if (t >= 1.0)
        return b;
    const auto ch = [t](int ca, int cb) { return static_cast<int>(std::floor(ca + (cb - ca) * t + 0.5)); };
    return RGB(ch(GetRValue(a), GetRValue(b)), ch(GetGValue(a), GetGValue(b)), ch(GetBValue(a), GetBValue(b)));
}

// 'over' drawn pct % opaque on 'under' (rounded)
COLORREF Blend(COLORREF under, COLORREF over, int pct) noexcept
{
    const auto ch = [pct](int u, int o) { return (u * (100 - pct) + o * pct + 50) / 100; };
    return RGB(ch(GetRValue(under), GetRValue(over)), ch(GetGValue(under), GetGValue(over)),
        ch(GetBValue(under), GetBValue(over)));
}

bool HighContrast() noexcept
{
    HIGHCONTRASTW hc = {};
    hc.cbSize = sizeof(hc);
    return ::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE && (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

struct Palette {
    bool hc;
    COLORREF strip, border, activeFill, inactiveTop, inactiveBottom, activeText, inactiveText;
};

Palette ReadPalette(bool hc) noexcept
{
    Palette p = {};
    p.hc = hc;
    if (hc) {   // system colours, no gradient, outline in the text colour (clear edges)
        p.strip = ::GetSysColor(COLOR_BTNFACE);
        p.border = ::GetSysColor(COLOR_WINDOWTEXT);
        p.activeFill = ::GetSysColor(COLOR_WINDOW);
        p.inactiveTop = p.inactiveBottom = ::GetSysColor(COLOR_BTNFACE);
        p.activeText = ::GetSysColor(COLOR_WINDOWTEXT);
        p.inactiveText = ::GetSysColor(COLOR_BTNTEXT);
    } else {
        p.strip = kFixed.strip;
        p.border = kFixed.border;
        p.activeFill = kFixed.activeFill;
        p.inactiveTop = kFixed.inactiveTop;
        p.inactiveBottom = kFixed.inactiveBottom;
        p.activeText = p.inactiveText = kFixed.text;
    }
    return p;
}

// X colours: state 0 normal, 1 hot, 2 pressed; 'active' = level >= 0.5 (only used in high contrast); 'bg' = the tab
// fill behind the X (only used at rest outside high contrast).
void XColors(const Palette& p, bool active, int state, COLORREF bg, COLORREF& fill, COLORREF& glyph) noexcept
{
    if (p.hc) {
        if (state == 1) {
            fill = ::GetSysColor(COLOR_HIGHLIGHT);
            glyph = ::GetSysColor(COLOR_HIGHLIGHTTEXT);
        } else if (state == 2) {   // review_T22 S5: pressed = the hot colours swapped (visible in high contrast)
            fill = ::GetSysColor(COLOR_HIGHLIGHTTEXT);
            glyph = ::GetSysColor(COLOR_HIGHLIGHT);
        } else {
            fill = active ? p.activeText : p.inactiveText;
            glyph = active ? p.activeFill : p.inactiveTop;
        }
        return;
    }
    // T25f (user correction, DECISIONS 2026-11-16): at rest the light grey X of 2.png, #B4B4B4 disc + white cross
    // kXAlphaPct over the tab fill; hot = opaque red #E81123, pressed = opaque dark red #B10E1C, both with an opaque
    // white cross.
    if (state == 0) {
        fill = Blend(bg, kFixed.xDisc, kXAlphaPct);
        glyph = Blend(bg, kFixed.xGlyph, kXAlphaPct);
    } else {
        fill = state == 1 ? kFixed.xHot : kFixed.xDown;
        glyph = kFixed.xGlyph;
    }
}

void Fill(HDC dc, int l, int t, int r, int b, COLORREF c) noexcept
{
    if (r <= l || b <= t)
        return;
    const RECT rc = { l, t, r, b };
    ::SetDCBrushColor(dc, c);
    ::FillRect(dc, &rc, static_cast<HBRUSH>(::GetStockObject(DC_BRUSH)));
}

inline DWORD Px(COLORREF c) noexcept
{
    return (static_cast<DWORD>(GetRValue(c)) << 16) | (static_cast<DWORD>(GetGValue(c)) << 8) | GetBValue(c);
}

// The round X, anti-aliased by 4x4 supersampling straight into the DIB (pixels outside the circle keep what is
// below). Cross: two strokes along the diagonals, +-0.25 d on both axes, 0.1 d wide (>= 1 px).
void PaintX(DWORD* bits, int w, int h, int clipRight, const RECT& xr, COLORREF fill, COLORREF glyph) noexcept
{
    const double d = static_cast<double>(xr.right - xr.left);
    const double r = d / 2.0, cx = xr.left + r, cy = xr.top + r;
    const double halfLen = d * 0.25 * 1.41421356;
    const double halfW = (d * 0.1 < 1.0 ? 1.0 : d * 0.1) / 2.0;
    const int S = 4;
    const int fr = GetRValue(fill), fg = GetGValue(fill), fb = GetBValue(fill);
    const int gr = GetRValue(glyph), gg = GetGValue(glyph), gb = GetBValue(glyph);
    const int x0 = xr.left > 0 ? xr.left : 0, y0 = xr.top > 0 ? xr.top : 0;
    const int x1 = xr.right < clipRight ? xr.right : clipRight, y1 = xr.bottom < h ? xr.bottom : h;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1 && x < w; ++x) {
            DWORD& px = bits[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
            const int br = static_cast<int>((px >> 16) & 0xFF), bg = static_cast<int>((px >> 8) & 0xFF), bb = static_cast<int>(px & 0xFF);
            int sr = 0, sg = 0, sb = 0;
            for (int sy = 0; sy < S; ++sy) {
                for (int sx = 0; sx < S; ++sx) {
                    const double dx = x + (sx + 0.5) / S - cx, dy = y + (sy + 0.5) / S - cy;
                    if (dx * dx + dy * dy > r * r) {
                        sr += br; sg += bg; sb += bb;
                        continue;
                    }
                    const double u = std::fabs(dx + dy) / 1.41421356, v = std::fabs(dx - dy) / 1.41421356;
                    if ((v <= halfW && u <= halfLen) || (u <= halfW && v <= halfLen)) {
                        sr += gr; sg += gg; sb += gb;
                    } else {
                        sr += fr; sg += fg; sb += fb;
                    }
                }
            }
            const int n = S * S;
            px = (static_cast<DWORD>((sr + n / 2) / n) << 16) | (static_cast<DWORD>((sg + n / 2) / n) << 8) |
                 static_cast<DWORD>((sb + n / 2) / n);
        }
    }
}

// ---- T23a tab shape (Dragablz Trapezoid, measured against 2.png) ----
// Local coordinates (y down) of a shape of width W and height H, k = dpi / 96, r1 = 3k, r2 = 6k, t = tan20 * (H - 2 r1):
//   (0, H) -concave quarter circle r1 (centre (0, H - r1))-> (r1, H - r1) -side-> (r1 + t, r1)
//   -round corner r2-> (r1 + t + r2, 0) -top-> mirror ... -> (W, H) -bottom-> (0, H)
// The outline is a 1 px (border) band INSIDE the shape (the C# pen is 2 px wide and clipped to the shape).
struct Shape {
    static constexpr int kMax = 40;
    double px[kMax], py[kMax];   // polygon, tab client coordinates
    int n;
    double left, width, r1, corner;   // corner = local x where the round top-left corner ends (r1 + t + r2)
    int top, height;

    void Build(double l, double w, int t, int h, double k) noexcept
    {
        left = l;
        width = w;
        top = t;
        height = h;
        r1 = 3.0 * k;
        const double r2 = 6.0 * k, side = kTan20 * (h - 2.0 * r1);
        corner = r1 + side + r2;
        double lx[kMax / 2], ly[kMax / 2];
        int m = 0;
        constexpr int kFlareSegs = 6, kCornerSegs = 8;
        for (int i = 0; i <= kFlareSegs; ++i) {   // bottom-left flare (0, H) .. (r1, H - r1)
            const double th = (kPi / 2.0) * i / kFlareSegs;
            lx[m] = r1 * std::sin(th);
            ly[m] = h - r1 + r1 * std::cos(th);
            ++m;
        }
        // top-left corner: P2 = (r1 + side, r1) .. P3 = (corner, 0) on a circle of radius r2 whose centre lies below
        // the chord (the arc bulges up / left)
        const double p2x = r1 + side, p2y = r1, p3x = corner, p3y = 0.0;
        const double dx = p3x - p2x, dy = p3y - p2y, len = std::sqrt(dx * dx + dy * dy);
        const double hh = std::sqrt((r2 * r2 - len * len / 4.0) > 0.0 ? (r2 * r2 - len * len / 4.0) : 0.0);
        const double cx = (p2x + p3x) / 2.0 + hh * (-dy / len), cy = (p2y + p3y) / 2.0 + hh * (dx / len);
        const double a0 = std::atan2(p2y - cy, p2x - cx);
        double da = std::atan2(p3y - cy, p3x - cx) - a0;
        while (da > kPi)
            da -= 2.0 * kPi;
        while (da <= -kPi)
            da += 2.0 * kPi;
        for (int i = 0; i <= kCornerSegs; ++i) {
            const double a = a0 + da * i / kCornerSegs;
            lx[m] = (i == kCornerSegs) ? p3x : cx + r2 * std::cos(a);
            ly[m] = (i == kCornerSegs) ? p3y : cy + r2 * std::sin(a);
            ++m;
        }
        n = 0;
        for (int i = 0; i < m; ++i, ++n) {   // left half, then the mirrored right half backwards
            px[n] = left + lx[i];
            py[n] = top + ly[i];
        }
        for (int i = m - 1; i >= 0; --i, ++n) {
            px[n] = left + width - lx[i];
            py[n] = top + ly[i];
        }
    }
    // x interval of the shape on the horizontal line y (false = the line misses it)
    bool Span(double y, double& xl, double& xr) const noexcept
    {
        bool any = false;
        xl = 1e9;
        xr = -1e9;
        for (int i = 0; i < n; ++i) {
            const int j = (i + 1 == n) ? 0 : i + 1;
            const double ay = py[i], by = py[j];
            if ((ay <= y && y < by) || (by <= y && y < ay)) {
                const double x = px[i] + (y - ay) * (px[j] - px[i]) / (by - ay);
                if (x < xl)
                    xl = x;
                if (x > xr)
                    xr = x;
                any = true;
            }
        }
        return any;
    }
    // squared distance from (x, y) to the outline
    double Dist2(double x, double y) const noexcept
    {
        double best = 1e18;
        for (int i = 0; i < n; ++i) {
            const int j = (i + 1 == n) ? 0 : i + 1;
            const double ax = px[i], ay = py[i], bx = px[j], by = py[j];
            // cheap reject: distance to the edge's bounding box
            const double ex = x < (ax < bx ? ax : bx) ? (ax < bx ? ax : bx) - x : (x > (ax > bx ? ax : bx) ? x - (ax > bx ? ax : bx) : 0.0);
            const double ey = y < (ay < by ? ay : by) ? (ay < by ? ay : by) - y : (y > (ay > by ? ay : by) ? y - (ay > by ? ay : by) : 0.0);
            if (ex * ex + ey * ey >= best)
                continue;
            const double vx = bx - ax, vy = by - ay, wx = x - ax, wy = y - ay;
            const double vv = vx * vx + vy * vy;
            double t = vv > 0.0 ? (wx * vx + wy * vy) / vv : 0.0;
            t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
            const double qx = wx - t * vx, qy = wy - t * vy, d2 = qx * qx + qy * qy;
            if (d2 < best)
                best = d2;
        }
        return best;
    }
    bool Contains(double x, double y) const noexcept
    {
        if (y < top || y >= top + height)
            return false;
        double xl = 0.0, xr = 0.0;
        return Span(y, xl, xr) && x >= xl && x < xr;
    }
};

struct ShapeColours {
    COLORREF border;                // outline
    COLORREF fillTop, fillBottom;   // fill gradient (already mixed with the active fill by the tab's level)
    COLORREF base;                  // bottom band between the flares: border (inactive) .. active fill (active)
};

// Paints the shape into the DIB (columns < clipRight). Pixels far from the outline are written directly, edge pixels
// are 4x4 supersampled: outside samples keep the pixel below (strip, another tab), inside samples are outline
// (within 'border' of the outline) or fill.
void PaintShape(DWORD* bits, int w, int h, int clipRight, const Shape& s, const ShapeColours& c, int border) noexcept
{
    constexpr int S = 4;
    const double inv = 1.0 / S, bw = static_cast<double>(border), bw2 = bw * bw;
    // rows the round top corners can reach: corner - r1 = side + r2 (more than the arc's r2 rows: conservative,
    // costs only speed) + the outline band + AA (review_T23 S5: comment matches the value)
    const double nearCornerRows = s.corner - s.r1 + bw + 1.5;
    // review_T23 T4: the bottom band takes 'base' (the active tab covers the base line) between the flare ends r1 and
    // W - r1, both rounded to whole pixels (2.png: white up to the pixel the right flare ends in, as WPF snaps it);
    // at 96 dpi the left end is a pixel edge already.
    const double coverL = std::floor(s.left + s.r1 + 0.5) - s.left;
    const double coverR = std::floor(s.left + s.width - s.r1 + 0.5) - s.left;
    const int rowEnd = (s.top + s.height < h) ? s.top + s.height : h;
    const int xLimit = (clipRight < w) ? clipRight : w;
    const auto fillAt = [&c, &s](double ly) {
        return Lerp(c.fillTop, c.fillBottom, ly / static_cast<double>(s.height));
    };
    for (int r = (s.top > 0 ? s.top : 0); r < rowEnd; ++r) {
        double sxl[S], sxr[S];
        double xlMin = 1e9, xlMax = -1e9, xrMin = 1e9, xrMax = -1e9;
        bool all = true, any = false;
        for (int sy = 0; sy < S; ++sy) {
            if (s.Span(r + (sy + 0.5) * inv, sxl[sy], sxr[sy])) {
                any = true;
                xlMin = sxl[sy] < xlMin ? sxl[sy] : xlMin;
                xlMax = sxl[sy] > xlMax ? sxl[sy] : xlMax;
                xrMin = sxr[sy] < xrMin ? sxr[sy] : xrMin;
                xrMax = sxr[sy] > xrMax ? sxr[sy] : xrMax;
            } else {
                all = false;
            }
        }
        if (!any)
            continue;
        const int ly0 = r - s.top;
        const COLORREF rowFill = fillAt(ly0 + 0.5);
        const COLORREF rowFar = (ly0 < border) ? c.border : (ly0 >= s.height - border ? c.base : rowFill);
        COLORREF subFill[S];
        for (int sy = 0; sy < S; ++sy)
            subFill[sy] = fillAt(ly0 + (sy + 0.5) * inv);
        const bool cornerRows = ly0 < nearCornerRows;
        const double cornerL = s.left + s.corner + 1.0, cornerR = s.left + s.width - s.corner - 1.0;
        double cxl = 0.0, cxr = 0.0;
        const bool centreRow = s.Span(r + 0.5, cxl, cxr);
        int xa = static_cast<int>(std::floor(xlMin));
        int xb = static_cast<int>(std::ceil(xrMax));
        xa = xa < 0 ? 0 : xa;
        xb = xb > xLimit ? xLimit : xb;
        DWORD* row = bits + static_cast<size_t>(r) * static_cast<size_t>(w);
        for (int x = xa; x < xb; ++x) {
            const bool clear = all && x >= xlMax + bw + 1.5 && x + 1 <= xrMin - bw - 1.5 &&
                             (!cornerRows || (x >= cornerL && x + 1 <= cornerR));
            if (clear) {
                row[x] = Px(rowFar);
                continue;
            }
            const double d2 = s.Dist2(x + 0.5, r + 0.5);
            const bool centreIn = centreRow && x + 0.5 >= cxl && x + 0.5 < cxr;
            if (!centreIn && d2 >= 0.5)
                continue;   // outside, more than half a pixel diagonal away
            if (centreIn && all && x >= xlMax && x + 1 <= xrMin && d2 >= (bw + 0.7072) * (bw + 0.7072)) {
                row[x] = Px(rowFill);   // inside, clear of the outline band
                continue;
            }
            const DWORD below = row[x];
            int sr = 0, sg = 0, sb = 0, nBelow = 0;
            for (int sy = 0; sy < S; ++sy) {
                const double ys = r + (sy + 0.5) * inv, ly = ys - s.top;
                for (int sx = 0; sx < S; ++sx) {
                    const double xs = x + (sx + 0.5) * inv;
                    if (!(xs >= sxl[sy] && xs < sxr[sy])) {
                        ++nBelow;
                        continue;
                    }
                    COLORREF col;
                    if (s.Dist2(xs, ys) < bw2) {
                        const double lx = xs - s.left;
                        col = (ly >= s.height - bw && lx >= coverL && lx <= coverR) ? c.base : c.border;
                    } else {
                        col = subFill[sy];
                    }
                    sr += GetRValue(col);
                    sg += GetGValue(col);
                    sb += GetBValue(col);
                }
            }
            sr += static_cast<int>((below >> 16) & 0xFF) * nBelow;
            sg += static_cast<int>((below >> 8) & 0xFF) * nBelow;
            sb += static_cast<int>(below & 0xFF) * nBelow;
            constexpr int N = S * S;
            row[x] = (static_cast<DWORD>((sr + N / 2) / N) << 16) | (static_cast<DWORD>((sg + N / 2) / N) << 8) |
                     static_cast<DWORD>((sb + N / 2) / N);
        }
    }
}

void ShapeOfItem(const RECT& ir, const CDocTabView::Metrics& m, Shape& s) noexcept
{
    const double side = kTan20 * (m.height - 6.0 * m.k);
    s.Build(static_cast<double>(ir.left - m.itemOrg), static_cast<double>(ir.right - ir.left) + 3.0 * m.k + side, m.top,
            m.height, m.k);
}

}  // namespace

CDocTabView::Metrics CDocTabView::TabMetrics() const noexcept
{
    return MetricsFor(TabDpi(), m_fontHeight, m_fontAscent, m_fontDescent);
}

CDocTabView::Metrics CDocTabView::MetricsFor(UINT dpi, int fontHeight, int fontAscent, int fontDescent) noexcept
{
    Metrics m = {};
    m.k = static_cast<double>(dpi) / 96.0;
    m.border = Dpi::Scale(1, dpi) < 1 ? 1 : Dpi::Scale(1, dpi);
    m.top = Dpi::Scale(3, dpi);
    const int h22 = Dpi::Scale(22, dpi);
    m.height = h22;
    m.textBase = Dpi::Scale(16, dpi);
    // review_T23 G1: the shape grows with the tab font. The default fonts (Segoe UI 9 pt: TEXTMETRIC height 15 / 20 /
    // 25 / 32 at 96 / 120 / 144 / 192 dpi) need at most s(22) (15 + 5 = 20, 26, 33, 42 <= 22 / 28 / 33 / 44), so 2.png's
    // geometry is unchanged for them; a larger font gets height + s(5) (>= 2 free rows above and below the label
    // cell inside the outline rows at 96 dpi) and its cell centred.
    if (fontHeight > 0) {
        const int need = fontHeight + Dpi::Scale(5, dpi);
        if (need > h22)
            m.height = need;
        const bool fits = m.height == h22 && m.textBase - fontAscent >= m.border &&
                          m.textBase + fontDescent <= m.height - m.border;
        if (!fits)
            m.textBase = (m.height - fontHeight) / 2 + fontAscent;
    }
    // A taller shape has longer slanted sides (tan 20 per extra row): the label starts that much further right (the
    // left side must not run through its first glyph), and the item grows by the same amount (padding on both sides)
    // so the label .. X gap stays. 0 for the default fonts.
    const int grow = m.height - h22;
    const int shift = grow > 0 ? static_cast<int>(std::ceil(kTan20 * grow)) : 0;
    m.itemOrg = 2;
    m.padX = Dpi::Scale(18, dpi) + (shift + 1) / 2;
    m.textLeft = Dpi::Scale(14, dpi) + shift;
    m.textXGap = Dpi::Scale(2, dpi);
    m.xDiam = Dpi::Scale(12, dpi);
    m.xRight = Dpi::Scale(6, dpi);
    m.xTop = (m.height - m.xDiam) / 2;
    return m;
}

// The frame's DPI (m_dpi: set before the tab view is created, updated by ApplyDpi before ApplyFonts sets the new
// font here) - the same DPI as the tab font, also under the Debug DPI hook 33 that does not move the window.
UINT CDocTabView::TabDpi() const noexcept
{
    return m_frame.m_dpi != 0 ? m_frame.m_dpi : Dpi::ForWindow(m_tab.m_hWnd);
}

int CDocTabView::CalcTabHeight()
{
    // review_T23 G1: the tab font's metrics decide the shape height (TabMetrics); every font change of the strip
    // (creation, CTabViewImpl::OnSetFont from ApplyFonts / a DPI change, WM_THEMECHANGED) comes through here.
    m_fontHeight = m_fontAscent = m_fontDescent = 0;
    if (const HDC dc = ::CreateCompatibleDC(nullptr)) {
        const HGDIOBJ f = reinterpret_cast<HGDIOBJ>(m_tab.SendMessage(WM_GETFONT));
        const HGDIOBJ old = f ? ::SelectObject(dc, f) : nullptr;
        TEXTMETRICW tm = {};
        if (::GetTextMetricsW(dc, &tm)) {
            m_fontHeight = static_cast<int>(tm.tmHeight);
            m_fontAscent = static_cast<int>(tm.tmAscent);
            m_fontDescent = static_cast<int>(tm.tmDescent);
        }
        if (old)
            ::SelectObject(dc, old);
        ::DeleteDC(dc);
    }
    const Metrics m = TabMetrics();
    // comctl32 makes an item label width + 2 * cx wide (T23a: the C# tab spacing, label + 36 px at 96 dpi) and
    // fontHeight + 2 * cy high, starting 2 px below the control top: the item covers the shape rows down to the row
    // above the base line (a press on the base line row is moved into the item, OnTabXButtonDown).
    // The item height is measured through comctl32's own layout: item height = Base::CalcTabHeight() - 4
    // (it inserts / deletes a probe item, so comctl32 re-measures every item). comctl32 re-measures the
    // ROW height only after a WM_SETFONT with a different font handle (measured T23a: the padding alone changes
    // nothing), hence the NULL / font pair before each measurement. Row = max(minimum, base + 2 cy), e.g.
    // max(18, 14 + 2 cy) at 96 dpi; base comes from a measurement at cy = 8 (above the minimum).
    m_tab.SendMessage(TCM_SETMINTABWIDTH, 0, static_cast<LPARAM>(-1));
    const auto measure = [this, &m](int cy) {
        m_tab.SendMessage(TCM_SETPADDING, 0, MAKELPARAM(m.padX, cy));
        const LRESULT font = m_tab.SendMessage(WM_GETFONT);
        m_tab.SendMessage(WM_SETFONT, 0, FALSE);
        m_tab.SendMessage(WM_SETFONT, static_cast<WPARAM>(font), FALSE);
        return Base::CalcTabHeight() - 4;
    };
    const int base = measure(8) - 16;
    const int want = m.top + m.height - m.border - 2;   // item top = 2 .. the row above the base line (rounded down)
    int cy = (want - base) / 2;
    if (cy < 0)
        cy = 0;
    measure(cy);
    return m.top + m.height;   // the strip: margin rows + the shapes (their bottom row is the base line)
}

bool CDocTabView::XRect(int item, RECT& rc) const noexcept
{
    RECT ir = {};
    if (m_tab.m_hWnd == nullptr || !::SendMessageW(m_tab.m_hWnd, TCM_GETITEMRECT, static_cast<WPARAM>(item), reinterpret_cast<LPARAM>(&ir)))
        return false;
    const Metrics m = TabMetrics();
    rc.right = ir.right - m.itemOrg - m.xRight;
    rc.left = rc.right - m.xDiam;
    rc.top = m.top + m.xTop;
    rc.bottom = rc.top + m.xDiam;
    return true;
}

int CDocTabView::VisibleRight() const noexcept
{
    RECT rc = {};
    ::GetClientRect(m_tab.m_hWnd, &rc);
    const HWND ud = ::FindWindowExW(m_tab.m_hWnd, nullptr, UPDOWN_CLASSW, nullptr);
    if (ud != nullptr && ::IsWindowVisible(ud)) {
        RECT ur = {};
        ::GetWindowRect(ud, &ur);
        ::MapWindowPoints(nullptr, m_tab.m_hWnd, reinterpret_cast<POINT*>(&ur), 2);
        if (ur.left < rc.right)
            return ur.left;
    }
    return rc.right;
}

// review_T22 S1: comctl32 may recompute its layout (and show / hide the scroll up-down) lazily inside the first
// TCM_GETITEMRECT after an insert / delete; ask for one item rect before VisibleRight() looks at the up-down.
static void SyncTabLayout(HWND tab) noexcept
{
    RECT ir = {};
    ::SendMessageW(tab, TCM_GETITEMRECT, 0, reinterpret_cast<LPARAM>(&ir));
}

int CDocTabView::XHitTest(POINT pt) const noexcept
{
    if (m_tab.m_hWnd == nullptr)
        return -1;
    SyncTabLayout(m_tab.m_hWnd);
    if (pt.x >= VisibleRight())
        return -1;
    const int n = static_cast<int>(::SendMessageW(m_tab.m_hWnd, TCM_GETITEMCOUNT, 0, 0));
    for (int i = 0; i < n; ++i) {
        RECT xr = {};
        if (XRect(i, xr) && ::PtInRect(&xr, pt))
            return i;
    }
    return -1;
}

void CDocTabView::InvalidateX(int item) noexcept
{
    RECT xr = {};
    if (item >= 0 && XRect(item, xr)) {
        ::InflateRect(&xr, 1, 1);
        m_tab.InvalidateRect(&xr, FALSE);
    }
}

void CDocTabView::SetHotX(int item) noexcept
{
    if (item == m_xHot)
        return;
    const int old = m_xHot;
    m_xHot = item;
    InvalidateX(old);
    InvalidateX(item);
    // The tab's tooltip tool is the whole item: make it ask for the text again (path <-> "Close" / "Close (Ctrl+W)").
    if (const HWND tt = m_tab.GetTooltips()) {
        ::SendMessageW(tt, TTM_POP, 0, 0);
        ::SendMessageW(tt, TTM_ACTIVATE, FALSE, 0);
        ::SendMessageW(tt, TTM_ACTIVATE, TRUE, 0);
    }
}

void CDocTabView::UpdateTooltipText(LPNMTTDISPINFO pTTDI)
{
    const int item = static_cast<int>(pTTDI->hdr.idFrom);
    POINT pt = {};
    int shown = item;
    if (::GetCursorPos(&pt) && ::ScreenToClient(m_tab.m_hWnd, &pt)) {
        if (XHitTest(pt) == item && item >= 0) {
            // review_T22 S7: Ctrl+W closes the ACTIVE tab only, so only its X names the shortcut
            pTTDI->lpszText = const_cast<LPWSTR>(item == m_tab.GetCurSel() ? L"Close (Ctrl+W)" : L"Close");
            return;
        }
        const int shape = TabHitTest(pt);   // T23a: the tab whose shape is under the mouse (it may reach into this item)
        if (shape >= 0)
            shown = shape;
    }
    const DocView* v = PageView(shown);
    pTTDI->lpszText = v ? const_cast<LPWSTR>(v->TabTooltip().c_str()) : const_cast<LPWSTR>(L"");
}

// ---- T23a hit test by shape ----

int CDocTabView::TabHitTest(POINT pt) const noexcept
{
    if (m_tab.m_hWnd == nullptr)
        return -1;
    SyncTabLayout(m_tab.m_hWnd);
    RECT client = {};
    ::GetClientRect(m_tab.m_hWnd, &client);
    if (pt.x < 0 || pt.y < 0 || pt.y >= client.bottom || pt.x >= VisibleRight())
        return -1;
    const Metrics m = TabMetrics();
    const auto hits = [&](int i) {
        RECT ir = {};
        if (!::SendMessageW(m_tab.m_hWnd, TCM_GETITEMRECT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&ir)))
            return false;
        if (pt.x < ir.left - m.itemOrg - 1 || pt.x > ir.right + 4 * m.height)   // far from this shape
            return false;
        Shape s;
        ShapeOfItem(ir, m, s);
        return s.Contains(pt.x + 0.5, pt.y + 0.5);
    };
    int raised[kAnimMax + 1] = {};
    double lev[kAnimMax + 1] = {};
    const int nr = RaisedPages(raised, lev);
    for (int k = nr - 1; k >= 0; --k)   // top-most first: the raised pages backwards, then the rest right to left
        if (hits(raised[k]))
            return raised[k];
    const int n = static_cast<int>(::SendMessageW(m_tab.m_hWnd, TCM_GETITEMCOUNT, 0, 0));
    for (int i = n - 1; i >= 0; --i) {
        bool isRaised = false;
        for (int k = 0; k < nr; ++k)
            isRaised = isRaised || raised[k] == i;
        if (!isRaised && hits(i))
            return i;
    }
    return -1;
}

LRESULT CDocTabView::OnTabsContextMenu(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    if (reinterpret_cast<HWND>(wParam) != m_tab.m_hWnd || (pt.x == -1 && pt.y == -1) || ::WindowFromPoint(pt) != m_tab.m_hWnd) {
        bHandled = FALSE;   // keyboard menu / not on the strip: WTL as before
        return 0;
    }
    POINT c = pt;
    ::ScreenToClient(m_tab.m_hWnd, &c);
    OnContextMenu(TabHitTest(c), pt);   // WTL's TBVN_CONTEXTMENU, page = the shape under the mouse (-1: none)
    return 0;
}

// ---- mouse on the X ----

void CDocTabView::DropHotX() noexcept
{
    const int old = m_xHot;
    m_xHot = -1;
    InvalidateX(old);   // invalidation only (quiet functions: no synchronous paint)
}

int CDocTabView::XPressItem() const noexcept
{
    if (!m_xPressing)
        return -1;
    const int n = GetPageCount();
    for (int i = 0; i < n; ++i)
        if (const DocView* v = PageView(i))
            if (v->Id() == m_xPressViewId)
                return i;
    return -1;
}

LRESULT CDocTabView::OnTabXButtonDown(UINT uMsg, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    m_xSwallowUp = false;        // a new press: a pending swallow (G1) whose button up never came is over
    m_xLastClickValid = false;   // and a later WM_LBUTTONDBLCLK pairs with this press, not with the last X click
    const POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    const int item = XHitTest(pt);
    const DocView* v = PageView(item);
    if (v == nullptr) {
        // T23a: not on an X - the tab under the mouse is the one whose SHAPE is there (the shapes overlap their
        // neighbours' item rects and reach down to the base line row below the item rects).
        const int shape = TabHitTest(pt);
        TCHITTESTINFO hti = {};
        hti.pt = pt;
        const int cc = static_cast<int>(::SendMessageW(m_tab.m_hWnd, TCM_HITTEST, 0, reinterpret_cast<LPARAM>(&hti)));
        if (shape == cc) {
            bHandled = FALSE;   // comctl32 selects as usual (TCN_SELCHANGING guard)
            return 0;
        }
        if (shape < 0)
            return 0;   // bare strip (between two tabs' top corners, above the tabs): nothing to select
        RECT ir = {};
        if (!m_tab.GetItemRect(shape, &ir)) {
            bHandled = FALSE;
            return 0;
        }
        // review_T23 S2: the item rect's CENTRE (left of the scroll up-down), away from every neighbour item - so the
        // press lands in 'shape' whatever comctl32 does with the selected item's inflated rect in its hit test.
        const int visRight = VisibleRight();
        int x = (ir.left + ir.right) / 2;
        if (x >= visRight)
            x = visRight - 1;
        if (x < ir.left)
            x = ir.left;
        const int y = (ir.top + ir.bottom) / 2;
        return m_tab.DefWindowProc(uMsg, wParam, MAKELPARAM(x, y));   // comctl32 selects 'shape' (guard as usual)
    }
    // Swallowed: comctl32 never sees the press, so the tab is not selected before it closes.
    if (const HWND tt = m_tab.GetTooltips())
        ::SendMessageW(tt, TTM_POP, 0, 0);
    m_xPressing = true;
    m_xPressViewId = v->Id();
    // review_T22 R1-G1: Windows measures a double click from the first BUTTON DOWN (its point and time), not from the
    // release - keep both; a click that closes copies them into m_xLastClick*.
    m_xPressTime = static_cast<DWORD>(::GetMessageTime());
    m_xPressPt = pt;
    ::ClientToScreen(m_tab.m_hWnd, &m_xPressPt);
    m_tab.SetCapture();
    SetHotX(item);
    InvalidateX(item);
    return 0;
}

// review_T22 G1: the first click of a fast double click on an X queued a close, and the executor ran it (OnIdle)
// before the second press arrived: the tabs have moved left under the mouse, so the WM_LBUTTONDBLCLK would land on
// another tab's X (closing a second document), on a label (selecting it) or on nothing - depending on the label
// widths. A WM_LBUTTONDBLCLK within the double-click time and rectangle of the last closing X click is therefore
// swallowed with its button up (neither comctl32 nor a new X press sees it). Outside them: an ordinary press.
// The test mirrors the system's own (R1-G1): measured from the closing click's BUTTON DOWN (m_xLastClickPt / Time =
// its press), a rectangle SM_CXDOUBLECLK x SM_CYDOUBLECLK CENTRED on that point (half the width / height on each
// side; ReactOS win32k co_IntProcessMouseMessage: abs(dx) < SM_CXDOUBLECLK / 2, (time2 - time1) < double-click
// time). Bounds here are inclusive (<=), one pixel / millisecond more than the system, never less: a real
// WM_LBUTTONDBLCLK that completes the closing click is always inside. The time is an unsigned DWORD difference, so
// the GetTickCount wrap (49.7 days) is harmless; a DBLCLK "older" than the press gives a huge dt (not swallowed).
LRESULT CDocTabView::OnTabXButtonDblClk(UINT uMsg, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
    if (m_xLastClickValid) {
        m_xLastClickValid = false;   // one double click per closing click
        POINT spt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ::ClientToScreen(m_tab.m_hWnd, &spt);
        const DWORD dt = static_cast<DWORD>(::GetMessageTime()) - m_xLastClickTime;
        const int dx = spt.x - m_xLastClickPt.x, dy = spt.y - m_xLastClickPt.y;
        const int cx = ::GetSystemMetrics(SM_CXDOUBLECLK) / 2, cy = ::GetSystemMetrics(SM_CYDOUBLECLK) / 2;
        if (dt <= ::GetDoubleClickTime() && std::abs(dx) <= cx && std::abs(dy) <= cy) {
            m_xSwallowUp = true;
            return 0;
        }
    }
    return OnTabXButtonDown(uMsg, wParam, lParam, bHandled);
}

LRESULT CDocTabView::OnTabXButtonUp(UINT, WPARAM, LPARAM lParam, BOOL& bHandled)
{
    if (m_xSwallowUp) {   // G1: the button up of a swallowed double click
        m_xSwallowUp = false;
        return 0;
    }
    if (!m_xPressing) {
        bHandled = FALSE;
        return 0;
    }
    const POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    const UINT id = m_xPressViewId;
    const int pressItem = XPressItem();
    const DocView* v = PageView(XHitTest(pt));
    const bool click = (v != nullptr && v->Id() == id);
    m_xPressing = false;
    m_xPressViewId = 0;
    if (::GetCapture() == m_tab.m_hWnd)
        ::ReleaseCapture();   // WM_CAPTURECHANGED: nothing left to reset
    InvalidateX(pressItem);
    m_xLastClickValid = false;
    if (click) {
        m_xLastClickValid = true;   // G1: a double click completed by the next press is swallowed
        m_xLastClickTime = m_xPressTime;   // R1-G1: the PRESS of this click (the system's reference), not the release
        m_xLastClickPt = m_xPressPt;
        m_frame.RequestCloseView(id);   // queued (md 1.6), by view id - as the middle click / Ctrl+W
    }
    return 0;
}

LRESULT CDocTabView::OnTabXCaptureChanged(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    if (m_xPressing) {   // capture taken away (another window, Alt+Tab, a menu): the press is cancelled
        InvalidateX(XPressItem());
        m_xPressing = false;
        m_xPressViewId = 0;
    }
    bHandled = FALSE;
    return 0;
}

LRESULT CDocTabView::OnTabXMouseMove(UINT, WPARAM, LPARAM lParam, BOOL& bHandled)
{
    const POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    const int item = XHitTest(pt);
    const bool hotChanged = (item != m_xHot);
    if (hotChanged) {
        SetHotX(item);   // also makes the tooltip ask for its text again
        if (m_xPressing)
            InvalidateX(XPressItem());
    }
    // T23a: the tooltip tool is the comctl32 item; when the SHAPE under the mouse changes inside the same item (a
    // neighbour's slanted side reaches into it) the text must be asked for again as well.
    TCHITTESTINFO hti = {};
    hti.pt = pt;
    const int cc = static_cast<int>(::SendMessageW(m_tab.m_hWnd, TCM_HITTEST, 0, reinterpret_cast<LPARAM>(&hti)));
    const int shape = TabHitTest(pt);
    if (!hotChanged && cc == m_tipItem && shape != m_tipShape) {
        if (const HWND tt = m_tab.GetTooltips()) {
            ::SendMessageW(tt, TTM_POP, 0, 0);
            ::SendMessageW(tt, TTM_ACTIVATE, FALSE, 0);
            ::SendMessageW(tt, TTM_ACTIVATE, TRUE, 0);
        }
    }
    m_tipItem = cc;
    m_tipShape = shape;
    if (item != -1) {
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, m_tab.m_hWnd, 0 };
        ::TrackMouseEvent(&tme);
    }
    bHandled = FALSE;   // comctl32: hot tracking, tooltip relay
    return 0;
}

LRESULT CDocTabView::OnTabXMouseLeave(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    if (m_xHot != -1) {
        const int old = m_xHot;
        m_xHot = -1;
        InvalidateX(old);
    }
    m_tipItem = m_tipShape = -1;
    bHandled = FALSE;
    return 0;
}

// ---- T23a switch animation ----

bool CDocTabView::PaletteHighContrast() const noexcept
{
#ifdef _DEBUG
    if (m_dbgForce & 1)
        return true;
#endif
    return HighContrast();
}

bool CDocTabView::AnimEnabled() const noexcept
{
#ifdef _DEBUG
    if (m_dbgForce & 2)
        return false;
#endif
    if (m_animMs == 0 || PaletteHighContrast() || ::GetSystemMetrics(SM_REMOTESESSION) != 0)
        return false;
    BOOL on = TRUE;
    if (!::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0))
        on = TRUE;   // query failed: animations count as on
    return on != FALSE;
}

double CDocTabView::LevelOf(UINT viewId) const noexcept
{
    for (int i = 0; i < m_animCount; ++i)
        if (m_anim[i].viewId == viewId)
            return m_anim[i].level;
    return (viewId != 0 && viewId == m_visSel) ? 1.0 : 0.0;
}

int CDocTabView::PageOfViewId(UINT viewId) const noexcept
{
    if (viewId == 0 || m_tab.m_hWnd == nullptr)
        return -1;
    const int n = GetPageCount();
    for (int i = 0; i < n; ++i)
        if (const DocView* v = PageView(i))
            if (v->Id() == viewId)
                return i;
    return -1;
}

int CDocTabView::RaisedPages(int* page, double* level) const noexcept
{
    int n = 0;
    const auto add = [&](UINT id) {
        const double l = LevelOf(id);
        const int p = PageOfViewId(id);
        if (p < 0 || l <= 0.0)
            return;
        for (int k = 0; k < n; ++k)
            if (page[k] == p)
                return;
        if (n < kAnimMax + 1) {
            page[n] = p;
            level[n] = l;
            ++n;
        }
    };
    add(m_visSel);
    for (int i = 0; i < m_animCount; ++i)
        add(m_anim[i].viewId);
    for (int i = 1; i < n; ++i) {   // ascending level (ties: page order), i.e. paint order bottom to top
        for (int j = i; j > 0 && (level[j - 1] > level[j] || (level[j - 1] == level[j] && page[j - 1] > page[j])); --j) {
            const int tp = page[j]; page[j] = page[j - 1]; page[j - 1] = tp;
            const double tl = level[j]; level[j] = level[j - 1]; level[j - 1] = tl;
        }
    }
    return n;
}

void CDocTabView::InvalidateTabOfView(UINT viewId) noexcept
{
    const int p = PageOfViewId(viewId);
    RECT ir = {};
    if (p < 0 || !m_tab.GetItemRect(p, &ir))
        return;
    const Metrics m = TabMetrics();
    RECT client = {};
    m_tab.GetClientRect(&client);
    const RECT rc = { ir.left - m.itemOrg - 1, 0, ir.right + static_cast<int>(3.0 * m.k + kTan20 * m.height) + 2, client.bottom };
    m_tab.InvalidateRect(&rc, FALSE);
}

void CDocTabView::StopAnim() noexcept
{
    m_animCount = 0;
    if (m_animTimer) {
        if (m_tab.m_hWnd != nullptr)
            ::KillTimer(m_tab.m_hWnd, kAnimTimerId);
        m_animTimer = false;
    }
}

void CDocTabView::AdvanceAnim(DWORD now) noexcept
{
    const double step = m_animMs != 0 ? static_cast<double>(now - m_animLast) / static_cast<double>(m_animMs) : 1.0;
    m_animLast = now;
    int o = 0;
    for (int i = 0; i < m_animCount; ++i) {
        AnimTab e = m_anim[i];
        if (PageOfViewId(e.viewId) < 0)
            continue;   // its page was removed: nothing left to paint
        InvalidateTabOfView(e.viewId);   // also when it arrives now: its final look must be painted
        const double target = (e.viewId == m_visSel) ? 1.0 : 0.0;
        e.level = (e.level < target) ? (e.level + step < target ? e.level + step : target)
                                     : (e.level - step > target ? e.level - step : target);
        if (e.level != target)
            m_anim[o++] = e;
    }
    m_animCount = o;
}

void CDocTabView::SyncAnimSelection() noexcept
{
    const int sel = m_tab.m_hWnd ? m_tab.GetCurSel() : -1;
    const DocView* v = PageView(sel);
    const UINT cur = v ? v->Id() : 0;
    if (cur == m_visSel)
        return;
    const UINT old = m_visSel;
    if (cur == 0 || PageOfViewId(old) < 0 || !AnimEnabled()) {   // no fade: nothing shown before / closed / off
        m_visSel = cur;
        StopAnim();
        if (m_tab.m_hWnd)
            m_tab.Invalidate(FALSE);
        return;
    }
    const DWORD now = ::GetTickCount();
    if (m_animCount > 0)
        AdvanceAnim(now);   // the running fades up to now (old targets)
    m_animLast = now;
    const double levelOld = LevelOf(old), levelNew = LevelOf(cur);
    m_visSel = cur;
    const auto set = [this](UINT id, double level) {
        for (int i = 0; i < m_animCount; ++i) {
            if (m_anim[i].viewId == id) {
                m_anim[i].level = level;
                return;
            }
        }
        if (m_animCount == kAnimMax) {   // full: the oldest fade ends at once
            for (int i = 1; i < m_animCount; ++i)
                m_anim[i - 1] = m_anim[i];
            --m_animCount;
        }
        m_anim[m_animCount].viewId = id;
        m_anim[m_animCount].level = level;
        ++m_animCount;
    };
    set(old, levelOld);
    set(cur, levelNew);
    if (!m_animTimer)
        m_animTimer = ::SetTimer(m_tab.m_hWnd, kAnimTimerId, kAnimTickMs, nullptr) != 0;
    if (!m_animTimer)
        m_animCount = 0;   // no timer: switch at once
    m_tab.Invalidate(FALSE);   // invalidation only (also from the quiet functions)
}

LRESULT CDocTabView::OnTabTimer(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
{
    if (wParam != kAnimTimerId) {
        bHandled = FALSE;
        return 0;
    }
    AdvanceAnim(::GetTickCount());
    if (m_animCount == 0)
        StopAnim();
    return 0;
}

LRESULT CDocTabView::OnTabDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    StopAnim();
    m_visSel = 0;
    bHandled = FALSE;
    return 0;
}

#ifdef _DEBUG
DWORD CDocTabView::DbgSetAnimMs(DWORD ms) noexcept
{
    const DWORD old = m_animMs;
    m_animMs = ms != 0 ? ms : kAnimMsDefault;
    return old;
}

LRESULT CDocTabView::DbgAnimState() const noexcept
{
    return static_cast<LRESULT>(m_animCount) | (m_animTimer ? 0x100 : 0) | (AnimEnabled() ? 0x200 : 0);
}

LRESULT CDocTabView::DbgLevel(int page) const noexcept
{
    const DocView* v = PageView(page);
    return v ? static_cast<LRESULT>(std::floor(LevelOf(v->Id()) * 1000.0 + 0.5)) : -1;
}

LRESULT CDocTabView::DbgSetForce(LRESULT flags) noexcept
{
    const LRESULT old = m_dbgForce;
    m_dbgForce = flags;
    if (m_tab.m_hWnd)
        m_tab.Invalidate(FALSE);
    return old;
}
#endif

// ---- painting ----

LRESULT CDocTabView::OnTabPaint(UINT uMsg, WPARAM wParam, LPARAM, BOOL&)
{
    if (uMsg == WM_PRINTCLIENT || wParam != 0) {
        PaintStrip(reinterpret_cast<HDC>(wParam));
        return 0;
    }
    PAINTSTRUCT ps = {};
    if (const HDC dc = ::BeginPaint(m_tab.m_hWnd, &ps)) {
        PaintStrip(dc);
        ::EndPaint(m_tab.m_hWnd, &ps);
    }
    return 0;
}

void CDocTabView::PaintStrip(HDC hdc)
{
    if (hdc == nullptr)
        return;
    RECT client = {};
    m_tab.GetClientRect(&client);
    const int w = client.right, h = client.bottom;
    if (w <= 0 || h <= 0)
        return;
    const Palette pal = ReadPalette(PaletteHighContrast());

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;   // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* pv = nullptr;
    const HBITMAP bmp = ::CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &pv, nullptr, 0);
    const HDC mem = bmp ? ::CreateCompatibleDC(hdc) : nullptr;
    if (mem == nullptr) {   // out of GDI resources: at least a plain background
        if (bmp)
            ::DeleteObject(bmp);
        const COLORREF oldBrush = ::GetDCBrushColor(hdc);   // S8: the caller's DC (WM_PRINTCLIENT) is left as it was
        Fill(hdc, 0, 0, w, h, pal.strip);
        if (oldBrush != CLR_INVALID)
            ::SetDCBrushColor(hdc, oldBrush);
        return;
    }
    DWORD* const bits = static_cast<DWORD*>(pv);
    const HGDIOBJ oldBmp = ::SelectObject(mem, bmp);
    // T23a: the labels are grayscale anti-aliased like 2.png (a copy of the tab font, same metrics, so comctl32's item
    // widths fit); high contrast keeps the tab font itself (the user's ClearType setting).
    const HFONT tabFont = reinterpret_cast<HFONT>(m_tab.SendMessage(WM_GETFONT));
    HFONT aaFont = nullptr;
    LOGFONTW lf = {};
    if (tabFont && !pal.hc && ::GetObjectW(tabFont, sizeof(lf), &lf) == sizeof(lf)) {
        lf.lfQuality = ANTIALIASED_QUALITY;
        aaFont = ::CreateFontIndirectW(&lf);
    }
    const HGDIOBJ font = aaFont ? static_cast<HGDIOBJ>(aaFont) : static_cast<HGDIOBJ>(tabFont);
    const HGDIOBJ oldFont = font ? ::SelectObject(mem, font) : nullptr;
    ::SetBkMode(mem, TRANSPARENT);

    const Metrics m = TabMetrics();
    SyncTabLayout(m_tab.m_hWnd);   // S1: the up-down state of the current layout
    const int right = VisibleRight();
    const int count = m_tab.GetItemCount();
    const int sel = m_tab.GetCurSel();
    const bool focus = (::GetFocus() == m_tab.m_hWnd) &&
                       (LOWORD(m_tab.SendMessage(WM_QUERYUISTATE)) & UISF_HIDEFOCUS) == 0;

    Fill(mem, 0, 0, w, h, pal.strip);
    Fill(mem, 0, h - m.border, w, h, pal.border);   // base line: the top edge of the page area
    ::IntersectClipRect(mem, 0, 0, right, h);         // the scroll up-down covers the rest
    const int pressItem = XPressItem();   // G2: by view id (page indices may have shifted during the press)
    TEXTMETRICW tm = {};
    const int ascent = ::GetTextMetricsW(mem, &tm) ? static_cast<int>(tm.tmAscent) : m.textBase - m.border;

    const auto paintTab = [&](int i, double level) {
        RECT ir = {};
        if (!m_tab.GetItemRect(i, &ir))
            return;
        Shape s;
        ShapeOfItem(ir, m, s);
        const int sl = static_cast<int>(std::floor(s.left)), sr = static_cast<int>(std::ceil(s.left + s.width));
        // review_T23 S3: the real update region (not its bounding box): an animation frame invalidates 2-4 tabs that
        // may lie far apart; the tabs between them are not repainted
        const RECT box = { sl, 0, sr, h };
        if (sr <= 0 || sl >= right || !::RectVisible(hdc, &box))
            return;   // not visible / outside the area being painted
        ShapeColours sc = {};
        sc.border = pal.border;
        sc.fillTop = Lerp(pal.inactiveTop, pal.activeFill, level);
        sc.fillBottom = Lerp(pal.inactiveBottom, pal.activeFill, level);
        sc.base = Lerp(pal.border, pal.activeFill, level);
        ::GdiFlush();   // GDI is done with the DIB: the shape is written straight into its pixels
        PaintShape(bits, w, h, right, s, sc, m.border);

        RECT xr = {};
        XRect(i, xr);
        wchar_t text[kTabItemTextMax + 1] = {};   // the item text: every '&' doubled (ShortenTitle, S4)
        TCITEMW ti = {};
        ti.mask = TCIF_TEXT;
        ti.pszText = text;
        ti.cchTextMax = kTabItemTextMax + 1;
        m_tab.SendMessage(TCM_GETITEMW, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&ti));
        // the baseline sits textBase below the shape's top (2.png: 16 px at 96 dpi), whatever the font's leading;
        // a large tab font: the cell centred in the taller shape (MetricsFor, review_T23 G1)
        RECT tr = { sl + m.textLeft, m.top + m.textBase - ascent, xr.left - m.textXGap, m.top + m.height };
        ::SetTextColor(mem, Lerp(pal.inactiveText, pal.activeText, level));
        ::DrawTextW(mem, text, -1, &tr, DT_SINGLELINE | DT_TOP | DT_LEFT | DT_END_ELLIPSIS | DT_HIDEPREFIX);
        if (i == sel && focus) {
            const int inset = Dpi::Scale(4, TabDpi());
            RECT fr = { tr.left - Dpi::Scale(3, TabDpi()), m.top + inset, xr.left - 1, m.top + m.height - inset };
            ::SetTextColor(mem, pal.activeText);
            ::SetBkColor(mem, pal.activeFill);
            ::DrawFocusRect(mem, &fr);
        }
        ::GdiFlush();
        if (xr.right > 0 && xr.left < right) {
            const int state = (i == pressItem) ? (m_xHot == i ? 2 : 0) : (m_xHot == i ? 1 : 0);
            const COLORREF bg = Lerp(sc.fillTop, sc.fillBottom, 0.5);   // the tab fill at the X (EB inactive, FF active)
            COLORREF fill = 0, glyph = 0;
            XColors(pal, level >= 0.5, state, bg, fill, glyph);
            PaintX(bits, w, h, right, xr, fill, glyph);
        }
    };
    // bottom to top: the tabs at rest left to right (a tab covers its left neighbour's slanted side), then the
    // active one and the fading ones by rising level (the active tab is on top: it covers the base line too)
    int raised[kAnimMax + 1] = {};
    double lev[kAnimMax + 1] = {};
    const int nr = RaisedPages(raised, lev);
    for (int i = 0; i < count; ++i) {
        bool isRaised = false;
        for (int k = 0; k < nr; ++k)
            isRaised = isRaised || raised[k] == i;
        if (!isRaised)
            paintTab(i, 0.0);
    }
    for (int k = 0; k < nr; ++k)
        paintTab(raised[k], lev[k]);
    ::SelectClipRgn(mem, nullptr);

    ::BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    if (oldFont)
        ::SelectObject(mem, oldFont);
    if (aaFont)
        ::DeleteObject(aaFont);
    ::SelectObject(mem, oldBmp);
    ::DeleteDC(mem);
    ::DeleteObject(bmp);
}
