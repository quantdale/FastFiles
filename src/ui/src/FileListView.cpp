#include "FileListView.h"

#include "SelectionModel.h"
#include "UiStyle.h"
#include "Util.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <unordered_set>

namespace ffui {

namespace {

constexpr float kRowHorizontalInset = 6.0f;
constexpr float kRowVerticalInset = 1.0f;
constexpr float kRowCornerRadius = UiMetrics::kRadiusControl;
constexpr float kRowHeightCompact = 28.0f;
constexpr float kCheckboxColWidth = 28.0f;
constexpr float kCheckboxSize = 16.0f;
constexpr float kScrollbarTrackWidth = 14.0f;
constexpr float kScrollbarMinThumb = 28.0f;
constexpr float kDragThresholdDip = 6.0f;
constexpr float kMarqueeThresholdDip = 4.0f;
constexpr float kDividerHitHalfWidth = 4.0f;
constexpr float kMarqueeAutoScrollMargin = 28.0f;
constexpr uint64_t kTypeAheadTimeoutMs = 1100ULL;
constexpr UINT_PTR kRenameSubclassId = 0xFF22u;

constexpr std::array<float, 5> kColMinWidths{140.0f, 110.0f, 80.0f, 76.0f, 120.0f};
constexpr float kColMaxWidth = 1200.0f;

inline D2D1_COLOR_F WithAlpha(D2D1_COLOR_F color, float alpha) noexcept {
    color.a = std::clamp(alpha, 0.0f, 1.0f);
    return color;
}

inline D2D1_COLOR_F MultiplyAlpha(D2D1_COLOR_F color, float factor) noexcept {
    color.a = std::clamp(color.a * factor, 0.0f, 1.0f);
    return color;
}

inline bool IsCloudOnlineOnly(const ExplorerFileItem& item) noexcept {
    if (item.isCloudPlaceholder) {
        return true;
    }
    constexpr uint32_t kCloudMask =
        FILE_ATTRIBUTE_OFFLINE |
        FILE_ATTRIBUTE_RECALL_ON_OPEN |
        FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
    return (item.attributes & kCloudMask) != 0u;
}

bool IsThumbnailEligibleExtension(const std::wstring& ext) noexcept {
    if (ext.empty()) {
        return false;
    }
    static constexpr const wchar_t* kThumbExts[] = {
        L".png", L".jpg", L".jpeg", L".gif", L".bmp", L".webp", L".ico",
        L".tif", L".tiff", L".heic", L".avif", L".svg", L".jfif",
        L".mp4", L".mkv", L".mov", L".avi", L".wmv", L".webm", L".m4v",
        L".pdf"
    };
    for (const wchar_t* candidate : kThumbExts) {
        if (_wcsicmp(ext.c_str(), candidate) == 0) {
            return true;
        }
    }
    return false;
}

std::wstring FoldLowerInvariant(const std::wstring& input) {
    if (input.empty()) {
        return {};
    }
    const int needed = LCMapStringW(
        LOCALE_INVARIANT, LCMAP_LOWERCASE,
        input.c_str(), static_cast<int>(input.size()),
        nullptr, 0);
    if (needed <= 0) {
        std::wstring fallback = input;
        for (wchar_t& ch : fallback) {
            ch = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
        }
        return fallback;
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    LCMapStringW(
        LOCALE_INVARIANT, LCMAP_LOWERCASE,
        input.c_str(), static_cast<int>(input.size()),
        out.data(), needed);
    return out;
}

bool FormatModifiedTime(uint64_t fileTime64, wchar_t* buffer, size_t bufferCount) noexcept {
    if (fileTime64 == 0 || buffer == nullptr || bufferCount == 0) {
        if (buffer != nullptr && bufferCount > 0) {
            buffer[0] = L'\0';
        }
        return false;
    }
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(fileTime64 & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>((fileTime64 >> 32) & 0xFFFFFFFFULL);

    SYSTEMTIME utcSt{};
    if (!FileTimeToSystemTime(&ft, &utcSt)) {
        buffer[0] = L'\0';
        return false;
    }
    SYSTEMTIME localSt{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utcSt, &localSt)) {
        localSt = utcSt;
    }
    const int written = swprintf_s(
        buffer, bufferCount, L"%04u-%02u-%02u %02u:%02u",
        static_cast<unsigned>(localSt.wYear),
        static_cast<unsigned>(localSt.wMonth),
        static_cast<unsigned>(localSt.wDay),
        static_cast<unsigned>(localSt.wHour),
        static_cast<unsigned>(localSt.wMinute));
    return written > 0;
}

std::wstring FallbackTypeLabel(const ExplorerFileItem& item) {
    if (!item.typeLabel.empty()) {
        return item.typeLabel;
    }
    if (item.isDirectory) {
        return L"File folder";
    }
    if (item.extension.size() > 1 && item.extension[0] == L'.') {
        std::wstring extUpper;
        const size_t maxLen = (std::min)(item.extension.size() - 1, static_cast<size_t>(12));
        extUpper.reserve(maxLen + 5);
        for (size_t i = 0; i < maxLen; ++i) {
            extUpper.push_back(static_cast<wchar_t>(std::towupper(static_cast<wint_t>(item.extension[i + 1]))));
        }
        extUpper += L" File";
        return extUpper;
    }
    return L"File";
}

bool IsStructuredFilterToken(const std::wstring& token) {
    const size_t colon = token.find(L':');
    if (colon == std::wstring::npos || colon == 0) {
        return false;
    }
    const std::wstring prefix = token.substr(0, colon);
    static constexpr const wchar_t* kPrefixes[] = {
        L"size", L"date", L"modified", L"type", L"kind", L"ext", L"path", L"in", L"scope"
    };
    for (const wchar_t* p : kPrefixes) {
        if (_wcsicmp(prefix.c_str(), p) == 0) {
            return true;
        }
    }
    return false;
}

ExplorerSortField SortFieldForDetailsCol(int colIndex) noexcept {
    switch (colIndex) {
        case 0: return ExplorerSortField::Name;
        case 1: return ExplorerSortField::DateModified;
        case 2: return ExplorerSortField::Type;
        case 3: return ExplorerSortField::Size;
        case 4: return ExplorerSortField::Path;
        default: return ExplorerSortField::Name;
    }
}

const wchar_t* HeaderLabelForDetailsCol(int colIndex) noexcept {
    switch (colIndex) {
        case 0: return L"Name";
        case 1: return L"Date modified";
        case 2: return L"Type";
        case 3: return L"Size";
        case 4: return L"Location";
        default: return L"";
    }
}

} // namespace

FileListView::FileListView() = default;

FileListView::~FileListView() {
    parentHwnd_ = nullptr;
    onRequestRepaint = nullptr;
    CancelInlineRename();
    if (renameBgBrush_ != nullptr) {
        DeleteObject(renameBgBrush_);
        renameBgBrush_ = nullptr;
    }
}

// ============================================================================
// Static Search Highlight Helpers
// ============================================================================

std::vector<std::wstring> FileListView::ParseHighlightTerms(const std::wstring& query) {
    std::vector<std::wstring> terms;
    const size_t n = query.size();
    size_t i = 0;
    while (i < n) {
        while (i < n && std::iswspace(static_cast<wint_t>(query[i]))) {
            ++i;
        }
        if (i >= n) {
            break;
        }
        std::wstring token;
        if (query[i] == L'"') {
            ++i;
            const size_t start = i;
            while (i < n && query[i] != L'"') {
                ++i;
            }
            token = query.substr(start, i - start);
            if (i < n && query[i] == L'"') {
                ++i;
            }
        } else {
            const size_t start = i;
            while (i < n && !std::iswspace(static_cast<wint_t>(query[i]))) {
                ++i;
            }
            token = query.substr(start, i - start);
            if (IsStructuredFilterToken(token)) {
                continue;
            }
        }
        // Trim wildcard characters from edges for clean highlight matching.
        while (!token.empty() && (token.front() == L'*' || token.front() == L'?')) {
            token.erase(token.begin());
        }
        while (!token.empty() && (token.back() == L'*' || token.back() == L'?')) {
            token.pop_back();
        }
        if (!token.empty()) {
            terms.push_back(std::move(token));
        }
    }
    return terms;
}

std::vector<std::pair<uint32_t, uint32_t>> FileListView::FindHighlightSpans(
    const std::wstring& text, const std::vector<std::wstring>& terms) {
    std::vector<std::pair<uint32_t, uint32_t>> spans;
    if (text.empty() || terms.empty()) {
        return spans;
    }

    auto asciiLower = [](wchar_t ch) noexcept -> wchar_t {
        return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
    };

    const wchar_t* const textData = text.data();
    const size_t textLen = text.size();
    for (const std::wstring& term : terms) {
        const size_t termLen = term.size();
        if (termLen == 0 || termLen > textLen ||
            termLen > static_cast<size_t>((std::numeric_limits<int>::max)())) {
            continue;
        }

        bool isPureAscii = true;
        for (wchar_t ch : term) {
            if (static_cast<uint16_t>(ch) >= 128u) {
                isPureAscii = false;
                break;
            }
        }

        if (isPureAscii) {
            wchar_t stackLower[64];
            std::wstring heapLower;
            wchar_t* termLower = stackLower;
            if (termLen > std::size(stackLower)) {
                heapLower.resize(termLen);
                termLower = heapLower.data();
            }
            for (size_t i = 0; i < termLen; ++i) {
                termLower[i] = asciiLower(term[i]);
            }

            const wchar_t firstChar = termLower[0];
            size_t pos = 0;
            const size_t maxPos = textLen - termLen;
            while (pos <= maxPos) {
                if (asciiLower(textData[pos]) == firstChar) {
                    size_t k = 1;
                    while (k < termLen && asciiLower(textData[pos + k]) == termLower[k]) {
                        ++k;
                    }
                    if (k == termLen) {
                        spans.emplace_back(static_cast<uint32_t>(pos), static_cast<uint32_t>(pos + termLen));
                        pos += termLen;
                        continue;
                    }
                }
                ++pos;
            }
        } else {
            const int termLenInt = static_cast<int>(termLen);
            size_t pos = 0;
            while (pos + termLen <= textLen) {
                if (CompareStringOrdinal(textData + pos, termLenInt,
                                         term.c_str(), termLenInt, TRUE) == CSTR_EQUAL) {
                    spans.emplace_back(static_cast<uint32_t>(pos), static_cast<uint32_t>(pos + termLen));
                    pos += termLen;
                } else {
                    ++pos;
                }
            }
        }
    }
    if (spans.size() <= 1) {
        return spans;
    }
    std::sort(spans.begin(), spans.end(),
              [](const std::pair<uint32_t, uint32_t>& a, const std::pair<uint32_t, uint32_t>& b) {
                  return a.first < b.first || (a.first == b.first && a.second < b.second);
              });
    std::vector<std::pair<uint32_t, uint32_t>> merged;
    merged.reserve(spans.size());
    for (const auto& span : spans) {
        if (merged.empty() || span.first > merged.back().second) {
            merged.push_back(span);
        } else {
            merged.back().second = (std::max)(merged.back().second, span.second);
        }
    }
    return merged;
}

// ============================================================================
// Data & Configuration
// ============================================================================

void FileListView::SetItems(std::vector<ExplorerFileItem> items, bool preserveSelection) {
    CancelInlineRename();
    pendingDrag_ = false;
    pendingDragIndex_ = -1;
    deferredCollapseIndex_ = -1;
    marqueePending_ = false;
    marqueeActive_ = false;
    lastMarqueeRange_ = {};
    scrollbarDragging_ = false;
    resizingColumn_ = -1;
    dropTargetIndex_ = -1;

    std::unordered_set<std::wstring> previousSelectedPaths;
    std::wstring previousFocusedPath;
    if (preserveSelection && !items_.empty()) {
        for (int idx : selected_) {
            if (idx >= 0 && static_cast<size_t>(idx) < items_.size()) {
                previousSelectedPaths.insert(FoldLowerInvariant(items_[static_cast<size_t>(idx)].fullPath));
            }
        }
        if (focusedIndex_ >= 0 && static_cast<size_t>(focusedIndex_) < items_.size()) {
            previousFocusedPath = FoldLowerInvariant(items_[static_cast<size_t>(focusedIndex_)].fullPath);
        }
    }

    items_ = std::move(items);
    RebuildPathLookup();
    RecomputeMaxFolderSize();

    selected_.clear();
    anchorIndex_ = -1;
    focusedIndex_ = -1;
    hoveredIndex_ = -1;
    hoveredCheckbox_ = false;

    if (preserveSelection && (!previousSelectedPaths.empty() || !previousFocusedPath.empty())) {
        for (const std::wstring& key : previousSelectedPaths) {
            const auto it = pathToIndex_.find(key);
            if (it != pathToIndex_.end()) {
                selected_.insert(static_cast<int>(it->second));
            }
        }
        if (!previousFocusedPath.empty()) {
            const auto it = pathToIndex_.find(previousFocusedPath);
            if (it != pathToIndex_.end()) {
                focusedIndex_ = static_cast<int>(it->second);
                anchorIndex_ = focusedIndex_;
            }
        }
        if (focusedIndex_ < 0 && !selected_.empty()) {
            focusedIndex_ = *selected_.begin();
            anchorIndex_ = focusedIndex_;
        }
        ClampScrollY(lastBounds_);
    } else {
        scrollY_ = 0.0f;
        typeAheadBuffer_.clear();
        typeAheadTimestampMs_ = 0;
    }
}

bool FileListView::UpdateFolderSize(const std::wstring& fullPath, uint64_t folderSizeBytes, uint64_t itemCount) {
    if (fullPath.empty() || pathToIndex_.empty()) {
        return false;
    }
    const auto it = pathToIndex_.find(FoldLowerInvariant(fullPath));
    if (it == pathToIndex_.end() || it->second >= items_.size()) {
        return false;
    }
    ExplorerFileItem& item = items_[it->second];
    const bool changed = !item.folderSizeKnown ||
                         item.folderSizeBytes != folderSizeBytes ||
                         item.folderItemCount != itemCount;
    item.folderSizeKnown = true;
    item.folderSizeBytes = folderSizeBytes;
    item.folderItemCount = itemCount;
    if (folderSizeBytes > maxFolderSizeBytes_) {
        maxFolderSizeBytes_ = folderSizeBytes;
    }
    return changed;
}

void FileListView::SetDisplayMode(FileDisplayMode mode) {
    if (displayMode_ == mode) {
        return;
    }
    CancelInlineRename();
    displayMode_ = mode;
    hoveredIndex_ = -1;
    hoveredCheckbox_ = false;
    hoveredHeaderCol_ = -1;
    hoveredDividerCol_ = -1;
    resizingColumn_ = -1;
    ClampScrollY(lastBounds_);
    if (focusedIndex_ >= 0) {
        EnsureIndexVisible(focusedIndex_);
    }
}

void FileListView::SetCompactMode(bool compact) {
    if (compactMode_ == compact) {
        return;
    }
    compactMode_ = compact;
    ClampScrollY(lastBounds_);
    if (IsRenaming()) {
        UpdateInlineRenameBounds(lastBounds_, lastDpiScale_);
    }
}

void FileListView::SetShowCheckboxes(bool show) {
    showCheckboxes_ = show;
}

void FileListView::SetSort(ExplorerSortField field, bool ascending) noexcept {
    sortField_ = field;
    sortAscending_ = ascending;
}

void FileListView::SetSearchMode(bool searchMode, const std::wstring& queryText, bool scopeEverywhere) {
    searchMode_ = searchMode;
    searchQuery_ = queryText;
    searchScopeEverywhere_ = scopeEverywhere;
    if (searchMode_) {
        highlightTerms_ = ParseHighlightTerms(queryText);
    } else {
        highlightTerms_.clear();
    }
}

void FileListView::SetHighlightTerms(std::vector<std::wstring> terms) {
    highlightTerms_ = std::move(terms);
}

void FileListView::SetEmptyState(std::wstring headline, std::wstring actionLabel) {
    customEmptyHeadline_ = std::move(headline);
    customEmptyActionLabel_ = std::move(actionLabel);
}

// ============================================================================
// Selection & Focus Queries
// ============================================================================

std::vector<std::wstring> FileListView::SelectedPaths() const {
    std::vector<std::wstring> paths;
    paths.reserve(selected_.size());
    for (int idx : selected_) {
        if (idx >= 0 && static_cast<size_t>(idx) < items_.size()) {
            paths.push_back(items_[static_cast<size_t>(idx)].fullPath);
        }
    }
    return paths;
}

std::vector<const ExplorerFileItem*> FileListView::SelectedItems() const {
    std::vector<const ExplorerFileItem*> result;
    result.reserve(selected_.size());
    for (int idx : selected_) {
        if (idx >= 0 && static_cast<size_t>(idx) < items_.size()) {
            result.push_back(&items_[static_cast<size_t>(idx)]);
        }
    }
    return result;
}

const ExplorerFileItem* FileListView::FocusedItem() const noexcept {
    if (focusedIndex_ < 0 || static_cast<size_t>(focusedIndex_) >= items_.size()) {
        return nullptr;
    }
    return &items_[static_cast<size_t>(focusedIndex_)];
}

uint64_t FileListView::SelectedTotalBytes(bool* allKnown) const noexcept {
    uint64_t total = 0;
    bool known = true;
    for (int idx : selected_) {
        if (idx < 0 || static_cast<size_t>(idx) >= items_.size()) {
            continue;
        }
        const ExplorerFileItem& item = items_[static_cast<size_t>(idx)];
        if (item.isDirectory) {
            if (item.folderSizeKnown) {
                total += item.folderSizeBytes;
            } else {
                known = false;
            }
        } else {
            total += item.sizeBytes;
        }
    }
    if (allKnown != nullptr) {
        *allKnown = known;
    }
    return total;
}

void FileListView::SelectIndex(int index, bool scrollIntoView) {
    if (index < 0 || static_cast<size_t>(index) >= items_.size()) {
        return;
    }
    selected_ = {index};
    anchorIndex_ = index;
    focusedIndex_ = index;
    if (scrollIntoView) {
        EnsureIndexVisible(index);
    }
    NotifySelectionChanged();
}

void FileListView::SelectByPath(const std::wstring& fullPath, bool scrollIntoView) {
    const auto it = pathToIndex_.find(FoldLowerInvariant(fullPath));
    if (it != pathToIndex_.end()) {
        SelectIndex(static_cast<int>(it->second), scrollIntoView);
    }
}

void FileListView::SelectAll() {
    SelectAllItems(selected_, anchorIndex_, focusedIndex_, static_cast<int>(items_.size()));
    NotifySelectionChanged();
}

void FileListView::ClearSelection() {
    if (selected_.empty()) {
        return;
    }
    selected_.clear();
    NotifySelectionChanged();
}

void FileListView::InvertSelection() {
    std::set<int> inverted;
    const int count = static_cast<int>(items_.size());
    for (int i = 0; i < count; ++i) {
        if (!selected_.contains(i)) {
            inverted.insert(i);
        }
    }
    selected_ = std::move(inverted);
    NotifySelectionChanged();
}

// ============================================================================
// Layout & Geometry
// ============================================================================

float FileListView::ListTop(const D2D1_RECT_F& bounds) const noexcept {
    return (displayMode_ == FileDisplayMode::Details)
        ? (bounds.top + UiMetrics::kExplorerHeaderHeight)
        : bounds.top;
}

float FileListView::DetailsRowHeight() const noexcept {
    return compactMode_ ? kRowHeightCompact : UiMetrics::kExplorerRowHeight;
}

FileListView::GridMetrics FileListView::ComputeGridMetrics(const D2D1_RECT_F& bounds) const noexcept {
    GridMetrics gm{};
    switch (displayMode_) {
        case FileDisplayMode::ExtraLargeIcons:
            gm.cellWidth = 256.0f;
            gm.cellHeight = 280.0f;
            gm.gapX = 8.0f;
            gm.gapY = 8.0f;
            gm.padX = 12.0f;
            gm.padY = 10.0f;
            break;
        case FileDisplayMode::LargeIcons:
            gm.cellWidth = 112.0f;
            gm.cellHeight = 136.0f;
            gm.gapX = 8.0f;
            gm.gapY = 8.0f;
            gm.padX = 12.0f;
            gm.padY = 10.0f;
            break;
        case FileDisplayMode::MediumIcons:
            gm.cellWidth = 84.0f;
            gm.cellHeight = 108.0f;
            gm.gapX = 6.0f;
            gm.gapY = 6.0f;
            gm.padX = 10.0f;
            gm.padY = 10.0f;
            break;
        case FileDisplayMode::SmallIcons:
            gm.cellWidth = 220.0f;
            gm.cellHeight = 28.0f;
            gm.gapX = 6.0f;
            gm.gapY = 2.0f;
            gm.padX = 8.0f;
            gm.padY = 6.0f;
            break;
        case FileDisplayMode::Tiles:
            gm.cellWidth = 250.0f;
            gm.cellHeight = 62.0f;
            gm.gapX = 8.0f;
            gm.gapY = 6.0f;
            gm.padX = 10.0f;
            gm.padY = 8.0f;
            break;
        case FileDisplayMode::List:
            gm.cellWidth = 240.0f;
            gm.cellHeight = 28.0f;
            gm.gapX = 8.0f;
            gm.gapY = 2.0f;
            gm.padX = 8.0f;
            gm.padY = 6.0f;
            break;
        case FileDisplayMode::Details:
        default:
            gm.cellWidth = (std::max)(1.0f, RectWidth(bounds) - kScrollbarTrackWidth);
            gm.cellHeight = DetailsRowHeight();
            gm.gapX = 0.0f;
            gm.gapY = 0.0f;
            gm.padX = 0.0f;
            gm.padY = 4.0f;
            break;
    }

    const float usableW = (std::max)(1.0f, RectWidth(bounds) - kScrollbarTrackWidth - gm.padX * 2.0f);
    if (displayMode_ == FileDisplayMode::Details) {
        gm.columns = 1;
    } else {
        const float strideX = gm.cellWidth + gm.gapX;
        const int cols = static_cast<int>(std::floor((usableW + gm.gapX) / strideX));
        gm.columns = (std::max)(1, cols);
    }

    const int count = static_cast<int>(items_.size());
    gm.totalRows = (count > 0) ? ((count + gm.columns - 1) / gm.columns) : 0;
    if (gm.totalRows == 0) {
        gm.contentHeight = 0.0f;
    } else {
        gm.contentHeight = gm.padY * 2.0f +
            static_cast<float>(gm.totalRows) * gm.cellHeight +
            static_cast<float>(gm.totalRows - 1) * gm.gapY;
    }
    return gm;
}

float FileListView::ComputeContentHeight(const D2D1_RECT_F& bounds) const noexcept {
    return ComputeGridMetrics(bounds).contentHeight;
}

float FileListView::ComputeMaxScrollY(const D2D1_RECT_F& bounds) const noexcept {
    const float viewportH = (std::max)(0.0f, bounds.bottom - ListTop(bounds));
    const float contentH = ComputeContentHeight(bounds);
    return (contentH > viewportH) ? (contentH - viewportH) : 0.0f;
}

void FileListView::ClampScrollY(const D2D1_RECT_F& bounds) noexcept {
    const float maxScroll = ComputeMaxScrollY(bounds);
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScroll);
}

void FileListView::SetScrollY(float y) {
    scrollY_ = y;
    ClampScrollY(lastBounds_);
    if (IsRenaming()) {
        UpdateInlineRenameBounds(lastBounds_, lastDpiScale_);
    }
}

void FileListView::EnsureIndexVisible(int index) {
    if (index < 0 || static_cast<size_t>(index) >= items_.size()) {
        return;
    }
    const float listTop = ListTop(lastBounds_);
    const float viewportH = lastBounds_.bottom - listTop;
    if (viewportH <= 0.0f) {
        return;
    }
    const GridMetrics gm = ComputeGridMetrics(lastBounds_);
    const int row = index / gm.columns;
    const float strideY = gm.cellHeight + gm.gapY;
    const float itemTopContent = gm.padY + static_cast<float>(row) * strideY;
    const float itemBottomContent = itemTopContent + gm.cellHeight;

    if (itemTopContent < scrollY_) {
        scrollY_ = itemTopContent;
    } else if (itemBottomContent > scrollY_ + viewportH) {
        scrollY_ = itemBottomContent - viewportH;
    }
    ClampScrollY(lastBounds_);
    if (IsRenaming()) {
        UpdateInlineRenameBounds(lastBounds_, lastDpiScale_);
    }
}

FileListView::ColumnLayout FileListView::ComputeDetailsColumns(const D2D1_RECT_F& bounds) const noexcept {
    ColumnLayout layout{};
    layout.visibleCount = searchMode_ ? 5 : 4;
    const float contentLeft = bounds.left + kRowHorizontalInset;
    const float availWidth = (std::max)(
        240.0f,
        RectWidth(bounds) - kRowHorizontalInset * 2.0f - kScrollbarTrackWidth);

    layout.checkboxLeft = contentLeft;
    layout.checkboxRight = contentLeft + kCheckboxColWidth;

    std::array<float, 5> widths = colWidths_;
    if (!userResizedColumns_) {
        const float dataAvail = (std::max)(200.0f, availWidth - kCheckboxColWidth);
        if (searchMode_) {
            const float fixedSum = widths[1] + widths[2] + widths[3];
            const float flex = (std::max)(260.0f, dataAvail - fixedSum);
            widths[0] = (std::max)(kColMinWidths[0], flex * 0.56f);
            widths[4] = (std::max)(kColMinWidths[4], flex - widths[0]);
        } else {
            const float fixedSum = widths[1] + widths[2] + widths[3];
            widths[0] = (std::max)(kColMinWidths[0], dataAvail - fixedSum);
        }
    }

    float x = layout.checkboxRight;
    for (int i = 0; i < layout.visibleCount; ++i) {
        layout.left[static_cast<size_t>(i)] = x;
        x += widths[static_cast<size_t>(i)];
        layout.right[static_cast<size_t>(i)] = x;
    }
    return layout;
}

FileListView::ScrollbarGeometry FileListView::ComputeScrollbar(const D2D1_RECT_F& bounds) const noexcept {
    ScrollbarGeometry sb{};
    const float listTop = ListTop(bounds);
    const float viewportH = bounds.bottom - listTop;
    const float contentH = ComputeContentHeight(bounds);
    if (viewportH <= 4.0f || contentH <= viewportH + 0.5f) {
        sb.visible = false;
        return sb;
    }

    sb.visible = true;
    sb.maxScrollY = contentH - viewportH;
    sb.track = D2D1::RectF(bounds.right - kScrollbarTrackWidth, listTop, bounds.right, bounds.bottom);

    const float trackMarginY = 3.0f;
    const float trackTop = sb.track.top + trackMarginY;
    const float trackBottom = (std::max)(trackTop + 1.0f, sb.track.bottom - trackMarginY);
    const float trackH = trackBottom - trackTop;

    const double ratio = static_cast<double>(viewportH) / static_cast<double>(contentH);
    const float thumbH = std::clamp(static_cast<float>(static_cast<double>(trackH) * ratio),
                                    (std::min)(kScrollbarMinThumb, trackH), trackH);
    const float usableTrackH = (std::max)(0.0f, trackH - thumbH);
    const double scrollFrac = (sb.maxScrollY > 0.0f)
        ? std::clamp(static_cast<double>(scrollY_) / static_cast<double>(sb.maxScrollY), 0.0, 1.0)
        : 0.0;
    const float thumbTop = trackTop + static_cast<float>(scrollFrac * static_cast<double>(usableTrackH));

    const bool expanded = hoveredScrollbar_ || scrollbarDragging_;
    const float thumbW = expanded ? 8.0f : 4.0f;
    const float rightPad = 3.0f;
    sb.thumb = D2D1::RectF(
        sb.track.right - rightPad - thumbW,
        thumbTop,
        sb.track.right - rightPad,
        thumbTop + thumbH);
    return sb;
}

D2D1_RECT_F FileListView::GetItemRect(int index, const D2D1_RECT_F& bounds) const {
    if (index < 0 || static_cast<size_t>(index) >= items_.size()) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float listTop = ListTop(bounds);
    const GridMetrics gm = ComputeGridMetrics(bounds);
    const int row = index / gm.columns;
    const int col = index % gm.columns;
    const float strideY = gm.cellHeight + gm.gapY;
    const float yTop = listTop + gm.padY + static_cast<float>(row) * strideY - scrollY_;

    if (displayMode_ == FileDisplayMode::Details) {
        const float left = bounds.left + kRowHorizontalInset;
        const float right = (std::max)(left, bounds.right - kScrollbarTrackWidth - kRowHorizontalInset);
        return D2D1::RectF(left, yTop + kRowVerticalInset, right, yTop + gm.cellHeight - kRowVerticalInset);
    }

    const float strideX = gm.cellWidth + gm.gapX;
    const float xLeft = bounds.left + gm.padX + static_cast<float>(col) * strideX;
    return D2D1::RectF(xLeft, yTop, xLeft + gm.cellWidth, yTop + gm.cellHeight);
}

D2D1_RECT_F FileListView::ComputeCheckboxRect(
    int /*index*/, const D2D1_RECT_F& itemRect, const ColumnLayout& cols) const noexcept {
    if (displayMode_ == FileDisplayMode::Details) {
        const float cx = (cols.checkboxLeft + cols.checkboxRight) * 0.5f;
        const float cy = (itemRect.top + itemRect.bottom) * 0.5f;
        const float half = kCheckboxSize * 0.5f;
        return D2D1::RectF(cx - half, cy - half, cx + half, cy + half);
    }
    if (displayMode_ == FileDisplayMode::ExtraLargeIcons ||
        displayMode_ == FileDisplayMode::LargeIcons ||
        displayMode_ == FileDisplayMode::MediumIcons) {
        return D2D1::RectF(itemRect.left + 6.0f, itemRect.top + 6.0f,
                           itemRect.left + 6.0f + kCheckboxSize, itemRect.top + 6.0f + kCheckboxSize);
    }
    return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
}

int FileListView::HitTestItem(float x, float y, const D2D1_RECT_F& bounds) const {
    const float listTop = ListTop(bounds);
    if (items_.empty() || y < listTop || y >= bounds.bottom || x < bounds.left || x >= bounds.right) {
        return -1;
    }
    const ScrollbarGeometry sb = ComputeScrollbar(bounds);
    if (sb.visible && x >= sb.track.left) {
        return -1;
    }

    const GridMetrics gm = ComputeGridMetrics(bounds);
    const float contentY = (y - listTop) + scrollY_ - gm.padY;
    if (contentY < 0.0f) {
        return -1;
    }
    const float strideY = gm.cellHeight + gm.gapY;
    const int row = static_cast<int>(std::floor(contentY / strideY));
    if (row < 0 || row >= gm.totalRows) {
        return -1;
    }
    const float inRowY = contentY - static_cast<float>(row) * strideY;
    if (inRowY > gm.cellHeight) {
        return -1;
    }

    if (displayMode_ == FileDisplayMode::Details) {
        const float pillLeft = bounds.left + kRowHorizontalInset;
        const float pillRight = bounds.right - kScrollbarTrackWidth - kRowHorizontalInset;
        if (x < pillLeft || x >= pillRight) {
            return -1;
        }
        return (row < static_cast<int>(items_.size())) ? row : -1;
    }

    const float relX = x - (bounds.left + gm.padX);
    if (relX < 0.0f) {
        return -1;
    }
    const float strideX = gm.cellWidth + gm.gapX;
    const int col = static_cast<int>(std::floor(relX / strideX));
    if (col < 0 || col >= gm.columns) {
        return -1;
    }
    const float inCellX = relX - static_cast<float>(col) * strideX;
    if (inCellX > gm.cellWidth) {
        return -1;
    }
    const int idx = row * gm.columns + col;
    return (idx >= 0 && idx < static_cast<int>(items_.size())) ? idx : -1;
}

int FileListView::HitTestDropFolder(float x, float y, const D2D1_RECT_F& bounds) const {
    const int idx = HitTestItem(x, y, bounds);
    if (idx >= 0 && static_cast<size_t>(idx) < items_.size() &&
        items_[static_cast<size_t>(idx)].isDirectory) {
        return idx;
    }
    return -1;
}

D2D1_RECT_F FileListView::ComputeHeaderCheckboxRect(
    const D2D1_RECT_F& bounds, const ColumnLayout& cols) const noexcept {
    if (displayMode_ != FileDisplayMode::Details) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float cx = (cols.checkboxLeft + cols.checkboxRight) * 0.5f;
    const float cy = bounds.top + UiMetrics::kExplorerHeaderHeight * 0.5f;
    const float half = kCheckboxSize * 0.5f;
    return D2D1::RectF(cx - half, cy - half, cx + half, cy + half);
}

int FileListView::HitTestDetailsHeader(
    float x, float y, const D2D1_RECT_F& bounds, int* outDividerCol) const noexcept {
    if (outDividerCol != nullptr) {
        *outDividerCol = -1;
    }
    if (displayMode_ != FileDisplayMode::Details) {
        return -1;
    }
    const float headerBottom = bounds.top + UiMetrics::kExplorerHeaderHeight;
    if (y < bounds.top || y >= headerBottom || x < bounds.left || x >= bounds.right) {
        return -1;
    }
    const ColumnLayout cols = ComputeDetailsColumns(bounds);
    for (int i = 0; i < cols.visibleCount; ++i) {
        const float edgeX = cols.right[static_cast<size_t>(i)];
        if (std::fabs(x - edgeX) <= kDividerHitHalfWidth) {
            if (outDividerCol != nullptr) {
                *outDividerCol = i;
            }
            return i;
        }
    }
    for (int i = 0; i < cols.visibleCount; ++i) {
        if (x >= cols.left[static_cast<size_t>(i)] && x < cols.right[static_cast<size_t>(i)]) {
            return i;
        }
    }
    return -1;
}

float FileListView::MeasureDetailsNameEnd(int index, const ColumnLayout& cols) const {
    if (index < 0 || static_cast<size_t>(index) >= items_.size()) {
        return cols.left[0];
    }
    const float iconSize = compactMode_ ? 16.0f : 18.0f;
    const float iconLeft = cols.left[0] + 4.0f;
    const float textLeft = iconLeft + iconSize + 8.0f;
    const float maxRight = (std::max)(textLeft + 24.0f, cols.right[0] - 6.0f);
    const std::wstring& name = items_[static_cast<size_t>(index)].name;

    if (dwriteFactory_ && bodyLeftFormat_) {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(dwriteFactory_->CreateTextLayout(
                name.c_str(), static_cast<UINT32>(name.size()),
                bodyLeftFormat_.Get(), maxRight - textLeft, 32.0f, &layout)) && layout) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                const float measuredEnd = textLeft + tm.widthIncludingTrailingWhitespace + 12.0f;
                return std::clamp(measuredEnd, textLeft + 24.0f, maxRight);
            }
        }
    }
    const float estEnd = textLeft + static_cast<float>(name.size()) * 7.6f + 16.0f;
    return std::clamp(estEnd, textLeft + 24.0f, maxRight);
}

void FileListView::AutoFitDetailsColumn(int colIndex, const D2D1_RECT_F& bounds) {
    if (colIndex < 0 || colIndex >= 5) {
        return;
    }
    const ColumnLayout current = ComputeDetailsColumns(bounds);
    if (!userResizedColumns_) {
        for (int i = 0; i < current.visibleCount; ++i) {
            colWidths_[static_cast<size_t>(i)] =
                current.right[static_cast<size_t>(i)] - current.left[static_cast<size_t>(i)];
        }
        userResizedColumns_ = true;
    }

    const float listTop = ListTop(bounds);
    const float viewportH = (std::max)(1.0f, bounds.bottom - listTop);
    const float rowH = DetailsRowHeight();
    const int count = static_cast<int>(items_.size());
    const int firstRow = (std::max)(0, static_cast<int>(std::floor(scrollY_ / rowH)));
    const int lastRow = (std::min)(count - 1, static_cast<int>(std::ceil((scrollY_ + viewportH) / rowH)) + 20);

    float maxTextWidth = 0.0f;
    auto measureStr = [&](const std::wstring& s) -> float {
        if (s.empty()) {
            return 0.0f;
        }
        if (dwriteFactory_ && bodyLeftFormat_) {
            Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(dwriteFactory_->CreateTextLayout(
                    s.c_str(), static_cast<UINT32>(s.size()),
                    bodyLeftFormat_.Get(), 2000.0f, 32.0f, &layout)) && layout) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    return tm.widthIncludingTrailingWhitespace;
                }
            }
        }
        return static_cast<float>(s.size()) * 7.8f;
    };

    maxTextWidth = (std::max)(maxTextWidth, measureStr(HeaderLabelForDetailsCol(colIndex)) + 26.0f);
    for (int i = firstRow; i <= lastRow; ++i) {
        const ExplorerFileItem& item = items_[static_cast<size_t>(i)];
        std::wstring cellText;
        switch (colIndex) {
            case 0: cellText = item.name; break;
            case 1: {
                wchar_t buf[32]{};
                if (FormatModifiedTime(item.modifiedTime, buf, 32)) {
                    cellText = buf;
                }
                break;
            }
            case 2: cellText = FallbackTypeLabel(item); break;
            case 3:
                if (item.isDirectory) {
                    if (item.folderSizeKnown) {
                        cellText = FormatSize(item.folderSizeBytes);
                    }
                } else {
                    cellText = FormatSize(item.sizeBytes);
                }
                break;
            case 4: cellText = item.parentPath; break;
            default: break;
        }
        maxTextWidth = (std::max)(maxTextWidth, measureStr(cellText));
    }

    const size_t colIdx = static_cast<size_t>(colIndex);
    if (colIdx >= colWidths_.size()) {
        return;
    }
    const float extraPadding = (colIdx == 0) ? 54.0f : 24.0f;
    colWidths_[colIdx] = std::clamp(
        maxTextWidth + extraPadding,
        kColMinWidths[colIdx],
        640.0f);
}

D2D1_RECT_F FileListView::ComputeEmptyActionRect(const D2D1_RECT_F& bounds) const noexcept {
    const bool hasAction = !loading_ &&
        ((searchMode_ && !searchScopeEverywhere_) || !customEmptyActionLabel_.empty());
    if (!hasAction) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float listTop = ListTop(bounds);
    const float cx = (bounds.left + bounds.right) * 0.5f;
    const float cy = listTop + (bounds.bottom - listTop) * 0.44f;
    const float btnW = 168.0f;
    const float btnH = 34.0f;
    return D2D1::RectF(cx - btnW * 0.5f, cy + 46.0f, cx + btnW * 0.5f, cy + 46.0f + btnH);
}

D2D1_RECT_F FileListView::ComputeInlineRenameRect(int index, const D2D1_RECT_F& bounds) const {
    const D2D1_RECT_F itemRect = GetItemRect(index, bounds);
    if (displayMode_ == FileDisplayMode::Details) {
        const ColumnLayout cols = ComputeDetailsColumns(bounds);
        const float iconSize = compactMode_ ? 16.0f : 18.0f;
        const float left = cols.left[0] + 4.0f + iconSize + 6.0f;
        const float right = (std::max)(left + 80.0f, cols.right[0] - 6.0f);
        return D2D1::RectF(left, itemRect.top + 2.0f, right, itemRect.bottom - 2.0f);
    }
    if (displayMode_ == FileDisplayMode::SmallIcons || displayMode_ == FileDisplayMode::List) {
        return D2D1::RectF(itemRect.left + 26.0f, itemRect.top + 2.0f, itemRect.right - 4.0f, itemRect.bottom - 2.0f);
    }
    if (displayMode_ == FileDisplayMode::Tiles) {
        return D2D1::RectF(itemRect.left + 58.0f, itemRect.top + 6.0f, itemRect.right - 8.0f, itemRect.top + 28.0f);
    }
    // MediumIcons / LargeIcons / ExtraLargeIcons: label sits in bottom ~40 DIP of cell.
    return D2D1::RectF(itemRect.left + 4.0f, itemRect.bottom - 38.0f, itemRect.right - 4.0f, itemRect.bottom - 6.0f);
}

// ============================================================================
// DirectWrite Format Caching
// ============================================================================

void FileListView::EnsureTextFormats(IDWriteFactory* dwriteFactory) {
    if (dwriteFactory == nullptr) {
        return;
    }
    if (dwriteFactory_.Get() == dwriteFactory && bodyLeftFormat_ && bodyRightFormat_ &&
        iconLabelWrapFormat_ && emptyGlyphFormat_) {
        return;
    }
    dwriteFactory_ = dwriteFactory;
    const wchar_t* family = ResolveUiTextFontFamily(dwriteFactory);
    const wchar_t* iconFamily = ResolveUiIconFontFamily(dwriteFactory);

    auto makeFormat = [&](const wchar_t* fontName, const wchar_t* fallbackName,
                          float sizeDip, DWRITE_FONT_WEIGHT weight,
                          DWRITE_TEXT_ALIGNMENT hAlign, DWRITE_PARAGRAPH_ALIGNMENT vAlign,
                          DWRITE_WORD_WRAPPING wrap, bool withEllipsis,
                          Microsoft::WRL::ComPtr<IDWriteTextFormat>* out) {
        Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt;
        HRESULT hr = dwriteFactory->CreateTextFormat(
            fontName, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            sizeDip, L"", &fmt);
        if (FAILED(hr)) {
            fmt.Reset();
            hr = dwriteFactory->CreateTextFormat(
                fallbackName, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                sizeDip, L"", &fmt);
        }
        if (SUCCEEDED(hr) && fmt) {
            fmt->SetTextAlignment(hAlign);
            fmt->SetParagraphAlignment(vAlign);
            fmt->SetWordWrapping(wrap);
            if (withEllipsis) {
                Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
                if (SUCCEEDED(dwriteFactory->CreateEllipsisTrimmingSign(fmt.Get(), &ellipsis)) && ellipsis) {
                    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                    fmt->SetTrimming(&trimming, ellipsis.Get());
                }
            }
            *out = std::move(fmt);
        }
    };

    makeFormat(family, L"Segoe UI", UiMetrics::kFontSizeBody, DWRITE_FONT_WEIGHT_REGULAR,
               DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
               DWRITE_WORD_WRAPPING_NO_WRAP, true, &bodyLeftFormat_);
    makeFormat(family, L"Segoe UI", UiMetrics::kFontSizeBody, DWRITE_FONT_WEIGHT_REGULAR,
               DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
               DWRITE_WORD_WRAPPING_NO_WRAP, true, &bodyRightFormat_);
    makeFormat(family, L"Segoe UI", UiMetrics::kFontSizeCaption, DWRITE_FONT_WEIGHT_REGULAR,
               DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
               DWRITE_WORD_WRAPPING_NO_WRAP, true, &captionRightFormat_);
    makeFormat(family, L"Segoe UI", UiMetrics::kFontSizeCaption, DWRITE_FONT_WEIGHT_REGULAR,
               DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
               DWRITE_WORD_WRAPPING_EMERGENCY_BREAK, true, &iconLabelWrapFormat_);
    makeFormat(iconFamily, L"Segoe MDL2 Assets", 48.0f, DWRITE_FONT_WEIGHT_REGULAR,
               DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
               DWRITE_WORD_WRAPPING_NO_WRAP, false, &emptyGlyphFormat_);
    makeFormat(family, L"Segoe UI", UiMetrics::kFontSizeSubtitle, DWRITE_FONT_WEIGHT_SEMI_BOLD,
               DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
               DWRITE_WORD_WRAPPING_NO_WRAP, true, &emptyTitleFormat_);
    makeFormat(family, L"Segoe UI", UiMetrics::kFontSizeBody, DWRITE_FONT_WEIGHT_REGULAR,
               DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
               DWRITE_WORD_WRAPPING_NO_WRAP, true, &emptyBodyFormat_);
}

void FileListView::OnDeviceLost() noexcept {
    // All brushes are sourced via renderer.SolidBrush() and DirectWrite formats
    // are device-independent, so nothing device-bound is held here.
}

// ============================================================================
// Rendering
// ============================================================================

void FileListView::Render(Renderer& renderer,
                          ID2D1DeviceContext* ctx,
                          const D2D1_RECT_F& bounds,
                          const UiTheme& theme,
                          IconCache* iconCache,
                          ThumbnailCache* thumbnailCache,
                          bool darkTheme) {
    if (ctx == nullptr || RectWidth(bounds) <= 0.0f || RectHeight(bounds) <= 0.0f) {
        return;
    }

    lastBounds_ = bounds;
    lastDpiScale_ = renderer.DpiScale();
    lastDarkTheme_ = darkTheme;
    EnsureTextFormats(renderer.DWriteFactory());
    ClampScrollY(bounds);

    ctx->PushAxisAlignedClip(bounds, D2D1_ANTIALIAS_MODE_ALIASED);

    // Content surface backdrop
    const D2D1_COLOR_F surfaceBg = renderer.MicaActive() ? theme.contentLayer : theme.contentLayerOpaque;
    ctx->FillRectangle(bounds, renderer.SolidBrush(surfaceBg));

    const ColumnLayout detailsCols = ComputeDetailsColumns(bounds);
    if (displayMode_ == FileDisplayMode::Details) {
        RenderDetailsHeader(renderer, ctx, bounds, detailsCols, theme);
    }

    const float listTop = ListTop(bounds);
    const D2D1_RECT_F listClip = D2D1::RectF(bounds.left, listTop, bounds.right, bounds.bottom);
    ctx->PushAxisAlignedClip(listClip, D2D1_ANTIALIAS_MODE_ALIASED);

    if (items_.empty()) {
        RenderEmptyState(renderer, ctx, bounds, theme);
    } else if (displayMode_ == FileDisplayMode::Details) {
        RenderDetailsRows(renderer, ctx, bounds, detailsCols, theme, iconCache, darkTheme);
    } else {
        RenderGridItems(renderer, ctx, bounds, theme, iconCache, thumbnailCache, darkTheme);
    }

    if (marqueeActive_) {
        RenderMarquee(renderer, ctx, bounds, theme);
    }

    const ScrollbarGeometry sb = ComputeScrollbar(bounds);
    if (sb.visible) {
        RenderScrollbar(renderer, ctx, sb, theme, darkTheme);
    }

    if (HasActiveTypeAhead()) {
        RenderTypeAheadPill(renderer, ctx, bounds, theme);
    }

    ctx->PopAxisAlignedClip(); // listClip
    ctx->PopAxisAlignedClip(); // bounds
}

void FileListView::RenderDetailsHeader(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const D2D1_RECT_F& bounds, const ColumnLayout& cols, const UiTheme& theme) {
    const D2D1_RECT_F headerRect = D2D1::RectF(
        bounds.left, bounds.top, bounds.right, bounds.top + UiMetrics::kExplorerHeaderHeight);

    // Subtle bottom hairline separator under sticky header.
    ctx->DrawLine(
        D2D1::Point2F(headerRect.left, headerRect.bottom - 0.5f),
        D2D1::Point2F(headerRect.right, headerRect.bottom - 0.5f),
        renderer.SolidBrush(theme.dividerSubtle),
        1.0f);

    // Header select-all checkbox (shown when checkboxes enabled, items selected, or hovered).
    if (!items_.empty() && (showCheckboxes_ || !selected_.empty() || hoveredHeaderCheckbox_)) {
        const D2D1_RECT_F hdrCb = ComputeHeaderCheckboxRect(bounds, cols);
        const bool allSelected = !items_.empty() && (selected_.size() == items_.size());
        RenderCheckbox(renderer, ctx, hdrCb, allSelected, hoveredHeaderCheckbox_, theme);
    }

    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon10Fmt = renderer.GetTextFormat(TextStyle::Icon10);
    const float headerClipRight = bounds.right - kScrollbarTrackWidth;

    for (int i = 0; i < cols.visibleCount; ++i) {
        const float left = cols.left[static_cast<size_t>(i)];
        const float right = (std::min)(cols.right[static_cast<size_t>(i)], headerClipRight);
        if (left >= headerClipRight) {
            break;
        }
        if (right <= left + 2.0f) {
            continue;
        }
        const D2D1_RECT_F cellRect = D2D1::RectF(left, headerRect.top + 2.0f, right - 1.0f, headerRect.bottom - 2.0f);

        if (i == hoveredHeaderCol_ && hoveredDividerCol_ < 0 && resizingColumn_ < 0) {
            UiFillRoundedRect(ctx, cellRect, renderer.SolidBrush(theme.hoverOverlay), 4.0f);
        }

        const ExplorerSortField colField = SortFieldForDetailsCol(i);
        const bool isSorted = (sortField_ == colField);
        const wchar_t* label = HeaderLabelForDetailsCol(i);
        const bool rightAligned = (i == static_cast<int>(DetailsCol::Size));

        const D2D1_COLOR_F labelColor = isSorted ? theme.text : theme.textSecondary;
        if (rightAligned && captionRightFormat_) {
            const float textRight = isSorted ? (right - 24.0f) : (right - 10.0f);
            const D2D1_RECT_F textRect = D2D1::RectF(left + 6.0f, headerRect.top, textRight, headerRect.bottom);
            ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)),
                           captionRightFormat_.Get(), textRect, renderer.SolidBrush(labelColor),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (isSorted && icon10Fmt != nullptr) {
                const wchar_t arrow[2] = {sortAscending_ ? L'\uE70E' : L'\uE70D', L'\0'};
                const D2D1_RECT_F arrowRect = D2D1::RectF(right - 22.0f, headerRect.top, right - 6.0f, headerRect.bottom);
                ctx->DrawTextW(arrow, 1, icon10Fmt, arrowRect, renderer.SolidBrush(theme.accent));
            }
        } else if (captionFmt != nullptr) {
            const float textRight = isSorted ? (right - 24.0f) : (right - 8.0f);
            const D2D1_RECT_F textRect = D2D1::RectF(left + 8.0f, headerRect.top, (std::max)(left + 8.0f, textRight), headerRect.bottom);
            ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)),
                           captionFmt, textRect, renderer.SolidBrush(labelColor),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (isSorted && icon10Fmt != nullptr) {
                const wchar_t arrow[2] = {sortAscending_ ? L'\uE70E' : L'\uE70D', L'\0'};
                const D2D1_RECT_F arrowRect = D2D1::RectF(right - 22.0f, headerRect.top, right - 6.0f, headerRect.bottom);
                ctx->DrawTextW(arrow, 1, icon10Fmt, arrowRect, renderer.SolidBrush(theme.accent));
            }
        }

        // Column divider hairline.
        const bool divActive = (i == hoveredDividerCol_ || i == resizingColumn_);
        const D2D1_COLOR_F divColor = divActive ? theme.accent : theme.dividerSubtle;
        ctx->DrawLine(
            D2D1::Point2F(right - 0.5f, headerRect.top + 6.0f),
            D2D1::Point2F(right - 0.5f, headerRect.bottom - 6.0f),
            renderer.SolidBrush(divColor),
            divActive ? 2.0f : 1.0f);
    }
}

void FileListView::RenderDetailsRows(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const D2D1_RECT_F& bounds, const ColumnLayout& cols,
    const UiTheme& theme, IconCache* iconCache, bool darkTheme) {
    const float listTop = ListTop(bounds);
    const float viewportH = bounds.bottom - listTop;
    const float rowH = DetailsRowHeight();
    const float topPad = 4.0f;
    const int count = static_cast<int>(items_.size());
    const int firstRow = (std::max)(0, static_cast<int>(std::floor((scrollY_ - topPad) / rowH)));
    const int lastRow = (std::min)(count - 1, static_cast<int>(std::ceil((scrollY_ + viewportH - topPad) / rowH)));

    IDWriteTextFormat* bodyFmt = renderer.GetTextFormat(TextStyle::Body);
    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon12Fmt = renderer.GetTextFormat(TextStyle::Icon12);

    const float pillLeft = bounds.left + kRowHorizontalInset;
    const float pillRight = (std::max)(pillLeft, bounds.right - kScrollbarTrackWidth - kRowHorizontalInset);
    const float iconSize = compactMode_ ? 16.0f : 18.0f;

    for (int i = firstRow; i <= lastRow; ++i) {
        const ExplorerFileItem& item = items_[static_cast<size_t>(i)];
        const float yTop = listTop + topPad + static_cast<float>(i) * rowH - scrollY_;
        const D2D1_RECT_F pillRect = D2D1::RectF(
            pillLeft, yTop + kRowVerticalInset, pillRight, yTop + rowH - kRowVerticalInset);

        const bool isSelected = selected_.contains(i);
        const bool isHovered = (i == hoveredIndex_);
        const bool isFocusedRow = (isFocused_ && i == focusedIndex_);
        const bool isDropTarget = (i == dropTargetIndex_);

        // Row background pill
        if (isDropTarget) {
            UiFillRoundedRect(ctx, pillRect, renderer.SolidBrush(WithAlpha(theme.accent, 0.22f)), kRowCornerRadius);
            UiDrawRoundedRect(ctx, pillRect, renderer.SolidBrush(theme.dropTargetStroke), kRowCornerRadius, 1.5f);
        } else if (isSelected) {
            const D2D1_COLOR_F fill = isFocused_ ? theme.selectionFill : theme.selectionSoft;
            UiFillRoundedRect(ctx, pillRect, renderer.SolidBrush(fill), kRowCornerRadius);
            if (isHovered || isFocusedRow) {
                UiDrawRoundedRect(ctx, pillRect, renderer.SolidBrush(theme.selectionStroke), kRowCornerRadius, 1.0f);
            }
        } else if (isHovered) {
            UiFillRoundedRect(ctx, pillRect, renderer.SolidBrush(theme.hoverOverlay), kRowCornerRadius);
        }

        if (isFocusedRow && !isDropTarget) {
            if (!isSelected) {
                UiDrawRoundedRect(ctx, pillRect, renderer.SolidBrush(theme.focusStroke), kRowCornerRadius, 1.0f);
            }
            // Crisp Fluent 2 left accent indicator pill on focused selected row.
            if (isSelected) {
                const D2D1_RECT_F accentBar = D2D1::RectF(
                    pillRect.left + 1.5f, pillRect.top + 6.0f,
                    pillRect.left + 4.5f, pillRect.bottom - 6.0f);
                UiFillRoundedRect(ctx, accentBar, renderer.SolidBrush(theme.accent), 1.5f);
            }
        }

        // Checkbox (visible on hover, when checked, or always when showCheckboxes_ is on)
        if (showCheckboxes_ || isSelected || isHovered) {
            const D2D1_RECT_F cbRect = ComputeCheckboxRect(i, pillRect, cols);
            RenderCheckbox(renderer, ctx, cbRect, isSelected, isHovered && hoveredCheckbox_, theme);
        }

        const float alphaMult = item.isHidden ? 0.56f : 1.0f;

        // Col 0: Icon + Filename (+ subtle Cloud badge)
        const float iconLeft = cols.left[0] + 4.0f;
        const float iconTop = (pillRect.top + pillRect.bottom - iconSize) * 0.5f;
        const D2D1_RECT_F iconRect = D2D1::RectF(iconLeft, iconTop, iconLeft + iconSize, iconTop + iconSize);
        RenderItemVisual(renderer, ctx, item, iconRect, 0, false, theme, iconCache, nullptr);

        const bool showCloud = IsCloudOnlineOnly(item);
        const float cloudSpace = showCloud ? 20.0f : 0.0f;
        const float nameLeft = iconRect.right + 8.0f;
        const float nameRight = (std::max)(nameLeft, cols.right[0] - 6.0f - cloudSpace);
        if (!(IsRenaming() && i == renameIndex_) && bodyFmt != nullptr && nameRight > nameLeft) {
            const D2D1_RECT_F nameRect = D2D1::RectF(nameLeft, pillRect.top, nameRight, pillRect.bottom);
            const D2D1_COLOR_F nameColor = MultiplyAlpha(theme.text, alphaMult);
            if (!highlightTerms_.empty()) {
                RenderHighlightedText(renderer, ctx, bodyFmt, item.name, nameRect, nameColor, theme, darkTheme);
            } else {
                ctx->DrawTextW(item.name.c_str(), static_cast<UINT32>(item.name.size()),
                               bodyFmt, nameRect, renderer.SolidBrush(nameColor),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        if (showCloud && icon12Fmt != nullptr && cols.right[0] - 22.0f > nameLeft) {
            const wchar_t cloudGlyph[2] = {L'\uE753', L'\0'};
            const D2D1_RECT_F cloudRect = D2D1::RectF(cols.right[0] - 22.0f, pillRect.top, cols.right[0] - 4.0f, pillRect.bottom);
            ctx->DrawTextW(cloudGlyph, 1, icon12Fmt, cloudRect, renderer.SolidBrush(theme.textTertiary));
        }

        // Col 1: Date modified
        if (cols.left[1] < pillRight && captionFmt != nullptr) {
            wchar_t dateBuf[32]{};
            if (FormatModifiedTime(item.modifiedTime, dateBuf, 32)) {
                const D2D1_RECT_F dateRect = D2D1::RectF(
                    cols.left[1] + 8.0f, pillRect.top,
                    (std::min)(pillRight, cols.right[1] - 8.0f), pillRect.bottom);
                if (dateRect.right > dateRect.left) {
                    ctx->DrawTextW(dateBuf, static_cast<UINT32>(wcslen(dateBuf)),
                                   captionFmt, dateRect,
                                   renderer.SolidBrush(MultiplyAlpha(theme.textSecondary, alphaMult)),
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
        }

        // Col 2: Type
        if (cols.left[2] < pillRight && captionFmt != nullptr) {
            const std::wstring typeStr = FallbackTypeLabel(item);
            const D2D1_RECT_F typeRect = D2D1::RectF(
                cols.left[2] + 8.0f, pillRect.top,
                (std::min)(pillRight, cols.right[2] - 8.0f), pillRect.bottom);
            if (typeRect.right > typeRect.left) {
                ctx->DrawTextW(typeStr.c_str(), static_cast<UINT32>(typeStr.size()),
                               captionFmt, typeRect,
                               renderer.SolidBrush(MultiplyAlpha(theme.textSecondary, alphaMult)),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // Col 3: Size (instant recursive folder size + subtle proportional size bar!)
        if (cols.left[3] < pillRight && captionRightFormat_) {
            const D2D1_RECT_F sizeRect = D2D1::RectF(
                cols.left[3] + 6.0f, pillRect.top,
                (std::min)(pillRight, cols.right[3] - 10.0f), pillRect.bottom);
            if (sizeRect.right > sizeRect.left) {
                if (item.isDirectory) {
                    if (item.folderSizeKnown) {
                        if (showFolderSizeBars_ && maxFolderSizeBytes_ > 0 && item.folderSizeBytes > 0) {
                            const double frac = static_cast<double>(item.folderSizeBytes) /
                                                static_cast<double>(maxFolderSizeBytes_);
                            const float barRatio = std::clamp(static_cast<float>(frac), 0.04f, 1.0f);
                            const float barW = (sizeRect.right - sizeRect.left) * barRatio;
                            const D2D1_RECT_F barRect = D2D1::RectF(
                                sizeRect.right - barW, pillRect.top + 5.0f,
                                sizeRect.right + 2.0f, pillRect.bottom - 5.0f);
                            const D2D1_COLOR_F barColor = WithAlpha(theme.accent, darkTheme ? 0.16f : 0.12f);
                            UiFillRoundedRect(ctx, barRect, renderer.SolidBrush(barColor), 3.0f);
                        }
                        const std::wstring sizeStr = FormatSize(item.folderSizeBytes);
                        ctx->DrawTextW(sizeStr.c_str(), static_cast<UINT32>(sizeStr.size()),
                                       captionRightFormat_.Get(), sizeRect,
                                       renderer.SolidBrush(MultiplyAlpha(theme.textSecondary, alphaMult)),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                } else {
                    const std::wstring sizeStr = FormatSize(item.sizeBytes);
                    ctx->DrawTextW(sizeStr.c_str(), static_cast<UINT32>(sizeStr.size()),
                                   captionRightFormat_.Get(), sizeRect,
                                   renderer.SolidBrush(MultiplyAlpha(theme.textSecondary, alphaMult)),
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
        }

        // Col 4: Location / Path (Search mode)
        if (cols.visibleCount > 4 && cols.left[4] < pillRight && captionFmt != nullptr) {
            const D2D1_RECT_F pathRect = D2D1::RectF(
                cols.left[4] + 8.0f, pillRect.top,
                (std::min)(pillRight, cols.right[4] - 8.0f), pillRect.bottom);
            if (pathRect.right > pathRect.left && !item.parentPath.empty()) {
                ctx->DrawTextW(item.parentPath.c_str(), static_cast<UINT32>(item.parentPath.size()),
                               captionFmt, pathRect,
                               renderer.SolidBrush(MultiplyAlpha(theme.textTertiary, alphaMult)),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
    }
}

void FileListView::RenderGridItems(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const D2D1_RECT_F& bounds, const UiTheme& theme,
    IconCache* iconCache, ThumbnailCache* thumbnailCache, bool darkTheme) {
    const float listTop = ListTop(bounds);
    const float viewportH = bounds.bottom - listTop;
    const GridMetrics gm = ComputeGridMetrics(bounds);
    const float strideX = gm.cellWidth + gm.gapX;
    const float strideY = gm.cellHeight + gm.gapY;
    const int count = static_cast<int>(items_.size());

    const int firstGridRow = (std::max)(0, static_cast<int>(std::floor((scrollY_ - gm.padY) / strideY)));
    const int lastGridRow = (std::min)(
        gm.totalRows - 1,
        static_cast<int>(std::ceil((scrollY_ + viewportH - gm.padY) / strideY)));

    IDWriteTextFormat* bodyFmt = renderer.GetTextFormat(TextStyle::Body);
    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon12Fmt = renderer.GetTextFormat(TextStyle::Icon12);
    const ColumnLayout emptyCols{};

    const bool isLargeCardMode = (displayMode_ == FileDisplayMode::ExtraLargeIcons ||
                                  displayMode_ == FileDisplayMode::LargeIcons ||
                                  displayMode_ == FileDisplayMode::MediumIcons);
    UINT thumbPx = 0;
    if (displayMode_ == FileDisplayMode::ExtraLargeIcons) {
        thumbPx = 256;
    } else if (displayMode_ == FileDisplayMode::LargeIcons) {
        thumbPx = 128;
    } else if (displayMode_ == FileDisplayMode::MediumIcons) {
        thumbPx = 96;
    } else if (displayMode_ == FileDisplayMode::Tiles) {
        thumbPx = 64;
    }

    for (int row = firstGridRow; row <= lastGridRow; ++row) {
        const float yTop = listTop + gm.padY + static_cast<float>(row) * strideY - scrollY_;
        for (int col = 0; col < gm.columns; ++col) {
            const int i = row * gm.columns + col;
            if (i >= count) {
                break;
            }
            const ExplorerFileItem& item = items_[static_cast<size_t>(i)];
            const float xLeft = bounds.left + gm.padX + static_cast<float>(col) * strideX;
            const D2D1_RECT_F cellRect = D2D1::RectF(xLeft, yTop, xLeft + gm.cellWidth, yTop + gm.cellHeight);

            const bool isSelected = selected_.contains(i);
            const bool isHovered = (i == hoveredIndex_);
            const bool isFocusedCell = (isFocused_ && i == focusedIndex_);
            const bool isDropTarget = (i == dropTargetIndex_);
            const float cellRadius = isLargeCardMode ? 8.0f : 4.0f;

            // Cell background & outline
            if (isDropTarget) {
                UiFillRoundedRect(ctx, cellRect, renderer.SolidBrush(WithAlpha(theme.accent, 0.22f)), cellRadius);
                UiDrawRoundedRect(ctx, cellRect, renderer.SolidBrush(theme.dropTargetStroke), cellRadius, 1.5f);
            } else if (isSelected) {
                const D2D1_COLOR_F fill = isFocused_ ? theme.selectionFill : theme.selectionSoft;
                UiFillRoundedRect(ctx, cellRect, renderer.SolidBrush(fill), cellRadius);
                UiDrawRoundedRect(ctx, cellRect, renderer.SolidBrush(theme.selectionStroke), cellRadius, 1.0f);
            } else if (isHovered) {
                UiFillRoundedRect(ctx, cellRect, renderer.SolidBrush(theme.hoverOverlay), cellRadius);
            }

            if (isFocusedCell && !isDropTarget && !isSelected) {
                UiDrawRoundedRect(ctx, cellRect, renderer.SolidBrush(theme.focusStroke), cellRadius, 1.0f);
            }

            const float alphaMult = item.isHidden ? 0.56f : 1.0f;
            const bool showCloud = IsCloudOnlineOnly(item);

            if (isLargeCardMode) {
                const float wellPad = (displayMode_ == FileDisplayMode::MediumIcons) ? 6.0f : 8.0f;
                const float labelH = (displayMode_ == FileDisplayMode::ExtraLargeIcons) ? 44.0f : 38.0f;
                const D2D1_RECT_F wellRect = D2D1::RectF(
                    cellRect.left + wellPad, cellRect.top + wellPad,
                    cellRect.right - wellPad, cellRect.bottom - labelH - 4.0f);
                UiFillRoundedRect(ctx, wellRect, renderer.SolidBrush(theme.cardFill), 8.0f);
                UiDrawRoundedRect(ctx, wellRect, renderer.SolidBrush(theme.cardStroke), 8.0f, 1.0f);

                const D2D1_RECT_F visualRect = D2D1::RectF(
                    wellRect.left + 6.0f, wellRect.top + 6.0f,
                    wellRect.right - 6.0f, wellRect.bottom - 6.0f);
                RenderItemVisual(renderer, ctx, item, visualRect, thumbPx, true, theme, iconCache, thumbnailCache);

                if (showCloud && icon12Fmt != nullptr) {
                    const wchar_t cloudGlyph[2] = {L'\uE753', L'\0'};
                    const D2D1_RECT_F cloudRect = D2D1::RectF(
                        wellRect.right - 20.0f, wellRect.bottom - 18.0f,
                        wellRect.right - 4.0f, wellRect.bottom - 2.0f);
                    ctx->DrawTextW(cloudGlyph, 1, icon12Fmt, cloudRect, renderer.SolidBrush(theme.textTertiary));
                }

                if (showCheckboxes_ || isSelected || isHovered) {
                    const D2D1_RECT_F cbRect = ComputeCheckboxRect(i, cellRect, emptyCols);
                    RenderCheckbox(renderer, ctx, cbRect, isSelected, isHovered && hoveredCheckbox_, theme);
                }

                if (!(IsRenaming() && i == renameIndex_) && iconLabelWrapFormat_) {
                    const D2D1_RECT_F labelRect = D2D1::RectF(
                        cellRect.left + 4.0f, wellRect.bottom + 4.0f,
                        cellRect.right - 4.0f, cellRect.bottom - 4.0f);
                    const D2D1_COLOR_F labelColor = MultiplyAlpha(theme.text, alphaMult);
                    if (!highlightTerms_.empty()) {
                        RenderHighlightedText(renderer, ctx, iconLabelWrapFormat_.Get(),
                                              item.name, labelRect, labelColor, theme, darkTheme);
                    } else {
                        ctx->DrawTextW(item.name.c_str(), static_cast<UINT32>(item.name.size()),
                                       iconLabelWrapFormat_.Get(), labelRect, renderer.SolidBrush(labelColor),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                }
            } else if (displayMode_ == FileDisplayMode::Tiles) {
                const D2D1_RECT_F wellRect = D2D1::RectF(
                    cellRect.left + 8.0f, cellRect.top + 9.0f,
                    cellRect.left + 52.0f, cellRect.top + 53.0f);
                UiFillRoundedRect(ctx, wellRect, renderer.SolidBrush(theme.cardFill), 6.0f);
                const D2D1_RECT_F visualRect = D2D1::RectF(
                    wellRect.left + 4.0f, wellRect.top + 4.0f,
                    wellRect.right - 4.0f, wellRect.bottom - 4.0f);
                RenderItemVisual(renderer, ctx, item, visualRect, thumbPx, true, theme, iconCache, thumbnailCache);

                const float textLeft = wellRect.right + 10.0f;
                const float textRight = cellRect.right - 8.0f;
                if (!(IsRenaming() && i == renameIndex_) && bodyFmt != nullptr) {
                    const D2D1_RECT_F nameRect = D2D1::RectF(textLeft, cellRect.top + 6.0f, textRight, cellRect.top + 25.0f);
                    const D2D1_COLOR_F nameColor = MultiplyAlpha(theme.text, alphaMult);
                    if (!highlightTerms_.empty()) {
                        RenderHighlightedText(renderer, ctx, bodyFmt, item.name, nameRect, nameColor, theme, darkTheme);
                    } else {
                        ctx->DrawTextW(item.name.c_str(), static_cast<UINT32>(item.name.size()),
                                       bodyFmt, nameRect, renderer.SolidBrush(nameColor),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                }
                if (captionFmt != nullptr) {
                    const std::wstring typeStr = FallbackTypeLabel(item);
                    const D2D1_RECT_F typeRect = D2D1::RectF(textLeft, cellRect.top + 25.0f, textRight, cellRect.top + 41.0f);
                    ctx->DrawTextW(typeStr.c_str(), static_cast<UINT32>(typeStr.size()),
                                   captionFmt, typeRect,
                                   renderer.SolidBrush(MultiplyAlpha(theme.textSecondary, alphaMult)),
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);

                    std::wstring metaStr;
                    if (item.isDirectory) {
                        if (item.folderSizeKnown) {
                            metaStr = FormatSize(item.folderSizeBytes);
                        }
                    } else {
                        metaStr = FormatSize(item.sizeBytes);
                    }
                    if (!metaStr.empty()) {
                        const D2D1_RECT_F sizeRect = D2D1::RectF(textLeft, cellRect.top + 41.0f, textRight, cellRect.bottom - 4.0f);
                        ctx->DrawTextW(metaStr.c_str(), static_cast<UINT32>(metaStr.size()),
                                       captionFmt, sizeRect,
                                       renderer.SolidBrush(MultiplyAlpha(theme.textTertiary, alphaMult)),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                }
            } else {
                // SmallIcons & List (compact horizontal icon + single-line name)
                const float iconSize = 16.0f;
                const float iconTop = (cellRect.top + cellRect.bottom - iconSize) * 0.5f;
                const D2D1_RECT_F iconRect = D2D1::RectF(
                    cellRect.left + 6.0f, iconTop, cellRect.left + 6.0f + iconSize, iconTop + iconSize);
                RenderItemVisual(renderer, ctx, item, iconRect, 0, false, theme, iconCache, nullptr);

                const float cloudSpace = showCloud ? 18.0f : 0.0f;
                const float nameLeft = iconRect.right + 6.0f;
                const float nameRight = (std::max)(nameLeft, cellRect.right - 6.0f - cloudSpace);
                if (!(IsRenaming() && i == renameIndex_) && bodyFmt != nullptr && nameRight > nameLeft) {
                    const D2D1_RECT_F nameRect = D2D1::RectF(nameLeft, cellRect.top, nameRight, cellRect.bottom);
                    const D2D1_COLOR_F nameColor = MultiplyAlpha(theme.text, alphaMult);
                    if (!highlightTerms_.empty()) {
                        RenderHighlightedText(renderer, ctx, bodyFmt, item.name, nameRect, nameColor, theme, darkTheme);
                    } else {
                        ctx->DrawTextW(item.name.c_str(), static_cast<UINT32>(item.name.size()),
                                       bodyFmt, nameRect, renderer.SolidBrush(nameColor),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                }
                if (showCloud && icon12Fmt != nullptr) {
                    const wchar_t cloudGlyph[2] = {L'\uE753', L'\0'};
                    const D2D1_RECT_F cloudRect = D2D1::RectF(cellRect.right - 20.0f, cellRect.top, cellRect.right - 4.0f, cellRect.bottom);
                    ctx->DrawTextW(cloudGlyph, 1, icon12Fmt, cloudRect, renderer.SolidBrush(theme.textTertiary));
                }
            }
        }
    }
}

void FileListView::RenderCheckbox(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const D2D1_RECT_F& boxRect, bool checked, bool hovered, const UiTheme& theme) {
    if (checked) {
        UiFillRoundedRect(ctx, boxRect, renderer.SolidBrush(theme.accent), 3.0f);
        if (IDWriteTextFormat* icon10Fmt = renderer.GetTextFormat(TextStyle::Icon10)) {
            const wchar_t checkGlyph[2] = {L'\uE73E', L'\0'};
            ctx->DrawTextW(checkGlyph, 1, icon10Fmt, boxRect, renderer.SolidBrush(theme.textOnAccent));
        }
    } else {
        const D2D1_COLOR_F bg = hovered ? theme.controlHover : theme.controlFill;
        const D2D1_COLOR_F stroke = hovered ? theme.textSecondary : theme.border;
        UiFillRoundedRect(ctx, boxRect, renderer.SolidBrush(bg), 3.0f);
        UiDrawRoundedRect(ctx, boxRect, renderer.SolidBrush(stroke), 3.0f, 1.0f);
    }
}

void FileListView::RenderItemVisual(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const ExplorerFileItem& item, const D2D1_RECT_F& iconRect,
    UINT thumbPx, bool allowThumbnail,
    const UiTheme& theme, IconCache* iconCache, ThumbnailCache* thumbnailCache) {
    const float opacity = item.isHidden ? 0.50f : 1.0f;

    // 1. Try cloud-safe shell thumbnail in large/medium/tile views.
    if (allowThumbnail && thumbPx > 0 && thumbnailCache != nullptr &&
        !item.isDirectory && !IsCloudOnlineOnly(item) &&
        IsThumbnailEligibleExtension(item.extension)) {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> thumbBmp;
        if (thumbnailCache->GetOrPrefetch(ctx, item.fullPath, thumbPx, item.attributes, &thumbBmp) && thumbBmp) {
            const D2D1_SIZE_F bmpSize = thumbBmp->GetSize();
            if (bmpSize.width > 0.0f && bmpSize.height > 0.0f) {
                const float availW = RectWidth(iconRect);
                const float availH = RectHeight(iconRect);
                const float scale = (std::min)(availW / bmpSize.width, availH / bmpSize.height);
                const float drawW = bmpSize.width * scale;
                const float drawH = bmpSize.height * scale;
                const float dx = iconRect.left + (availW - drawW) * 0.5f;
                const float dy = iconRect.top + (availH - drawH) * 0.5f;
                const D2D1_RECT_F destRect = D2D1::RectF(dx, dy, dx + drawW, dy + drawH);
                ctx->DrawBitmap(thumbBmp.Get(), destRect, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                return;
            }
        }
    }

    // 2. Try Shell IconCache (no disk access, always cloud-safe).
    if (iconCache != nullptr) {
        const std::wstring iconKey = item.isDirectory
            ? std::wstring(FolderKey())
            : IconKeyForExtension(item.extension);
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> iconBmp;
        if (iconCache->Get(ctx, iconKey, &iconBmp) && iconBmp) {
            const float availW = RectWidth(iconRect);
            const float availH = RectHeight(iconRect);
            const float maxIcon = allowThumbnail ? 48.0f : (std::min)(availW, availH);
            const float drawSize = (std::min)(maxIcon, (std::min)(availW, availH));
            const float dx = iconRect.left + (availW - drawSize) * 0.5f;
            const float dy = iconRect.top + (availH - drawSize) * 0.5f;
            const D2D1_RECT_F destRect = D2D1::RectF(dx, dy, dx + drawSize, dy + drawSize);
            ctx->DrawBitmap(iconBmp.Get(), destRect, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            return;
        }
        iconCache->Prefetch(iconKey);
    }

    // 3. Segoe Fluent Icons fallback while async icon loads.
    const float minSide = (std::min)(RectWidth(iconRect), RectHeight(iconRect));
    TextStyle glyphStyle = TextStyle::Icon16;
    if (minSide >= 48.0f) {
        glyphStyle = TextStyle::Icon40;
    } else if (minSide >= 28.0f) {
        glyphStyle = TextStyle::Icon24;
    } else if (minSide >= 20.0f) {
        glyphStyle = TextStyle::Icon20;
    }
    if (IDWriteTextFormat* glyphFmt = renderer.GetTextFormat(glyphStyle)) {
        const wchar_t glyph[2] = {item.isDirectory ? L'\uE8B7' : L'\uE8A5', L'\0'};
        const D2D1_COLOR_F glyphColor = MultiplyAlpha(
            item.isDirectory ? theme.folderGlyph : theme.fileGlyph, opacity);
        ctx->DrawTextW(glyph, 1, glyphFmt, iconRect, renderer.SolidBrush(glyphColor));
    }
}

void FileListView::RenderHighlightedText(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    IDWriteTextFormat* format, const std::wstring& text,
    const D2D1_RECT_F& rect, D2D1_COLOR_F textColor,
    const UiTheme& theme, bool darkTheme) {
    if (format == nullptr || text.empty() || RectWidth(rect) <= 0.0f || RectHeight(rect) <= 0.0f) {
        return;
    }
    if (highlightTerms_.empty() || !dwriteFactory_) {
        ctx->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()),
                       format, rect, renderer.SolidBrush(textColor),
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
        return;
    }
    const auto spans = FindHighlightSpans(text, highlightTerms_);
    if (spans.empty()) {
        ctx->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()),
                       format, rect, renderer.SolidBrush(textColor),
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
        return;
    }

    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwriteFactory_->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()),
            format, RectWidth(rect), RectHeight(rect), &layout)) || !layout) {
        ctx->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()),
                       format, rect, renderer.SolidBrush(textColor),
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
        return;
    }

    const D2D1_COLOR_F pillColor = WithAlpha(theme.accent, darkTheme ? 0.30f : 0.22f);
    ID2D1SolidColorBrush* pillBrush = renderer.SolidBrush(pillColor);

    ctx->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_ALIASED);
    for (const auto& span : spans) {
        if (span.second <= span.first) {
            continue;
        }
        const UINT32 len = span.second - span.first;
        DWRITE_HIT_TEST_METRICS stackMetrics[8]{};
        UINT32 actualCount = 0;
        HRESULT hr = layout->HitTestTextRange(
            span.first, len, rect.left, rect.top,
            stackMetrics, 8, &actualCount);
        if (hr == E_NOT_SUFFICIENT_BUFFER && actualCount > 8) {
            std::vector<DWRITE_HIT_TEST_METRICS> dynMetrics(actualCount);
            if (SUCCEEDED(layout->HitTestTextRange(
                    span.first, len, rect.left, rect.top,
                    dynMetrics.data(), actualCount, &actualCount))) {
                for (UINT32 m = 0; m < actualCount; ++m) {
                    const auto& hm = dynMetrics[m];
                    const D2D1_RECT_F hlRect = D2D1::RectF(
                        hm.left - 1.5f, hm.top + 0.5f,
                        hm.left + hm.width + 1.5f, hm.top + hm.height - 0.5f);
                    UiFillRoundedRect(ctx, hlRect, pillBrush, 3.0f);
                }
            }
        } else if (SUCCEEDED(hr)) {
            for (UINT32 m = 0; m < actualCount; ++m) {
                const auto& hm = stackMetrics[m];
                const D2D1_RECT_F hlRect = D2D1::RectF(
                    hm.left - 1.5f, hm.top + 0.5f,
                    hm.left + hm.width + 1.5f, hm.top + hm.height - 0.5f);
                UiFillRoundedRect(ctx, hlRect, pillBrush, 3.0f);
            }
        }
    }

    ctx->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.Get(),
                        renderer.SolidBrush(textColor), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    ctx->PopAxisAlignedClip();
}

void FileListView::RenderMarquee(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const D2D1_RECT_F& bounds, const UiTheme& theme) {
    const float listTop = ListTop(bounds);
    const float y1 = listTop + marqueeStartContentY_ - scrollY_;
    const float y2 = listTop + marqueeCurrentContentY_ - scrollY_;
    const D2D1_RECT_F marqueeRect = D2D1::RectF(
        (std::min)(marqueeStartX_, marqueeCurrentX_),
        (std::min)(y1, y2),
        (std::max)(marqueeStartX_, marqueeCurrentX_),
        (std::max)(y1, y2));
    if (RectWidth(marqueeRect) < 1.0f && RectHeight(marqueeRect) < 1.0f) {
        return;
    }
    ctx->FillRectangle(marqueeRect, renderer.SolidBrush(theme.selectionFill));
    ctx->DrawRectangle(marqueeRect, renderer.SolidBrush(theme.selectionStroke), 1.0f);
}

void FileListView::RenderScrollbar(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const ScrollbarGeometry& sb, const UiTheme& theme, bool darkTheme) {
    const bool expanded = hoveredScrollbar_ || scrollbarDragging_;
    if (expanded) {
        const D2D1_RECT_F trackBg = D2D1::RectF(
            sb.track.left + 1.0f, sb.track.top + 2.0f,
            sb.track.right - 1.0f, sb.track.bottom - 2.0f);
        UiFillRoundedRect(ctx, trackBg,
                          renderer.SolidBrush(WithAlpha(theme.surfaceSubtle, darkTheme ? 0.55f : 0.65f)),
                          6.0f);
    }
    const D2D1_COLOR_F thumbColor = scrollbarDragging_
        ? theme.textSecondary
        : (hoveredScrollbar_ ? WithAlpha(theme.textSecondary, 0.85f)
                             : WithAlpha(theme.textTertiary, 0.55f));
    const float radius = RectWidth(sb.thumb) * 0.5f;
    UiFillRoundedRect(ctx, sb.thumb, renderer.SolidBrush(thumbColor), radius);
}

void FileListView::RenderEmptyState(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const D2D1_RECT_F& bounds, const UiTheme& theme) {
    const float listTop = ListTop(bounds);
    const float cx = (bounds.left + bounds.right) * 0.5f;
    const float cy = listTop + (bounds.bottom - listTop) * 0.44f;

    const wchar_t* glyph = L"\uE8B7";
    std::wstring headline;
    std::wstring actionLabel;

    if (loading_) {
        glyph = L"\uE895";
        headline = L"Loading...";
    } else if (searchMode_) {
        glyph = L"\uE721";
        headline = searchQuery_.empty()
            ? L"No matching items"
            : (L"No matches for \"" + searchQuery_ + L"\"");
        if (!searchScopeEverywhere_) {
            actionLabel = L"Search everywhere";
        }
    } else {
        glyph = L"\uE8B7";
        headline = customEmptyHeadline_.empty() ? L"This folder is empty" : customEmptyHeadline_;
        actionLabel = customEmptyActionLabel_;
    }

    IDWriteTextFormat* glyphFmt = emptyGlyphFormat_
        ? emptyGlyphFormat_.Get()
        : renderer.GetTextFormat(TextStyle::Icon40);
    if (glyphFmt != nullptr) {
        const D2D1_RECT_F glyphRect = D2D1::RectF(cx - 32.0f, cy - 56.0f, cx + 32.0f, cy + 4.0f);
        ctx->DrawTextW(glyph, 1, glyphFmt, glyphRect, renderer.SolidBrush(theme.textTertiary));
    }

    if (emptyTitleFormat_) {
        const D2D1_RECT_F titleRect = D2D1::RectF(bounds.left + 24.0f, cy + 10.0f, bounds.right - 24.0f, cy + 38.0f);
        ctx->DrawTextW(headline.c_str(), static_cast<UINT32>(headline.size()),
                       emptyTitleFormat_.Get(), titleRect, renderer.SolidBrush(theme.textSecondary),
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    if (!actionLabel.empty() && emptyBodyFormat_) {
        const D2D1_RECT_F btnRect = ComputeEmptyActionRect(bounds);
        const D2D1_COLOR_F bg = pressedEmptyAction_
            ? theme.controlPress
            : (hoveredEmptyAction_ ? theme.controlHover : theme.controlFill);
        UiFillRoundedRect(ctx, btnRect, renderer.SolidBrush(bg), 6.0f);
        UiDrawRoundedRect(ctx, btnRect, renderer.SolidBrush(theme.controlStroke), 6.0f, 1.0f);
        ctx->DrawTextW(actionLabel.c_str(), static_cast<UINT32>(actionLabel.size()),
                       emptyBodyFormat_.Get(), btnRect, renderer.SolidBrush(theme.text),
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

void FileListView::RenderTypeAheadPill(
    Renderer& renderer, ID2D1DeviceContext* ctx,
    const D2D1_RECT_F& bounds, const UiTheme& theme) {
    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    if (captionFmt == nullptr || typeAheadBuffer_.empty()) {
        return;
    }
    const std::wstring text = L"Jump: " + typeAheadBuffer_;
    float textW = static_cast<float>(text.size()) * 7.5f;
    if (dwriteFactory_) {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(dwriteFactory_->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()),
                captionFmt, 320.0f, 24.0f, &layout)) && layout) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                textW = tm.widthIncludingTrailingWhitespace;
            }
        }
    }
    const float pillW = std::clamp(textW + 20.0f, 64.0f, 280.0f);
    const float pillH = 26.0f;
    const float rightEdge = bounds.right - kScrollbarTrackWidth - 10.0f;
    const D2D1_RECT_F pillRect = D2D1::RectF(
        rightEdge - pillW, bounds.bottom - pillH - 10.0f,
        rightEdge, bounds.bottom - 10.0f);

    UiFillRoundedRect(ctx, pillRect, renderer.SolidBrush(theme.surfaceElevated), 6.0f);
    UiDrawRoundedRect(ctx, pillRect, renderer.SolidBrush(theme.accent), 6.0f, 1.0f);
    const D2D1_RECT_F textRect = D2D1::RectF(pillRect.left + 10.0f, pillRect.top, pillRect.right - 10.0f, pillRect.bottom);
    ctx->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()),
                   captionFmt, textRect, renderer.SolidBrush(theme.text),
                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// ============================================================================
// Mouse & Pointer Input
// ============================================================================

bool FileListView::OnMouseMove(float x, float y, const D2D1_RECT_F& bounds, WPARAM wParam) {
    lastBounds_ = bounds;

    // 1. Active column divider resize
    if (resizingColumn_ >= 0 && resizingColumn_ < 5) {
        const float delta = x - resizeStartX_;
        const float newW = std::clamp(
            resizeStartWidth_ + delta,
            kColMinWidths[static_cast<size_t>(resizingColumn_)],
            kColMaxWidth);
        if (std::fabs(newW - colWidths_[static_cast<size_t>(resizingColumn_)]) > 0.25f) {
            colWidths_[static_cast<size_t>(resizingColumn_)] = newW;
            if (IsRenaming()) {
                UpdateInlineRenameBounds(bounds, lastDpiScale_);
            }
            return true;
        }
        return false;
    }

    // 2. Active scrollbar thumb drag
    if (scrollbarDragging_) {
        const ScrollbarGeometry sb = ComputeScrollbar(bounds);
        if (sb.visible && sb.maxScrollY > 0.0f) {
            const float trackTop = sb.track.top + 3.0f;
            const float trackBottom = (std::max)(trackTop + 1.0f, sb.track.bottom - 3.0f);
            const float thumbH = RectHeight(sb.thumb);
            const float usableH = (std::max)(1.0f, (trackBottom - trackTop) - thumbH);
            const float newThumbTop = std::clamp(y - scrollbarDragOffsetY_, trackTop, trackTop + usableH);
            const double frac = static_cast<double>(newThumbTop - trackTop) / static_cast<double>(usableH);
            const float newScroll = static_cast<float>(frac * static_cast<double>(sb.maxScrollY));
            if (std::fabs(newScroll - scrollY_) > 0.25f) {
                scrollY_ = newScroll;
                ClampScrollY(bounds);
                if (IsRenaming()) {
                    UpdateInlineRenameBounds(bounds, lastDpiScale_);
                }
                return true;
            }
        }
        return false;
    }

    // 3. Pending OLE item drag check
    if (pendingDrag_) {
        if ((wParam & MK_LBUTTON) == 0 && GetAsyncKeyState(VK_LBUTTON) >= 0) {
            pendingDrag_ = false;
            pendingDragIndex_ = -1;
            deferredCollapseIndex_ = -1;
        } else {
            const float dx = x - dragStartX_;
            const float dy = y - dragStartY_;
            if (dx * dx + dy * dy >= kDragThresholdDip * kDragThresholdDip) {
                pendingDrag_ = false;
                pendingDragIndex_ = -1;
                deferredCollapseIndex_ = -1;
                const auto paths = SelectedPaths();
                if (!paths.empty() && onStartDrag) {
                    onStartDrag(paths);
                }
                return true;
            }
            return false;
        }
    }

    // 4. Pending or active rubber-band marquee
    if (marqueePending_ || marqueeActive_) {
        const float listTop = ListTop(bounds);
        marqueeCurrentX_ = x;
        marqueeCurrentY_ = y;
        marqueeCurrentContentY_ = (y - listTop) + scrollY_;
        if (!marqueeActive_) {
            const float dx = x - dragStartX_;
            const float dy = y - dragStartY_;
            if (dx * dx + dy * dy >= kMarqueeThresholdDip * kMarqueeThresholdDip) {
                marqueeActive_ = true;
                marqueePending_ = false;
                marqueeBaseSelection_ = (marqueeCtrl_ || marqueeShift_) ? selected_ : std::set<int>{};
                lastMarqueeRange_ = {};
            }
        }
        if (marqueeActive_) {
            UpdateMarqueeSelection(bounds);
            return true;
        }
        return false;
    }

    // 5. Passive hover tracking — return true ONLY when visual hover state changed!
    const int prevHoverIdx = hoveredIndex_;
    const bool prevHoverCb = hoveredCheckbox_;
    const bool prevHoverHdrCb = hoveredHeaderCheckbox_;
    const int prevHoverHeader = hoveredHeaderCol_;
    const int prevHoverDiv = hoveredDividerCol_;
    const bool prevHoverSb = hoveredScrollbar_;
    const bool prevHoverEmpty = hoveredEmptyAction_;

    hoveredIndex_ = -1;
    hoveredCheckbox_ = false;
    hoveredHeaderCheckbox_ = false;
    hoveredHeaderCol_ = -1;
    hoveredDividerCol_ = -1;
    hoveredScrollbar_ = false;
    hoveredEmptyAction_ = false;

    const ScrollbarGeometry sb = ComputeScrollbar(bounds);
    if (sb.visible && RectContainsPoint(sb.track, x, y)) {
        hoveredScrollbar_ = true;
    } else if (displayMode_ == FileDisplayMode::Details && y >= bounds.top && y < ListTop(bounds)) {
        const ColumnLayout cols = ComputeDetailsColumns(bounds);
        const D2D1_RECT_F hdrCb = ComputeHeaderCheckboxRect(bounds, cols);
        if (!items_.empty() && RectContainsPoint(hdrCb, x, y)) {
            hoveredHeaderCheckbox_ = true;
        } else {
            int divCol = -1;
            hoveredHeaderCol_ = HitTestDetailsHeader(x, y, bounds, &divCol);
            hoveredDividerCol_ = divCol;
        }
    } else if (items_.empty()) {
        const D2D1_RECT_F actionRect = ComputeEmptyActionRect(bounds);
        hoveredEmptyAction_ = RectContainsPoint(actionRect, x, y);
    } else {
        hoveredIndex_ = HitTestItem(x, y, bounds);
        if (hoveredIndex_ >= 0) {
            const ColumnLayout cols = ComputeDetailsColumns(bounds);
            const D2D1_RECT_F itemRect = GetItemRect(hoveredIndex_, bounds);
            const D2D1_RECT_F cbRect = ComputeCheckboxRect(hoveredIndex_, itemRect, cols);
            hoveredCheckbox_ = RectContainsPoint(cbRect, x, y);
        }
    }

    return hoveredIndex_ != prevHoverIdx ||
           hoveredCheckbox_ != prevHoverCb ||
           hoveredHeaderCheckbox_ != prevHoverHdrCb ||
           hoveredHeaderCol_ != prevHoverHeader ||
           hoveredDividerCol_ != prevHoverDiv ||
           hoveredScrollbar_ != prevHoverSb ||
           hoveredEmptyAction_ != prevHoverEmpty;
}

void FileListView::OnMouseLeave() {
    hoveredIndex_ = -1;
    hoveredCheckbox_ = false;
    hoveredHeaderCheckbox_ = false;
    hoveredHeaderCol_ = -1;
    hoveredDividerCol_ = -1;
    hoveredScrollbar_ = false;
    hoveredEmptyAction_ = false;
    pressedEmptyAction_ = false;
}

bool FileListView::OnLButtonDown(float x, float y, const D2D1_RECT_F& bounds, bool ctrl, bool shift) {
    lastBounds_ = bounds;
    if (IsRenaming()) {
        CommitInlineRename();
    }

    pendingDrag_ = false;
    pendingDragIndex_ = -1;
    deferredCollapseIndex_ = -1;
    marqueePending_ = false;
    marqueeActive_ = false;
    pressedEmptyAction_ = false;

    // 1. Scrollbar interaction
    const ScrollbarGeometry sb = ComputeScrollbar(bounds);
    if (sb.visible && RectContainsPoint(sb.track, x, y)) {
        if (y >= sb.thumb.top && y <= sb.thumb.bottom) {
            scrollbarDragging_ = true;
            scrollbarDragOffsetY_ = y - sb.thumb.top;
            return true;
        }
        const float viewportH = (std::max)(1.0f, bounds.bottom - ListTop(bounds));
        if (y < sb.thumb.top) {
            scrollY_ -= viewportH * 0.85f;
        } else {
            scrollY_ += viewportH * 0.85f;
        }
        ClampScrollY(bounds);
        return true;
    }

    // 2. Details header click (select-all checkbox, column resize, or sort)
    if (displayMode_ == FileDisplayMode::Details && y >= bounds.top && y < ListTop(bounds)) {
        const ColumnLayout current = ComputeDetailsColumns(bounds);
        const D2D1_RECT_F hdrCb = ComputeHeaderCheckboxRect(bounds, current);
        if (!items_.empty() && RectContainsPoint(hdrCb, x, y)) {
            if (selected_.size() == items_.size()) {
                ClearSelection();
            } else {
                SelectAll();
            }
            return true;
        }

        int divCol = -1;
        const int headerCol = HitTestDetailsHeader(x, y, bounds, &divCol);
        if (divCol >= 0) {
            if (!userResizedColumns_) {
                for (int i = 0; i < current.visibleCount; ++i) {
                    colWidths_[static_cast<size_t>(i)] =
                        current.right[static_cast<size_t>(i)] - current.left[static_cast<size_t>(i)];
                }
                userResizedColumns_ = true;
            }
            resizingColumn_ = divCol;
            resizeStartX_ = x;
            resizeStartWidth_ = colWidths_[static_cast<size_t>(divCol)];
            return true;
        }
        if (headerCol >= 0) {
            const ExplorerSortField clickedField = SortFieldForDetailsCol(headerCol);
            if (sortField_ == clickedField) {
                sortAscending_ = !sortAscending_;
            } else {
                sortField_ = clickedField;
                sortAscending_ = (clickedField != ExplorerSortField::DateModified &&
                                  clickedField != ExplorerSortField::Size);
            }
            if (onSortChanged) {
                onSortChanged(sortField_, sortAscending_);
            }
            return true;
        }
        return false;
    }

    // 3. Empty state secondary action button
    if (items_.empty()) {
        const D2D1_RECT_F actionRect = ComputeEmptyActionRect(bounds);
        if (RectContainsPoint(actionRect, x, y)) {
            pressedEmptyAction_ = true;
            return true;
        }
        return false;
    }

    // 4. Item vs. blank-space / gutter / past-filename marquee hit-test
    const float listTop = ListTop(bounds);
    const int idx = HitTestItem(x, y, bounds);
    if (idx < 0) {
        // Genuine blank space or gutter margin -> arm marquee immediately.
        marqueePending_ = true;
        marqueeCtrl_ = ctrl;
        marqueeShift_ = shift;
        marqueeClickedRow_ = -1;
        dragStartX_ = x;
        dragStartY_ = y;
        marqueeStartX_ = x;
        marqueeStartContentY_ = (y - listTop) + scrollY_;
        marqueeCurrentX_ = x;
        marqueeCurrentY_ = y;
        marqueeCurrentContentY_ = marqueeStartContentY_;
        return true;
    }

    const ColumnLayout cols = ComputeDetailsColumns(bounds);
    const D2D1_RECT_F itemRect = GetItemRect(idx, bounds);
    const D2D1_RECT_F cbRect = ComputeCheckboxRect(idx, itemRect, cols);

    // 4a. Direct checkbox click toggles item selection (exact Windows 11 Explorer behavior).
    if (RectContainsPoint(cbRect, x, y)) {
        ApplySelectionClick(selected_, anchorIndex_, focusedIndex_, idx, true, shift);
        NotifySelectionChanged();
        return true;
    }

    // 4b. In Details view, dragging past the filename text starts rubber-band marquee!
    if (displayMode_ == FileDisplayMode::Details) {
        const float nameEnd = MeasureDetailsNameEnd(idx, cols);
        if (x > nameEnd) {
            marqueePending_ = true;
            marqueeCtrl_ = ctrl;
            marqueeShift_ = shift;
            marqueeClickedRow_ = idx;
            dragStartX_ = x;
            dragStartY_ = y;
            marqueeStartX_ = x;
            marqueeStartContentY_ = (y - listTop) + scrollY_;
            marqueeCurrentX_ = x;
            marqueeCurrentY_ = y;
            marqueeCurrentContentY_ = marqueeStartContentY_;
            return true;
        }
    }

    // 4c. Standard Windows Explorer item selection + deferred multi-select collapse + drag arming.
    const bool alreadySelected = selected_.contains(idx);
    if (alreadySelected && !ctrl && !shift && selected_.size() > 1) {
        // Keep full multi-selection intact in case user drags; collapse only on OnLButtonUp.
        deferredCollapseIndex_ = idx;
        focusedIndex_ = idx;
        pendingDrag_ = true;
        pendingDragIndex_ = idx;
        dragStartX_ = x;
        dragStartY_ = y;
        return true;
    }

    ApplySelectionClick(selected_, anchorIndex_, focusedIndex_, idx, ctrl, shift);
    NotifySelectionChanged();

    if (selected_.contains(idx)) {
        pendingDrag_ = true;
        pendingDragIndex_ = idx;
        dragStartX_ = x;
        dragStartY_ = y;
    }
    return true;
}

bool FileListView::OnLButtonUp(float x, float y, const D2D1_RECT_F& bounds, bool ctrl, bool shift) {
    lastBounds_ = bounds;
    bool changed = false;

    if (resizingColumn_ >= 0) {
        resizingColumn_ = -1;
        changed = true;
    }
    if (scrollbarDragging_) {
        scrollbarDragging_ = false;
        changed = true;
    }
    if (pressedEmptyAction_) {
        pressedEmptyAction_ = false;
        const D2D1_RECT_F actionRect = ComputeEmptyActionRect(bounds);
        if (RectContainsPoint(actionRect, x, y) && onSearchEverywhere) {
            onSearchEverywhere();
        }
        return true;
    }

    if (marqueeActive_) {
        marqueeActive_ = false;
        marqueePending_ = false;
        marqueeBaseSelection_.clear();
        return true;
    }

    if (marqueePending_) {
        const int clickedRow = marqueeClickedRow_;
        marqueePending_ = false;
        marqueeClickedRow_ = -1;
        if (clickedRow >= 0 && static_cast<size_t>(clickedRow) < items_.size()) {
            // Clicked without dragging on Details whitespace/sub-column -> select row cleanly.
            ApplySelectionClick(selected_, anchorIndex_, focusedIndex_, clickedRow, ctrl, shift);
            NotifySelectionChanged();
        } else if (!ctrl && !shift && !selected_.empty()) {
            selected_.clear();
            NotifySelectionChanged();
        }
        return true;
    }

    pendingDrag_ = false;
    pendingDragIndex_ = -1;

    if (deferredCollapseIndex_ >= 0) {
        const int collapseIdx = deferredCollapseIndex_;
        deferredCollapseIndex_ = -1;
        if (static_cast<size_t>(collapseIdx) < items_.size()) {
            selected_ = {collapseIdx};
            anchorIndex_ = collapseIdx;
            focusedIndex_ = collapseIdx;
            NotifySelectionChanged();
            changed = true;
        }
    }

    return changed;
}

bool FileListView::OnLButtonDblClk(float x, float y, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    pendingDrag_ = false;
    pendingDragIndex_ = -1;
    deferredCollapseIndex_ = -1;
    marqueePending_ = false;
    marqueeActive_ = false;

    // Double-click on Details column divider -> auto-fit column width.
    if (displayMode_ == FileDisplayMode::Details && y >= bounds.top && y < ListTop(bounds)) {
        int divCol = -1;
        HitTestDetailsHeader(x, y, bounds, &divCol);
        if (divCol >= 0) {
            AutoFitDetailsColumn(divCol, bounds);
            return true;
        }
        return false;
    }

    const ScrollbarGeometry sb = ComputeScrollbar(bounds);
    if (sb.visible && RectContainsPoint(sb.track, x, y)) {
        return false;
    }

    // Strict item hit-test: blank whitespace NEVER activates a file!
    const int idx = HitTestItem(x, y, bounds);
    if (idx < 0 || static_cast<size_t>(idx) >= items_.size()) {
        return false;
    }

    const ColumnLayout cols = ComputeDetailsColumns(bounds);
    const D2D1_RECT_F itemRect = GetItemRect(idx, bounds);
    const D2D1_RECT_F cbRect = ComputeCheckboxRect(idx, itemRect, cols);
    if (RectContainsPoint(cbRect, x, y)) {
        return false;
    }

    selected_ = {idx};
    anchorIndex_ = idx;
    focusedIndex_ = idx;
    NotifySelectionChanged();

    if (onActivateItem) {
        onActivateItem(items_[static_cast<size_t>(idx)]);
    }
    return true;
}

bool FileListView::OnRButtonDown(float x, float y, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    if (IsRenaming()) {
        CommitInlineRename();
    }
    const int idx = HitTestItem(x, y, bounds);
    if (idx >= 0 && !selected_.contains(idx)) {
        selected_ = {idx};
        anchorIndex_ = idx;
        focusedIndex_ = idx;
        NotifySelectionChanged();
        return true;
    }
    return false;
}

bool FileListView::OnRButtonUp(float x, float y, const D2D1_RECT_F& bounds, POINT screenPt) {
    lastBounds_ = bounds;
    const int idx = HitTestItem(x, y, bounds);
    if (idx >= 0 && !selected_.contains(idx)) {
        selected_ = {idx};
        anchorIndex_ = idx;
        focusedIndex_ = idx;
        NotifySelectionChanged();
    }
    if (onContextMenu) {
        onContextMenu(idx, screenPt);
    }
    return true;
}

bool FileListView::OnMouseWheel(int wheelDelta, float /*x*/, float /*y*/, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    const float maxScroll = ComputeMaxScrollY(bounds);
    if (maxScroll <= 0.0f) {
        return false;
    }
    const float step = (displayMode_ == FileDisplayMode::Details)
        ? (DetailsRowHeight() * 3.0f)
        : 84.0f;
    const float notches = static_cast<float>(wheelDelta) / static_cast<float>(WHEEL_DELTA);
    const float oldScroll = scrollY_;
    scrollY_ = std::clamp(scrollY_ - notches * step, 0.0f, maxScroll);
    if (std::fabs(scrollY_ - oldScroll) > 0.1f) {
        if (IsRenaming()) {
            UpdateInlineRenameBounds(bounds, lastDpiScale_);
        }
        return true;
    }
    return false;
}

HCURSOR FileListView::GetCursorForPoint(float x, float y, const D2D1_RECT_F& bounds) const {
    if (resizingColumn_ >= 0) {
        return LoadCursorW(nullptr, IDC_SIZEWE);
    }
    if (displayMode_ == FileDisplayMode::Details && y >= bounds.top && y < ListTop(bounds)) {
        int divCol = -1;
        HitTestDetailsHeader(x, y, bounds, &divCol);
        if (divCol >= 0) {
            return LoadCursorW(nullptr, IDC_SIZEWE);
        }
    }
    if (items_.empty()) {
        const D2D1_RECT_F actionRect = ComputeEmptyActionRect(bounds);
        if (RectContainsPoint(actionRect, x, y)) {
            return LoadCursorW(nullptr, IDC_HAND);
        }
    }
    return nullptr;
}

bool FileListView::TickMarqueeAutoScroll(const D2D1_RECT_F& bounds) {
    if (!marqueeActive_) {
        return false;
    }
    const float listTop = ListTop(bounds);
    const float maxScroll = ComputeMaxScrollY(bounds);
    if (maxScroll <= 0.0f) {
        return false;
    }

    float delta = 0.0f;
    if (marqueeCurrentY_ < listTop + kMarqueeAutoScrollMargin) {
        const float pen = (listTop + kMarqueeAutoScrollMargin) - marqueeCurrentY_;
        delta = -std::clamp(4.0f + pen * 0.45f, 4.0f, 24.0f);
    } else if (marqueeCurrentY_ > bounds.bottom - kMarqueeAutoScrollMargin) {
        const float pen = marqueeCurrentY_ - (bounds.bottom - kMarqueeAutoScrollMargin);
        delta = std::clamp(4.0f + pen * 0.45f, 4.0f, 24.0f);
    }
    if (delta == 0.0f) {
        return false;
    }

    const float oldScroll = scrollY_;
    scrollY_ = std::clamp(scrollY_ + delta, 0.0f, maxScroll);
    if (std::fabs(scrollY_ - oldScroll) <= 0.1f) {
        return false;
    }
    marqueeCurrentContentY_ = (marqueeCurrentY_ - listTop) + scrollY_;
    UpdateMarqueeSelection(bounds);
    return true;
}

void FileListView::UpdateMarqueeSelection(const D2D1_RECT_F& bounds) {
    if (items_.empty()) {
        return;
    }
    const GridMetrics gm = ComputeGridMetrics(bounds);
    const float strideX = gm.cellWidth + gm.gapX;
    const float strideY = gm.cellHeight + gm.gapY;

    const D2D1_RECT_F marqueeContentRect = D2D1::RectF(
        (std::min)(marqueeStartX_, marqueeCurrentX_),
        (std::min)(marqueeStartContentY_, marqueeCurrentContentY_),
        (std::max)(marqueeStartX_, marqueeCurrentX_),
        (std::max)(marqueeStartContentY_, marqueeCurrentContentY_));

    const int firstRow = (std::max)(0, static_cast<int>(std::floor((marqueeContentRect.top - gm.padY) / strideY)));
    const int lastRow = (std::min)(
        gm.totalRows - 1,
        static_cast<int>(std::floor((marqueeContentRect.bottom - gm.padY) / strideY)));

    const float pillLeft = bounds.left + kRowHorizontalInset;
    const float pillRight = (std::max)(pillLeft, bounds.right - kScrollbarTrackWidth - kRowHorizontalInset);

    // Compute exact intersecting row/col bounds in O(1) to skip rebuilding std::set
    // when pointer motion stays inside the same selection range.
    MarqueeHitRange range{};
    range.valid = true;
    if (firstRow <= lastRow) {
        int hitFirstRow = -1;
        int hitLastRow = -1;
        for (int row = firstRow; row <= lastRow; ++row) {
            const float rowTop = gm.padY + static_cast<float>(row) * strideY;
            const float rowBottom = rowTop + gm.cellHeight;
            const float itemTop = (displayMode_ == FileDisplayMode::Details) ? (rowTop + kRowVerticalInset) : rowTop;
            const float itemBot = (displayMode_ == FileDisplayMode::Details) ? (rowBottom - kRowVerticalInset) : rowBottom;
            if (marqueeContentRect.top < itemBot && marqueeContentRect.bottom > itemTop) {
                if (hitFirstRow < 0) hitFirstRow = row;
                hitLastRow = row;
            }
        }
        int hitFirstCol = -1;
        int hitLastCol = -1;
        if (hitFirstRow >= 0) {
            if (displayMode_ == FileDisplayMode::Details) {
                if (marqueeContentRect.left < pillRight && marqueeContentRect.right > pillLeft) {
                    hitFirstCol = 0;
                    hitLastCol = 0;
                }
            } else {
                for (int col = 0; col < gm.columns; ++col) {
                    const float xLeft = bounds.left + gm.padX + static_cast<float>(col) * strideX;
                    if (marqueeContentRect.left < xLeft + gm.cellWidth && marqueeContentRect.right > xLeft) {
                        if (hitFirstCol < 0) hitFirstCol = col;
                        hitLastCol = col;
                    }
                }
            }
        }
        if (hitFirstRow >= 0 && hitFirstCol >= 0) {
            range.firstRow = hitFirstRow;
            range.lastRow = hitLastRow;
            range.firstCol = hitFirstCol;
            range.lastCol = hitLastCol;
        }
    }

    if (lastMarqueeRange_.valid && range == lastMarqueeRange_) {
        return;
    }
    lastMarqueeRange_ = range;

    std::set<int> nextSelection;
    if (marqueeShift_ || marqueeCtrl_) {
        nextSelection = marqueeBaseSelection_;
    }

    const int count = static_cast<int>(items_.size());
    int lastHit = -1;

    if (range.firstRow >= 0 && range.firstCol >= 0) {
        for (int row = range.firstRow; row <= range.lastRow; ++row) {
            for (int col = range.firstCol; col <= range.lastCol; ++col) {
                const int idx = row * gm.columns + col;
                if (idx >= count) {
                    break;
                }
                lastHit = idx;
                if (marqueeCtrl_) {
                    if (!nextSelection.erase(idx)) {
                        nextSelection.insert(idx);
                    }
                } else {
                    nextSelection.insert(idx);
                }
            }
        }
    }

    if (nextSelection != selected_) {
        selected_ = std::move(nextSelection);
        if (lastHit >= 0) {
            focusedIndex_ = lastHit;
            if (anchorIndex_ < 0) {
                anchorIndex_ = lastHit;
            }
        }
        NotifySelectionChanged();
    }
}

// ============================================================================
// Keyboard Navigation & Unicode Type-Ahead
// ============================================================================

bool FileListView::OnKeyDown(WPARAM vk, bool ctrl, bool shift) {
    if (IsRenaming()) {
        if (vk == VK_RETURN) {
            CommitInlineRename();
            return true;
        }
        if (vk == VK_ESCAPE) {
            CancelInlineRename();
            return true;
        }
        return false;
    }

    if (vk == VK_BACK && !ctrl && !shift) {
        if (onNavigateUp) {
            onNavigateUp();
        }
        return true;
    }

    const int count = static_cast<int>(items_.size());
    if (count == 0) {
        return false;
    }

    if (ctrl && vk == 'A') {
        SelectAll();
        return true;
    }

    if (vk == VK_F2 && !ctrl && !shift) {
        return BeginInlineRename();
    }

    if (vk == VK_RETURN && !ctrl && !shift) {
        if (focusedIndex_ >= 0 && focusedIndex_ < count && onActivateItem) {
            onActivateItem(items_[static_cast<size_t>(focusedIndex_)]);
            return true;
        }
        return false;
    }

    if (vk == VK_SPACE) {
        if (focusedIndex_ >= 0 && focusedIndex_ < count) {
            if (ctrl) {
                if (!selected_.erase(focusedIndex_)) {
                    selected_.insert(focusedIndex_);
                }
                NotifySelectionChanged();
                return true;
            }
            if (!shift && !selected_.contains(focusedIndex_)) {
                selected_.insert(focusedIndex_);
                NotifySelectionChanged();
                return true;
            }
        }
        return false;
    }

    const GridMetrics gm = ComputeGridMetrics(lastBounds_);
    const float viewportH = (std::max)(1.0f, lastBounds_.bottom - ListTop(lastBounds_));
    const float strideY = (std::max)(1.0f, gm.cellHeight + gm.gapY);
    const int visibleRows = (std::max)(1, static_cast<int>(std::floor(viewportH / strideY)));

    int target = -1;
    switch (vk) {
        case VK_UP:
            target = ListFocusTarget(focusedIndex_, count, -gm.columns);
            break;
        case VK_DOWN:
            target = ListFocusTarget(focusedIndex_, count, gm.columns);
            break;
        case VK_LEFT:
            if (displayMode_ == FileDisplayMode::Details) {
                return false;
            }
            target = ListFocusTarget(focusedIndex_, count, -1);
            break;
        case VK_RIGHT:
            if (displayMode_ == FileDisplayMode::Details) {
                return false;
            }
            target = ListFocusTarget(focusedIndex_, count, 1);
            break;
        case VK_PRIOR:
            target = ListFocusTarget(focusedIndex_, count, -(visibleRows * gm.columns));
            break;
        case VK_NEXT:
            target = ListFocusTarget(focusedIndex_, count, visibleRows * gm.columns);
            break;
        case VK_HOME:
            target = 0;
            break;
        case VK_END:
            target = count - 1;
            break;
        default:
            return false;
    }

    if (target < 0 || target >= count) {
        return false;
    }
    ApplyKeyboardFocusMove(selected_, anchorIndex_, focusedIndex_, target, ctrl, shift);
    EnsureIndexVisible(focusedIndex_);
    NotifySelectionChanged();
    return true;
}

bool FileListView::OnChar(wchar_t ch) {
    if (IsRenaming() || items_.empty()) {
        return false;
    }
    // Accept all printable Unicode characters (exclude C0 controls and DEL).
    if (ch < 32 || ch == 0x7F) {
        return false;
    }
    if ((GetKeyState(VK_CONTROL) < 0) || (GetKeyState(VK_MENU) < 0)) {
        return false;
    }

    const uint64_t nowMs = GetTickCount64();
    if (!typeAheadBuffer_.empty() && (nowMs - typeAheadTimestampMs_) >= kTypeAheadTimeoutMs) {
        typeAheadBuffer_.clear();
    }
    typeAheadTimestampMs_ = nowMs;

    const int count = static_cast<int>(items_.size());
    int startIndex = (focusedIndex_ >= 0 && focusedIndex_ < count) ? focusedIndex_ : 0;

    // Single-character repeat cycles through matching items (authentic Explorer behavior).
    if (typeAheadBuffer_.size() == 1 &&
        CompareStringOrdinal(typeAheadBuffer_.c_str(), 1, &ch, 1, TRUE) == CSTR_EQUAL) {
        startIndex = (focusedIndex_ + 1) % count;
    } else {
        typeAheadBuffer_.push_back(ch);
    }

    const int prefixLen = static_cast<int>(typeAheadBuffer_.size());
    int found = -1;
    for (int offset = 0; offset < count; ++offset) {
        const int idx = (startIndex + offset) % count;
        const std::wstring& name = items_[static_cast<size_t>(idx)].name;
        if (static_cast<int>(name.size()) >= prefixLen &&
            CompareStringOrdinal(name.c_str(), prefixLen,
                                 typeAheadBuffer_.c_str(), prefixLen, TRUE) == CSTR_EQUAL) {
            found = idx;
            break;
        }
    }

    if (found >= 0) {
        selected_ = {found};
        anchorIndex_ = found;
        focusedIndex_ = found;
        EnsureIndexVisible(found);
        NotifySelectionChanged();
    }
    return true;
}

bool FileListView::ClearExpiredTypeAhead(uint64_t nowMs) noexcept {
    if (typeAheadBuffer_.empty()) {
        return false;
    }
    if (nowMs >= typeAheadTimestampMs_ && (nowMs - typeAheadTimestampMs_) >= kTypeAheadTimeoutMs) {
        typeAheadBuffer_.clear();
        typeAheadTimestampMs_ = 0;
        return true;
    }
    return false;
}

// ============================================================================
// Inline F2 Rename
// ============================================================================

bool FileListView::BeginInlineRename() {
    return BeginInlineRename(parentHwnd_, lastBounds_, lastDpiScale_, lastDarkTheme_);
}

bool FileListView::BeginInlineRename(
    HWND parentHwnd, const D2D1_RECT_F& bounds, float dpiScale, bool darkTheme) {
    if (parentHwnd == nullptr || !IsWindow(parentHwnd)) {
        return false;
    }
    if (focusedIndex_ < 0 || static_cast<size_t>(focusedIndex_) >= items_.size()) {
        return false;
    }

    CancelInlineRename();

    parentHwnd_ = parentHwnd;
    lastBounds_ = bounds;
    lastDpiScale_ = (dpiScale > 0.0f) ? dpiScale : 1.0f;
    lastDarkTheme_ = darkTheme;
    EnsureIndexVisible(focusedIndex_);

    const ExplorerFileItem& item = items_[static_cast<size_t>(focusedIndex_)];
    const D2D1_RECT_F dipRect = ComputeInlineRenameRect(focusedIndex_, bounds);
    const int px = static_cast<int>(std::lround(dipRect.left * lastDpiScale_));
    const int py = static_cast<int>(std::lround(dipRect.top * lastDpiScale_));
    const int pw = (std::max)(48, static_cast<int>(std::lround(RectWidth(dipRect) * lastDpiScale_)));
    const int ph = (std::max)(22, static_cast<int>(std::lround(RectHeight(dipRect) * lastDpiScale_)));

    DWORD style = WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL;
    if (displayMode_ == FileDisplayMode::ExtraLargeIcons ||
        displayMode_ == FileDisplayMode::LargeIcons ||
        displayMode_ == FileDisplayMode::MediumIcons) {
        style |= ES_CENTER;
    }

    HWND edit = CreateWindowExW(
        0, L"EDIT", item.name.c_str(), style,
        px, py, pw, ph, parentHwnd, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    if (edit == nullptr) {
        return false;
    }

    const int fontHeight = -static_cast<int>(std::lround(UiMetrics::kFontSizeBody * lastDpiScale_));
    renameFont_ = CreateFontW(
        fontHeight, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        ResolveUiTextFontFamily(dwriteFactory_.Get()));
    if (renameFont_ != nullptr) {
        SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(renameFont_), TRUE);
    }

    SetWindowSubclass(edit, &FileListView::RenameEditSubclassProc,
                      kRenameSubclassId, reinterpret_cast<DWORD_PTR>(this));

    renameEdit_ = edit;
    renameIndex_ = focusedIndex_;

    // Pre-select filename stem (excluding extension for files, full name for folders).
    int selEnd = -1;
    if (!item.isDirectory) {
        const size_t dotPos = item.name.find_last_of(L'.');
        if (dotPos != std::wstring::npos && dotPos > 0) {
            selEnd = static_cast<int>(dotPos);
        }
    }
    SetFocus(edit);
    SendMessageW(edit, EM_SETSEL, 0, static_cast<LPARAM>(selEnd));
    return true;
}

bool FileListView::CommitInlineRename() {
    if (!IsRenaming() || inRenameTransition_) {
        return false;
    }
    inRenameTransition_ = true;

    const int targetIdx = renameIndex_;
    HWND edit = renameEdit_;

    const int textLen = GetWindowTextLengthW(edit);
    std::wstring newName;
    if (textLen > 0) {
        newName.resize(static_cast<size_t>(textLen) + 1);
        const int copied = GetWindowTextW(edit, newName.data(), textLen + 1);
        newName.resize(static_cast<size_t>((std::max)(0, copied)));
    }

    renameEdit_ = nullptr;
    renameIndex_ = -1;
    if (IsWindow(edit)) {
        DestroyWindow(edit);
    }
    if (renameFont_ != nullptr) {
        DeleteObject(renameFont_);
        renameFont_ = nullptr;
    }
    if (parentHwnd_ != nullptr && IsWindow(parentHwnd_)) {
        SetFocus(parentHwnd_);
    }
    inRenameTransition_ = false;

    if (onRequestRepaint) {
        onRequestRepaint();
    }

    if (targetIdx >= 0 && static_cast<size_t>(targetIdx) < items_.size() && !newName.empty()) {
        const ExplorerFileItem itemCopy = items_[static_cast<size_t>(targetIdx)];
        if (newName != itemCopy.name && onRenameItem) {
            onRenameItem(itemCopy, newName);
            return true;
        }
    }
    return false;
}

void FileListView::CancelInlineRename() {
    if (inRenameTransition_) {
        return;
    }
    inRenameTransition_ = true;
    HWND edit = renameEdit_;
    renameEdit_ = nullptr;
    renameIndex_ = -1;
    if (edit != nullptr && IsWindow(edit)) {
        DestroyWindow(edit);
    }
    if (renameFont_ != nullptr) {
        DeleteObject(renameFont_);
        renameFont_ = nullptr;
    }
    if (edit != nullptr && parentHwnd_ != nullptr && IsWindow(parentHwnd_)) {
        SetFocus(parentHwnd_);
    }
    inRenameTransition_ = false;

    if (edit != nullptr && onRequestRepaint) {
        onRequestRepaint();
    }
}

void FileListView::UpdateInlineRenameBounds(const D2D1_RECT_F& bounds, float dpiScale) {
    if (!IsRenaming() || !IsWindow(renameEdit_)) {
        return;
    }
    const float scale = (dpiScale > 0.0f) ? dpiScale : 1.0f;
    const D2D1_RECT_F dipRect = ComputeInlineRenameRect(renameIndex_, bounds);
    const int px = static_cast<int>(std::lround(dipRect.left * scale));
    const int py = static_cast<int>(std::lround(dipRect.top * scale));
    const int pw = (std::max)(48, static_cast<int>(std::lround(RectWidth(dipRect) * scale)));
    const int ph = (std::max)(22, static_cast<int>(std::lround(RectHeight(dipRect) * scale)));
    SetWindowPos(renameEdit_, nullptr, px, py, pw, ph, SWP_NOZORDER | SWP_NOACTIVATE);
}

bool FileListView::HandleCtlColorEdit(HDC hdc, HWND hwndEdit, HBRUSH* outBrush, bool darkTheme) {
    if (hwndEdit == nullptr || hwndEdit != renameEdit_ || outBrush == nullptr) {
        return false;
    }
    const UiTheme theme = GetUiTheme(darkTheme);
    const COLORREF bgColor = ToColorRef(theme.inputActiveBg);
    const COLORREF fgColor = ToColorRef(theme.text);
    if (renameBgBrush_ == nullptr || renameBgColor_ != bgColor) {
        if (renameBgBrush_ != nullptr) {
            DeleteObject(renameBgBrush_);
        }
        renameBgBrush_ = CreateSolidBrush(bgColor);
        renameBgColor_ = bgColor;
    }
    SetTextColor(hdc, fgColor);
    SetBkColor(hdc, bgColor);
    *outBrush = renameBgBrush_;
    return true;
}

LRESULT CALLBACK FileListView::RenameEditSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR refData) {
    auto* self = reinterpret_cast<FileListView*>(refData);
    switch (msg) {
        case WM_GETDLGCODE:
            return DLGC_WANTALLKEYS;
        case WM_KEYDOWN:
            if (wParam == VK_RETURN) {
                if (self != nullptr) {
                    self->CommitInlineRename();
                }
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                if (self != nullptr) {
                    self->CancelInlineRename();
                }
                return 0;
            }
            break;
        case WM_CHAR:
            if (wParam == VK_RETURN || wParam == VK_ESCAPE) {
                return 0; // suppress system beep
            }
            break;
        case WM_KILLFOCUS:
            if (self != nullptr && !self->inRenameTransition_) {
                self->CancelInlineRename();
            }
            break;
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, &FileListView::RenameEditSubclassProc, subclassId);
            break;
        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

// ============================================================================
// Internal Helpers
// ============================================================================

void FileListView::RebuildPathLookup() {
    pathToIndex_.clear();
    pathToIndex_.reserve(items_.size());
    for (size_t i = 0; i < items_.size(); ++i) {
        if (!items_[i].fullPath.empty()) {
            pathToIndex_[FoldLowerInvariant(items_[i].fullPath)] = i;
        }
    }
}

void FileListView::RecomputeMaxFolderSize() noexcept {
    uint64_t maxSize = 0;
    for (const ExplorerFileItem& item : items_) {
        if (item.isDirectory && item.folderSizeKnown && item.folderSizeBytes > maxSize) {
            maxSize = item.folderSizeBytes;
        }
    }
    maxFolderSizeBytes_ = maxSize;
}

void FileListView::NotifySelectionChanged() {
    if (onSelectionChanged) {
        onSelectionChanged();
    }
}

} // namespace ffui
