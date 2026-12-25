#pragma once

#include "FileOperationPolicy.h"

#include <windows.h>

namespace ffui {

std::wstring ResolveConflictIncomingDisplayName(const std::wstring& source, const std::wstring& destination);
ConflictDecision ShowConflictDialog(HWND owner, const std::wstring& source, const std::wstring& destination);

} // namespace ffui
