// WelcomeView.cpp - see WelcomeView.h.
#include "WelcomeView.h"
#include "resource.h"

namespace {
const COLORREF kWelcomeBg = RGB(0, 255, 255);   // cyan, like the original application
}

HWND CWelcomeView::Create(HWND hParent)
{
    wchar_t buf[512] = L"";
    ::LoadStringW(ATL::_AtlBaseModule.GetResourceInstance(), IDS_WELCOME_TEXT, buf, 512);
    m_text = buf;
    return CWindowImpl<CWelcomeView>::Create(hParent, ATL::CWindow::rcDefault, nullptr,
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0);
}

void CWelcomeView::SetFont(HFONT hFont)
{
    m_font = hFont;
    if (m_hWnd)
        Invalidate();
}

void CWelcomeView::SetText(const std::wstring& text)
{
    m_text = text;
    if (m_hWnd)
        Invalidate();
}

LRESULT CWelcomeView::OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    bHandled = TRUE;
    return 1;   // painted entirely in WM_PAINT
}

LRESULT CWelcomeView::OnPaint(UINT, WPARAM, LPARAM, BOOL& bHandled)
{
    PAINTSTRUCT ps;
    HDC dc = ::BeginPaint(m_hWnd, &ps);
    RECT rc;
    GetClientRect(&rc);
    HBRUSH bg = ::CreateSolidBrush(kWelcomeBg);
    ::FillRect(dc, &rc, bg);
    ::DeleteObject(bg);

    HGDIOBJ old = ::SelectObject(dc, m_font ? static_cast<HGDIOBJ>(m_font) : ::GetStockObject(DEFAULT_GUI_FONT));
    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, RGB(0, 0, 0));
    // centre the (possibly wrapped) text block vertically
    RECT calc = rc;
    ::DrawTextW(dc, m_text.c_str(), -1, &calc, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
    int h = calc.bottom - calc.top;
    RECT draw = rc;
    draw.top = rc.top + ((rc.bottom - rc.top) - h) / 2;
    draw.bottom = draw.top + h;
    ::DrawTextW(dc, m_text.c_str(), -1, &draw, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    ::SelectObject(dc, old);
    ::EndPaint(m_hWnd, &ps);
    bHandled = TRUE;
    return 0;
}
