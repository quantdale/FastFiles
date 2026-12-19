#pragma once

#include <algorithm>
#include <cwctype>
#include <string>

namespace ffui {

// Win32 file APIs without the extended-length prefix silently fail past
// MAX_PATH; shell items keep their unprefixed form. Normalize '/' to '\'
// first because the \\?\ prefix disables Win32 slash canonicalization.
inline std::wstring ExtendedLengthPath(const std::wstring& path) {
    std::wstring normalized = path;
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    if (normalized.size() >= 4 &&
        (normalized.compare(0, 4, L"\\\\?\\") == 0 || normalized.compare(0, 4, L"\\\\.\\") == 0)) {
        return normalized;
    }
    if (normalized.size() >= 2 && normalized[0] == L'\\' && normalized[1] == L'\\') {
        return L"\\\\?\\UNC\\" + normalized.substr(2);
    }
    if (normalized.size() >= 3 && std::iswalpha(normalized[0]) != 0 &&
        normalized[1] == L':' && normalized[2] == L'\\') {
        return L"\\\\?\\" + normalized;
    }
    return normalized;
}

// Shell parsing APIs (SHCreateItemFromParsingName / SHParseDisplayName) expect
// standard Win32 paths rather than \\?\ or \\?\UNC\ extended prefixes.
inline std::wstring StripExtendedLengthPrefix(const std::wstring& path) {
    std::wstring normalized = path;
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    if (normalized.size() >= 8 && _wcsnicmp(normalized.c_str(), L"\\\\?\\UNC\\", 8) == 0) {
        return L"\\\\" + normalized.substr(8);
    }
    if (normalized.size() >= 4 && normalized.compare(0, 4, L"\\\\?\\") == 0) {
        return normalized.substr(4);
    }
    return normalized;
}

}
