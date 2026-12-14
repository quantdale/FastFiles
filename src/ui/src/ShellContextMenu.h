#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace ffui {

// Shows the real Windows Explorer shell context menu (IContextMenu / IContextMenu2 /
// IContextMenu3) for one or more filesystem paths in the same parent folder at
// screen coordinates `pt`. Returns true if the menu was displayed.
bool ShowNativeShellContextMenu(HWND owner, const std::vector<std::wstring>& paths, POINT pt);

} // namespace ffui
