// PaneBase.h - common base for the three content panes (ModuleTree, SymbolList, ModuleList). T8.
//
// Design (notification routing, "T8 decides" in PLAN): every pane is a self-contained container window
// (ATL::CWindowImpl) that owns ONE child common control (TreeView / ListView). The container is the
// control's parent, so the control's WM_NOTIFY (NM_*, TVN_*, LVN_*, custom draw ...) arrives in the
// pane's own message map - the main frame does NOT forward notifications. T10-T12 add a message map
// to the concrete pane class and chain to the base:
//
//     typedef PaneImpl<...> PaneBase;                // use the concrete typedef, it has no commas
//     BEGIN_MSG_MAP(ModuleTree)
//         NOTIFY_CODE_HANDLER(TVN_SELCHANGEDW, OnSelChanged)
//         CHAIN_MSG_MAP(PaneBase)
//     END_MSG_MAP()
//
// and implement 'void OnCtrlCreated()' (called once from WM_CREATE after m_ctrl exists).
// Each concrete pane MUST declare its own DECLARE_WND_CLASS_EX(L"DW32.<Name>", ...) (unique class name).
// A pane is never a top-level window, so there is no PostQuitMessage hazard here.
//
// Talking to the frame / other panes (T9-T15 must NOT edit MainFrm.*): see FrameHost.h for the full contract.
//   Host()->OnModuleSelected(module, ModuleSource::Tree)   // from TVN_SELCHANGED (ModuleTree)
//   Host()->OnModuleSelected(module, ModuleSource::ModuleList) // from the module list selection
//   Host()->RequestSelectInTree(module)                    // module list double click
//   Host()->RequestOpen(path)                              // "Analyze This Module" (queued: new tab / switch)
//   Host()->SetStatus(text)                                // this view's status text (status bar when active)
//   Host()->PostDocCommand(cmd)                            // a frame command for THIS view (T18b3, FrameHost.h 1.)
// T18b3 (multi-tab): Host() is the pane's DocView (one per tab, DocView.h), set by the DocView (SetHost) BEFORE
// the pane window is created, so it is valid from OnCtrlCreated on. Guard with 'if (auto* h = Host())' only in code
// that may run on a pane used outside a DocView. A pane must not rely on its parent chain to carry WM_COMMAND /
// WM_NOTIFY to the frame (it ends at the DocView): use Host() (FrameHost.h 1.).
// Hooks the DocView calls for its own panes (the frame drives every view, hidden ones too; non-virtual; a concrete
// pane hides the ones it needs, the defaults below are no-ops):
//   ApplyFont(HFONT), OnSettingsChanged(), OnDpiChanged(UINT dpi), OnCtrlCreated(),
//   OnDocumentChanged(DocChange phase, Document* doc)  (FrameHost.h 2a: drop cached pointers on kDocClosing).
// The document itself: Host()->CurrentDocument() (FrameHost.h 1., nullptr when none / busy).
#pragma once
#include "Wtl.h"
#include "FrameHost.h"
#include <uxtheme.h>

template <class T, class TCtrl, DWORD CtrlStyle, DWORD CtrlExStyle>
class PaneImpl : public ATL::CWindowImpl<T, ATL::CWindow,
                     ATL::CWinTraits<WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0> >
{
public:
    typedef ATL::CWindowImpl<T, ATL::CWindow,
        ATL::CWinTraits<WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0> > WndBase;

    TCtrl m_ctrl;   // the embedded TreeView / ListView

    // Injected by the owning DocView before Create() (T18b3; before T18b2: the frame). Not owned.
    void SetHost(IFrameHost* host) { m_host = host; }
    IFrameHost* Host() const { return m_host; }

    BEGIN_MSG_MAP(PaneImpl)
        MESSAGE_HANDLER(WM_CREATE, OnPaneCreate)
        MESSAGE_HANDLER(WM_SIZE, OnPaneSize)
        MESSAGE_HANDLER(WM_SETFOCUS, OnPaneSetFocus)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnPaneEraseBkgnd)
    END_MSG_MAP()

    HWND Create(HWND hParent, UINT nID = 0)
    {
        return WndBase::Create(hParent, ATL::CWindow::rcDefault, nullptr, 0, 0, nID);
    }

    // Font handle is owned by the frame (one list font for every view); panes only reference it.
    void ApplyFont(HFONT hFont)
    {
        if (m_ctrl.m_hWnd)
            m_ctrl.SetFont(hFont, TRUE);
    }

    // Re-read Settings (Full Paths / Undecorate ...) and repaint. Concrete panes may hide this.
    void OnSettingsChanged()
    {
        if (m_ctrl.m_hWnd)
            m_ctrl.Invalidate();
    }

    // The monitor DPI changed (WM_DPICHANGED). Called AFTER the frame replaced the UI font and ApplyFont()
    // ran. Rescale column widths, image lists, row heights ... Default: nothing. Concrete panes may hide it.
    void OnDpiChanged(UINT /*dpi*/) {}

    // Document notification (FrameHost.h 2a part (a)): only for THIS view's document (switching tabs does not
    // notify panes), called BEFORE the modeless windows get theirs (part (b)). phase = kDocClosing
    // (doc = the old document or nullptr; forget every pointer into it), kDocReady (doc != nullptr) or
    // kDocClosed (doc == nullptr). Default: nothing. Concrete panes may hide it.
    void OnDocumentChanged(DocChange /*phase*/, Document* /*doc*/) {}

    // Default hook; concrete panes hide it (non-virtual, resolved through CRTP).
    void OnCtrlCreated() {}

    LRESULT OnPaneCreate(UINT, WPARAM, LPARAM, BOOL& bHandled)
    {
        HWND h = m_ctrl.Create(this->m_hWnd, ATL::CWindow::rcDefault, nullptr, CtrlStyle, CtrlExStyle, 1U);
        if (!h)
            return -1;
        ::SetWindowTheme(h, L"Explorer", nullptr);
        static_cast<T*>(this)->OnCtrlCreated();
        bHandled = TRUE;
        return 0;
    }

    LRESULT OnPaneSize(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
    {
        if (wParam != SIZE_MINIMIZED && m_ctrl.m_hWnd) {
            RECT rc;
            ::GetClientRect(this->m_hWnd, &rc);
            m_ctrl.MoveWindow(0, 0, rc.right - rc.left, rc.bottom - rc.top, TRUE);
        }
        bHandled = TRUE;
        return 0;
    }

    LRESULT OnPaneSetFocus(UINT, WPARAM, LPARAM, BOOL& bHandled)
    {
        if (m_ctrl.m_hWnd)
            m_ctrl.SetFocus();
        bHandled = TRUE;
        return 0;
    }

    LRESULT OnPaneEraseBkgnd(UINT, WPARAM, LPARAM, BOOL& bHandled)
    {
        bHandled = TRUE;   // the child control covers the whole client area
        return 1;
    }

protected:
    IFrameHost* m_host = nullptr;
};
