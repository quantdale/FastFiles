#include "NavigationWorkspace.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <shlobj.h>
#include <windows.h>

#include "ExtendedPath.h"
#include "RecentFolders.h"
#include "ffui/DisplayPath.h"

namespace ffui {
namespace {

constexpr size_t kMaxRecentlyClosedTabs = 16;

std::optional<std::wstring> Utf8ToWide(const std::string& value) {
    if (value.empty()) return std::wstring{};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                           static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) return std::nullopt;
    std::wstring result(static_cast<size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(), length) <= 0) {
        return std::nullopt;
    }
    return result;
}

std::optional<std::string> WideToUtf8(const std::wstring& value) {
    if (value.empty()) return std::string{};
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                           static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) return std::nullopt;
    std::string result(static_cast<size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(), length, nullptr, nullptr) <= 0) {
        return std::nullopt;
    }
    return result;
}

bool IsAbsolutePath(const std::wstring& path) {
    if (path.starts_with(L"\\\\.\\")) {
        // Device namespaces are not filesystem navigation targets. In
        // particular, never turn an address-bar entry into a raw device path.
        return false;
    }
    if (path.starts_with(L"\\\\?\\")) {
        const bool extendedDrive = path.size() >= 7 && std::iswalpha(path[4]) &&
                                    path[5] == L':' && path[6] == L'\\';
        const bool extendedUnc = path.starts_with(L"\\\\?\\UNC\\");
        return extendedDrive || extendedUnc;
    }
    return (path.size() >= 3 && std::iswalpha(path[0]) && path[1] == L':' && path[2] == L'\\') ||
           (path.size() >= 3 && path[0] == L'\\' && path[1] == L'\\' && path[2] != L'\\');
}

std::wstring DefaultBookmarkName(const std::wstring& path) {
    return ffui::DisplayPathLeaf(path);
}

std::wstring EscapeJson(const std::wstring& value) {
    std::wstring result;
    for (wchar_t ch : value) {
        if (ch == L'"' || ch == L'\\') result += L'\\';
        if (ch == L'\n') result += L"\\n";
        else if (ch == L'\r') result += L"\\r";
        else if (ch == L'\t') result += L"\\t";
        else result += ch;
    }
    return result;
}

std::wstring UnescapeJson(const std::wstring& value) {
    std::wstring result;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] != L'\\' || i + 1 == value.size()) {
            result += value[i];
            continue;
        }
        const wchar_t escaped = value[++i];
        result += escaped == L'n' ? L'\n' : escaped == L'r' ? L'\r' : escaped == L't' ? L'\t' : escaped;
    }
    return result;
}

size_t SkipJsonString(const std::wstring& json, size_t quotePos) {
    if (quotePos >= json.size() || json[quotePos] != L'"') return std::wstring::npos;
    size_t i = quotePos + 1;
    while (i < json.size()) {
        if (json[i] == L'\\') {
            if (i + 1 >= json.size()) return std::wstring::npos;
            i += 2;
            continue;
        }
        if (json[i] == L'"') return i + 1;
        ++i;
    }
    return std::wstring::npos;
}

size_t FindMatchingDelimiter(const std::wstring& json, size_t openPos, wchar_t openCh, wchar_t closeCh) {
    if (openPos >= json.size() || json[openPos] != openCh) return std::wstring::npos;
    size_t depth = 1;
    size_t i = openPos + 1;
    while (i < json.size()) {
        const wchar_t ch = json[i];
        if (ch == L'"') {
            i = SkipJsonString(json, i);
            if (i == std::wstring::npos) return std::wstring::npos;
            continue;
        }
        if (ch == openCh) {
            ++depth;
        } else if (ch == closeCh) {
            --depth;
            if (depth == 0) return i;
        }
        ++i;
    }
    return std::wstring::npos;
}

bool ParseQuoted(const std::wstring& json, size_t quote, std::wstring& value, size_t& next) {
    if (quote >= json.size() || json[quote] != L'"') return false;
    const size_t after = SkipJsonString(json, quote);
    if (after == std::wstring::npos) return false;
    value = UnescapeJson(json.substr(quote + 1, after - quote - 2));
    next = after;
    return true;
}

bool FindJsonObjectValue(const std::wstring& json, size_t objOpen, size_t objClose,
                         const wchar_t* name, size_t& valueStart) {
    if (objOpen >= objClose || objClose >= json.size() || json[objOpen] != L'{') return false;
    size_t i = objOpen + 1;
    while (i < objClose) {
        while (i < objClose && (std::iswspace(json[i]) != 0 || json[i] == L',')) ++i;
        if (i >= objClose || json[i] != L'"') break;
        std::wstring key;
        size_t afterKey = i;
        if (!ParseQuoted(json, i, key, afterKey)) break;
        i = afterKey;
        while (i < objClose && std::iswspace(json[i]) != 0) ++i;
        if (i >= objClose || json[i] != L':') break;
        ++i;
        while (i < objClose && std::iswspace(json[i]) != 0) ++i;
        if (i >= objClose) break;
        if (key == name) {
            valueStart = i;
            return true;
        }
        const wchar_t ch = json[i];
        if (ch == L'"') {
            i = SkipJsonString(json, i);
        } else if (ch == L'{') {
            const size_t match = FindMatchingDelimiter(json, i, L'{', L'}');
            i = match == std::wstring::npos ? std::wstring::npos : match + 1;
        } else if (ch == L'[') {
            const size_t match = FindMatchingDelimiter(json, i, L'[', L']');
            i = match == std::wstring::npos ? std::wstring::npos : match + 1;
        } else {
            while (i < objClose && json[i] != L',' && json[i] != L'}') ++i;
        }
        if (i == std::wstring::npos) break;
    }
    return false;
}

bool ReadBooleanInObject(const std::wstring& json, size_t objOpen, size_t objClose, const wchar_t* name) {
    size_t value = 0;
    if (!FindJsonObjectValue(json, objOpen, objClose, name, value)) return false;
    return value + 4 <= objClose && json.compare(value, 4, L"true") == 0;
}

bool HasSupportedVersion(const std::wstring& json) {
    const size_t objOpen = json.find_first_not_of(L" \t\r\n");
    if (objOpen == std::wstring::npos || json[objOpen] != L'{') return false;
    const size_t objClose = FindMatchingDelimiter(json, objOpen, L'{', L'}');
    if (objClose == std::wstring::npos) return false;
    size_t value = 0;
    if (!FindJsonObjectValue(json, objOpen, objClose, L"version", value)) return false;
    if (value >= objClose || json[value] != L'1') return false;
    const size_t after = value + 1;
    return after == json.size() || std::iswspace(json[after]) != 0 ||
           json[after] == L',' || json[after] == L'}';
}

std::wstring TabTombstoneKey(const NavigationLocation& location) {
    if (location.IsHome()) return L"home";
    if (location.path.empty()) return L"thispc";
    return location.path;
}

class ScopedWorkspaceMutex {
public:
    explicit ScopedWorkspaceMutex(const std::wstring& stateFilePath) {
        if (stateFilePath.empty()) return;
        std::wstring normalized = stateFilePath;
        for (wchar_t& ch : normalized) {
            ch = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
        }
        const size_t hash = std::hash<std::wstring>{}(normalized);
        const std::wstring mutexName = L"Local\\FastFilesWorkspaceState_" + std::to_wstring(hash);
        mutex_ = CreateMutexW(nullptr, FALSE, mutexName.c_str());
        if (mutex_ != nullptr) {
            const DWORD waitResult = WaitForSingleObject(mutex_, 5000);
            locked_ = (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_ABANDONED);
        }
    }
    ~ScopedWorkspaceMutex() {
        if (mutex_ != nullptr) {
            if (locked_) ReleaseMutex(mutex_);
            CloseHandle(mutex_);
        }
    }
    ScopedWorkspaceMutex(const ScopedWorkspaceMutex&) = delete;
    ScopedWorkspaceMutex& operator=(const ScopedWorkspaceMutex&) = delete;

private:
    HANDLE mutex_ = nullptr;
    bool locked_ = false;
};

} // namespace

NavigationContext NavigationWorkspace::MakeContext(const NavigationLocation& location) {
    NavigationContext result;
    result.currentPath = location.IsFileSystem() ? location.path : std::wstring{};
    result.isHomeLocation = location.IsHome();
    result.history.push_back(location);
    return result;
}

NavigationWorkspace::NavigationWorkspace(std::wstring defaultPath) : defaultPath_(std::move(defaultPath)) {
    tabs_.push_back({{MakeContext(NavigationLocation::FromPath(defaultPath_))}, 0});
    bool failed = false;
    auto parsed = ReadStateFile(failed, &persistedDocument_);
    if (parsed) {
        state_ = std::move(*parsed);
        persistedSavedSearches_ = state_.savedSearches;
        loadStatus_ = WorkspaceLoadStatus::Ok;
    } else {
        loadStatus_ = failed ? WorkspaceLoadStatus::Failed : WorkspaceLoadStatus::Missing;
        persistedDocument_.clear();
        persistedSavedSearches_.clear();
    }
}

NavigationWorkspace::Tab& NavigationWorkspace::ActiveTab() { return tabs_[activeTab_]; }
const NavigationWorkspace::Tab& NavigationWorkspace::ActiveTab() const { return tabs_[activeTab_]; }
NavigationContext& NavigationWorkspace::ActiveContext() { return ActiveTab().panes[ActiveTab().activePane]; }
const NavigationContext& NavigationWorkspace::ActiveContext() const { return ActiveTab().panes[ActiveTab().activePane]; }
NavigationContext& NavigationWorkspace::PaneContext(size_t paneIndex) { return ActiveTab().panes.at(paneIndex); }
const NavigationContext& NavigationWorkspace::PaneContext(size_t paneIndex) const { return ActiveTab().panes.at(paneIndex); }
size_t NavigationWorkspace::ActivePaneIndex() const { return ActiveTab().activePane; }
size_t NavigationWorkspace::ActivePaneCount() const { return ActiveTab().panes.size(); }

std::wstring NavigationWorkspace::TabPath(size_t index) const {
    if (index >= tabs_.size() || tabs_[index].panes.empty()) return {};
    const auto& tab = tabs_[index];
    const size_t pane = (std::min)(tab.activePane, tab.panes.size() - 1);
    return tab.panes[pane].currentPath;
}

NavigationLocation NavigationWorkspace::TabLocation(size_t index) const {
    if (index >= tabs_.size() || tabs_[index].panes.empty()) return NavigationLocation::FromPath({});
    const auto& tab = tabs_[index];
    const size_t pane = (std::min)(tab.activePane, tab.panes.size() - 1);
    // quick-access-home hardening: shared typed extraction -- a Home tab keeps
    // its Home kind, This PC stays FileSystem(empty), never Home.
    return LocationOf(tab.panes[pane]);
}

std::vector<std::wstring> NavigationWorkspace::RecentFoldersForHome(size_t maxCount) const {
    return RecentFolderHistory::RecentForHome(state_.recentFolders, maxCount);
}

void NavigationWorkspace::ClearRecentFolders() {
    // quick-access-home 2.3: clearing must persist, so mark the state dirty.
    RecentFolderHistory::Clear(state_.recentFolders);
    MarkStateDirty();
}

bool NavigationWorkspace::IsDualPane() const { return ActiveTab().panes.size() == 2; }
bool NavigationWorkspace::CanGoBack() const { return ActiveContext().historyIndex > 0; }
bool NavigationWorkspace::CanGoForward() const {
    return ActiveContext().historyIndex + 1 < ActiveContext().history.size();
}

void NavigationWorkspace::Navigate(const std::wstring& path) {
    Navigate(NavigationLocation::FromPath(path));
}

void NavigationWorkspace::Navigate(const NavigationLocation& location) {
    auto& context = ActiveContext();
    // quick-access-home 1.3: kind-aware same-location no-op. Two Home
    // locations are always "the same" (Home has no path); a filesystem
    // navigation is a no-op only when the active context is already that exact
    // filesystem path. Navigating to a filesystem path while Home is active, or
    // to Home while a filesystem path is active, must NOT be treated as a
    // no-op. Combined with the recording guard below, this also excludes
    // selection/scroll churn from the history.
    const bool sameLocation = location.IsHome()
        ? context.isHomeLocation
        : (!context.isHomeLocation && location.path == context.currentPath);
    if (sameLocation) return;
    // Truncate any forward history without default-constructing entries.
    if (context.history.size() > context.historyIndex + 1) {
        context.history.erase(context.history.begin() + static_cast<std::ptrdiff_t>(context.historyIndex + 1),
                              context.history.end());
    }
    context.history.push_back(location);
    context.historyIndex = context.history.size() - 1;
    context.currentPath = location.IsFileSystem() ? location.path : std::wstring{};
    context.isHomeLocation = location.IsHome();
    context.addressBarMode = AddressBarMode::Breadcrumb;
    context.addressBarError.clear();
    // quick-access-home 2.3: record only real filesystem folder visits. This
    // automatically excludes Home (kind != FileSystem) and "This PC" (empty
    // path); the no-op above already excludes non-changing navigations.
    if (location.IsFileSystem() && !location.path.empty()) {
        RecentFolderHistory::Record(state_.recentFolders, location.path);
        // History recording is automatic, not a user mutation: after a failed
        // load a navigation alone must not license a clobbering write (D1).
        stateDirty_ = true;
    }
}

bool NavigationWorkspace::GoBack() {
    if (!CanGoBack()) return false;
    auto& context = ActiveContext();
    const NavigationLocation& location = context.history[--context.historyIndex];
    context.currentPath = location.IsFileSystem() ? location.path : std::wstring{};
    context.isHomeLocation = location.IsHome();
    // A history move is a successful navigation: drop any stale address-bar
    // error so it cannot paint over the new location's breadcrumbs.
    context.addressBarMode = AddressBarMode::Breadcrumb;
    context.addressBarError.clear();
    return true;
}

bool NavigationWorkspace::GoForward() {
    if (!CanGoForward()) return false;
    auto& context = ActiveContext();
    const NavigationLocation& location = context.history[++context.historyIndex];
    context.currentPath = location.IsFileSystem() ? location.path : std::wstring{};
    context.isHomeLocation = location.IsHome();
    context.addressBarMode = AddressBarMode::Breadcrumb;
    context.addressBarError.clear();
    return true;
}

std::vector<BreadcrumbSegment> NavigationWorkspace::Breadcrumbs() const {
    // quick-access-home 1.4: a Home context exposes a single, non-clickable
    // "Home" segment (its path is empty, like the "This PC" first segment).
    if (ActiveContext().isHomeLocation) {
        return {{L"Home", L""}};
    }
    const std::wstring& path = ActiveContext().currentPath;
    std::vector<BreadcrumbSegment> result{{L"This PC", L"", true}};
    const auto applyDisplayLabels = [&](std::vector<BreadcrumbSegment> segments) {
        const std::wstring displayPath = ffui::NormalizeDisplayPath(path);
        if (displayPath.empty() || segments.size() <= 1) return segments;

        std::vector<std::wstring> labels{L"This PC"};
        if (displayPath.size() >= 3 && displayPath[1] == L':' && displayPath[2] == L'\\') {
            labels.push_back(displayPath.substr(0, 2));
            size_t start = 3;
            while (start < displayPath.size()) {
                const size_t end = displayPath.find(L'\\', start);
                const std::wstring component = displayPath.substr(
                    start, end == std::wstring::npos ? std::wstring::npos : end - start);
                if (!component.empty()) labels.push_back(component);
                if (end == std::wstring::npos) break;
                start = end + 1;
            }
        } else if (displayPath.rfind(L"\\\\", 0) == 0) {
            size_t start = 2;
            size_t componentsSeen = 0;
            while (start < displayPath.size()) {
                const size_t end = displayPath.find(L'\\', start);
                const std::wstring component = displayPath.substr(
                    start, end == std::wstring::npos ? std::wstring::npos : end - start);
                if (!component.empty()) {
                    ++componentsSeen;
                    if (componentsSeen >= 2) labels.push_back(component);
                }
                if (end == std::wstring::npos) break;
                start = end + 1;
            }
        }
        const size_t count = (std::min)(segments.size(), labels.size());
        for (size_t index = 1; index < count; ++index) segments[index].label = labels[index];
        return segments;
    };
    if (path.starts_with(L"\\\\?\\") && path.size() >= 7 &&
        std::iswalpha(path[4]) && path[5] == L':' && path[6] == L'\\') {
        std::wstring accumulated = path.substr(0, 7);
        result.push_back({path.substr(4, 2), accumulated});
        size_t start = 7;
        while (start < path.size()) {
            const size_t end = path.find(L'\\', start);
            const std::wstring component = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!component.empty()) {
                if (accumulated.back() != L'\\') accumulated += L'\\';
                accumulated += component;
                result.push_back({component, accumulated});
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        return applyDisplayLabels(std::move(result));
    }
    if (path.starts_with(L"\\\\?\\UNC\\")) {
        std::wstring accumulated = L"\\\\?\\UNC\\";
        size_t start = accumulated.size();
        // The server and share merge into one segment: bare `\\?\UNC\server`
        // is not an enumerable navigation target, only the share root is.
        size_t componentsSeen = 0;
        while (start < path.size()) {
            const size_t end = path.find(L'\\', start);
            const std::wstring component = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!component.empty()) {
                accumulated += component;
                ++componentsSeen;
                // First component is the server, second the share: emit them
                // together as a single share-root segment.
                if (componentsSeen >= 2) {
                    result.push_back({component, accumulated});
                }
                accumulated += L'\\';
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        return applyDisplayLabels(std::move(result));
    }
    if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') {
        std::wstring accumulated = path.substr(0, 3);
        result.push_back({path.substr(0, 2), accumulated});
        size_t start = 3;
        while (start < path.size()) {
            const size_t end = path.find(L'\\', start);
            const std::wstring component = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!component.empty()) {
                if (accumulated.back() != L'\\') accumulated += L'\\';
                accumulated += component;
                result.push_back({component, accumulated});
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        return applyDisplayLabels(std::move(result));
    }
    if (path.rfind(L"\\\\", 0) == 0) {
        std::wstring accumulated = L"\\\\";
        size_t start = 2;
        // The server and share merge into one segment: bare `\\server` is not
        // an enumerable navigation target, only the share root is.
        size_t componentsSeen = 0;
        while (start < path.size()) {
            const size_t end = path.find(L'\\', start);
            const std::wstring component = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!component.empty()) {
                accumulated += component;
                ++componentsSeen;
                // First component is the server, second the share: emit them
                // together as a single share-root segment.
                if (componentsSeen >= 2) {
                    result.push_back({component, accumulated});
                }
                accumulated += L'\\';
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
    }
    return applyDisplayLabels(std::move(result));
}

void NavigationWorkspace::BeginAddressBarEdit() {
    auto& context = ActiveContext();
    context.addressBarMode = AddressBarMode::EditableText;
    // The editable field is the path identity surface. Display-only prefix
    // stripping and 8.3 expansion belong to breadcrumbs/tabs, never here.
    if (context.isHomeLocation) {
        context.addressBarText = L"Home";
    } else {
        context.addressBarText = context.currentPath.empty() ? L"This PC" : context.currentPath;
    }
    context.addressBarError.clear();
}

void NavigationWorkspace::CancelAddressBarEdit() {
    auto& context = ActiveContext();
    context.addressBarMode = AddressBarMode::Breadcrumb;
    context.addressBarText.clear();
    context.addressBarError.clear();
}

bool NavigationWorkspace::NavigateBreadcrumb(size_t segmentIndex) {
    const auto segments = Breadcrumbs();
    if (segmentIndex >= segments.size()) return false;
    // The synthetic "This PC" root is a real target even though its path is
    // empty; everything else must carry a concrete path.
    if (!segments[segmentIndex].syntheticRoot && segments[segmentIndex].path.empty()) return false;
    Navigate(segments[segmentIndex].path);
    return true;
}

void NavigationWorkspace::OpenTab() {
    // quick-access-home 1.3 / D7: a new tab opens Home by default.
    OpenTab(NavigationLocation::Home());
}

void NavigationWorkspace::OpenTab(const NavigationLocation& location) {
    // quick-access-home hardening (HOME-POST-01/04): tabs are created from the
    // typed location with a fresh {location} history.
    const std::wstring key = TabTombstoneKey(location);
    std::erase_if(removedTabIds_, [&](const std::wstring& removed) {
        return _wcsicmp(removed.c_str(), key.c_str()) == 0;
    });
    tabs_.push_back({{MakeContext(location)}, 0});
    activeTab_ = tabs_.size() - 1;
}

void NavigationWorkspace::OpenTab(const std::wstring& path) {
    OpenTab(NavigationLocation::FromPath(path));
}

bool NavigationWorkspace::CloseActiveTab() {
    return CloseTab(activeTab_);
}

bool NavigationWorkspace::CloseTab(size_t index) {
    if (tabs_.size() <= 1 || index >= tabs_.size()) return false;
    const auto& closingTab = tabs_[index];
    const auto& closingCtx = closingTab.panes[closingTab.activePane];
    const NavigationLocation closedLoc = LocationOf(closingCtx);
    state_.recentlyClosedTabs.push_front(closedLoc);
    if (state_.recentlyClosedTabs.size() > kMaxRecentlyClosedTabs) state_.recentlyClosedTabs.pop_back();
    tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(index));
    const bool stillOpen = std::any_of(tabs_.begin(), tabs_.end(), [&](const Tab& tab) {
        const auto& ctx = tab.panes[tab.activePane];
        const NavigationLocation loc = LocationOf(ctx);
        if (loc.kind != closedLoc.kind) return false;
        return loc.IsHome() || _wcsicmp(loc.path.c_str(), closedLoc.path.c_str()) == 0;
    });
    if (!stillOpen) {
        const std::wstring key = TabTombstoneKey(closedLoc);
        if (std::none_of(removedTabIds_.begin(), removedTabIds_.end(), [&](const std::wstring& existing) {
                return _wcsicmp(existing.c_str(), key.c_str()) == 0;
            })) {
            removedTabIds_.push_back(key);
        }
    }
    if (index < activeTab_) {
        --activeTab_;
    } else if (activeTab_ >= tabs_.size()) {
        activeTab_ = tabs_.size() - 1;
    }
    stateDirty_ = true;
    userStateMutated_ = true;
    return true;
}

bool NavigationWorkspace::DuplicateTab(size_t index) {
    if (index >= tabs_.size()) return false;
    const auto& source = tabs_[index];
    Tab copy;
    copy.activePane = source.activePane;
    for (const auto& pane : source.panes) {
        copy.panes.push_back(MakeContext(LocationOf(pane)));
    }
    const size_t insertPos = index + 1;
    tabs_.insert(tabs_.begin() + static_cast<std::ptrdiff_t>(insertPos), std::move(copy));
    activeTab_ = insertPos;
    stateDirty_ = true;
    userStateMutated_ = true;
    return true;
}

bool NavigationWorkspace::CloseOtherTabs(size_t keepIndex) {
    if (tabs_.size() <= 1 || keepIndex >= tabs_.size()) return false;
    Tab kept = std::move(tabs_[keepIndex]);
    const NavigationLocation keptLoc = LocationOf(kept.panes[kept.activePane]);
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (i == keepIndex) continue;
        const auto& ctx = tabs_[i].panes[tabs_[i].activePane];
        const NavigationLocation closedLoc = LocationOf(ctx);
        state_.recentlyClosedTabs.push_front(closedLoc);
        if (state_.recentlyClosedTabs.size() > kMaxRecentlyClosedTabs) state_.recentlyClosedTabs.pop_back();
        const bool sameAsKept = closedLoc.kind == keptLoc.kind &&
            (closedLoc.IsHome() || _wcsicmp(closedLoc.path.c_str(), keptLoc.path.c_str()) == 0);
        if (!sameAsKept) {
            const std::wstring key = TabTombstoneKey(closedLoc);
            if (std::none_of(removedTabIds_.begin(), removedTabIds_.end(), [&](const std::wstring& existing) {
                    return _wcsicmp(existing.c_str(), key.c_str()) == 0;
                })) {
                removedTabIds_.push_back(key);
            }
        }
    }
    tabs_.clear();
    tabs_.push_back(std::move(kept));
    activeTab_ = 0;
    stateDirty_ = true;
    userStateMutated_ = true;
    return true;
}

bool NavigationWorkspace::CloseTabsToRight(size_t index) {
    if (index + 1 >= tabs_.size()) return false;
    for (size_t i = tabs_.size(); i-- > index + 1;) {
        const auto& ctx = tabs_[i].panes[tabs_[i].activePane];
        const NavigationLocation closedLoc = LocationOf(ctx);
        state_.recentlyClosedTabs.push_front(closedLoc);
        if (state_.recentlyClosedTabs.size() > kMaxRecentlyClosedTabs) state_.recentlyClosedTabs.pop_back();
        const bool stillOpenLeft = std::any_of(tabs_.begin(), tabs_.begin() + static_cast<std::ptrdiff_t>(index + 1),
            [&](const Tab& tab) {
                const NavigationLocation loc = LocationOf(tab.panes[tab.activePane]);
                return loc.kind == closedLoc.kind &&
                       (loc.IsHome() || _wcsicmp(loc.path.c_str(), closedLoc.path.c_str()) == 0);
            });
        if (!stillOpenLeft) {
            const std::wstring key = TabTombstoneKey(closedLoc);
            if (std::none_of(removedTabIds_.begin(), removedTabIds_.end(), [&](const std::wstring& existing) {
                    return _wcsicmp(existing.c_str(), key.c_str()) == 0;
                })) {
                removedTabIds_.push_back(key);
            }
        }
    }
    tabs_.resize(index + 1);
    if (activeTab_ >= tabs_.size()) activeTab_ = tabs_.size() - 1;
    stateDirty_ = true;
    userStateMutated_ = true;
    return true;
}

bool NavigationWorkspace::SwitchTab(size_t index) {
    if (index >= tabs_.size()) return false;
    activeTab_ = index;
    return true;
}

bool NavigationWorkspace::ReopenClosedTab() {
    if (state_.recentlyClosedTabs.empty()) return false;
    // quick-access-home hardening (HOME-POST-01): reopen restores the typed
    // location (Home stays Home; FileSystem keeps its path; This PC stays
    // FileSystem(empty)).
    const auto location = state_.recentlyClosedTabs.front();
    state_.recentlyClosedTabs.pop_front();
    OpenTab(location);
    stateDirty_ = true;
    userStateMutated_ = true;
    return true;
}

void NavigationWorkspace::EnableDualPane() {
    // quick-access-home hardening (HOME-POST-04): clone the ACTIVE TYPED
    // location instead of the bare path. From Home the new pane starts Home
    // with history {Home}; from a filesystem context it starts at the same
    // folder with a fresh {folder} history; This PC stays FileSystem(empty),
    // never Home.
    if (!IsDualPane()) ActiveTab().panes.push_back(MakeContext(LocationOf(ActiveContext())));
}

void NavigationWorkspace::DisableDualPane() {
    auto& tab = ActiveTab();
    if (!IsDualPane()) return;
    auto kept = tab.panes[tab.activePane];
    tab.panes = {std::move(kept)};
    tab.activePane = 0;
}

void NavigationWorkspace::ActivatePane(size_t index) {
    if (index < ActiveTab().panes.size()) ActiveTab().activePane = index;
}

std::optional<std::wstring> NavigationWorkspace::OtherPanePath() const {
    const auto& tab = ActiveTab();
    if (tab.panes.size() != 2) return std::nullopt;
    // activePane is always < panes.size() (ActivatePane clamps), so the
    // inactive pane index is 0 or 1.
    return tab.panes[1 - tab.activePane].currentPath;
}

void NavigationWorkspace::AddBookmark(const std::wstring& path, std::wstring name) {
    if (path.empty()) return;
    const bool alreadyPresent = std::any_of(state_.bookmarks.begin(), state_.bookmarks.end(),
        [&path](const Bookmark& bookmark) {
            return CompareStringOrdinal(bookmark.path.data(), static_cast<int>(bookmark.path.size()),
                                        path.data(), static_cast<int>(path.size()), TRUE) == CSTR_EQUAL;
        });
    if (alreadyPresent) return;
    state_.bookmarks.push_back({path, name.empty() ? DefaultBookmarkName(path) : std::move(name)});
    // Re-adding a path cancels its session tombstone so the merge keeps it.
    std::erase_if(removedBookmarkPaths_, [&path](const std::wstring& removed) {
        return _wcsicmp(removed.c_str(), path.c_str()) == 0;
    });
    stateDirty_ = true;
    userStateMutated_ = true;
}

bool NavigationWorkspace::RenameBookmark(size_t index, const std::wstring& name) {
    if (index >= state_.bookmarks.size() || name.empty()) return false;
    state_.bookmarks[index].displayName = name;
    stateDirty_ = true;
    userStateMutated_ = true;
    return true;
}

bool NavigationWorkspace::ReorderBookmark(size_t from, size_t to) {
    if (from >= state_.bookmarks.size() || to >= state_.bookmarks.size()) return false;
    auto bookmark = state_.bookmarks[from];
    state_.bookmarks.erase(state_.bookmarks.begin() + static_cast<std::ptrdiff_t>(from));
    state_.bookmarks.insert(state_.bookmarks.begin() + static_cast<std::ptrdiff_t>(to), std::move(bookmark));
    stateDirty_ = true;
    userStateMutated_ = true;
    return true;
}

bool NavigationWorkspace::RemoveBookmark(size_t index) {
    if (index >= state_.bookmarks.size()) return false;
    // Session tombstone: another window may still have this path and would
    // otherwise resurrect it in the merge on flush (D3).
    removedBookmarkPaths_.push_back(state_.bookmarks[index].path);
    state_.bookmarks.erase(state_.bookmarks.begin() + static_cast<std::ptrdiff_t>(index));
    stateDirty_ = true;
    userStateMutated_ = true;
    return true;
}

std::vector<std::wstring> NavigationWorkspace::EnumerateDrives() {
    std::vector<std::wstring> result;
    const DWORD mask = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((mask & (1u << (letter - L'A'))) != 0) result.push_back(std::wstring(1, letter) + L":\\");
    }
    return result;
}

std::vector<Bookmark> NavigationWorkspace::EnumerateKnownFolders() {
    if (knownFoldersDirty_) {
        knownFoldersCache_.clear();
        struct KnownFolder { const wchar_t* name; const KNOWNFOLDERID* id; };
        const KnownFolder folders[] = {
            {L"Desktop", &FOLDERID_Desktop}, {L"Documents", &FOLDERID_Documents},
            {L"Downloads", &FOLDERID_Downloads}, {L"Pictures", &FOLDERID_Pictures},
            {L"Videos", &FOLDERID_Videos}, {L"Music", &FOLDERID_Music}};
        for (const auto& folder : folders) {
            PWSTR path = nullptr;
            const HRESULT status = SHGetKnownFolderPath(*folder.id, KF_FLAG_DEFAULT, nullptr, &path);
            knownFoldersCache_.push_back({status == S_OK && path != nullptr ? path : L"", folder.name});
            if (path != nullptr) CoTaskMemFree(path);
        }
        knownFoldersDirty_ = false;
    }
    return knownFoldersCache_;
}

void NavigationWorkspace::ReResolveKnownFolders() {
    knownFoldersDirty_ = true;
    EnumerateKnownFolders(); // refresh the cache immediately
}

std::wstring NavigationWorkspace::StateFilePath() {
    std::vector<wchar_t> buffer(32768);
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer.data(), static_cast<DWORD>(buffer.size()));
    return length == 0 || length >= buffer.size() ? L"" : std::wstring(buffer.data()) + L"\\FastFiles\\workspace-state.json";
}

std::optional<WorkspaceState> NavigationWorkspace::ReadStateFile(bool& failed, std::wstring* document) {
    failed = false;
    if (document != nullptr) document->clear();
    const std::wstring file = StateFilePath();
    if (file.empty()) return std::nullopt;
    std::ifstream input(file, std::ios::binary);
    if (!input) return std::nullopt;
    const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (input.bad()) {
        failed = true;
        return std::nullopt;
    }
    const auto decoded = Utf8ToWide(bytes);
    if (!decoded) {
        failed = true;
        return std::nullopt;
    }
    if (!HasSupportedVersion(*decoded)) {
        failed = true;
        return std::nullopt;
    }
    WorkspaceState parsed;
    if (!DeserializeState(*decoded, parsed)) {
        failed = true;
        return std::nullopt;
    }
    if (document != nullptr) *document = *decoded;
    return parsed;
}

WorkspaceLoadStatus NavigationWorkspace::LoadState(WorkspaceState& state) {
    state = {};
    bool failed = false;
    auto parsed = ReadStateFile(failed);
    if (!parsed) return failed ? WorkspaceLoadStatus::Failed : WorkspaceLoadStatus::Missing;
    state = std::move(*parsed);
    return WorkspaceLoadStatus::Ok;
}

bool DeserializeState(const std::wstring& json, WorkspaceState& out) {
    out = {};
    const size_t rootOpen = json.find_first_not_of(L" \t\r\n");
    if (rootOpen == std::wstring::npos || json[rootOpen] != L'{') return false;
    const size_t rootClose = FindMatchingDelimiter(json, rootOpen, L'{', L'}');
    if (rootClose == std::wstring::npos) return false;

    out.sidebarCollapsed = ReadBooleanInObject(json, rootOpen, rootClose, L"sidebarCollapsed");
    out.drivesCollapsed = ReadBooleanInObject(json, rootOpen, rootClose, L"drivesCollapsed");
    out.knownFoldersCollapsed = ReadBooleanInObject(json, rootOpen, rootClose, L"knownFoldersCollapsed");
    out.bookmarksCollapsed = ReadBooleanInObject(json, rootOpen, rootClose, L"bookmarksCollapsed");
    {
        size_t valStart = 0;
        size_t next = 0;
        if (FindJsonObjectValue(json, rootOpen, rootClose, L"lastLocation", valStart) &&
            valStart < rootClose && json[valStart] == L'"') {
            ParseQuoted(json, valStart, out.lastLocation, next);
        }
    }
    out.lastLocationIsHome = ReadBooleanInObject(json, rootOpen, rootClose, L"lastLocationIsHome");

    auto readIntField = [&](const wchar_t* key, int& target) -> bool {
        size_t start = 0;
        if (!FindJsonObjectValue(json, rootOpen, rootClose, key, start)) return false;
        wchar_t* endPtr = nullptr;
        const long val = std::wcstol(json.c_str() + start, &endPtr, 10);
        if (endPtr == json.c_str() + start) return false;
        target = static_cast<int>(val);
        return true;
    };
    int wLeft = 0, wTop = 0, wWidth = 1280, wHeight = 800;
    if (readIntField(L"windowWidth", wWidth) && readIntField(L"windowHeight", wHeight) &&
        wWidth >= 480 && wHeight >= 360) {
        readIntField(L"windowLeft", wLeft);
        readIntField(L"windowTop", wTop);
        out.hasWindowRect = true;
        out.windowLeft = wLeft;
        out.windowTop = wTop;
        out.windowWidth = wWidth;
        out.windowHeight = wHeight;
    }
    out.windowMaximized = ReadBooleanInObject(json, rootOpen, rootClose, L"windowMaximized");
    int savedTab = 0;
    if (readIntField(L"savedActiveTab", savedTab) && savedTab >= 0) {
        out.savedActiveTab = static_cast<size_t>(savedTab);
    }

    auto skipArrayElement = [&](size_t cursor, size_t arrayClose) -> size_t {
        if (cursor >= arrayClose) return arrayClose;
        const wchar_t ch = json[cursor];
        if (ch == L'"') {
            const size_t after = SkipJsonString(json, cursor);
            return after == std::wstring::npos ? arrayClose : after;
        }
        if (ch == L'{') {
            const size_t after = FindMatchingDelimiter(json, cursor, L'{', L'}');
            return after == std::wstring::npos ? arrayClose : after + 1;
        }
        if (ch == L'[') {
            const size_t after = FindMatchingDelimiter(json, cursor, L'[', L']');
            return after == std::wstring::npos ? arrayClose : after + 1;
        }
        while (cursor < arrayClose && json[cursor] != L',') ++cursor;
        return cursor;
    };

    // Scope bookmark extraction to the "bookmarks" array using string-aware and
    // container-depth-aware scanning.
    size_t bmOpen = 0;
    if (FindJsonObjectValue(json, rootOpen, rootClose, L"bookmarks", bmOpen) &&
        bmOpen < rootClose && json[bmOpen] == L'[') {
        const size_t bmClose = FindMatchingDelimiter(json, bmOpen, L'[', L']');
        if (bmClose != std::wstring::npos && bmClose < rootClose) {
            size_t cursor = bmOpen + 1;
            while (cursor < bmClose) {
                while (cursor < bmClose && (std::iswspace(json[cursor]) != 0 || json[cursor] == L',')) ++cursor;
                if (cursor >= bmClose) break;
                if (json[cursor] == L'{') {
                    const size_t objClose = FindMatchingDelimiter(json, cursor, L'{', L'}');
                    if (objClose == std::wstring::npos || objClose > bmClose) break;
                    size_t pathStart = 0;
                    size_t nameStart = 0;
                    std::wstring path;
                    std::wstring displayName;
                    size_t next = 0;
                    if (FindJsonObjectValue(json, cursor, objClose, L"path", pathStart) &&
                        ParseQuoted(json, pathStart, path, next) &&
                        FindJsonObjectValue(json, cursor, objClose, L"displayName", nameStart) &&
                        ParseQuoted(json, nameStart, displayName, next)) {
                        out.bookmarks.push_back({std::move(path), std::move(displayName)});
                    }
                    cursor = objClose + 1;
                } else {
                    cursor = skipArrayElement(cursor, bmClose);
                }
            }
        }
    }

    auto readLocationArray = [&](const wchar_t* arrayKey, auto& dest, size_t maxCount) {
        size_t open = 0;
        if (!FindJsonObjectValue(json, rootOpen, rootClose, arrayKey, open) ||
            open >= rootClose || json[open] != L'[') {
            return;
        }
        const size_t close = FindMatchingDelimiter(json, open, L'[', L']');
        if (close == std::wstring::npos || close > rootClose) return;
        size_t cursor = open + 1;
        while (cursor < close && dest.size() < maxCount) {
            while (cursor < close && (std::iswspace(json[cursor]) != 0 || json[cursor] == L',')) ++cursor;
            if (cursor >= close) break;
            if (json[cursor] == L'"') {
                std::wstring locPath;
                size_t next = cursor;
                if (!ParseQuoted(json, cursor, locPath, next)) break;
                dest.push_back(NavigationLocation::FromPath(std::move(locPath)));
                cursor = next;
            } else if (json[cursor] == L'{') {
                const size_t braceEnd = FindMatchingDelimiter(json, cursor, L'{', L'}');
                if (braceEnd == std::wstring::npos || braceEnd > close) break;
                size_t kindStart = 0;
                std::wstring kind;
                size_t kindNext = 0;
                if (FindJsonObjectValue(json, cursor, braceEnd, L"kind", kindStart) &&
                    ParseQuoted(json, kindStart, kind, kindNext)) {
                    if (kind == L"home") {
                        dest.push_back(NavigationLocation::Home());
                    } else {
                        size_t pathStart = 0;
                        std::wstring locPath;
                        size_t pathNext = 0;
                        const bool hasPath = FindJsonObjectValue(json, cursor, braceEnd, L"path", pathStart) &&
                                             ParseQuoted(json, pathStart, locPath, pathNext);
                        dest.push_back(NavigationLocation::FromPath(hasPath ? std::move(locPath) : std::wstring{}));
                    }
                }
                cursor = braceEnd + 1;
            } else {
                cursor = skipArrayElement(cursor, close);
            }
        }
    };

    readLocationArray(L"recentlyClosedTabs", out.recentlyClosedTabs, kMaxRecentlyClosedTabs);
    readLocationArray(L"openTabs", out.openTabs, 32);

    auto readStringArray = [&](const wchar_t* arrayKey, auto& dest, size_t maxCount) {
        size_t open = 0;
        if (!FindJsonObjectValue(json, rootOpen, rootClose, arrayKey, open) ||
            open >= rootClose || json[open] != L'[') {
            return;
        }
        const size_t close = FindMatchingDelimiter(json, open, L'[', L']');
        if (close == std::wstring::npos || close > rootClose) return;
        size_t cursor = open + 1;
        while (cursor < close && dest.size() < maxCount) {
            while (cursor < close && (std::iswspace(json[cursor]) != 0 || json[cursor] == L',')) ++cursor;
            if (cursor >= close) break;
            if (json[cursor] != L'"') {
                cursor = skipArrayElement(cursor, close);
                continue;
            }
            std::wstring entry;
            size_t next = cursor;
            if (!ParseQuoted(json, cursor, entry, next)) break;
            dest.push_back(std::move(entry));
            cursor = next;
        }
    };

    readStringArray(L"recentFolders", out.recentFolders, RecentFolderHistory::kMaxRecentFoldersPersisted);
    readStringArray(L"savedSearches", out.savedSearches, 32);
    return true;
}

WorkspaceState MergeWorkspaceStateForWrite(const WorkspaceState& onDisk, const WorkspaceState& writer,
                                           const std::vector<std::wstring>& removedBookmarkPaths,
                                           const std::vector<std::wstring>& removedTabIds,
                                           const std::vector<std::wstring>& removedSavedSearchQueries) {
    WorkspaceState merged = writer;
    const auto samePath = [](const std::wstring& left, const std::wstring& right) {
        return _wcsicmp(left.c_str(), right.c_str()) == 0;
    };
    const auto tombstoned = [&](const std::wstring& path) {
        return std::any_of(removedBookmarkPaths.begin(), removedBookmarkPaths.end(),
                           [&](const std::wstring& removed) { return samePath(removed, path); });
    };
    for (const auto& bookmark : onDisk.bookmarks) {
        if (tombstoned(bookmark.path)) continue;
        const bool present = std::any_of(merged.bookmarks.begin(), merged.bookmarks.end(),
            [&](const Bookmark& existing) { return samePath(existing.path, bookmark.path); });
        if (!present) merged.bookmarks.push_back(bookmark);
    }
    for (const auto& folder : onDisk.recentFolders) {
        if (merged.recentFolders.size() >= RecentFolderHistory::kMaxRecentFoldersPersisted) break;
        const bool present = std::any_of(merged.recentFolders.begin(), merged.recentFolders.end(),
            [&](const std::wstring& existing) { return RecentFolderHistory::Equivalent(existing, folder); });
        if (!present) merged.recentFolders.push_back(folder);
    }
    for (const auto& tab : onDisk.recentlyClosedTabs) {
        if (merged.recentlyClosedTabs.size() >= kMaxRecentlyClosedTabs) break;
        const bool present = std::find(merged.recentlyClosedTabs.begin(), merged.recentlyClosedTabs.end(), tab) !=
                             merged.recentlyClosedTabs.end();
        if (!present) merged.recentlyClosedTabs.push_back(tab);
    }
    const auto tabTombstoned = [&](const NavigationLocation& loc) {
        const std::wstring key = TabTombstoneKey(loc);
        return std::any_of(removedTabIds.begin(), removedTabIds.end(), [&](const std::wstring& removed) {
            if (samePath(removed, key)) return true;
            if (loc.IsFileSystem() && !loc.path.empty() && samePath(removed, L"fs:" + loc.path)) return true;
            return loc.IsFileSystem() && samePath(removed, loc.path);
        });
    };
    const auto sameLocation = [&](const NavigationLocation& a, const NavigationLocation& b) {
        if (a.kind != b.kind) return false;
        return a.IsHome() || samePath(a.path, b.path);
    };
    for (const auto& tab : onDisk.openTabs) {
        if (merged.openTabs.size() >= 32) break;
        if (tabTombstoned(tab)) continue;
        const bool present = std::any_of(merged.openTabs.begin(), merged.openTabs.end(),
                                         [&](const NavigationLocation& existing) { return sameLocation(existing, tab); });
        if (!present) merged.openTabs.push_back(tab);
    }
    const auto searchTombstoned = [&](const std::wstring& query) {
        return std::find(removedSavedSearchQueries.begin(), removedSavedSearchQueries.end(), query) !=
               removedSavedSearchQueries.end();
    };
    for (const auto& query : onDisk.savedSearches) {
        if (merged.savedSearches.size() >= 32) break;
        if (searchTombstoned(query)) continue;
        const bool present = std::find(merged.savedSearches.begin(), merged.savedSearches.end(), query) !=
                             merged.savedSearches.end();
        if (!present) merged.savedSearches.push_back(query);
    }
    return merged;
}

std::wstring SerializeState(const WorkspaceState& state) {
    std::wostringstream document;
    document << L"{\n  \"version\": 1,\n  \"lastLocation\": \"" << EscapeJson(state.lastLocation)
            << L"\",\n  \"lastLocationIsHome\": " << (state.lastLocationIsHome ? L"true" : L"false")
            << L",\n  \"sidebarCollapsed\": "
            << (state.sidebarCollapsed ? L"true" : L"false") << L",\n  \"drivesCollapsed\": "
            << (state.drivesCollapsed ? L"true" : L"false") << L",\n  \"knownFoldersCollapsed\": "
            << (state.knownFoldersCollapsed ? L"true" : L"false") << L",\n  \"bookmarksCollapsed\": "
            << (state.bookmarksCollapsed ? L"true" : L"false") << L",\n  \"bookmarks\": [";
    for (size_t i = 0; i < state.bookmarks.size(); ++i) {
        const auto& bookmark = state.bookmarks[i];
        document << (i ? L"," : L"") << L"\n    {\"path\": \"" << EscapeJson(bookmark.path)
                << L"\", \"displayName\": \"" << EscapeJson(bookmark.displayName) << L"\"}";
    }
    document << L"\n  ],\n  \"recentlyClosedTabs\": [";
    for (size_t i = 0; i < state.recentlyClosedTabs.size(); ++i) {
        const auto& entry = state.recentlyClosedTabs[i];
        document << (i ? L", " : L"");
        // quick-access-home hardening (HOME-POST-01): filesystem entries keep
        // the legacy bare-string form so older binaries still read them; only
        // Home entries use the typed {"kind": "home"} object form.
        if (entry.IsHome()) {
            document << L"{\"kind\": \"home\"}";
        } else {
            document << L"\"" << EscapeJson(entry.path) << L"\"";
        }
    }
    document << L"],\n  \"recentFolders\": [";
    for (size_t i = 0; i < state.recentFolders.size(); ++i) {
        document << (i ? L", " : L"") << L"\"" << EscapeJson(state.recentFolders[i]) << L"\"";
    }
    document << L"]";
    if (state.hasWindowRect) {
        document << L",\n  \"windowLeft\": " << state.windowLeft
                 << L",\n  \"windowTop\": " << state.windowTop
                 << L",\n  \"windowWidth\": " << state.windowWidth
                 << L",\n  \"windowHeight\": " << state.windowHeight
                 << L",\n  \"windowMaximized\": " << (state.windowMaximized ? L"true" : L"false");
    }
    if (!state.openTabs.empty()) {
        document << L",\n  \"savedActiveTab\": " << state.savedActiveTab
                 << L",\n  \"openTabs\": [";
        for (size_t i = 0; i < state.openTabs.size(); ++i) {
            const auto& entry = state.openTabs[i];
            document << (i ? L", " : L"");
            if (entry.IsHome()) {
                document << L"{\"kind\": \"home\"}";
            } else {
                document << L"\"" << EscapeJson(entry.path) << L"\"";
            }
        }
        document << L"]";
    }
    if (!state.savedSearches.empty()) {
        document << L",\n  \"savedSearches\": [";
        for (size_t i = 0; i < state.savedSearches.size(); ++i) {
            document << (i ? L", " : L"") << L"\"" << EscapeJson(state.savedSearches[i]) << L"\"";
        }
        document << L"]";
    }
    document << L"\n}\n";
    return document.str();
}

bool NavigationWorkspace::SaveState(const WorkspaceState& state) {
    const std::wstring file = StateFilePath();
    if (file.empty()) return false;
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(file).parent_path(), error);
    if (error) return false;
    // harden-workspace-state-multi-writer D2: a unique temporary name per
    // write, so two live windows cannot truncate each other's temp file.
    const std::wstring temporary = file + L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                                   std::to_wstring(GetTickCount64()) + L".tmp";
    const auto document = SerializeState(state);
    const auto encoded = WideToUtf8(document);
    if (!encoded) return false;
    std::ofstream output(temporary, std::ios::trunc | std::ios::binary);
    if (!output) return false;
    output.write(encoded->data(), static_cast<std::streamsize>(encoded->size()));
    output.close();
    if (!output) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    if (!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    return true;
}

bool NavigationWorkspace::FlushState() {
    const std::wstring currentPath = ActiveContext().currentPath;
    const bool isHome = ActiveContext().isHomeLocation;
    // quick-access-home: a session that ends on Home must restore as Home, so
    // the typed kind is persisted alongside the (empty) Home path.
    if (state_.lastLocation != currentPath || state_.lastLocationIsHome != isHome) {
        state_.lastLocation = currentPath;
        state_.lastLocationIsHome = isHome;
        // A failed load must not be clobbered merely because this session's
        // location differs from the in-memory default (D1).
        if (loadStatus_ != WorkspaceLoadStatus::Failed || userStateMutated_) stateDirty_ = true;
    }
    if (!stateDirty_) return true;
    // D1: an unreadable/unsupported document is replaced only after a real
    // user mutation in this session (an explicit recovery write).
    if (loadStatus_ == WorkspaceLoadStatus::Failed && !userStateMutated_) return true;
    // Sync saved-search tombstones from any changes to state_.savedSearches.
    for (const auto& prevQuery : persistedSavedSearches_) {
        if (std::find(state_.savedSearches.begin(), state_.savedSearches.end(), prevQuery) ==
            state_.savedSearches.end()) {
            if (std::find(removedSavedSearchQueries_.begin(), removedSavedSearchQueries_.end(), prevQuery) ==
                removedSavedSearchQueries_.end()) {
                removedSavedSearchQueries_.push_back(prevQuery);
            }
        }
    }
    for (const auto& currentQuery : state_.savedSearches) {
        std::erase(removedSavedSearchQueries_, currentQuery);
    }

    // D3: serialize cross-process read-modify-write under a per-file named mutex
    // so concurrent windows union list fields without clobbering or resurrecting
    // closed tabs, removed bookmarks, or deleted saved searches.
    const ScopedWorkspaceMutex stateMutex(StateFilePath());
    WorkspaceState effective = state_;
    std::wstring onDiskDocument;
    bool onDiskFailed = false;
    const auto onDisk = ReadStateFile(onDiskFailed, &onDiskDocument);
    if (onDisk && onDiskDocument != persistedDocument_) {
        effective = MergeWorkspaceStateForWrite(*onDisk, effective, removedBookmarkPaths_,
                                                removedTabIds_, removedSavedSearchQueries_);
    }
    const std::wstring document = SerializeState(effective);
    const bool saved = SaveState(effective);
    if (saved) {
        stateDirty_ = false;
        persistedDocument_ = document;
        persistedSavedSearches_ = effective.savedSearches;
    }
    return saved;
}

ParsedPath ParseNavigationPath(const std::wstring& input) {
    const auto first = input.find_first_not_of(L" \t\r\n");
    const auto last = input.find_last_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {{}, L"Enter an absolute path."};
    std::wstring value = input.substr(first, last - first + 1);
    if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') value = value.substr(1, value.size() - 2);
    if (_wcsicmp(value.c_str(), L"This PC") == 0) return {{}, {}};
    if (value == L"~" || value.starts_with(L"~\\") || value.starts_with(L"~/")) {
        wchar_t profile[MAX_PATH * 4]{};
        const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", profile, static_cast<DWORD>(std::size(profile)));
        if (len > 0 && len < std::size(profile)) {
            value = std::wstring(profile, len) + value.substr(1);
        }
    }
    std::replace(value.begin(), value.end(), L'/', L'\\');
    const DWORD needed = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
    if (needed != 0) {
        std::wstring expanded(needed, L'\0');
        ExpandEnvironmentStringsW(value.c_str(), expanded.data(), needed);
        expanded.pop_back();
        value = std::move(expanded);
    }
    const bool extendedPath = value.starts_with(L"\\\\?\\");
    if (value.starts_with(L"\\\\.\\")) return {{}, L"Device paths are not valid navigation targets."};
    if (!IsAbsolutePath(value)) return {{}, L"Paths must begin with a drive or UNC root."};
    const size_t reservedSearchStart = extendedPath ? 4 : 0;
    if (value.find_first_of(L"<>|?*", reservedSearchStart) != std::wstring::npos) {
        return {{}, L"The path contains reserved characters."};
    }
    std::wstring full(32768, L'\0');
    const DWORD size = GetFullPathNameW(value.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (size == 0 || size >= full.size()) return {{}, L"The path is invalid."};
    full.resize(size);
    // Keep the trailing separator on an extended drive root (`\\?\\C:\\`),
    // where trimming it would turn a root into the invalid `\\?\\C:` form.
    if (!extendedPath) {
        while (full.size() > 3 && full.back() == L'\\') full.pop_back();
    }
    return {std::move(full), {}};
}

std::wstring ResolveInitialNavigationPath(bool restorePreviousSession,
                                          const std::wstring& lastLocation,
                                          const std::wstring& startupLocation) {
    if (restorePreviousSession && !lastLocation.empty()) {
        const auto parsedLastLocation = ParseNavigationPath(lastLocation);
        if (parsedLastLocation.error.empty() && !parsedLastLocation.path.empty()) {
            const DWORD attributes = GetFileAttributesW(parsedLastLocation.path.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                return parsedLastLocation.path;
            }
            const DWORD error = GetLastError();
            if (attributes == INVALID_FILE_ATTRIBUTES &&
                (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD)) {
                return parsedLastLocation.path;
            }
        }
    }

    if (!startupLocation.empty()) {
        const auto parsedStartup = ParseNavigationPath(startupLocation);
        if (parsedStartup.error.empty()) return parsedStartup.path;
    }
    return {};
}

NavigationLocation ResolveInitialNavigationLocation(bool restorePreviousSession,
                                                    const WorkspaceState& state,
                                                    const std::wstring& startupLocation) {
    // A session that ended on Home restores as Home; Home never reaches any
    // filesystem API, so no existence check applies.
    if (restorePreviousSession && state.lastLocationIsHome) {
        return NavigationLocation::Home();
    }
    return NavigationLocation::FromPath(
        ResolveInitialNavigationPath(restorePreviousSession, state.lastLocation, startupLocation));
}

PathCommitResult CommitAddressBarPath(NavigationWorkspace& workspace, const std::wstring& input) {
    const auto first = input.find_first_not_of(L" \t\r\n");
    const auto last = input.find_last_not_of(L" \t\r\n");
    if (first != std::wstring::npos) {
        const std::wstring trimmed = input.substr(first, last - first + 1);
        if (_wcsicmp(trimmed.c_str(), L"Home") == 0) {
            workspace.Navigate(NavigationLocation::Home());
            return PathCommitResult::Navigated;
        }
    }
    const auto parsed = ParseNavigationPath(input);
    auto& context = workspace.ActiveContext();
    if (!parsed.error.empty()) {
        context.addressBarError = parsed.error;
        context.addressBarMode = AddressBarMode::EditableText;
        return PathCommitResult::Invalid;
    }
    if (parsed.path.empty()) {
        workspace.Navigate(std::wstring{});
        return PathCommitResult::Navigated;
    }
    const DWORD attributes = GetFileAttributesW(ExtendedLengthPath(parsed.path).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        if (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD) {
            // The destination may exist but be unreadable. Let the bound
            // column surface its permission-denied state rather than turning
            // an authorization failure into a misleading "not found" error.
            workspace.Navigate(parsed.path);
            return PathCommitResult::Navigated;
        }
        context.addressBarError = L"This location no longer exists.";
        context.addressBarMode = AddressBarMode::EditableText;
        return PathCommitResult::NotFound;
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        context.addressBarError = L"Enter a folder path.";
        context.addressBarMode = AddressBarMode::EditableText;
        return PathCommitResult::Invalid;
    }
    workspace.Navigate(parsed.path);
    return PathCommitResult::Navigated;
}

std::optional<std::wstring> ParentNavigationPath(const std::wstring& path) {
    if (path.empty()) {
        return std::nullopt;
    }

    std::wstring normalized = path;
    const bool extendedDrive = normalized.size() >= 7 && normalized.starts_with(L"\\\\?\\") &&
                               std::iswalpha(normalized[4]) && normalized[5] == L':' && normalized[6] == L'\\';
    if (extendedDrive) {
        while (normalized.size() > 7 && normalized.back() == L'\\') normalized.pop_back();
        if (normalized.size() == 7) return std::wstring{};
        const size_t slash = normalized.find_last_of(L'\\');
        if (slash < 6) return std::wstring{};
        return normalized.substr(0, slash == 6 ? 7 : slash);
    }

    while (normalized.size() > 3 && (normalized.back() == L'\\' || normalized.back() == L'/')) {
        normalized.pop_back();
    }

    if (normalized.starts_with(L"\\\\?\\UNC\\")) {
        const size_t serverEnd = normalized.find(L'\\', 8);
        if (serverEnd == std::wstring::npos) return std::wstring{};
        const size_t shareEnd = normalized.find(L'\\', serverEnd + 1);
        if (shareEnd == std::wstring::npos || normalized.size() == shareEnd) return std::wstring{};
        const size_t slash = normalized.find_last_of(L'\\');
        if (slash < shareEnd) return std::wstring{};
        return normalized.substr(0, slash);
    }

    // A drive root's parent is the synthetic This-PC root, not itself.
    if (normalized.size() == 3 && std::iswalpha(normalized[0]) && normalized[1] == L':' && normalized[2] == L'\\') {
        return std::wstring{};
    }

    // Treat a UNC server and share root as a single navigable root. The
    // standard filesystem parent operation is not consistent about whether
    // `\\server\share` is its own parent across Windows library versions.
    if (normalized.rfind(L"\\\\", 0) == 0) {
        const size_t serverEnd = normalized.find(L'\\', 2);
        if (serverEnd == std::wstring::npos) {
            return std::wstring{};
        }
        const size_t shareEnd = normalized.find(L'\\', serverEnd + 1);
        if (shareEnd == std::wstring::npos) {
            return std::wstring{};
        }
        if (normalized.size() == shareEnd) {
            return std::wstring{};
        }
    }

    const std::wstring parent = std::filesystem::path(normalized).parent_path().wstring();
    if (parent.empty() || parent == normalized) {
        return std::nullopt;
    }
    return parent;
}

} // namespace ffui
