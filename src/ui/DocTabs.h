// DocTabs.h - the tab view of the main frame (T18b3, internal design notes 1.1 / 1.2 / 1.6): a
// WTL::CTabViewImpl (SysTabControl32 + page windows; atlctrlx.h, not edited) whose pages are the DocView windows.
// Page data (pData) = the DocView* (not owned: the frame owns the views and destroys them only in its idle executor;
// m_bDestroyPageOnRemove = false).
//
// What this class adds to CTabViewImpl (CRTP overrides, the vendored header is untouched):
//   * TCN_SELCHANGING: a user tab switch (click / keyboard on the tab strip) is vetoed while the frame says it is
//     not safe (CMainFrame::CanSwitchTab: modal UI, menu, a view handler on the stack, the executor running) - so
//     the tab strip and the shown page never disagree (mdi_design 5.1). Before an allowed switch the active view
//     remembers its focused child.
//   * middle click on a tab (ALT_MSG_MAP(1), the subclassed tab control): a QUEUED close request for that tab (by
//     view id, never by page index).
//   * tooltips: a tab shows the full path of its file; over its close X the ACTIVE tab shows "Close (Ctrl+W)" and an
//     inactive tab "Close" (Ctrl+W closes the active tab only; the tip is reset when the mouse moves onto / off an X
//     so the text is asked for again).
//   * T22a owner-painted strip (DocTabs.cpp; DECISIONS 2026-11-15 Q1-Q4): the REAL SysTabControl32 keeps every item,
//     its text (UIA / MSAA read it unchanged), keyboard handling, tooltips, the scroll up-down and its layout; only
//     WM_PAINT / WM_PRINTCLIENT / WM_ERASEBKGND are taken over (double buffered into a 32-bit DIB, nothing is drawn
//     synchronously: invalidation only). Item rects = TCM_GETITEMRECT, never re-laid out.
//   * T23a look (DECISIONS 2026-11-15 gen14, measured from a reference screenshot; internal design notes): every
//     tab is the trapezoid of the C# Dependencies (Dragablz): 20-degree sides, round top corners (r 6), concave bottom
//     flares (r 3), 1 px inner outline #ACACAC, all anti-aliased by 4x4 supersampling straight into the DIB (no GDI+).
//     Strip #5C8F88 with a #ACACAC base line in its bottom row; inactive fill = vertical gradient #F0F0F0 -> #E5E5E5,
//     active fill #FFFFFF and the active tab covers the base line (joins the page). Tab k's shape starts at its item
//     left - 2 (comctl32's first item left) and reaches 3 + tan(20) * (H - 6) px (96 dpi) past its item right, i.e.
//     over the next tab's left side; the active tab is painted last (on top). Label: black, grayscale anti-aliased
//     tab font. High contrast (SPI_GETHIGHCONTRAST): the same shapes in system colours (strip / inactive
//     COLOR_BTNFACE, active COLOR_WINDOW, outline + base line COLOR_WINDOWTEXT), no gradient, no animation. Colours
//     are read on every paint (no cached GDI objects); WM_THEMECHANGED on the control and OnSystemColorsChanged
//     (frame: WM_SYSCOLORCHANGE / WM_SETTINGCHANGE) invalidate it.
//   * T23a hit testing by SHAPE (TabHitTest): a left press / double click, the middle click and the context menu act on
//     the tab whose painted shape is under the mouse (top-most first); a press there that comctl32 would give to
//     another item is passed on with its point moved into the right item rect; a press on the bare strip (the gap
//     between two tabs' top corners, the rows above the tabs) is swallowed. Tooltips name that tab too.
//   * T23a switch animation: when the active view changes (OnPageActivated - every activation path ends there), the
//     old and the new active tab cross-fade their fill / base row / resting X colours over kAnimMs (150 ms): WM_TIMER on the
//     tab control + InvalidateRect only (never a synchronous paint, also from the quiet functions). State is kept per
//     VIEW ID (never a page index): a removed page simply drops out. Off (immediate switch) with
//     SPI_GETCLIENTAREAANIMATION FALSE (a failing query counts as on), high contrast, SM_REMOTESESSION, when the
//     old active view is gone (its tab was closed) or when SetTimer fails.
//   * T23a rework 1 (review_T23 G1): the tab height follows the tab font: H = max(s(22), font height + s(5)); with
//     a larger message font (Win7 advanced appearance, "Make text bigger") the shapes, the label baseline (centred),
//     the X row, the label start (the slanted side moves right) and the item padding grow with it. The default
//     fonts (Segoe UI 9 pt at 96 / 120 / 144 / 192 dpi) keep the 2.png geometry exactly (H = s(22), baseline
//     s(16)). The font's metrics are taken in CalcTabHeight (every font change goes through it).
//   * an always visible round close X at the right of every tab (T25f per the user's correction: at rest a light grey
//     #B4B4B4 disc + white cross 80 % over the tab fill, as 2.png; hot opaque red #E81123, pressed opaque dark red
//     #B10E1C, both with an opaque white cross; high contrast uses system colours). TCM_SETPADDING (CalcTabHeight, per DPI) widens the items
//     for it - the label is untouched.
//     Left button down on an X is swallowed (no TCN_SELCHANGING, the tab is NOT activated first) and captures the
//     mouse; the release on the same X (same view id) queues m_frame.RequestCloseView(id) like the middle click.
//     A WM_LBUTTONDBLCLK (and its button up) that completes a double click on an X that has just closed a tab is
//     swallowed (review_T22 G1: the strip has moved left under the mouse by then).
//     WTL's floating hover close button (m_bTabCloseButton) is switched off; TBVN_TABCLOSEBTN no longer occurs.
//   * ActivatePage(i): SetActivePage + the TBVN_PAGEACTIVATED notification (CTabViewImpl::SetActivePage alone does not
//     notify).
//   * RemovePageQuiet / InsertPageQuiet / ActivatePageQuiet (T18b3 / T18d): the same page changes as RemovePage /
//     InsertPage / SetActivePage without their synchronous full repaint (InsertPageQuiet does not activate at all;
//     the frame activates one page per batch slice, mdi_design 6.3).
//   * ShortenTitle never shortens: CMainFrame::TabLabel shortens the labels itself (<= kTabTextMax) and keeps the
//     state suffix; ShortenTitle only doubles every '&' for the item text (review_T22 S4), which is therefore up to
//     kTabItemTextMax (= 2 x kTabTextMax) characters long.
// TBVN_PAGEACTIVATED / TBVN_CONTEXTMENU go to the parent (the frame) unchanged (WTL default).
// No PreTranslateMessage: Ctrl+Tab is a frame accelerator (guarded like every switch).
#pragma once
#include "Wtl.h"
#include "DocView.h"
#include <new>

class CMainFrame;

class CDocTabView : public WTL::CTabViewImpl<CDocTabView>
{
public:
    typedef WTL::CTabViewImpl<CDocTabView> Base;
    DECLARE_WND_CLASS_EX(L"DW32.DocTabs", 0, COLOR_APPWORKSPACE)

    explicit CDocTabView(CMainFrame& frame) : m_frame(frame)
    {
        m_bDestroyPageOnRemove = false;   // the frame destroys the views (idle executor)
        m_bNoTabDrag = true;              // no drag reordering (mouse capture / MovePage activation churn)
        m_cchTabTextLength = kTabItemTextMax;   // labels <= kTabTextMax: ShortenTitle (below) never cuts one
        m_bTabCloseButton = false;        // T22a: the painted X of every tab replaces WTL's hover button
    }

    // review_T18b3 S1: CMainFrame::TabLabel is the ONLY place a tab label is shortened (the name part, never the
    // state suffix such as " [failed]"). Its labels are at most kTabTextMax characters.
    static constexpr int kTabTextMax = 64;
    // review_T22 S4: the tab ITEM text is the label with every '&' doubled (ShortenTitle): up to twice as long.
    static constexpr int kTabItemTextMax = 2 * kTabTextMax;

    BEGIN_MSG_MAP(CDocTabView)
        NOTIFY_HANDLER(m_nTabID, TCN_SELCHANGING, OnSelChanging)   // before the chain: CTabViewImpl swallows it
        MESSAGE_HANDLER(WM_CONTEXTMENU, OnTabsContextMenu)          // T23a: the tab under the mouse by shape
        CHAIN_MSG_MAP(Base)
    ALT_MSG_MAP(1)   // the tab control
        MESSAGE_HANDLER(WM_TIMER, OnTabTimer)                // T23a: switch animation
        MESSAGE_HANDLER(WM_DESTROY, OnTabDestroy)
        MESSAGE_HANDLER(WM_MBUTTONUP, OnTabMButtonUp)
        MESSAGE_HANDLER(WM_PAINT, OnTabPaint)               // T22a: owner-painted strip (DocTabs.cpp)
        MESSAGE_HANDLER(WM_PRINTCLIENT, OnTabPaint)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnTabEraseBkgnd)
        MESSAGE_HANDLER(WM_THEMECHANGED, OnTabThemeChanged)
        MESSAGE_HANDLER(WM_LBUTTONDOWN, OnTabXButtonDown)    // before the chain: a press on an X never selects
        MESSAGE_HANDLER(WM_LBUTTONDBLCLK, OnTabXButtonDblClk)   // G1: may complete a double click on a closed X
        MESSAGE_HANDLER(WM_LBUTTONUP, OnTabXButtonUp)
        MESSAGE_HANDLER(WM_MOUSEMOVE, OnTabXMouseMove)
        MESSAGE_HANDLER(WM_MOUSELEAVE, OnTabXMouseLeave)
        MESSAGE_HANDLER(WM_CAPTURECHANGED, OnTabXCaptureChanged)
        CHAIN_MSG_MAP_ALT(Base, 1)
    END_MSG_MAP()

    // T22a: the frame got WM_SYSCOLORCHANGE / WM_SETTINGCHANGE (top-level only): repaint with the new colours.
    void OnSystemColorsChanged() noexcept
    {
        if (PaletteHighContrast())
            StopAnim();   // T23a: high contrast switches at once
        if (m_tab.m_hWnd != nullptr)
            m_tab.Invalidate(FALSE);
    }

    DocView* PageView(int page) const
    {
        return IsValidPageIndex(page) ? static_cast<DocView*>(GetPageData(page)) : nullptr;
    }
    int PageOfView(const DocView* v) const
    {
        const int n = GetPageCount();
        for (int i = 0; i < n; ++i)
            if (GetPageData(i) == v)
                return i;
        return -1;
    }
    // SetActivePage + TBVN_PAGEACTIVATED (-> CMainFrame::OnTabActivated). The caller checked the guard.
    void ActivatePage(int page)
    {
        if (!IsValidPageIndex(page))
            return;
        if (DocView* old = PageView(m_nActivePage))
            if (page != m_nActivePage)
                old->RememberFocus();
        SetActivePage(page);
        OnPageActivated(m_nActivePage);
    }
    // T18d (mdi_design 6.3 "InsertPageQuiet", 7.3 item 12 / S14): CTabViewImpl::InsertPage activates every new page
    // through SetActivePage and then repaints the whole tab view twice SYNCHRONOUSLY (RedrawWindow RDW_UPDATENOW |
    // RDW_ALLCHILDREN, WTL 10 atlctrlx.h InsertPage / SetActivePage); a batch of 64 files paid that 64 times.
    // Same item data as InsertPage (TCITEMEXTRA: view HWND, owned title copy, pData), but the page is neither shown,
    // sized nor activated and nothing is painted here: the caller activates ONE page when its batch slice ends
    // (ActivatePageQuiet). The page window stays hidden (DocView is created without WS_VISIBLE). No notification.
    // false = nothing was inserted (out of memory / TCM_INSERTITEM failed).
    bool InsertPageQuiet(int nPage, HWND hWndView, LPCTSTR lpstrTitle, int nImage, LPVOID pData) noexcept
    {
        if (nPage != GetPageCount() && !IsValidPageIndex(nPage))
            return false;
        const int cchBuff = ::lstrlenW(lpstrTitle) + 1;
        LPTSTR lpstrBuff = new (std::nothrow) TCHAR[cchBuff];   // freed with delete[] (RemovePageQuiet / WTL)
        if (lpstrBuff == nullptr)
            return false;
        ::lstrcpynW(lpstrBuff, lpstrTitle, cchBuff);
        TCHAR tabText[kTabItemTextMax + 1];
        const int cchText = (m_cchTabTextLength < kTabItemTextMax ? m_cchTabTextLength : kTabItemTextMax) + 1;
        ShortenTitle(lpstrTitle, tabText, cchText);
        TCITEMEXTRA tcix = {};
        tcix.tciheader.mask = TCIF_TEXT | TCIF_IMAGE | TCIF_PARAM;
        tcix.tciheader.pszText = tabText;
        tcix.tciheader.iImage = nImage;
        tcix.tvpage.hWnd = hWndView;
        tcix.tvpage.lpstrTitle = lpstrBuff;
        tcix.tvpage.pData = pData;
        DropHotX();   // T22a: the hot X is a page index (refreshed by the next mouse move); before the insert = old rect
        m_tipItem = m_tipShape = -1;   // review_T23 S5: page indices shift, as in RemovePageQuiet (tooltip refresh only)
        const int nItem = m_tab.InsertItem(nPage, tcix);
        if (nItem == -1) {
            delete[] lpstrBuff;
            return false;
        }
        if (m_nActivePage != -1 && nItem <= m_nActivePage)
            ++m_nActivePage;   // the active page moved one to the right (as InsertPage)
        if (GetPageCount() == 1)
            ShowTabControl(true);   // as InsertPage (UpdateLayout: no active page to size yet)
        return true;
    }
    // T18d: activation without CTabViewImpl::SetActivePage's synchronous full repaint (the repaint is left to WM_PAINT;
    // the executor returns to the message loop right after its batch slice). Same state changes as SetActivePage +
    // ActivatePage: the old page remembers its focus and is hidden, the strip selects 'page', the new page is sized
    // while hidden, shown, gets the focus like RemovePageQuiet, TBVN_PAGEACTIVATED (-> CMainFrame::OnTabActivated).
    // Nothing happens when 'page' is already active. The caller checked the guard (executor).
    void ActivatePageQuiet(int page) noexcept
    {
        if (!IsValidPageIndex(page) || page == m_nActivePage)
            return;
        if (m_nActivePage != -1) {
            if (DocView* old = PageView(m_nActivePage))
                old->RememberFocus();
            ::ShowWindow(GetPageHWND(m_nActivePage), SW_HIDE);
        }
        m_nActivePage = page;
        m_tab.SetCurSel(page);   // comctl32 paints the strip here itself (UpdateWindow; no SetRedraw)
        const HWND hPage = GetPageHWND(page);
        UpdateLayout();   // sizes the new active page while it is still hidden
        ::ShowWindow(hPage, SW_SHOW);
        FocusActivePage(hPage);
        m_tab.Invalidate();
        OnPageActivated(m_nActivePage);
    }
    // mdi_design 5.2 "RemovePageQuiet": CTabViewImpl::RemovePage re-activates a page through SetActivePage, which
    // ends with a SYNCHRONOUS RedrawWindow(RDW_UPDATENOW | RDW_ALLCHILDREN) of the whole tab view - measured 20-500 ms
    // on the test machine (closing a tab must not freeze the UI, tmdi item 4) - and even repaints the
    // unchanged active page when a background tab is removed. Same state changes here (page hidden, title freed, item
    // deleted, neighbour activated, focus moved like SetActivePage, TBVN_PAGEACTIVATED), but the repaint is left to
    // the normal WM_PAINT processing. m_bDestroyPageOnRemove is false for this view (the frame destroys the pages).
    void RemovePageQuiet(int nPage)
    {
        if (!IsValidPageIndex(nPage))
            return;
        const bool wasActive = (m_nActivePage == nPage);
        m_xHot = -1;   // T22a: page indices shift (a pending X press is kept by view id; the whole strip is invalidated)
        m_tipItem = m_tipShape = -1;   // T23a: page indices too (tooltip refresh only)
        if (GetPageCount() == 1)
            ShowTabControl(false);
        ::ShowWindow(GetPageHWND(nPage), SW_HIDE);
        delete[] const_cast<LPTSTR>(GetPageTitle(nPage));
        m_tab.DeleteItem(nPage);
        const int count = GetPageCount();
        int next = -1;
        if (wasActive)
            next = (nPage > 0) ? nPage - 1 : (count > 0 ? 0 : -1);
        else
            next = (nPage < m_nActivePage) ? m_nActivePage - 1 : m_nActivePage;
        m_nActivePage = next;
        if (next != -1) {
            m_tab.SetCurSel(next);
            if (wasActive) {
                const HWND hPage = GetPageHWND(next);
                UpdateLayout();   // sizes the new active page while it is still hidden
                ::ShowWindow(hPage, SW_SHOW);
                FocusActivePage(hPage);
            }
        }
        UpdateLayout();
        m_tab.Invalidate();
        OnPageActivated(m_nActivePage);
    }
    // The hot X is a page index: drop it before pages are removed (mdi_design 5.2 step 5). Since T22a WTL's hover
    // close button does not exist any more (m_bTabCloseButton = false); only the painted X's hot state is left.
    void DropCloseButton() noexcept { DropHotX(); }

    // ---- CTabViewImpl overrides ----
    // The base creates m_tab with CContainedWindow::Create, which SUPERCLASSES it as "ATL:SysTabControl32": UI
    // Automation / MSAA then see a plain pane without tab items (tests and screen readers read the tab texts there,
    // mdi_design 7.1). So the control is created with its real class and only SUBCLASSED (same message map ALT 1).
    // The rest mirrors CTabViewImpl::CreateTabControl.
    bool CreateTabControl()
    {
        HWND h = ::CreateWindowExW(0, WC_TABCONTROLW, nullptr, WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | TCS_TOOLTIPS,
                                   0, 0, 0, 0, m_hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(m_nTabID)),
                                   ATL::_AtlBaseModule.GetModuleInstance(), nullptr);
        if (h == nullptr)
            return false;
        if (!m_tab.SubclassWindow(h)) {
            ::DestroyWindow(h);
            return false;
        }
        m_tab.SetFont(WTL::AtlCreateControlFont());
        m_bInternalFont = true;
        m_tab.SetItemExtra(sizeof(TABVIEWPAGE));
        m_cyTabHeight = CalcTabHeight();
        return true;
    }

    // T22a: before WTL measures the strip (creation, every WM_SETFONT - the frame sets the font again after a DPI
    // change, ApplyFonts), the item padding is set for the frame's DPI (TabDpi() = m_frame.m_dpi, the DPI the tab font
    // was made for; not the window's DPI). T23a: cx = the C# tab spacing (label + 36 px at 96 dpi: label start, the
    // label .. X gap, the X, its right margin); cy is measured so the item rows cover the tab shapes down to the row
    // above the base line. Rework 1 (G1): first takes the tab font's metrics (m_fontHeight ...), which set the shape
    // height H (TabMetrics). Returns the strip height s(3) + H (not comctl32's own). Defined in DocTabs.cpp.
    int CalcTabHeight();

    // CTabViewImpl::ShortenTitle cuts the END of a title longer than m_cchTabTextLength ("..."), which would drop the
    // state suffix (review_T18b3 S1). TabLabel already shortened it (<= kTabTextMax), so this override never cuts a
    // label: it copies it with every '&' doubled (below), at most kTabItemTextMax characters; the cut is a guard only.
    // review_T22 S4: it makes the tab ITEM text (InsertPageQuiet, WTL SetPageTitle; the page title keeps the label)
    // and doubles every '&': comctl32 measures the item with prefix processing (a lone '&' was measured as nothing
    // and the painted label then ellipsized), PaintStrip draws it with DT_HIDEPREFIX ("&&" -> "&"), MSAA strips the
    // mnemonic the same way. WTL's other caller (UpdateTitleBar) is unused here (no title bar window is set).
    void ShortenTitle(LPCTSTR lpstrTitle, LPTSTR lpstrShortTitle, int cchShortTitle)
    {
        if (lpstrShortTitle == nullptr || cchShortTitle <= 0)
            return;
        int o = 0;
        if (lpstrTitle != nullptr) {
            for (int i = 0; lpstrTitle[i] != L'\0'; ++i) {
                const int need = (lpstrTitle[i] == L'&') ? 2 : 1;
                if (o + need > cchShortTitle - 1)
                    break;   // guard only (labels have at most kTabTextMax characters); never splits a "&&"
                lpstrShortTitle[o++] = lpstrTitle[i];
                if (need == 2)
                    lpstrShortTitle[o++] = L'&';
            }
        }
        lpstrShortTitle[o] = L'\0';
    }

    // Tool id = the item index (comctl32 tab tooltips). Over that item's X: the close command (DocTabs.cpp).
    void UpdateTooltipText(LPNMTTDISPINFO pTTDI);

    // ---- T22a / T23a layout (DocTabs.cpp; internal design notes) ----
    // Integer values at 96 dpi, scaled with Dpi::Scale for TabDpi() (the frame's m_dpi; border at least 1 px).
    // Rework 1 (G1): "+grow" = only when the tab font needs a taller shape than s(22) (0 for the default fonts).
    struct Metrics {
        double k;       // dpi / 96: the shape's radii / slope (r1 = 3k, r2 = 6k, sides 20 degrees)
        int border;     // 1: tab outline and the base line
        int top;        // 3: strip rows above the tab shapes
        int height;     // max(22, font height + 5): tab shape height (top outline row .. base line row); control
                        // height = top + height
        int itemOrg;    // 2 (not scaled, comctl32): a shape starts at its item rect's left - itemOrg
        int padX;       // 18 (+ half the label shift): TCM_SETPADDING cx (item = label + 2 padX)
        int textLeft;   // 14 (+ tan20 x the extra height): label start from the shape's left
        int textXGap;   // 2: label end (ellipsis limit) .. X
        int textBase;   // 16 (default fonts; else the label cell centred in the shape): baseline below the shape's top
        int xDiam;      // 12: X circle diameter
        int xRight;     // 6: X right = item right - itemOrg - xRight
        int xTop;       // (height - xDiam) / 2: X top below the shape's top
    };
    // fontHeight / fontAscent / fontDescent = the tab font's TEXTMETRIC (0 = unknown: the s(22) layout)
    static Metrics MetricsFor(UINT dpi, int fontHeight = 0, int fontAscent = 0, int fontDescent = 0) noexcept;
    Metrics TabMetrics() const noexcept;   // MetricsFor(TabDpi(), the tab font measured by CalcTabHeight)
    // The X circle's bounding square of item 'item' (tab control client coordinates); false = no such item.
    bool XRect(int item, RECT& rc) const noexcept;
    // T23a: page whose painted tab shape contains pt (tab control client coordinates; the top-most one where two
    // overlap), -1 = none (bare strip, outside the control, under the scroll up-down).
    int TabHitTest(POINT pt) const noexcept;

    // T23a WTL override (CRTP): every activation path (SetActivePage callers, ActivatePage, the quiet functions,
    // RemoveAllPages) ends here - starts / snaps the switch animation, then TBVN_PAGEACTIVATED as before.
    void OnPageActivated(int nPage)
    {
        SyncAnimSelection();
        Base::OnPageActivated(nPage);
    }
    static constexpr DWORD kAnimMsDefault = 150;   // cross-fade duration of a switch (ms)
#ifdef _DEBUG
    // Debug test hooks (CMainFrame::OnAppTest 34-37, FrameHost.h). Release has none of them.
    DWORD DbgSetAnimMs(DWORD ms) noexcept;             // 0 = default; returns the previous duration
    LRESULT DbgAnimState() const noexcept;             // animating tabs | 0x100 timer running | 0x200 enabled now
    LRESULT DbgLevel(int page) const noexcept;         // the page's "activeness" x 1000 (0 inactive .. 1000 active)
    LRESULT DbgSetForce(LRESULT flags) noexcept;       // bit 0 high contrast palette, bit 1 animations off
#endif

private:
    // Focus after a quiet activation (RemovePageQuiet, ActivatePageQuiet): moves like SetActivePage. No focus
    // (review_T18b3 O1): only when the frame is the thread's active window (the hidden page lost it); in the
    // background (GetFocus() == NULL) a SetFocus could activate the frame, so nothing is done there (as WTL's
    // SetActivePage / RemovePage).
    void FocusActivePage(HWND hPage) noexcept
    {
        const HWND hFocus = ::GetFocus();
        ATL::CWindow wndTop = GetTopLevelWindow();
        const bool move = (hFocus != nullptr)
            ? (hFocus == wndTop.m_hWnd || (wndTop.IsChild(hFocus) != FALSE && hFocus != m_tab.m_hWnd))
            : (::GetActiveWindow() == wndTop.m_hWnd);
        if (move)
            ::SetFocus(hPage);
    }

    LRESULT OnSelChanging(int, LPNMHDR, BOOL& bHandled);   // MainFrm.cpp (needs CMainFrame)
    LRESULT OnTabMButtonUp(UINT, WPARAM, LPARAM lParam, BOOL& bHandled);   // MainFrm.cpp

    // T22a (DocTabs.cpp)
    LRESULT OnTabPaint(UINT uMsg, WPARAM wParam, LPARAM, BOOL&);
    LRESULT OnTabEraseBkgnd(UINT, WPARAM, LPARAM, BOOL&) { return 1; }   // all painted in WM_PAINT (no flicker)
    LRESULT OnTabThemeChanged(UINT uMsg, WPARAM wParam, LPARAM lParam, BOOL&)
    {
        const LRESULT r = m_tab.DefWindowProc(uMsg, wParam, lParam);   // comctl32 re-reads its metrics first
        m_cyTabHeight = CalcTabHeight();                                 // then the X padding again
        UpdateLayout();
        m_tab.Invalidate(FALSE);
        return r;
    }
    LRESULT OnTabXButtonDown(UINT uMsg, WPARAM wParam, LPARAM lParam, BOOL& bHandled);
    LRESULT OnTabXButtonDblClk(UINT, WPARAM, LPARAM lParam, BOOL& bHandled);
    LRESULT OnTabXButtonUp(UINT, WPARAM, LPARAM lParam, BOOL& bHandled);
    LRESULT OnTabXMouseMove(UINT, WPARAM, LPARAM lParam, BOOL& bHandled);
    LRESULT OnTabXMouseLeave(UINT, WPARAM, LPARAM, BOOL& bHandled);
    LRESULT OnTabXCaptureChanged(UINT, WPARAM, LPARAM, BOOL& bHandled);
    void PaintStrip(HDC hdc);
    // T23a
    LRESULT OnTabsContextMenu(UINT, WPARAM wParam, LPARAM lParam, BOOL& bHandled);
    LRESULT OnTabTimer(UINT, WPARAM wParam, LPARAM, BOOL& bHandled);
    LRESULT OnTabDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled);
    // Pages painted above the tabs at rest (the active one and the fading ones), bottom to top, with their levels;
    // arrays of kAnimMax + 1. Returns their number.
    int RaisedPages(int* page, double* level) const noexcept;
    int PageOfViewId(UINT viewId) const noexcept;   // -1 = no page shows that view (any more)
    double LevelOf(UINT viewId) const noexcept;   // 0 inactive .. 1 active (the animation's current value)
    void SyncAnimSelection() noexcept;   // the active view changed? start / snap the cross-fade
    void AdvanceAnim(DWORD now) noexcept;   // levels towards their targets; drops finished / removed views
    void StopAnim() noexcept;
    bool AnimEnabled() const noexcept;
    bool PaletteHighContrast() const noexcept;
    void InvalidateTabOfView(UINT viewId) noexcept;
    UINT TabDpi() const noexcept;            // the frame's DPI (same as the tab font's)
    int XHitTest(POINT pt) const noexcept;   // item whose X contains pt (tab client coordinates), -1 = none
    int VisibleRight() const noexcept;       // left edge of the visible scroll up-down, else the client width
    void InvalidateX(int item) noexcept;
    void SetHotX(int item) noexcept;
    void DropHotX() noexcept;   // m_xHot = -1 and invalidate the old hot X (no synchronous paint)
    int XPressItem() const noexcept;   // current page index of the pressed view (m_xPressViewId), -1 = none

    CMainFrame& m_frame;
    int m_xHot = -1;            // item whose X is under the mouse (-1 none)
    bool m_xPressing = false;   // left button went down on an X and the tab control holds the capture
    UINT m_xPressViewId = 0;    // that X's view: the release closes only this view; its index is looked up (G2)
    DWORD m_xPressTime = 0;     // R1-G1: message time and screen point of that press (the button DOWN, as the
    POINT m_xPressPt = {};      // system measures a double click from it); copied below when the click closes
    // review_T22 G1: the last X click that closed a tab (message time and screen point of its PRESS, R1-G1). A
    // WM_LBUTTONDBLCLK within the double-click time / rectangle centred on it is swallowed together with its
    // WM_LBUTTONUP (m_xSwallowUp).
    bool m_xLastClickValid = false;
    DWORD m_xLastClickTime = 0;
    POINT m_xLastClickPt = {};
    bool m_xSwallowUp = false;
    // T23a tooltips by shape: the comctl32 item (tool) and the shape under the mouse at the last move
    int m_tipItem = -1;
    int m_tipShape = -1;
    // rework 1 (G1): the tab font's TEXTMETRIC, taken by CalcTabHeight (0 = not measured yet)
    int m_fontHeight = 0;
    int m_fontAscent = 0;
    int m_fontDescent = 0;

    // T23a switch animation (by view id). m_visSel = the view painted as active once its fade is over; every other
    // view's target is 0. A view in m_anim is still on its way (level != target); all others sit at their target.
    struct AnimTab {
        UINT viewId;
        double level;
    };
    static constexpr int kAnimMax = 8;            // more simultaneous fades: the oldest snap to their target
    static constexpr UINT_PTR kAnimTimerId = 0x7A23;   // on the tab control (comctl32 itself uses none this high)
    static constexpr UINT kAnimTickMs = 15;
    AnimTab m_anim[kAnimMax] = {};
    int m_animCount = 0;
    UINT m_visSel = 0;
    DWORD m_animLast = 0;      // GetTickCount of the last level update
    bool m_animTimer = false;
    DWORD m_animMs = kAnimMsDefault;
#ifdef _DEBUG
    LRESULT m_dbgForce = 0;    // DbgSetForce
#endif
};
