#pragma once

#include <string>
#include <string_view>
#include <windows.h>

namespace ffprotocol {

// Windows filesystem paths are case-insensitive even though the in-memory
// containers that carry them are not. Keep this comparison ordinal and
// locale-independent so a path's identity does not change with the user's
// locale settings.
inline bool WindowsPathEqual(std::wstring_view left, std::wstring_view right) noexcept {
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                                right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

struct CaseInsensitivePathLess {
    bool operator()(const std::wstring& left, const std::wstring& right) const noexcept {
        return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                                    right.data(), static_cast<int>(right.size()), TRUE) == CSTR_LESS_THAN;
    }
};

inline std::wstring NormalizeWindowsPathForPrefixMatch(std::wstring_view path) {
    if (path.empty()) {
        return {};
    }
    auto isAsciiAlpha = [](wchar_t ch) noexcept {
        return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
    };
    auto isDriveRoot = [&](std::wstring_view value) noexcept {
        return value.size() == 3 && isAsciiAlpha(value[0]) && value[1] == L':' && value[2] == L'\\';
    };

    std::wstring converted(path);
    for (wchar_t& ch : converted) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }

    std::wstring stripped;
    if (converted.size() >= 8 &&
        CompareStringOrdinal(converted.data(), 8, L"\\\\?\\UNC\\", 8, TRUE) == CSTR_EQUAL) {
        stripped = L"\\\\" + converted.substr(8);
    } else if (converted.size() >= 6 &&
               converted.compare(0, 4, L"\\\\?\\") == 0 &&
               isAsciiAlpha(converted[4]) &&
               converted[5] == L':' &&
               (converted.size() == 6 || converted[6] == L'\\')) {
        stripped = converted.substr(4);
    } else {
        stripped = std::move(converted);
    }

    const bool isUnc = stripped.size() >= 2 && stripped[0] == L'\\' && stripped[1] == L'\\';
    std::wstring collapsed;
    collapsed.reserve(stripped.size());
    size_t index = 0;
    if (isUnc) {
        collapsed.append(L"\\\\");
        index = 2;
    }
    for (; index < stripped.size(); ++index) {
        const wchar_t ch = stripped[index];
        if (ch == L'\\' && !collapsed.empty() && collapsed.back() == L'\\') {
            continue;
        }
        collapsed.push_back(ch);
    }

    while (collapsed.size() > 1 && collapsed.back() == L'\\' && !isDriveRoot(collapsed)) {
        if (isUnc && collapsed.size() == 2) {
            break;
        }
        collapsed.pop_back();
    }
    return collapsed;
}

inline bool IsSameOrDescendantWindowsPath(std::wstring_view candidatePath, std::wstring_view rootPath) {
    const std::wstring candidate = NormalizeWindowsPathForPrefixMatch(candidatePath);
    const std::wstring root = NormalizeWindowsPathForPrefixMatch(rootPath);
    if (candidate.empty() || root.empty() || candidate.size() < root.size()) {
        return false;
    }
    if (candidate.size() == root.size()) {
        return WindowsPathEqual(candidate, root);
    }
    if (root.back() != L'\\' && candidate[root.size()] != L'\\') {
        return false;
    }
    return WindowsPathEqual(std::wstring_view(candidate).substr(0, root.size()), root);
}

} // namespace ffprotocol
