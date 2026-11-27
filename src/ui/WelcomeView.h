// WelcomeView.h - the cyan "welcome" client window shown while no file is open (T8).
#pragma once
#include "Wtl.h"
#include <string>

class CWelcomeView : public ATL::CWindowImpl<CWelcomeView>
{
public:
    DECLARE_WND_CLASS_EX(L"DW32.WelcomeView", CS_HREDRAW | CS_VREDRAW, COLOR_WINDOW)

    BEGIN_MSG_MAP(CWelcomeView)
        MESSAGE_HANDLER(WM_PAINT, OnPaint)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBkgnd)
    END_MSG_MAP()

    HWND Create(HWND hParent);
    void SetFont(HFONT hFont);   // not owned
    void SetText(const std::wstring& text);

    LRESULT OnPaint(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL& bHandled);

private:
    HFONT m_font = nullptr;
    std::wstring m_text;
};
