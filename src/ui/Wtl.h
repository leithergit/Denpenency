// Wtl.h - the ONLY header in the UI layer that includes ATL/WTL (PLAN section 10.4).
//   * Include order is fixed: sdkddkver.h -> atlbase.h -> atlapp.h -> extern _Module -> the rest.
//   * Build defines (set in Dependencies.vcxproj, not here): _ATL_NO_DEFAULT_LIBS, _ATL_NO_OPENGL,
//     _WTL_NO_AUTOMATIC_NAMESPACE (so WTL types are written WTL::CFoo; ATL types are ATL::CFoo or global).
//   * NEVER define _ATL_DLL, _WTL_DPI_SUPPORT, _ATL_MIN_CRT, _WTL_USE_CSTRING, _ATL_USE_CSTRING
//     (see PLAN 10.2 / 10.6; _WTL_DPI_SUPPORT would statically import Win10-only GetDpiForWindow).
//   * atlctrlw.h (CommandBar) is intentionally NOT included: the main menu is a plain SetMenu menu.
//   * src\core, src\util and the command-line test tool must never include this file or any atl*.h.
#pragma once

#include <sdkddkver.h>

#pragma warning(push, 3)

#include <atlbase.h>
#include <atlapp.h>

// Defined exactly once, in App.cpp.
extern WTL::CAppModule _Module;

#include <atlwin.h>
#include <atlframe.h>
#include <atlctrls.h>
#include <atlctrlx.h>
#include <atlsplit.h>
#include <atldlgs.h>
#include <atlmisc.h>

#pragma warning(pop)
