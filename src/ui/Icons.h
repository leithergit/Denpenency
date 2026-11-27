// Icons.h - application / toolbar icons (T19: pre-rendered .ico resources, tools\gen_icons.ps1) and the GDI-drawn tree
// images (T10). Not an ATL/WTL header.
#pragma once
#include <windows.h>
#include <commctrl.h>

namespace Icons {

// Toolbar image indices in the image list returned by CreateToolbarImages(). One index per icon resource
// IDI_TB_FIRST + index (res\toolbar\toolbar_ids.h: open, refresh, close_doc, ... settings, in this order).
// kImgCopyLibrary / kImgCopyDeps: the Copy Library (IDM_TREE_COPY_LIBRARY) / Copy Deps (IDM_DOC_COPY_DEPS) buttons (T21).
enum ToolImage {
    kImgOpen = 0, kImgRefresh, kImgClose, kImgExpandAll, kImgCollapseAll, kImgFind,
    kImgFullPaths, kImgUndecorate, kImgProblems,
    kImgCopyLibrary, kImgCopyDeps, kImgLoadTest, kImgExport, kImgSettings,
    kImgCount
};

// Icon frame size (px) used by the toolbar at 'dpi': the smallest of 16/20/24/32/40/48 that is not smaller than
// round(16 * dpi / 96) (<= 96 -> 16, 120 -> 20, 144 -> 24, 192 -> 32, 240 -> 40, >= 288 -> 48).
int ToolbarIconPx(UINT dpi);

// 32 bpp (alpha) image list of kImgCount icons, each ToolbarIconPx(dpi) pixels square, taken frame-exact from the
// IDI_TB_* icon resources. An icon that cannot be loaded is replaced by a grey placeholder; nullptr only when the
// image list itself cannot be built (the caller keeps its previous list). Caller owns it (ImageList_Destroy).
HIMAGELIST CreateToolbarImages(UINT dpi);

// Application icon (IDI_APP, res\app.ico) at px x px (frames 16/20/24/32/40/48/64/256; other sizes are scaled by the
// system). nullptr when the resource cannot be loaded. Caller owns it (DestroyIcon).
HICON LoadAppIcon(int px);

// ---- Module tree (T10) ----
// Base glyphs of the tree image list returned by CreateTreeImages().
enum TreeImage {
    kTreeDll = 0,       // ordinary dll (white page, blue band)
    kTreeExe,           // executable (window)
    kTreeMissing,       // not found (red X badge)
    kTreeMismatch,      // wrong machine (orange "!" badge)
    kTreeParseFailed,   // file found but not a loadable PE (yellow warning badge)
    kTreeApiSet,        // api set contract (teal page with an arrow)
    kTreeKnownDll,      // KnownDlls (green band)
    kTreeSxs,           // side-by-side assembly (stacked pages)
    kTreeDotNet,        // managed (.NET) image (purple band)
    kTreeCycle,         // import cycle (orange circular arrow; never expandable)
    kTreeBaseCount
};
// Image index of the gray "already seen" variant of base glyph g is g + kTreeSeenOffset.
const int kTreeSeenOffset = kTreeBaseCount;
// Overlay image number (TreeView state INDEXTOOVERLAYMASK(kTreeDelayOverlay)): delay-load clock badge.
const int kTreeDelayOverlay = 1;

// 32 bpp (alpha + mask) image list of 2 * kTreeBaseCount images + the delay overlay, each (16*dpi/96)
// pixels square (at least 16), overlay kTreeDelayOverlay registered. Caller owns it (ImageList_Destroy).
HIMAGELIST CreateTreeImages(UINT dpi);

}  // namespace Icons
