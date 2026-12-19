#include "ColumnView.h"
#include "EngineStatusPolicy.h"
#include "SelectionModel.h"
#include "UITheme.h"
#include "UiAnimation.h"
#include "UiComponents.h"
#include "UiStyle.h"
#include "IconCache.h"
#include "ThumbnailCache.h"
#include "Util.h"
#include "ffui/SelectionIdentity.h"
#include "ffui/SnapshotPathLookup.h"
#include "ffui/DisplayPath.h"
#include "ffprotocol/Diagnostics.h"
#include "ColumnViewUiaProvider.h" // semantic-uia-core-surfaces 2.4

#include <algorithm>
#include <cwchar>
#include <functional>
#include <windows.h>
#include <wrl/implements.h> // Microsoft::WRL::Make

namespace ffui {

namespace {

// Task 3.2: extension of a display name (L"report.pdf" -> L"pdf"), used to
// key the shared type-icon cache; IconKeyForExtension normalizes the leading
// dot. Dotfiles, extensionless names, and the "C:\" drive rows all yield the
// empty string, which maps to the generic file icon.
std::wstring FileExtensionOf(const std::wstring& fileName) {
    const size_t nameStart = fileName.find_last_of(L"\\/");
    const size_t nameIndex = nameStart == std::wstring::npos ? 0 : nameStart + 1;
    const size_t dot = fileName.find_last_of(L'.');
    if (dot == std::wstring::npos || dot < nameIndex || dot + 1 >= fileName.size()) {
        return {};
    }
    return fileName.substr(dot + 1);
}

// Natural case-insensitive comparator ("file2.txt" < "file10.txt").
int NaturalCompareWide(const std::wstring& a, const std::wstring& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (std::iswdigit(a[i]) && std::iswdigit(b[j])) {
            size_t iStart = i;
            while (i < a.size() && a[i] == L'0') ++i;
            size_t jStart = j;
            while (j < b.size() && b[j] == L'0') ++j;
            size_t iNumStart = i;
            while (i < a.size() && std::iswdigit(a[i])) ++i;
            size_t jNumStart = j;
            while (j < b.size() && std::iswdigit(b[j])) ++j;
            const size_t iLen = i - iNumStart;
            const size_t jLen = j - jNumStart;
            if (iLen != jLen) return iLen < jLen ? -1 : 1;
            for (size_t k = 0; k < iLen; ++k) {
                if (a[iNumStart + k] != b[jNumStart + k]) {
                    return a[iNumStart + k] < b[jNumStart + k] ? -1 : 1;
                }
            }
            const size_t iZeros = iNumStart - iStart;
            const size_t jZeros = jNumStart - jStart;
            if (iZeros != jZeros) return iZeros < jZeros ? -1 : 1;
        } else {
            const wchar_t ca = static_cast<wchar_t>(std::towlower(a[i]));
            const wchar_t cb = static_cast<wchar_t>(std::towlower(b[j]));
            if (ca != cb) return ca < cb ? -1 : 1;
            ++i;
            ++j;
        }
    }
    if (i == a.size() && j == b.size()) return 0;
    return i == a.size() ? -1 : 1;
}

bool ContainsInsensitive(const std::wstring& haystack, const std::wstring& needle) {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t k = 0; k < needle.size(); ++k) {
            if (std::towlower(haystack[i + k]) != std::towlower(needle[k])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

bool StartsWithInsensitive(const std::wstring& value, const std::wstring& prefix) {
    if (prefix.size() > value.size()) return false;
    for (size_t k = 0; k < prefix.size(); ++k) {
        if (std::towlower(value[k]) != std::towlower(prefix[k])) return false;
    }
    return true;
}

std::wstring FriendlyTypeLabel(const ColumnItem& item) {
    if (item.isDirectory) return L"Folder";
    std::wstring ext = FileExtensionOf(item.name);
    if (ext.empty()) return L"File";
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
    if (ext == L"CPP" || ext == L"CC" || ext == L"CXX") return L"C++ Source";
    if (ext == L"H" || ext == L"HPP") return L"C/C++ Header";
    if (ext == L"PY") return L"Python Script";
    if (ext == L"JS" || ext == L"TS") return ext + L" Source";
    if (ext == L"PS1") return L"PowerShell";
    if (ext == L"MD") return L"Markdown";
    if (ext == L"TXT") return L"Text Document";
    if (ext == L"PDF") return L"PDF Document";
    if (ext == L"PNG" || ext == L"JPG" || ext == L"JPEG" || ext == L"WEBP" || ext == L"GIF" || ext == L"BMP") {
        return ext + L" Image";
    }
    if (ext == L"MP4" || ext == L"MKV" || ext == L"MOV" || ext == L"WEBM") return ext + L" Video";
    if (ext == L"MP3" || ext == L"WAV" || ext == L"FLAC" || ext == L"OGG") return ext + L" Audio";
    if (ext == L"ZIP" || ext == L"7Z" || ext == L"RAR" || ext == L"TAR") return ext + L" Archive";
    if (ext == L"EXE") return L"Application";
    return ext + L" File";
}

std::wstring FormatModifiedShort(uint64_t ticks) {
    if (ticks == 0) return L"\u2014";
    FILETIME ft{static_cast<DWORD>(ticks & 0xFFFFFFFFULL), static_cast<DWORD>(ticks >> 32)};
    FILETIME local{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &local) || !FileTimeToSystemTime(&local, &st)) return L"\u2014";
    wchar_t buf[32]{};
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return buf;
}

constexpr float kGridTileW = 128.0f;
constexpr float kGridTileH = 136.0f;
constexpr float kGridGap = 10.0f;
constexpr float kGridPad = 12.0f;
constexpr float kMinColumnWidthDip = 140.0f;
constexpr float kMaxColumnWidthDip = 520.0f;
constexpr float kColumnResizeGrabDip = 5.0f;

void ClearUnavailableColumn(Column& column) {
    column.items.clear();
    column.selectedIndices.clear();
    column.selectionAnchor = -1;
    column.focusIndex = -1;
}

// deterministic-missing-path-state D6: terminal path states (NotFound,
// AccessDenied) force the column to Unavailable, clearing retained rows.
// Transient failures (EnumerationFailed, PublishFailed, etc.) use the
// standard Fail which preserves labeled-stale rows when a last-known-good
// generation exists.
void ApplyColumnFailure(Column& column, SnapshotFailureReason reason, uint64_t generation = 0) {
    bool applied = false;
    if (reason == SnapshotFailureReason::NoLongerAvailable
        || reason == SnapshotFailureReason::AccessDenied
        || reason == SnapshotFailureReason::PathMissing) {
        applied = column.freshness.ForceUnavailable(reason, generation);
    } else {
        applied = column.freshness.Fail(reason, generation);
    }
    if (!applied) return;
    if (column.freshness.state == SnapshotViewState::Unavailable) {
        ClearUnavailableColumn(column);
    }
}

// semantic-uia-core-surfaces 3.x/2.4: the unavailable/status messages drawn
// inside a column, extracted from the Render lambdas so the UIA projection
// exposes exactly the text the user sees.
std::wstring UnavailableMessage(const Column& column) {
    switch (column.freshness.failure) {
        case SnapshotFailureReason::AccessDenied:
            return L"You don't have permission to view this folder.";
        case SnapshotFailureReason::PublishFailed:
            return L"Unable to load this location — snapshot publication failed.";
        case SnapshotFailureReason::EnumerationFailed:
            return L"Unable to load this location — the folder could not be read.";
        case SnapshotFailureReason::SnapshotLoadFailed:
            return L"Unable to load this location — snapshot data could not be read.";
        case SnapshotFailureReason::Disconnected:
            return L"Unable to load this location — the engine is unavailable.";
        case SnapshotFailureReason::PathMissing:
        case SnapshotFailureReason::NoLongerAvailable:
            return L"This folder is no longer available.";
        case SnapshotFailureReason::None:
            break;
    }
    return L"Unable to load this location.";
}

std::wstring StatusMessage(const Column& column) {
    if (column.freshness.state == SnapshotViewState::Loading) return L"Refreshing…";
    if (column.freshness.failure == SnapshotFailureReason::Disconnected) {
        return L"Showing previous results — engine disconnected.";
    }
    if (column.freshness.failure == SnapshotFailureReason::PublishFailed) {
        return L"Showing previous results — refresh failed (snapshot publication failed).";
    }
    return L"Showing previous results — refresh failed.";
}

// ui-v3 column-view: short StatePanel heading paired with UnavailableMessage.
// Terminal and transient-failure columns read as one grammar: a canonical
// title ("Access denied" / "Path not available") plus the detailed sentence
// as the body, instead of a bare corner text (docs/ui-improvement/03 §4).
const wchar_t* UnavailableTitle(SnapshotFailureReason reason) {
    switch (reason) {
        case SnapshotFailureReason::AccessDenied:
            return L"Access denied";
        case SnapshotFailureReason::None:
        case SnapshotFailureReason::PublishFailed:
        case SnapshotFailureReason::EnumerationFailed:
        case SnapshotFailureReason::SnapshotLoadFailed:
        case SnapshotFailureReason::Disconnected:
        case SnapshotFailureReason::PathMissing:
        case SnapshotFailureReason::NoLongerAvailable:
            return L"Path not available";
    }
    return L"Path not available";
}

// ui-v3 column-view: single-source status announcement so the UIA projection
// exposes exactly what the painted StatePanel shows (heading + body). Only
// meaningful for columns with no rows; callers gate on that.
std::wstring ColumnStateAnnouncement(const Column& column) {
    switch (column.freshness.state) {
        case SnapshotViewState::Unavailable:
            return std::wstring(UnavailableTitle(column.freshness.failure)) + L". " +
                   UnavailableMessage(column);
        case SnapshotViewState::Loading:
        case SnapshotViewState::StaleWithError:
            return StatusMessage(column);
        case SnapshotViewState::Current:
            break;
    }
    return L"Empty folder";
}

// ui-v3 column-view: safe single-line label painting for browse rows. The
// fast path keeps the visible-row loop allocation-free: a name estimated to
// fit is drawn with DrawTextW, which clips to the layout rect, so it can
// never paint outside the row. Only names that plausibly overflow pay for
// one trimming text layout (character ellipsis) — bounded by the number of
// visible rows, never by directory size.
void DrawRowLabel(ID2D1DeviceContext* context, IDWriteFactory* dwriteFactory, IDWriteTextFormat* format,
                  const wchar_t* text, UINT32 textLength, const D2D1_RECT_F& rect, ID2D1Brush* brush) {
    const float availableWidth = rect.right - rect.left;
    // Generous average-advance estimate (0.62 em): wide/uppercase names err
    // toward the trimming path, which is correct-but-slower, never clipped.
    const float estimatedWidth = format->GetFontSize() * 0.62f * static_cast<float>(textLength);
    const float lineHeight = format->GetFontSize() * 1.4f;
    const float textTop = rect.top + (std::max)(0.0f, ((rect.bottom - rect.top) - lineHeight) * 0.5f);
    if (estimatedWidth <= availableWidth) {
        context->DrawTextW(text, textLength, format,
                           D2D1::RectF(rect.left, textTop, rect.right, textTop + lineHeight), brush,
                           D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        return;
    }
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(dwriteFactory->CreateTextLayout(text, textLength, format,
                                                  availableWidth, lineHeight, &layout)) &&
        layout != nullptr) {
        // ui-overhaul phase 3: use the factory's ellipsis trimming sign. A
        // DWRITE_TRIMMING delimiter value alone does not render an ellipsis
        // (the layout silently clips), which left long names ending in a hard
        // cut instead of the documented character ellipsis.
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        if (SUCCEEDED(dwriteFactory->CreateEllipsisTrimmingSign(layout.Get(), &ellipsis)) &&
            SUCCEEDED(layout->SetTrimming(&trimming, ellipsis.Get()))) {
            context->DrawTextLayout(D2D1::Point2F(rect.left, textTop), layout.Get(), brush,
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            return;
        }
    }
    context->DrawTextW(text, textLength, format, rect, brush, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

// ---------------------------------------------------------------------------
// ui-v3 home: Home-surface helpers (presentation only)
// ---------------------------------------------------------------------------

// ui-v3 home 3: leaf display name of a folder path ("C:\Work\Reports" ->
// "Reports"). A trailing separator is ignored; a bare drive/root ("C:\")
// yields "C:" so the primary label is never blank.
std::wstring HomeLeafName(const std::wstring& path) {
    if (path.empty()) return path;
    size_t end = path.size();
    if (path[end - 1] == L'\\' || path[end - 1] == L'/') --end;
    const size_t start = path.find_last_of(L"\\/", end - 1);
    const size_t nameStart = start == std::wstring::npos ? 0 : start + 1;
    return path.substr(nameStart, end - nameStart);
}

std::wstring HomeBookmarkDisplayName(const Bookmark& bookmark) {
    return ffui::NormalizePathDerivedDisplayLabel(bookmark.displayName, bookmark.path);
}

// ui-v3 home 5: hover-revealed Clear affordances. The cursor position is not
// stored between frames, so OnMouseMove encodes "the pointer rests on a
// Recent-* header band" as one of these sentinels in `hoverItem_` (real items
// use global indices >= 0; -1 means no hover). Only the home-mode mouse and
// render paths interpret them; every browse-mode comparison is `== row` and
// therefore never matches a sentinel.
constexpr int kHomeHoverClearRecentFolders = -2;
constexpr int kHomeHoverClearRecentSearches = -3;

// ui-v3 home 5: viewport-space band of a laid-out Home section header, using
// the same transform the render path applies (status-badge inset minus the
// vertical scroll offset). `paneX` is the pane's viewport origin; callers
// working in pane-local coordinates pass 0.
D2D1_RECT_F HomeHeaderViewportRect(const ffui::HomeSectionLayout& section, float paneX, float vso) {
    const float left = paneX + section.headerX;
    const float top = ffui::UiMetrics::kBadgeHeight + section.headerY - vso;
    return D2D1::RectF(left, top, left + section.headerWidth, top + section.headerHeight);
}

// ui-v3 home 2: device-independent DirectWrite formats for the Home type ramp
// (Subtitle-size semibold section titles, Caption-size hints and secondary
// lines; sizes come from UiTypeSize/UiMetrics). Text formats carry no color
// and bind to no device, so one lazily created set serves both panes and
// every theme flip. A failed creation retries on the next frame; callers fall
// back to the surface's existing formats meanwhile.
struct HomeTextFormats {
    Microsoft::WRL::ComPtr<IDWriteTextFormat> sectionTitle;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> caption;
    IDWriteFactory* factory = nullptr;
};

HomeTextFormats& HomeFormats() {
    static HomeTextFormats formats;
    return formats;
}

void EnsureHomeFormats(IDWriteFactory* factory) {
    HomeTextFormats& formats = HomeFormats();
    if (factory == nullptr || formats.factory == factory) return;
    if (FAILED(UiCreateTextFormat(factory, ffui::UiTypeSize(ffui::UiTypeRole::Subtitle),
                                  DWRITE_FONT_WEIGHT_SEMI_BOLD, L"Segoe UI",
                                  &formats.sectionTitle))) {
        return;
    }
    formats.sectionTitle->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    if (FAILED(UiCreateTextFormat(factory, ffui::UiTypeSize(ffui::UiTypeRole::Caption),
                                  DWRITE_FONT_WEIGHT_NORMAL, L"Segoe UI",
                                  &formats.caption))) {
        formats.sectionTitle.Reset();
        return;
    }
    formats.caption->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    // ui-v3 home: single-line labels trim with an ellipsis so long names and
    // paths can never paint outside their item bounds (UX-001 stays fixed).
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    formats.sectionTitle->SetTrimming(&trimming, nullptr);
    formats.caption->SetTrimming(&trimming, nullptr);
    formats.factory = factory;
}

} // namespace

ColumnView::ColumnView() = default;

ColumnView::~ColumnView() {
    // semantic-uia-core-surfaces 1.1/2.4: flip the shared owner-lifetime
    // token BEFORE the provider is released so any UIA client still holding
    // an element of this surface gets clean failures instead of
    // use-after-free (WM_DESTROY normally releases the provider earlier).
    if (uiaState_) {
        uiaState_->alive = false;
    }
    uiaEvents_.Clear();
    uiaProvider_.Reset();
}

Column ColumnView::MakeComputerRootColumn() {
    Column root;
    root.path = L""; // sentinel: not engine-backed, populated directly below
    // The synthetic drive list is populated synchronously below; it does not
    // have an engine generation that could still be loading.
    root.freshness.state = SnapshotViewState::Current;

    const DWORD driveMask = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((driveMask & (1u << (letter - L'A'))) == 0) {
            continue;
        }
        wchar_t rootPath[] = {letter, L':', L'\\', L'\0'};
        // Keep the synthetic root consistent with the sidebar's logical-drive
        // list. Removable, optical, RAM-disk, and mapped network roots are
        // valid navigation targets too; inaccessible media is surfaced by
        // the normal degraded enumeration error state after activation.
        const UINT driveType = GetDriveTypeW(rootPath);
        if (driveType == DRIVE_UNKNOWN || driveType == DRIVE_NO_ROOT_DIR) {
            continue;
        }
        ColumnItem item;
        item.name = rootPath;
        item.isDirectory = true;
        root.allItems.push_back(item);
        root.items.push_back(std::move(item));
    }
    return root;
}

void ColumnView::Initialize(EngineClient* engineClient) {
    engineClient_ = engineClient;

    std::lock_guard<std::mutex> lock(columnsMutex_);
    columns_.push_back(MakeComputerRootColumn());
    focusedColumnIndex_ = 0;
}

void ColumnView::TruncateAfter(int columnIndex) {
    const int pane = activePane_;
    bool truncated = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = ActiveColumns();
        if (columnIndex + 1 < static_cast<int>(columns.size())) {
            columns.resize(columnIndex + 1);
            truncated = true;
        }
    }
    // semantic-uia-core-surfaces 2.6: structure events fire post-lock.
    if (truncated) {
        NotifyUia({UiaEventKind::StructureBulkRemoved, pane, -1, -1});
    }
}

void ColumnView::RequestColumn(int /*columnIndex*/, const std::wstring& path) {
    const int pane = activePane_;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = ActiveColumns();
        int& focusedIndex = ActiveFocusedColumnIndex();
        Column column;
        column.path = path;
        columns.push_back(std::move(column));
        focusedIndex = static_cast<int>(columns.size()) - 1;
        if (activePane_ == 0) verticalScrollOffset_ = 0.0f;
        else verticalScrollOffset2_ = 0.0f;
    }
    // semantic-uia-core-surfaces 2.6: structure events fire post-lock.
    NotifyUia({UiaEventKind::StructureBulkAdded, pane, -1, -1});
    if (engineClient_) {
        engineClient_->RequestDirectory(path);
    }
}

void ColumnView::SelectSingle(Column& column, int itemIndex) {
    ApplySelectionClick(column.selectedIndices, column.selectionAnchor, column.focusIndex, itemIndex, false, false);
}

void ColumnView::ToggleSelection(Column& column, int itemIndex) {
    ApplySelectionClick(column.selectedIndices, column.selectionAnchor, column.focusIndex, itemIndex, true, false);
}

void ColumnView::SelectRange(Column& column, int itemIndex) {
    ApplySelectionClick(column.selectedIndices, column.selectionAnchor, column.focusIndex, itemIndex, false, true);
}

bool ColumnView::ActivateItem(int columnIndex, int itemIndex, bool control, bool shift,
                              const UiaBrowseActionRequest* expected) {
    const int pane = expected ? expected->pane : activePane_;
    UiaSelectionSnapshot before;
    std::wstring childPath;
    bool isDirectory = false;
    bool clearedEmptyArea = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (expected && !MatchesUiaBrowseTargetLocked(*expected)) return false;
        before = CaptureUiaSelectionLocked(pane, columnIndex);
        auto& columns = pane == 0 ? columns_ : columns2_;
        if (columnIndex < 0 || columnIndex >= static_cast<int>(columns.size())) {
            return false;
        }
        Column& column = columns[columnIndex];
        if (itemIndex < 0 || itemIndex >= static_cast<int>(column.items.size())) {
            // selection-input-hardening: clicking empty content area below the
            // rows clears the selection and focus like Explorer (a plain click
            // only; Ctrl/Shift clicks never destructively clear).
            if (!control && !shift &&
                (!column.selectedIndices.empty() || column.focusIndex >= 0)) {
                column.selectedIndices.clear();
                column.selectionAnchor = -1;
                column.focusIndex = -1;
                clearedEmptyArea = true;
            }
            return false;
        }
        if (shift) {
            SelectRange(column, itemIndex);
        } else if (control) {
            ToggleSelection(column, itemIndex);
        } else {
            SelectSingle(column, itemIndex);
        }
        isDirectory = column.items[itemIndex].isDirectory;
        childPath = JoinPath(column.path, column.items[itemIndex].name);
    }

    if (pane != activePane_) ActivatePane(pane);

    // selection-input-hardening: empty-area clear fires the same selection
    // transition diff as a normal click.
    if (clearedEmptyArea) {
        NotifyUiaSelectionTransition(before, pane);
        return true;
    }

    if (control || shift) {
        {
            std::lock_guard<std::mutex> lock(columnsMutex_);
            ActiveFocusedColumnIndex() = columnIndex;
        }
        NotifyUiaSelectionTransition(before, pane);
        return true;
    }

    TruncateAfter(columnIndex);
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        ActiveFocusedColumnIndex() = columnIndex;
    }

    if (isDirectory) {
        // Overrides focusedColumnIndex_ to the newly created column, which
        // is the correct/deeper focus target.
        RequestColumn(columnIndex + 1, childPath);
    }
    NotifyUiaSelectionTransition(before, pane);
    return true;
}

void ColumnView::OnKeyDown(int virtualKey) {
    // quick-access-home 4.5: the Home pane owns its own keyboard model.
    if (homePane_[activePane_]) {
        HandleHomeKeyDown(virtualKey);
        return;
    }
    const int pane = activePane_;
    UiaSelectionSnapshot before;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        before = CaptureUiaSelectionLocked(pane, ActiveFocusedColumnIndex());
    }
    int activateColumnIndex = -1;
    int activateItemIndex = -1;
    bool enterOpensFile = false;

    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = ActiveColumns();
        int& focusedIndex = ActiveFocusedColumnIndex();
        if (columns.empty()) {
            return;
        }
        focusedIndex = std::clamp(focusedIndex, 0, static_cast<int>(columns.size()) - 1);
        Column& focused = columns[focusedIndex];
        const bool controlHeld = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        // selection-input-hardening: the visible-page row count for
        // PageUp/PageDown, derived from the viewport remembered by Render and
        // the same banner inset the render path applies.
        const float contentTopInset = ColumnContentTopInset(focused.freshness.state);
        const float visibleHeight = (std::max)(0.0f, lastViewportHeight_ - kBadgeHeight - contentTopInset);
        const int pageRows = (std::max)(1, static_cast<int>(visibleHeight / BrowseRowHeight()));

        switch (virtualKey) {
            case VK_UP:
                if (!focused.items.empty()) {
                    const int step = viewMode_ == ffprotocol::BrowseViewMode::Grid
                        ? -GridColumnsForWidth(PaneWidth(pane, lastViewportWidth_))
                        : -1;
                    ApplyKeyboardFocusMove(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                           ListFocusTarget(focused.focusIndex,
                                                           static_cast<int>(focused.items.size()), step),
                                           controlHeld, shiftHeld);
                }
                break;
            case VK_DOWN:
                if (!focused.items.empty()) {
                    const int step = viewMode_ == ffprotocol::BrowseViewMode::Grid
                        ? GridColumnsForWidth(PaneWidth(pane, lastViewportWidth_))
                        : 1;
                    ApplyKeyboardFocusMove(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                           ListFocusTarget(focused.focusIndex,
                                                           static_cast<int>(focused.items.size()), step),
                                           controlHeld, shiftHeld);
                }
                break;
            case VK_LEFT:
                if (viewMode_ == ffprotocol::BrowseViewMode::Grid && !focused.items.empty()) {
                    ApplyKeyboardFocusMove(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                           ListFocusTarget(focused.focusIndex,
                                                           static_cast<int>(focused.items.size()), -1),
                                           controlHeld, shiftHeld);
                } else {
                    focusedIndex = std::max(0, focusedIndex - 1);
                    if (pane == 0) verticalScrollOffset_ = columns[focusedIndex].verticalScrollOffset;
                    else verticalScrollOffset2_ = columns[focusedIndex].verticalScrollOffset;
                }
                break;
            case VK_RIGHT:
                if (viewMode_ == ffprotocol::BrowseViewMode::Grid && !focused.items.empty()) {
                    ApplyKeyboardFocusMove(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                           ListFocusTarget(focused.focusIndex,
                                                           static_cast<int>(focused.items.size()), 1),
                                           controlHeld, shiftHeld);
                } else {
                    focusedIndex = std::min(static_cast<int>(columns.size()) - 1, focusedIndex + 1);
                    if (pane == 0) verticalScrollOffset_ = columns[focusedIndex].verticalScrollOffset;
                    else verticalScrollOffset2_ = columns[focusedIndex].verticalScrollOffset;
                }
                break;
            case VK_SPACE:
                if (controlHeld && focused.focusIndex >= 0 &&
                    focused.focusIndex < static_cast<int>(focused.items.size())) {
                    ToggleSelection(focused, focused.focusIndex);
                }
                break;
            case VK_PRIOR:
                // selection-input-hardening: standard list semantics -- focus
                // (+selection unless Ctrl) moves a full page; Shift extends
                // from the anchor.
                ApplyKeyboardFocusMove(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                       ListFocusTarget(focused.focusIndex,
                                                       static_cast<int>(focused.items.size()), -pageRows),
                                       controlHeld, shiftHeld);
                break;
            case VK_NEXT:
                ApplyKeyboardFocusMove(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                       ListFocusTarget(focused.focusIndex,
                                                       static_cast<int>(focused.items.size()), pageRows),
                                       controlHeld, shiftHeld);
                break;
            case VK_HOME:
                ApplyKeyboardFocusMove(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                       ListFocusTarget(-1, static_cast<int>(focused.items.size()), INT_MIN),
                                       controlHeld, shiftHeld);
                break;
            case VK_END:
                ApplyKeyboardFocusMove(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                       ListFocusTarget(-1, static_cast<int>(focused.items.size()), INT_MAX),
                                       controlHeld, shiftHeld);
                break;
            case VK_RETURN: {
                // selection-input-hardening: Enter over a focused NON-DIRECTORY
                // opens the item via the shell-wired `item.open` seam (the same
                // path double-click uses); directories keep navigating here.
                // No focused item: no-op (never an empty-area clear).
                const bool focusValid = focused.focusIndex >= 0 &&
                                        focused.focusIndex < static_cast<int>(focused.items.size());
                if (focusValid) {
                    activateColumnIndex = focusedIndex;
                    activateItemIndex = focused.focusIndex;
                    enterOpensFile = EnterOpensFile(focusValid, focused.items[focused.focusIndex].isDirectory);
                }
                break;
            }
            case 'A':
                // harden-selection-model-semantics 3.1: route Ctrl+A through the
                // same tested Select All seam used by ColumnView::SelectAll so the
                // real keyboard path cannot drift from the proven select-all
                // semantic. SelectAllItems also correctly invalidates anchor/focus
                // on an empty column (canonical: "no valid anchor/focus").
                if (controlHeld) {
                    SelectAllItems(focused.selectedIndices, focused.selectionAnchor, focused.focusIndex,
                                   static_cast<int>(focused.items.size()));
                }
                break;
            default:
                break;
        }
    } // release columnsMutex_ before ActivateItem (which re-acquires it) to avoid a self-deadlock

    if (activateColumnIndex >= 0) {
        ActivateItem(activateColumnIndex, activateItemIndex);
    }
    if (enterOpensFile && openFocusedItemCallback_) {
        openFocusedItemCallback_();
    }
    NotifyUiaSelectionTransition(before, pane);
}

void ColumnView::OnMouseDown(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth, bool control, bool shift) {
    if (clientPoint.y < kBadgeHeight) {
        // Check right-aligned Engine Offline retry hit target first.
        if (engineState_.load() == EngineConnectionState::Unavailable && retryEngineCallback_ &&
            clientPoint.x >= viewportWidth - 180.0f) {
            retryEngineCallback_();
            return;
        }
        // In Details View, clicking the top 28-DIP header bar sorts by column!
        if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
            const float pane0W = PaneWidth(0, viewportWidth);
            const int clickedPane = (dualPane_ && clientPoint.x >= pane0W) ? 1 : 0;
            if (!homePane_[clickedPane]) {
                if (dualPane_ && clickedPane != activePane_) ActivatePane(clickedPane);
                const float paneX = PaneOriginX(clickedPane, viewportWidth);
                const float paneW = PaneWidth(clickedPane, viewportWidth);
                const DetailsColumnsLayout cols = ComputeDetailsColumnsLayout(paneX, paneW);
                BrowseSortField clickedField = BrowseSortField::Name;
                if (cols.showSize && clientPoint.x >= cols.sizeLeft) clickedField = BrowseSortField::Size;
                else if (cols.showType && clientPoint.x >= cols.typeLeft) clickedField = BrowseSortField::Type;
                else if (cols.showMod && clientPoint.x >= cols.modLeft) clickedField = BrowseSortField::Modified;
                if (clickedField == sortField_) {
                    SetSort(sortField_, !sortDescending_);
                } else {
                    SetSort(clickedField, clickedField == BrowseSortField::Modified || clickedField == BrowseSortField::Size);
                }
            }
        }
        return;
    }
    
    if (dualPane_) {
        const float pane0W = PaneWidth(0, viewportWidth);
        const int clickedPane = clientPoint.x < pane0W ? 0 : 1;
        if (clickedPane != activePane_) {
            ActivatePane(clickedPane);
        }
    }
    
    const int pane = activePane_;
    if (homePane_[pane]) {
        // quick-access-home 4.8: the section-header Clear affordances first.
        // RenderHomePane records their viewport-space rects only while the
        // link is revealed (header-band hover or keyboard focus), so a hidden
        // link is never clickable either.
        const auto& clears = homeClearButtons_[pane];
        const auto inRect = [&clientPoint](const D2D1_RECT_F& rect) {
            return clientPoint.x >= rect.left && clientPoint.x < rect.right &&
                   clientPoint.y >= rect.top && clientPoint.y < rect.bottom;
        };
        if (inRect(clears.recentFolders) || inRect(clears.recentSearches)) {
            if (homeActivateCallback_ != nullptr) {
                HomeActivation activation;
                activation.kind = inRect(clears.recentFolders)
                    ? HomeActionKind::ClearRecentFolders : HomeActionKind::ClearRecentSearches;
                homeActivateCallback_(activation);
            }
            return;
        }
        // quick-access-home 4.4: hit-test the Home surface. `clientPoint` is
        // converted to pane-local coords (pane origin removed) and the vertical
        // scroll offset is folded into the content offset so the Point2F lands
        // in the same coordinate space the layout was drawn in.
        const float paneWidth = PaneWidth(pane, viewportWidth);
        const float paneX = PaneOriginX(pane, viewportWidth);
        const D2D1_POINT_2F localPoint = D2D1::Point2F(clientPoint.x - paneX, clientPoint.y);
        const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
        const float vso = pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
        const float contentOffsetY = kBadgeHeight - vso;
        const int hit = ComputeHomeItemHitTest(layout, localPoint, contentOffsetY);
        HomeFocusEntry& focus = pane == 0 ? homeFocus_[0] : homeFocus_[1];
        // quick-access-home hardening (HOME-POST-02): clicking a non-actionable
        // item (unavailable known folder / hint placeholder) neither focuses
        // nor activates; a miss clears focus like before.
        const bool actionable = hit >= 0 && FindHomeItem(layout, hit) != nullptr &&
                                HomeItemFocusable(homeData_, *FindHomeItem(layout, hit));
        if (actionable) {
            homeDriveFocus_[pane] = -1;
            focus = {HomeFocusTarget::Item, hit};
            // quick-access-home 4.4: Ctrl (control) => open in new tab; the
            // activation always routes through the callback.
            ActivateHomeItem(pane, hit, control);
        } else {
            // Check interactive Drive Capacity Cards rendered below layout.contentHeight.
            if (!driveMetadata_.empty()) {
                const float contentW = layout.sections.empty()
                    ? (std::max)(0.0f, paneWidth - 2.0f * kHomeMargin)
                    : layout.sections.front().headerWidth;
                const float contentX = layout.sections.empty()
                    ? kHomeMargin
                    : layout.sections.front().headerX;
                const int cols = (contentW >= 540.0f) ? 2 : 1;
                const float cardGap = 12.0f;
                const float cardW = cols == 2 ? (contentW - cardGap) * 0.5f : contentW;
                const float cardH = 68.0f;
                const float cardsTop = kBadgeHeight + layout.contentHeight + 48.0f - vso;
                for (size_t di = 0; di < driveMetadata_.size(); ++di) {
                    const int r = static_cast<int>(di) / cols;
                    const int c = static_cast<int>(di) % cols;
                    const float cx = contentX + c * (cardW + cardGap);
                    const float cy = cardsTop + r * (cardH + cardGap);
                    if (localPoint.x >= cx && localPoint.x < cx + cardW &&
                        localPoint.y >= cy && localPoint.y < cy + cardH) {
                        focus = {};
                        homeDriveFocus_[pane] = static_cast<int>(di);
                        if (homeActivateCallback_) {
                            HomeActivation act;
                            act.kind = HomeActionKind::Folder;
                            act.value = driveMetadata_[di].rootPath;
                            act.openInNewTab = control;
                            homeActivateCallback_(act);
                        }
                        return;
                    }
                }
            }
            focus = {};
            homeDriveFocus_[pane] = -1;
        }
        return;
    }

    const float effectiveScrollOffset = activePane_ == 0 ? scrollOffset : scrollOffset2_;
    ColumnHitTestResult hit{-1, -1};
    const float paneWidth = PaneWidth(pane, viewportWidth);
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        const auto& columns = ActiveColumns();
        if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
            const int fc = ActiveFocusedColumnIndex();
            if (fc >= 0 && fc < static_cast<int>(columns.size())) {
                hit.columnIndex = fc;
                const auto& col = columns[static_cast<size_t>(fc)];
                const float topInset = ColumnContentTopInset(col.freshness.state);
                const float relY = clientPoint.y - kBadgeHeight - topInset + col.verticalScrollOffset;
                if (relY >= 0.0f) {
                    const int row = static_cast<int>(relY / BrowseRowHeight());
                    if (row >= 0 && row < static_cast<int>(col.items.size())) hit.itemIndex = row;
                }
            }
        } else if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
            const int fc = ActiveFocusedColumnIndex();
            if (fc >= 0 && fc < static_cast<int>(columns.size())) {
                hit.columnIndex = fc;
                const auto& col = columns[static_cast<size_t>(fc)];
                const float topInset = ColumnContentTopInset(col.freshness.state);
                const int cols = GridColumnsForWidth(paneWidth);
                const float gx = localX - kGridPad;
                const float gy = clientPoint.y - kBadgeHeight - topInset - kGridPad + col.verticalScrollOffset;
                if (gx >= 0.0f && gy >= 0.0f) {
                    const float stepX = kGridTileW + kGridGap;
                    const float stepY = kGridTileH + kGridGap;
                    const int c = static_cast<int>(gx / stepX);
                    const int r = static_cast<int>(gy / stepY);
                    const float inX = gx - c * stepX;
                    const float inY = gy - r * stepY;
                    if (c >= 0 && c < cols && inX <= kGridTileW && inY <= kGridTileH) {
                        const int idx = r * cols + c;
                        if (idx >= 0 && idx < static_cast<int>(col.items.size())) hit.itemIndex = idx;
                    }
                }
            }
        } else {
            const int colIdx = ColumnIndexAtLocalXLocked(columns, localX + effectiveScrollOffset);
            if (colIdx >= 0 && colIdx < static_cast<int>(columns.size())) {
                hit.columnIndex = colIdx;
                const auto& col = columns[static_cast<size_t>(colIdx)];
                const float topInset = ColumnContentTopInset(col.freshness.state);
                const float relY = clientPoint.y - kBadgeHeight - topInset + col.verticalScrollOffset;
                if (relY >= 0.0f) {
                    const int row = static_cast<int>(relY / BrowseRowHeight());
                    if (row >= 0 && row < static_cast<int>(col.items.size())) hit.itemIndex = row;
                }
            }
        }
    }
    pendingCollapsePane_ = -1;
    pendingCollapseColumn_ = -1;
    pendingCollapseItem_ = -1;
    if (!control && !shift && hit.columnIndex >= 0 && hit.itemIndex >= 0) {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        const auto& columns = ActiveColumns();
        if (hit.columnIndex == ActiveFocusedColumnIndex() &&
            hit.columnIndex < static_cast<int>(columns.size())) {
            const auto& col = columns[static_cast<size_t>(hit.columnIndex)];
            if (col.selectedIndices.size() > 1 && col.selectedIndices.count(hit.itemIndex) > 0) {
                pendingCollapsePane_ = activePane_;
                pendingCollapseColumn_ = hit.columnIndex;
                pendingCollapseItem_ = hit.itemIndex;
                return;
            }
        }
    }
    // In Details & Grid views, single-click selects a folder without opening it
    // immediately (Explorer/Finder convention); double-click or Enter opens it!
    if (viewMode_ != ffprotocol::BrowseViewMode::Columns && hit.columnIndex >= 0) {
        UiaSelectionSnapshot before;
        {
            std::lock_guard<std::mutex> lock(columnsMutex_);
            before = CaptureUiaSelectionLocked(activePane_, hit.columnIndex);
            auto& columns = ActiveColumns();
            if (hit.columnIndex < static_cast<int>(columns.size())) {
                auto& col = columns[static_cast<size_t>(hit.columnIndex)];
                if (hit.itemIndex < 0 || hit.itemIndex >= static_cast<int>(col.items.size())) {
                    if (!control && !shift) {
                        col.selectedIndices.clear();
                        col.selectionAnchor = -1;
                        col.focusIndex = -1;
                    }
                } else if (shift) {
                    SelectRange(col, hit.itemIndex);
                } else if (control) {
                    ToggleSelection(col, hit.itemIndex);
                } else {
                    SelectSingle(col, hit.itemIndex);
                }
            }
        }
        NotifyUiaSelectionTransition(before, activePane_);
        return;
    }
    ActivateItem(hit.columnIndex, hit.itemIndex, control, shift);
}

void ColumnView::OnLeftMouseUp(bool dragStarted) {
    const int pane = pendingCollapsePane_;
    const int col = pendingCollapseColumn_;
    const int item = pendingCollapseItem_;
    pendingCollapsePane_ = -1;
    pendingCollapseColumn_ = -1;
    pendingCollapseItem_ = -1;
    if (!dragStarted && pane == activePane_ && col >= 0 && item >= 0) {
        ActivateItem(col, item, false, false);
    }
}

void ColumnView::OnRightMouseDown(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) {
    pendingCollapsePane_ = -1;
    pendingCollapseColumn_ = -1;
    pendingCollapseItem_ = -1;
    if (clientPoint.y < kBadgeHeight || clientPoint.x < 0.0f || clientPoint.x >= viewportWidth) {
        return;
    }
    if (dualPane_) {
        const float pane0W = PaneWidth(0, viewportWidth);
        const int clickedPane = clientPoint.x < pane0W ? 0 : 1;
        if (clickedPane != activePane_) {
            ActivatePane(clickedPane);
        }
    }
    const int pane = activePane_;
    if (homePane_[pane]) {
        // Right-clicking on Home must never activate Home items or Clear links.
        return;
    }
    const float effectiveScrollOffset = activePane_ == 0 ? scrollOffset : scrollOffset2_;
    const float paneWidth = PaneWidth(pane, viewportWidth);
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    ColumnHitTestResult hit{-1, -1};
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        const auto& columns = ActiveColumns();
        if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
            const int fc = ActiveFocusedColumnIndex();
            if (fc >= 0 && fc < static_cast<int>(columns.size())) {
                hit.columnIndex = fc;
                const auto& col = columns[static_cast<size_t>(fc)];
                const float relY = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) + col.verticalScrollOffset;
                if (relY >= 0.0f) {
                    const int row = static_cast<int>(relY / BrowseRowHeight());
                    if (row >= 0 && row < static_cast<int>(col.items.size())) hit.itemIndex = row;
                }
            }
        } else if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
            const int fc = ActiveFocusedColumnIndex();
            if (fc >= 0 && fc < static_cast<int>(columns.size())) {
                hit.columnIndex = fc;
                const auto& col = columns[static_cast<size_t>(fc)];
                const int cols = GridColumnsForWidth(paneWidth);
                const float gx = localX - kGridPad;
                const float gy = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) - kGridPad + col.verticalScrollOffset;
                if (gx >= 0.0f && gy >= 0.0f) {
                    const float stepX = kGridTileW + kGridGap;
                    const float stepY = kGridTileH + kGridGap;
                    const int c = static_cast<int>(gx / stepX);
                    const int r = static_cast<int>(gy / stepY);
                    if (c >= 0 && c < cols && (gx - c * stepX) <= kGridTileW && (gy - r * stepY) <= kGridTileH) {
                        const int idx = r * cols + c;
                        if (idx >= 0 && idx < static_cast<int>(col.items.size())) hit.itemIndex = idx;
                    }
                }
            }
        } else {
            const int colIdx = ColumnIndexAtLocalXLocked(columns, localX + effectiveScrollOffset);
            if (colIdx >= 0 && colIdx < static_cast<int>(columns.size())) {
                hit.columnIndex = colIdx;
                const auto& col = columns[static_cast<size_t>(colIdx)];
                const float relY = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) + col.verticalScrollOffset;
                if (relY >= 0.0f) {
                    const int row = static_cast<int>(relY / BrowseRowHeight());
                    if (row >= 0 && row < static_cast<int>(col.items.size())) hit.itemIndex = row;
                }
            }
        }
    }
    UiaSelectionSnapshot before;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        before = CaptureUiaSelectionLocked(pane, ActiveFocusedColumnIndex());
        auto& columns = ActiveColumns();
        if (hit.columnIndex < 0 || hit.columnIndex >= static_cast<int>(columns.size())) {
            return;
        }
        int& focusedCol = ActiveFocusedColumnIndex();
        focusedCol = hit.columnIndex;
        auto& col = columns[static_cast<size_t>(hit.columnIndex)];
        if (hit.itemIndex < 0 || hit.itemIndex >= static_cast<int>(col.items.size())) {
            col.selectedIndices.clear();
            col.focusIndex = -1;
            col.selectionAnchor = -1;
        } else if (col.selectedIndices.count(hit.itemIndex) > 0) {
            // Preserve existing multi-selection; only move focus to the clicked item.
            col.focusIndex = hit.itemIndex;
        } else {
            // Select the right-clicked item in-place without opening child columns.
            col.selectedIndices.clear();
            col.selectedIndices.insert(hit.itemIndex);
            col.focusIndex = hit.itemIndex;
            col.selectionAnchor = hit.itemIndex;
        }
    }
    NotifyUiaSelectionTransition(before, pane);
}

bool ColumnView::SetCutPaths(std::vector<std::wstring> paths) {
    // ui-overhaul phase 3: presentation-only cut ghost state. Paths are
    // canonical filesystem paths (same lineage as the column/selection paths),
    // so a direct string match decides the ghosted treatment. Returns true when
    // the effective set changed so the caller can schedule the repaint that
    // makes keyboard cut/copy feedback immediate.
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (!CutPathSetChanged(cutPathSet_, paths)) return false;
    cutPathSet_.clear();
    for (auto& path : paths) {
        if (!path.empty()) cutPathSet_.insert(std::move(path));
    }
    return true;
}

void ColumnView::SetIconCache(IconCache* iconCache) {
    iconCache_ = iconCache;
}

void ColumnView::SetRepaintCallback(std::function<void()> repaint) {
    repaint_ = std::move(repaint);
}

void ColumnView::SetOpenFocusedItemCallback(std::function<void()> openFocusedItem) {
    openFocusedItemCallback_ = std::move(openFocusedItem);
}

void ColumnView::OnMouseMove(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) {
    if (clientPoint.y < kBadgeHeight) {
        return; // over the status badge: not hovering any row
    }
    // selection-input-hardening: hover is paint-only and must never change the
    // active pane. Switching panes on mere mouse-over stole keyboard focus
    // (Ctrl+A / Delete / Enter would target the hovered pane); pane activation
    // happens only on an actual click (OnMouseDown) or keyboard action.
    const int pane = activePane_;
    if (homePane_[pane]) {
        // quick-access-home 4.4: paint-only hover tracking for the Home surface
        // (no selection change). `hoverColumn_` is set to -1 in Home mode so the
        // column renderer's hover test (which requires a valid column) never
        // matches; the Home draw loop tests `hoverColumn_ == -1` instead.
        // quick-access-home hardening (HOME-POST-02): non-actionable items
        // (unavailable known folders / the hint placeholder) are never hover
        // targets, so no hover overlay claims they are actionable cards.
        const float paneWidth = PaneWidth(pane, viewportWidth);
        const float paneX = PaneOriginX(pane, viewportWidth);
        const D2D1_POINT_2F localPoint = D2D1::Point2F(clientPoint.x - paneX, clientPoint.y);
        const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
        const float vso = pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
        // ui-v3 home 5: resting on a Recent-* header band reveals that
        // section's Clear affordance. The band hover is encoded as a sentinel
        // hover target so RenderHomePane can show -- and fade out -- the link
        // without storing the cursor position between frames.
        int hit = -1;
        for (const auto& section : layout.sections) {
            const bool recentHeader =
                section.sectionIndex == static_cast<int>(HomeSectionKind::RecentFolders) ||
                section.sectionIndex == static_cast<int>(HomeSectionKind::RecentSearches);
            if (!recentHeader) continue;
            const D2D1_RECT_F band = HomeHeaderViewportRect(section, 0.0f, vso);
            if (localPoint.x >= band.left && localPoint.x < band.right &&
                localPoint.y >= band.top && localPoint.y < band.bottom) {
                hit = section.sectionIndex == static_cast<int>(HomeSectionKind::RecentFolders)
                          ? kHomeHoverClearRecentFolders
                          : kHomeHoverClearRecentSearches;
                break;
            }
        }
        if (hit == -1) {
            const int rawHit = ComputeHomeItemHitTest(layout, localPoint, kBadgeHeight - vso);
            hit = (rawHit >= 0 && FindHomeItem(layout, rawHit) != nullptr &&
                   HomeItemFocusable(homeData_, *FindHomeItem(layout, rawHit)))
                      ? rawHit : -1;
        }
        if (hit == -1 && !driveMetadata_.empty()) {
            const float contentW = layout.sections.empty()
                ? (std::max)(0.0f, paneWidth - 2.0f * kHomeMargin)
                : layout.sections.front().headerWidth;
            const float contentX = layout.sections.empty()
                ? kHomeMargin
                : layout.sections.front().headerX;
            const int cols = (contentW >= 540.0f) ? 2 : 1;
            const float cardGap = 12.0f;
            const float cardW = cols == 2 ? (contentW - cardGap) * 0.5f : contentW;
            const float cardH = 68.0f;
            const float cardsTop = kBadgeHeight + layout.contentHeight + 48.0f - vso;
            for (size_t di = 0; di < driveMetadata_.size(); ++di) {
                const int r = static_cast<int>(di) / cols;
                const int c = static_cast<int>(di) % cols;
                const float cx = contentX + c * (cardW + cardGap);
                const float cy = cardsTop + r * (cardH + cardGap);
                if (localPoint.x >= cx && localPoint.x < cx + cardW &&
                    localPoint.y >= cy && localPoint.y < cy + cardH) {
                    hit = -100 - static_cast<int>(di);
                    break;
                }
            }
        }
        if (hit != hoverItem_ || hoverColumn_ != -1 || !hoverActive_) {
            hoverItem_ = hit;
            hoverColumn_ = -1;
            hoverActive_ = true;
            hoverEnterMs_ = static_cast<uint64_t>(GetTickCount64());
            hoverOpacity_.AnimateTo(1.0f, kUiAnimationDefaultMs, hoverEnterMs_);
            if (repaint_) {
                repaint_();
            }
        }
        return;
    }

    const float effectiveScrollOffset = activePane_ == 0 ? scrollOffset : scrollOffset2_;
    const float paneWidth = PaneWidth(pane, viewportWidth);
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    ColumnHitTestResult hit{-1, -1};
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        const auto& columns = ActiveColumns();
        if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
            const int fc = ActiveFocusedColumnIndex();
            if (fc >= 0 && fc < static_cast<int>(columns.size())) {
                hit.columnIndex = fc;
                const auto& col = columns[static_cast<size_t>(fc)];
                const float relY = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) + col.verticalScrollOffset;
                if (relY >= 0.0f) {
                    const int row = static_cast<int>(relY / BrowseRowHeight());
                    if (row >= 0 && row < static_cast<int>(col.items.size())) hit.itemIndex = row;
                }
            }
        } else if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
            const int fc = ActiveFocusedColumnIndex();
            if (fc >= 0 && fc < static_cast<int>(columns.size())) {
                hit.columnIndex = fc;
                const auto& col = columns[static_cast<size_t>(fc)];
                const int cols = GridColumnsForWidth(paneWidth);
                const float gx = localX - kGridPad;
                const float gy = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) - kGridPad + col.verticalScrollOffset;
                if (gx >= 0.0f && gy >= 0.0f) {
                    const float stepX = kGridTileW + kGridGap;
                    const float stepY = kGridTileH + kGridGap;
                    const int c = static_cast<int>(gx / stepX);
                    const int r = static_cast<int>(gy / stepY);
                    if (c >= 0 && c < cols && (gx - c * stepX) <= kGridTileW && (gy - r * stepY) <= kGridTileH) {
                        const int idx = r * cols + c;
                        if (idx >= 0 && idx < static_cast<int>(col.items.size())) hit.itemIndex = idx;
                    }
                }
            }
        } else {
            const int colIdx = ColumnIndexAtLocalXLocked(columns, localX + effectiveScrollOffset);
            if (colIdx >= 0 && colIdx < static_cast<int>(columns.size())) {
                hit.columnIndex = colIdx;
                const auto& col = columns[static_cast<size_t>(colIdx)];
                const float relY = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) + col.verticalScrollOffset;
                if (relY >= 0.0f) {
                    const int row = static_cast<int>(relY / BrowseRowHeight());
                    if (row >= 0 && row < static_cast<int>(col.items.size())) hit.itemIndex = row;
                }
            }
        }
    }
    if (hit.columnIndex != hoverColumn_ || hit.itemIndex != hoverItem_ || !hoverActive_) {
        hoverColumn_ = hit.columnIndex;
        hoverItem_ = hit.itemIndex;
        hoverActive_ = true;
        hoverEnterMs_ = static_cast<uint64_t>(GetTickCount64());
        hoverOpacity_.AnimateTo(1.0f, kUiAnimationDefaultMs, hoverEnterMs_);
        if (repaint_) {
            repaint_();
        }
    }
}

void ColumnView::OnMouseLeave() {
    hoverActive_ = false;
    hoverLeaveMs_ = static_cast<uint64_t>(GetTickCount64());
    hoverOpacity_.AnimateTo(0.0f, kUiAnimationDefaultMs, hoverLeaveMs_);
    if (repaint_) {
        repaint_();
    }
}

bool ColumnView::HoverAnimating() const {
    return hoverOpacity_.IsAnimating();
}

std::vector<std::wstring> ColumnView::ActiveSelectionPaths() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    std::vector<std::wstring> paths;
    const auto& columns = ActiveColumns();
    const int& focusedIndex = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) {
        return paths;
    }
    const Column& column = columns[focusedIndex];
    for (int index : column.selectedIndices) {
        if (index >= 0 && index < static_cast<int>(column.items.size())) {
            paths.push_back(JoinPath(column.path, column.items[index].name));
        }
    }
    return paths;
}

std::vector<SelectionItem> ColumnView::ActiveSelectionItems() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    std::vector<SelectionItem> items;
    const auto& columns = ActiveColumns();
    const int& focusedIndex = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) return items;
    const Column& column = columns[focusedIndex];
    for (int index : column.selectedIndices) {
        if (index >= 0 && index < static_cast<int>(column.items.size())) {
            items.push_back({JoinPath(column.path, column.items[index].name), column.items[index].isDirectory});
        }
    }
    return items;
}

std::vector<std::wstring> ColumnView::OrderedDisplayPaths() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    std::vector<std::wstring> paths;
    if (homePane_[activePane_]) return paths;
    const auto& columns = ActiveColumns();
    const int focusedIndex = activePane_ == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
    if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) return paths;
    const Column& column = columns[static_cast<size_t>(focusedIndex)];
    paths.reserve(column.items.size());
    for (const auto& item : column.items) {
        paths.push_back(JoinPath(column.path, item.name));
    }
    return paths;
}

void ColumnView::SetPendingInlineRenamePath(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    pendingInlineRenamePath_ = path;
}

void ColumnView::SetPendingInlineRenameCallback(std::function<void(const std::wstring&)> callback) {
    pendingInlineRenameCallback_ = std::move(callback);
}

void ColumnView::SelectAll() {
    const int pane = activePane_;
    UiaSelectionSnapshot before;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        before = CaptureUiaSelectionLocked(pane, ActiveFocusedColumnIndex());
    }
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = ActiveColumns();
        int& focusedIndex = ActiveFocusedColumnIndex();
        if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) return;
        Column& column = columns[focusedIndex];
        SelectAllItems(column.selectedIndices, column.selectionAnchor, column.focusIndex,
                       static_cast<int>(column.items.size()));
    }
    NotifyUiaSelectionTransition(before, pane);
}

void ColumnView::RefreshActiveColumn() {
    const std::wstring path = ActivePanePath();
    if (!path.empty() && engineClient_ != nullptr) {
        MarkPathLoading(path);
        engineClient_->RequestDirectory(path);
    }
}

void ColumnView::RefreshAllColumns() {
    if (engineClient_ == nullptr) return;
    std::vector<std::wstring> paths;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        const auto collect = [&paths](std::vector<Column>& columns) {
            for (const auto& column : columns) {
                if (!column.path.empty()) paths.push_back(column.path);
            }
            for (auto& column : columns) {
                if (!column.path.empty()) column.freshness.BeginRequest();
            }
        };
        collect(columns_);
        collect(columns2_);
    }
    for (const auto& path : paths) engineClient_->RequestDirectory(path);
}

// semantic-uia-core-surfaces 2.x: the real vertical-scroll clamp for one
// pane (Home clamps against the laid-out content height; filesystem panes
// against the focused column's item count). ScrollVertical and the UIA
// Scroll pattern share this single implementation.
void ColumnView::ClampVerticalScrollForPane(int pane, float delta, float viewportHeight) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return;
    if (homePane_[pane]) {
        const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
        float extraDrivesH = 0.0f;
        if (!driveMetadata_.empty()) {
            const float contentW = layout.sections.empty()
                ? (std::max)(0.0f, PaneWidth(pane, lastViewportWidth_) - 2.0f * kHomeMargin)
                : layout.sections.front().headerWidth;
            const int cols = (contentW >= 540.0f) ? 2 : 1;
            const int rows = (static_cast<int>(driveMetadata_.size()) + cols - 1) / cols;
            extraDrivesH = 48.0f + rows * (68.0f + 12.0f) + 16.0f;
        }
        const float visibleHeight = (std::max)(0.0f, viewportHeight - kBadgeHeight);
        const float maximum = (std::max)(0.0f, layout.contentHeight + extraDrivesH - visibleHeight);
        float& offset = pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
        offset = std::clamp(offset + delta, 0.0f, maximum);
        return;
    }
    auto& columns = pane == 0 ? columns_ : columns2_;
    const int focusedIndex = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
    if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) return;
    auto& col = columns[static_cast<size_t>(focusedIndex)];
    const float contentTopInset = ColumnContentTopInset(col.freshness.state);
    const float visibleHeight = (std::max)(0.0f, viewportHeight - kBadgeHeight - contentTopInset);
    float totalH = 0.0f;
    if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
        const float paneW = PaneWidth(pane, lastViewportWidth_);
        const int cols = GridColumnsForWidth(paneW);
        const int rows = (static_cast<int>(col.items.size()) + cols - 1) / cols;
        totalH = kGridPad * 2.0f + rows * (kGridTileH + kGridGap);
    } else {
        totalH = static_cast<float>(col.items.size()) * BrowseRowHeight();
    }
    const float maximum = (std::max)(0.0f, totalH - visibleHeight);
    col.verticalScrollOffset = std::clamp(col.verticalScrollOffset + delta, 0.0f, maximum);
    if (pane == 0) verticalScrollOffset_ = col.verticalScrollOffset;
    else verticalScrollOffset2_ = col.verticalScrollOffset;
}

void ColumnView::ScrollVerticalAtPoint(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth,
                                       float delta, float viewportHeight) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
    if (homePane_[pane]) {
        const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
        float extraDrivesH = 0.0f;
        if (!driveMetadata_.empty()) {
            const float contentW = layout.sections.empty()
                ? (std::max)(0.0f, PaneWidth(pane, viewportWidth) - 2.0f * kHomeMargin)
                : layout.sections.front().headerWidth;
            const int cols = (contentW >= 540.0f) ? 2 : 1;
            const int rows = (static_cast<int>(driveMetadata_.size()) + cols - 1) / cols;
            extraDrivesH = 48.0f + rows * (68.0f + 12.0f) + 16.0f;
        }
        const float visibleHeight = (std::max)(0.0f, viewportHeight - kBadgeHeight);
        const float maximum = (std::max)(0.0f, layout.contentHeight + extraDrivesH - visibleHeight);
        float& offset = pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
        offset = std::clamp(offset + delta, 0.0f, maximum);
        return;
    }
    auto& columns = pane == 0 ? columns_ : columns2_;
    if (columns.empty()) return;
    const float paneW = PaneWidth(pane, viewportWidth);
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    const float effScroll = pane == 0 ? scrollOffset : scrollOffset2_;
    int colIdx = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
    if (viewMode_ == ffprotocol::BrowseViewMode::Columns) {
        const int hitCol = ColumnIndexAtLocalXLocked(columns, localX + effScroll);
        if (hitCol >= 0 && hitCol < static_cast<int>(columns.size())) colIdx = hitCol;
    }
    if (colIdx < 0 || colIdx >= static_cast<int>(columns.size())) return;
    auto& col = columns[static_cast<size_t>(colIdx)];
    const float contentTopInset = ColumnContentTopInset(col.freshness.state);
    const float visibleHeight = (std::max)(0.0f, viewportHeight - kBadgeHeight - contentTopInset);
    float totalH = 0.0f;
    if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
        const int cols = GridColumnsForWidth(paneW);
        const int rows = (static_cast<int>(col.items.size()) + cols - 1) / cols;
        totalH = kGridPad * 2.0f + rows * (kGridTileH + kGridGap);
    } else {
        totalH = static_cast<float>(col.items.size()) * BrowseRowHeight();
    }
    const float maximum = (std::max)(0.0f, totalH - visibleHeight);
    col.verticalScrollOffset = std::clamp(col.verticalScrollOffset + delta, 0.0f, maximum);
    if (colIdx == (pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_)) {
        if (pane == 0) verticalScrollOffset_ = col.verticalScrollOffset;
        else verticalScrollOffset2_ = col.verticalScrollOffset;
    }
}

void ColumnView::ScrollVertical(float delta, float viewportHeight) {
    ClampVerticalScrollForPane(activePane_, delta, viewportHeight);
}

void ColumnView::EnsureFocusedItemVisible(float viewportHeight) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    // quick-access-home 4.x: Home uses the focused item's rect from the layout.
    // quick-access-home hardening (HOME-POST-03): a focused Clear stop uses its
    // section header's rect.
    const int pane = activePane_;
    if (homePane_[pane]) {
        const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
        float extraDrivesH = 0.0f;
        if (!driveMetadata_.empty()) {
            const float contentW = layout.sections.empty()
                ? (std::max)(0.0f, PaneWidth(pane, lastViewportWidth_) - 2.0f * kHomeMargin)
                : layout.sections.front().headerWidth;
            const int cols = (contentW >= 540.0f) ? 2 : 1;
            const int rows = (static_cast<int>(driveMetadata_.size()) + cols - 1) / cols;
            extraDrivesH = 48.0f + rows * (68.0f + 12.0f) + 16.0f;
        }
        float itemTop = 0.0f;
        float itemBottom = 0.0f;
        const int driveIdx = homeDriveFocus_[pane];
        if (driveIdx >= 0 && driveIdx < static_cast<int>(driveMetadata_.size())) {
            const float contentW = layout.sections.empty()
                ? (std::max)(0.0f, PaneWidth(pane, lastViewportWidth_) - 2.0f * kHomeMargin)
                : layout.sections.front().headerWidth;
            const int cols = (contentW >= 540.0f) ? 2 : 1;
            const float cardGap = 12.0f;
            const float cardH = 68.0f;
            const float cardsTop = layout.contentHeight + 48.0f;
            const int r = driveIdx / cols;
            itemTop = cardsTop + r * (cardH + cardGap);
            itemBottom = itemTop + cardH;
        } else {
            const HomeFocusEntry focus = pane == 0 ? homeFocus_[0] : homeFocus_[1];
            if (focus.target == HomeFocusTarget::None) return;
            if (focus.target == HomeFocusTarget::Item) {
                for (const auto& item : layout.items) {
                    if (item.globalIndex == focus.itemIndex) {
                        itemTop = item.y;
                        itemBottom = item.y + item.height;
                        break;
                    }
                }
            } else {
                const int wantedSection = focus.target == HomeFocusTarget::ClearRecentFolders
                    ? static_cast<int>(HomeSectionKind::RecentFolders)
                    : static_cast<int>(HomeSectionKind::RecentSearches);
                for (const auto& section : layout.sections) {
                    if (section.sectionIndex == wantedSection) {
                        itemTop = section.headerY;
                        itemBottom = section.headerY + section.headerHeight;
                        break;
                    }
                }
            }
        }
        if (itemTop == 0.0f && itemBottom == 0.0f) return;
        const float visibleHeight = (std::max)(0.0f, viewportHeight - kBadgeHeight);
        float& offset = pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
        if (itemTop < offset) offset = itemTop;
        else if (itemBottom > offset + visibleHeight) offset = itemBottom - visibleHeight;
        const float maximum = (std::max)(0.0f, layout.contentHeight + extraDrivesH - visibleHeight);
        offset = std::clamp(offset, 0.0f, maximum);
        return;
    }
    auto& columns = ActiveColumns();
    const int focusedIndex = ActiveFocusedColumnIndex();
    if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) return;
    Column& column = columns[focusedIndex];
    const int itemIndex = column.focusIndex;
    if (itemIndex < 0) return;
    const float visibleHeight =
        (std::max)(0.0f, viewportHeight - kBadgeHeight - ColumnContentTopInset(column.freshness.state));
    float top = 0.0f;
    float bottom = 0.0f;
    float totalH = 0.0f;
    if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
        const float paneW = PaneWidth(pane, lastViewportWidth_);
        const int cols = GridColumnsForWidth(paneW);
        const int r = itemIndex / cols;
        const int totalRows = (static_cast<int>(column.items.size()) + cols - 1) / cols;
        top = kGridPad + r * (kGridTileH + kGridGap);
        bottom = top + kGridTileH;
        totalH = kGridPad * 2.0f + totalRows * (kGridTileH + kGridGap);
    } else {
        top = static_cast<float>(itemIndex) * BrowseRowHeight();
        bottom = top + BrowseRowHeight();
        totalH = static_cast<float>(column.items.size()) * BrowseRowHeight();
    }
    float& offset = column.verticalScrollOffset;
    if (top < offset) offset = top;
    else if (bottom > offset + visibleHeight) offset = bottom - visibleHeight;
    const float maximum = (std::max)(0.0f, totalH - visibleHeight);
    offset = std::clamp(offset, 0.0f, maximum);
    if (activePane_ == 0) verticalScrollOffset_ = offset;
    else verticalScrollOffset2_ = offset;
}

void ColumnView::NavigateToPath(const std::wstring& path, const std::wstring& selectName) {
    if (path.empty()) return;
    const std::vector<std::wstring> paths = BuildNavigationPathChain(path);
    if (paths.empty()) return;
    const int pane = activePane_;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = ActiveColumns();
        int& focusedIndex = ActiveFocusedColumnIndex();
        columns.clear();
        for (const auto& columnPath : paths) {
            Column column;
            column.path = columnPath;
            columns.push_back(std::move(column));
        }
        focusedIndex = static_cast<int>(columns.size()) - 1;
        if (activePane_ == 0) verticalScrollOffset_ = 0.0f;
        else verticalScrollOffset2_ = 0.0f;
        pendingSelectionName_ = selectName;
        pendingSelectionPath_ = selectName.empty() ? std::wstring{} : paths.back();
    }
    // semantic-uia-core-surfaces 2.6: structure events fire post-lock.
    NotifyUia({UiaEventKind::StructureBulkRemoved, pane, -1, -1});
    NotifyUia({UiaEventKind::StructureBulkAdded, pane, -1, -1});
    if (engineClient_ != nullptr) {
        for (const auto& columnPath : paths) engineClient_->RequestDirectory(columnPath);
    }
}

void ColumnView::NavigateToComputerRoot() {
    const int pane = activePane_;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = ActiveColumns();
        columns.clear();
        columns.push_back(MakeComputerRootColumn());
        ActiveFocusedColumnIndex() = 0;
        if (activePane_ == 0) verticalScrollOffset_ = 0.0f;
        else verticalScrollOffset2_ = 0.0f;
        pendingSelectionName_.clear();
        pendingSelectionPath_.clear();
        hoverColumn_ = -1;
        hoverItem_ = -1;
        hoverActive_ = false;
    }
    // semantic-uia-core-surfaces 2.6: structure events fire post-lock.
    NotifyUia({UiaEventKind::StructureBulkRemoved, pane, -1, -1});
    NotifyUia({UiaEventKind::StructureBulkAdded, pane, -1, -1});
}

void ColumnView::NavigateToHierarchy(const std::wstring& fullPath, bool isDirectory) {
    if (fullPath.size() < 3) return;
    const size_t slash = fullPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    const std::wstring containingPath = fullPath.substr(0, slash);
    const std::wstring selectedName = fullPath.substr(slash + 1);
    std::vector<std::wstring> paths;
    if (containingPath.size() >= 3 && containingPath[1] == L':') {
        std::wstring current = containingPath.substr(0, 3);
        paths.push_back(current);
        size_t start = 3;
        while (start < containingPath.size()) {
            const size_t end = containingPath.find(L'\\', start);
            const std::wstring component = containingPath.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!component.empty()) {
                if (current.back() != L'\\') current += L'\\';
                current += component;
                paths.push_back(current);
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
    } else {
        paths.push_back(containingPath);
    }
    const int pane = activePane_;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = ActiveColumns();
        int& focusedIndex = ActiveFocusedColumnIndex();
        columns.clear();
        for (const auto& path : paths) {
            Column column;
            column.path = path;
            columns.push_back(std::move(column));
        }
        focusedIndex = static_cast<int>(columns.size()) - 1;
        pendingSelectionName_ = selectedName;
        pendingSelectionPath_ = paths.empty() ? std::wstring{} : paths.back();
        if (activePane_ == 0) verticalScrollOffset_ = 0.0f;
        else verticalScrollOffset2_ = 0.0f;
    }
    // semantic-uia-core-surfaces 2.6: structure events fire post-lock.
    NotifyUia({UiaEventKind::StructureBulkRemoved, pane, -1, -1});
    NotifyUia({UiaEventKind::StructureBulkAdded, pane, -1, -1});
    for (const auto& path : paths) if (engineClient_ != nullptr) engineClient_->RequestDirectory(path);
    if (isDirectory && engineClient_ != nullptr) engineClient_->RequestDirectory(fullPath);
}

void ColumnView::NavigateToHierarchy(const std::vector<std::wstring>& segments, bool isDirectory) {
    if (segments.size() < 2) return;
    std::vector<std::wstring> paths;
    std::wstring current = segments.front();
    paths.push_back(current);
    for (size_t index = 1; index + 1 < segments.size(); ++index) {
        if (!current.empty() && current.back() != L'\\') current += L'\\';
        current += segments[index];
        paths.push_back(current);
    }
    const int pane = activePane_;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        // Search results are opened in the pane that currently owns focus.
        // The old implementation always rebuilt pane 0, so activating a
        // complete result from the right pane silently changed the left pane
        // instead and left the visible right pane unchanged.
        auto& columns = ActiveColumns();
        int& focusedIndex = ActiveFocusedColumnIndex();
        columns.clear();
        for (const auto& path : paths) {
            Column column;
            column.path = path;
            columns.push_back(std::move(column));
        }
        focusedIndex = static_cast<int>(columns.size()) - 1;
        pendingSelectionName_ = segments.back();
        pendingSelectionPath_ = paths.back();
        if (activePane_ == 0) verticalScrollOffset_ = 0.0f;
        else verticalScrollOffset2_ = 0.0f;
    }
    // semantic-uia-core-surfaces 2.6: structure events fire post-lock.
    NotifyUia({UiaEventKind::StructureBulkRemoved, pane, -1, -1});
    NotifyUia({UiaEventKind::StructureBulkAdded, pane, -1, -1});
    for (const auto& path : paths) if (engineClient_ != nullptr) engineClient_->RequestDirectory(path);
    if (isDirectory && engineClient_ != nullptr) {
        std::wstring folder = paths.back();
        if (folder.back() != L'\\') folder += L'\\';
        engineClient_->RequestDirectory(folder + segments.back());
    }
}

int ColumnView::FocusedItemIndex() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto& columns = const_cast<ColumnView*>(this)->ActiveColumns();
    const int& focusedIndex = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) return -1;
    return columns[focusedIndex].focusIndex;
}

std::wstring ColumnView::ActivePanePath() const {
    return PanePath(activePane_);
}

std::wstring ColumnView::PanePath(size_t pane) const {
    // stabilize-live-uia-e2e: pane-of-drop-point destination for file drops.
    // quick-access-home 4.2: a Home pane has no filesystem path -- returning the
    // empty string keeps every downstream consumer (file ops, reconciliation,
    // address-bar seeding) safe, identical to the "This PC" root.
    if (pane >= 2 || homePane_[pane]) {
        return {};
    }
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto& columns = pane == 0 ? columns_ : columns2_;
    const int& focused = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
    if (focused < 0 || focused >= static_cast<int>(columns.size())) {
        return {};
    }
    return columns[static_cast<size_t>(focused)].path;
}

// quick-access-home 4.2: data + activation plumbing. These never touch the
// engine; the shell pushes a fresh `HomeData` and owns the activation routing.
void ColumnView::SetHomeData(const HomeData& data) {
    homeData_ = data;
    // quick-access-home hardening (HOME-POST-03): after a data refresh (e.g. a
    // Clear action emptied a section) a focus target that no longer exists must
    // not stay stranded and invisible.
    RevalidateHomeFocus();
    // semantic-uia-core-surfaces 3.4: the Home tree of both panes changed.
    NotifyUia({UiaEventKind::StructureBulkRemoved, 0, -1, -1, -1, -1, /*home=*/true});
    NotifyUia({UiaEventKind::StructureBulkAdded, 0, -1, -1, -1, -1, /*home=*/true});
    NotifyUia({UiaEventKind::StructureBulkRemoved, 1, -1, -1, -1, -1, /*home=*/true});
    NotifyUia({UiaEventKind::StructureBulkAdded, 1, -1, -1, -1, -1, /*home=*/true});
}

void ColumnView::SetHomeActivateCallback(std::function<void(const HomeActivation&)> callback) {
    homeActivateCallback_ = std::move(callback);
}

bool ColumnView::IsPaneHome(int paneIndex) const {
    if (paneIndex < 0 || paneIndex > 1) return false;
    return homePane_[paneIndex];
}

void ColumnView::SetPaneHome(int paneIndex, bool home) {
    if (paneIndex < 0 || paneIndex > 1) return;
    if (home == homePane_[paneIndex]) return;
    homePane_[paneIndex] = home;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = paneIndex == 0 ? columns_ : columns2_;
        int& focusedIndex = paneIndex == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
        // quick-access-home 4.2: entering Home discards the pane's stale column
        // model so it is never rendered or engine-refreshed while Home is shown.
        columns.clear();
        focusedIndex = 0;
        if (paneIndex == 0) { verticalScrollOffset_ = 0.0f; scrollOffset_ = 0.0f; }
        else { verticalScrollOffset2_ = 0.0f; scrollOffset2_ = 0.0f; }
    }
    if (paneIndex == 0) { homeFocus_[0] = {}; homeDriveFocus_[0] = -1; }
    else { homeFocus_[1] = {}; homeDriveFocus_[1] = -1; }
    hoverItem_ = -1;
    hoverColumn_ = -1;
    hoverActive_ = false;
    // semantic-uia-core-surfaces 2.6: the pane's children changed surface.
    NotifyUia({UiaEventKind::StructureBulkRemoved, paneIndex, -1, -1});
    NotifyUia({UiaEventKind::StructureBulkAdded, paneIndex, -1, -1});
}

// quick-access-home hardening (HOME-POST-03): drop each pane's focus when its
// target no longer exists in the fresh data (cheap; called on every data push).
void ColumnView::RevalidateHomeFocus() {
    bool focusDropped = false;
    for (int pane = 0; pane < 2; ++pane) {
        HomeFocusEntry& focus = homeFocus_[static_cast<size_t>(pane)];
        if (focus.target == HomeFocusTarget::None) continue;
        const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
        const std::vector<HomeFocusEntry> focusList = BuildHomeFocusList(layout, homeData_);
        const bool stillValid = std::find(focusList.begin(), focusList.end(), focus) != focusList.end();
        if (!stillValid) {
            focus = {};
            focusDropped = true;
        }
    }
    for (int pane = 0; pane < 2; ++pane) {
        if (homeDriveFocus_[pane] >= static_cast<int>(driveMetadata_.size())) {
            homeDriveFocus_[pane] = driveMetadata_.empty() ? -1 : static_cast<int>(driveMetadata_.size()) - 1;
            focusDropped = true;
        }
    }
    // semantic-uia-core-surfaces 3.4: a dropped focus target is a focus change.
    if (focusDropped) {
        NotifyUia({UiaEventKind::FocusChanged});
    }
}

void ColumnView::ActivateHomeFocus(const HomeFocusEntry& focus, bool openInNewTab) {
    if (homeActivateCallback_ == nullptr) return;
    if (focus.target == HomeFocusTarget::Item) {
        ActivateHomeItem(activePane_, focus.itemIndex, openInNewTab);
    } else if (focus.target == HomeFocusTarget::ClearRecentFolders ||
               focus.target == HomeFocusTarget::ClearRecentSearches) {
        // quick-access-home hardening (HOME-POST-03): Enter on a focused Clear
        // stop invokes the existing clear operation through the callback.
        HomeActivation activation;
        activation.kind = HomeActionKindForFocusTarget(focus.target);
        homeActivateCallback_(activation);
    }
}

void ColumnView::HomeActivateFocused() {
    const int pane = activePane_;
    if (!homePane_[pane]) return;
    ActivateHomeFocus(pane == 0 ? homeFocus_[0] : homeFocus_[1], false);
}

// quick-access-home 4.2: rebuild the Home layout for a pane from the current
// `homeData_` and the last known viewport. Pure + cheap; ui-v3 home 4: empty
// sections (including an empty Pinned list) emit no items and no header at
// all -- the renderer draws the first-run explanation when nothing remains.
HomeLayoutResult ColumnView::ComputeHomeLayoutForPane(int paneIndex) const {
    HomeLayoutInput input{};
    const float paneWidth = PaneWidth(paneIndex, lastViewportWidth_);
    input.viewportWidth = (std::max)(0.0f, paneWidth);
    input.viewportHeight = lastViewportHeight_;
    input.pinnedCount = static_cast<int>(homeData_.pinned.size());
    input.recentFolderCount = static_cast<int>(homeData_.recentFolders.size());
    input.recentSearchCount = static_cast<int>(homeData_.recentSearches.size());
    input.knownFolderCount = static_cast<int>(homeData_.knownFolders.size());
    input.showActions = homeData_.showActions;
    return ComputeHomeLayout(input);
}

// quick-access-home 4.2/4.4: route a Home item activation through the callback.
// The section + position map back to the owning data vector. quick-access-home
// hardening (HOME-POST-02): the pure `ComputeHomeActivation` seam rejects the
// empty-Pinned hint placeholder and any empty-path Folder destination (an
// unavailable known folder must never navigate to "This PC").
void ColumnView::ActivateHomeItem(int paneIndex, int globalIndex, bool openInNewTab) {
    if (homeActivateCallback_ == nullptr) return;
    const auto activation = ComputeHomeActivation(homeData_, ComputeHomeLayoutForPane(paneIndex),
                                                  globalIndex, openInNewTab);
    if (!activation.has_value()) return;
    homeActivateCallback_(*activation);
}

std::optional<HomeActivation> ColumnView::HitTestHomeItem(D2D1_POINT_2F clientPoint, float viewportWidth) const {
    const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
    if (!homePane_[pane]) return std::nullopt;
    const float paneWidth = PaneWidth(pane, viewportWidth);
    const float paneX = PaneOriginX(pane, viewportWidth);
    const D2D1_POINT_2F localPoint = D2D1::Point2F(clientPoint.x - paneX, clientPoint.y);
    const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
    const float vso = pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
    const int hit = ComputeHomeItemHitTest(layout, localPoint, kBadgeHeight - vso);
    if (hit >= 0) {
        return ComputeHomeActivation(homeData_, layout, hit, false);
    }
    if (!driveMetadata_.empty()) {
        const float contentW = layout.sections.empty()
            ? (std::max)(0.0f, paneWidth - 2.0f * kHomeMargin)
            : layout.sections.front().headerWidth;
        const float contentX = layout.sections.empty() ? kHomeMargin : layout.sections.front().headerX;
        const int cols = (contentW >= 540.0f) ? 2 : 1;
        const float cardGap = 12.0f;
        const float cardW = cols == 2 ? (contentW - cardGap) * 0.5f : contentW;
        const float cardH = 68.0f;
        const float cardsTop = kBadgeHeight + layout.contentHeight + 48.0f - vso;
        for (size_t di = 0; di < driveMetadata_.size(); ++di) {
            const int r = static_cast<int>(di) / cols;
            const int c = static_cast<int>(di) % cols;
            const float cx = contentX + c * (cardW + cardGap);
            const float cy = cardsTop + r * (cardH + cardGap);
            if (localPoint.x >= cx && localPoint.x < cx + cardW &&
                localPoint.y >= cy && localPoint.y < cy + cardH) {
                HomeActivation act;
                act.kind = HomeActionKind::Folder;
                act.value = driveMetadata_[di].rootPath;
                return act;
            }
        }
    }
    return std::nullopt;
}

// quick-access-home 4.5: keyboard model for the Home pane. Up/Down move across
// the deterministic focus list (grid-aware inside a section; a section-boundary
// move lands on the section's Clear stop), Left/Right between the two columns
// when the layout is two-wide, Enter activates the focused target (Ctrl+Enter =
// new tab for Folder/Search), Home/End jump to first/last focus target. Escape
// and all other keys are intentionally ignored here so the shell keeps owning
// them. quick-access-home hardening (HOME-POST-03): the Clear affordances are
// real focus targets; the empty-Pinned hint and unavailable known folders are
// not.
void ColumnView::HandleHomeKeyDown(int virtualKey) {
    const int pane = activePane_;
    HomeFocusEntry& focus = pane == 0 ? homeFocus_[0] : homeFocus_[1];
    int& driveFocus = homeDriveFocus_[pane];
    const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
    const std::vector<HomeFocusEntry> focusList = BuildHomeFocusList(layout, homeData_);
    const int driveCount = static_cast<int>(driveMetadata_.size());
    const float contentW = layout.sections.empty()
        ? (std::max)(0.0f, PaneWidth(pane, lastViewportWidth_) - 2.0f * kHomeMargin)
        : layout.sections.front().headerWidth;
    const int driveCols = (contentW >= 540.0f) ? 2 : 1;

    if (driveFocus >= 0 && driveFocus < driveCount) {
        switch (virtualKey) {
            case VK_LEFT:
                if ((driveFocus % driveCols) > 0) --driveFocus;
                break;
            case VK_RIGHT:
                if ((driveFocus % driveCols) + 1 < driveCols && driveFocus + 1 < driveCount) ++driveFocus;
                break;
            case VK_UP:
                if (driveFocus - driveCols >= 0) {
                    driveFocus -= driveCols;
                } else {
                    const HomeFocusEntry last = HomeLastFocusEntry(focusList);
                    if (last.target != HomeFocusTarget::None) {
                        driveFocus = -1;
                        focus = last;
                    }
                }
                break;
            case VK_DOWN:
                if (driveFocus + driveCols < driveCount) {
                    driveFocus += driveCols;
                } else if (driveCols == 2 && (driveFocus / driveCols) < (driveCount - 1) / driveCols) {
                    driveFocus = driveCount - 1;
                }
                break;
            case VK_HOME:
                if (!focusList.empty()) {
                    driveFocus = -1;
                    focus = HomeFirstFocusEntry(focusList);
                } else {
                    driveFocus = 0;
                }
                break;
            case VK_END:
                driveFocus = driveCount - 1;
                break;
            case VK_RETURN: {
                const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (homeActivateCallback_) {
                    HomeActivation act;
                    act.kind = HomeActionKind::Folder;
                    act.value = driveMetadata_[static_cast<size_t>(driveFocus)].rootPath;
                    act.openInNewTab = control;
                    homeActivateCallback_(act);
                }
                break;
            }
            default:
                break;
        }
        return;
    }

    switch (virtualKey) {
        case VK_UP:
            focus = HomeMoveFocusEntry(layout, focusList, focus, 0, -1);
            break;
        case VK_DOWN: {
            const HomeFocusEntry next = HomeMoveFocusEntry(layout, focusList, focus, 0, 1);
            if (driveCount > 0 && (next == focus || focusList.empty())) {
                const int lastSection = layout.sections.empty() ? -1 : layout.sections.back().sectionIndex;
                const bool atBottomSection = focusList.empty() ||
                    (focus.target == HomeFocusTarget::Item && HomeSectionOf(layout, focus.itemIndex) == lastSection) ||
                    (focus.target != HomeFocusTarget::Item && !focusList.empty() && focus == focusList.back());
                if (atBottomSection) {
                    focus = {};
                    driveFocus = 0;
                    break;
                }
            }
            focus = next;
            break;
        }
        case VK_LEFT:
            focus = HomeMoveFocusEntry(layout, focusList, focus, -1, 0);
            break;
        case VK_RIGHT:
            focus = HomeMoveFocusEntry(layout, focusList, focus, 1, 0);
            break;
        case VK_HOME:
            // quick-access-home hardening (HOME-POST-03): Home/End land on
            // items, never on a Clear stop.
            driveFocus = -1;
            focus = HomeFirstFocusEntry(focusList);
            if (focus.target == HomeFocusTarget::None && driveCount > 0) driveFocus = 0;
            break;
        case VK_END:
            if (driveCount > 0) {
                focus = {};
                driveFocus = driveCount - 1;
            } else {
                focus = HomeLastFocusEntry(focusList);
            }
            break;
        case VK_RETURN: {
            const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            ActivateHomeFocus(focus, control);
            break;
        }
        default:
            break;
    }
}

std::wstring ColumnView::RootPath() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    for (const auto& column : columns_) {
        if (!column.path.empty()) return column.path;
    }
    for (const auto& column : columns2_) {
        if (!column.path.empty()) return column.path;
    }
    return {};
}

void ColumnView::RefreshColumnFromSnapshot(Column& column,
                                           const std::map<std::wstring, ffprotocol::SnapshotDirectory>& snapshot,
                                           uint64_t generation,
                                           int pane, int columnIndex,
                                           std::vector<UiaEventNotification>& outEvents,
                                           std::wstring* outPendingRenamePath) {
    const auto* directory = FindSnapshotDirectory(snapshot, column.path);
    if (directory == nullptr) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_UI_SNAPSHOT_PATH_MISS,
                                      column.path, {}, L"ui-snapshot-path-miss", ERROR_FILE_NOT_FOUND, 0});
        if (column.freshness.HasLastKnownGood()) {
            ApplyColumnFailure(column, SnapshotFailureReason::PathMissing, generation);
        }
        return; // an initial request may not have reached the published view yet
    }
    ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                  ffprotocol::DiagnosticCode::FFDIAG_UI_SNAPSHOT_COLUMN_REFRESH,
                                  column.path, {}, L"ui-snapshot-column-refresh",
                                  0, static_cast<uint64_t>(directory->entries.size())});

    if (directory->status == ffprotocol::DirectoryEnumerationStatus::AccessDenied) {
        ApplyColumnFailure(column, SnapshotFailureReason::AccessDenied, generation);
        return;
    }
    if (directory->status == ffprotocol::DirectoryEnumerationStatus::NotFound) {
        ApplyColumnFailure(column, SnapshotFailureReason::NoLongerAvailable, generation);
        return;
    }
    if (directory->status == ffprotocol::DirectoryEnumerationStatus::IoError) {
        ApplyColumnFailure(column, SnapshotFailureReason::EnumerationFailed, generation);
        return;
    }

    if (!column.freshness.AcceptGeneration(generation)) return;
    std::vector<SelectionIdentity> previousIdentities;
    previousIdentities.reserve(column.items.size());
    for (const auto& item : column.items) {
        previousIdentities.push_back(MakeSelectionIdentity(column.path, item.name, item.volumeRowId,
                                                           item.fileIdLow, item.fileIdHigh));
    }
    const SelectionIndexState previousState{column.selectedIndices, column.selectionAnchor, column.focusIndex};
    const SelectionIdentityState previousSelection =
        CaptureSelectionIdentityState(previousIdentities, previousState);
    const std::wstring pendingName = pendingSelectionName_;
    const std::wstring pendingPath = pendingSelectionPath_;
    bool pendingApplied = false;
    column.allItems.clear();
    column.allItems.reserve(directory->entries.size());
    for (const auto& entry : directory->entries) {
        ColumnItem ci{};
        ci.name = entry.name;
        ci.isDirectory = entry.isDirectory;
        ci.sizeBytes = entry.sizeBytes;
        ci.allocatedSizeBytes = entry.allocatedSizeBytes;
        ci.allocatedSizeKnown = entry.allocatedSizeKnown;
        ci.attributes = entry.attributes;
        ci.fileIdLow = static_cast<uint64_t>(entry.fileIdLow);
        ci.fileIdHigh = static_cast<uint64_t>(entry.fileIdHigh);
        ci.volumeRowId = entry.volumeRowId;
        ci.creationTime = entry.creationTime;
        ci.lastModifiedTime = entry.lastModifiedTime;
        column.allItems.push_back(std::move(ci));
    }
    ApplyFilterAndSortLocked(column);
    std::vector<SelectionIdentity> refreshedIdentities;
    refreshedIdentities.reserve(column.items.size());
    for (const auto& item : column.items) {
        refreshedIdentities.push_back(MakeSelectionIdentity(column.path, item.name, item.volumeRowId,
                                                            item.fileIdLow, item.fileIdHigh));
    }
    const SelectionIndexState restoredState = RestoreSelectionIndexState(refreshedIdentities, previousSelection);
    column.selectedIndices = restoredState.selectedIndices;
    column.selectionAnchor = restoredState.selectionAnchor;
    column.focusIndex = restoredState.focusIndex;
    if (!pendingName.empty() && MatchesPendingSnapshotPath(column.path, pendingPath)) {
        for (int index = 0; index < static_cast<int>(column.items.size()); ++index) {
            if (_wcsicmp(column.items[index].name.c_str(), pendingName.c_str()) == 0) {
                column.selectedIndices.insert(index);
                column.selectionAnchor = index;
                column.focusIndex = index;
                pendingApplied = true;
                break;
            }
        }
    }
    if (pendingApplied) {
        pendingSelectionName_.clear();
        pendingSelectionPath_.clear();
    }
    if (!pendingInlineRenamePath_.empty() && !column.path.empty()) {
        for (int index = 0; index < static_cast<int>(column.items.size()); ++index) {
            const std::wstring candidatePath = JoinPath(column.path, column.items[static_cast<size_t>(index)].name);
            if (ffprotocol::WindowsPathEqual(candidatePath, pendingInlineRenamePath_)) {
                column.selectedIndices.clear();
                column.selectedIndices.insert(index);
                column.selectionAnchor = index;
                column.focusIndex = index;
                pendingInlineRenamePath_.clear();
                if (outPendingRenamePath != nullptr) {
                    *outPendingRenamePath = candidatePath;
                }
                break;
            }
        }
    }

    // selection-input-hardening: hover is a raw index; when the refresh
    // changed the item set, the old index now names a different row. Drop the
    // hover target for this column so the pill cannot stick to the wrong item
    // until the next mouse move.
    if (hoverColumn_ == columnIndex) {
        bool itemsChanged = previousIdentities.size() != refreshedIdentities.size();
        for (size_t i = 0; !itemsChanged && i < previousIdentities.size(); ++i) {
            itemsChanged = !SameSelectionIdentity(previousIdentities[i], refreshedIdentities[i]);
        }
        if (itemsChanged) {
            hoverColumn_ = -1;
            hoverItem_ = -1;
        }
    }

    // semantic-uia-core-surfaces 2.6: the column's children were replaced and
    // selection/focus were identity-restored; collect the notifications for
    // the caller to fire after its lock is released.
    outEvents.push_back({UiaEventKind::StructureBulkRemoved, pane, columnIndex, -1});
    outEvents.push_back({UiaEventKind::StructureBulkAdded, pane, columnIndex, -1});
    if (previousState.selectedIndices != column.selectedIndices) {
        outEvents.push_back({UiaEventKind::SelectionInvalidated, pane, columnIndex, -1});
        for (int row : column.selectedIndices) {
            if (!previousState.selectedIndices.contains(row)) {
                outEvents.push_back({UiaEventKind::ElementAddedToSelection, pane, columnIndex, row});
            }
        }
        for (int row : previousState.selectedIndices) {
            if (!column.selectedIndices.contains(row)) {
                outEvents.push_back({UiaEventKind::ElementRemovedFromSelection, pane, columnIndex, row});
            }
        }
    }
    if (previousState.focusIndex != column.focusIndex) {
        outEvents.push_back({UiaEventKind::FocusChanged, pane, columnIndex, -1});
    }
}

void ColumnView::OnSnapshotUpdated(uint64_t announcedGeneration) {
    if (!engineClient_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        for (auto& column : columns_) {
            if (!column.path.empty()) column.freshness.AnnounceGeneration(announcedGeneration);
        }
        for (auto& column : columns2_) {
            if (!column.path.empty()) column.freshness.AnnounceGeneration(announcedGeneration);
        }
    }
    auto snapshot = engineClient_->ReadSnapshotWithGeneration();
    if (!snapshot || (announcedGeneration != 0 && snapshot->generation < announcedGeneration)) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_UI_SNAPSHOT_READ_FAILED,
                                      {}, {}, L"ui-snapshot-read-failed", ERROR_INVALID_DATA,
                                      announcedGeneration});
        MarkSnapshotLoadFailed(announcedGeneration);
        return;
    }
    // semantic-uia-core-surfaces 2.6: refresh notifications are collected
    // under the lock and fired after it is released (no reentrancy).
    std::vector<UiaEventNotification> uiaEvents;
    std::wstring matchedInlineRenamePath;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        for (int columnIndex = 0; columnIndex < static_cast<int>(columns_.size()); ++columnIndex) {
            auto& column = columns_[static_cast<size_t>(columnIndex)];
            if (column.path.empty()) {
                continue; // the synthetic root (drive list) column isn't engine-backed
            }
            RefreshColumnFromSnapshot(column, snapshot->directories, snapshot->generation,
                                      0, columnIndex, uiaEvents,
                                      matchedInlineRenamePath.empty() ? &matchedInlineRenamePath : nullptr);
        }
        for (int columnIndex = 0; columnIndex < static_cast<int>(columns2_.size()); ++columnIndex) {
            auto& column = columns2_[static_cast<size_t>(columnIndex)];
            if (column.path.empty()) {
                continue;
            }
            RefreshColumnFromSnapshot(column, snapshot->directories, snapshot->generation,
                                      1, columnIndex, uiaEvents,
                                      matchedInlineRenamePath.empty() ? &matchedInlineRenamePath : nullptr);
        }
    }
    for (const auto& notification : uiaEvents) {
        NotifyUia(notification);
    }
    if (!matchedInlineRenamePath.empty()) {
        EnsureFocusedItemVisible(lastViewportHeight_);
        if (pendingInlineRenameCallback_) {
            pendingInlineRenameCallback_(matchedInlineRenamePath);
        }
    }
}

void ColumnView::OnDirectoryError(const std::wstring& path, ffprotocol::DirectoryErrorReason reason) {
    const SnapshotFailureReason failure =
        reason == ffprotocol::DirectoryErrorReason::AccessDenied
            ? SnapshotFailureReason::AccessDenied
            : (reason == ffprotocol::DirectoryErrorReason::PublishFailed
                   ? SnapshotFailureReason::PublishFailed
                   : (reason == ffprotocol::DirectoryErrorReason::EnumerationFailed
                          ? SnapshotFailureReason::EnumerationFailed
                          : SnapshotFailureReason::NoLongerAvailable));
    std::lock_guard<std::mutex> lock(columnsMutex_);
    for (auto& column : columns_) {
        if (ffprotocol::WindowsPathEqual(column.path, path)) {
            ApplyColumnFailure(column, failure);
        }
    }
    for (auto& column : columns2_) {
        if (ffprotocol::WindowsPathEqual(column.path, path)) {
            ApplyColumnFailure(column, failure);
        }
    }
}

void ColumnView::ShowUnavailableLocation(const std::wstring& displayName) {
    const int pane = activePane_;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        Column column;
        column.path = displayName.empty() ? L"Unavailable location" : displayName;
        column.freshness.Fail(SnapshotFailureReason::NoLongerAvailable);
        ActiveColumns() = {std::move(column)};
        ActiveFocusedColumnIndex() = 0;
        homePane_[pane] = false;
        homeFocus_[pane] = {};
        pendingSelectionName_.clear();
        pendingSelectionPath_.clear();
    }
    // semantic-uia-core-surfaces 2.6: structure events fire post-lock.
    NotifyUia({UiaEventKind::StructureBulkRemoved, pane, -1, -1});
    NotifyUia({UiaEventKind::StructureBulkAdded, pane, -1, -1});
}

void ColumnView::MarkSnapshotLoadFailed(uint64_t generation) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    for (auto& column : columns_) {
        if (!column.path.empty()) ApplyColumnFailure(column, SnapshotFailureReason::SnapshotLoadFailed, generation);
    }
    for (auto& column : columns2_) {
        if (!column.path.empty()) ApplyColumnFailure(column, SnapshotFailureReason::SnapshotLoadFailed, generation);
    }
}

void ColumnView::MarkPathLoading(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    for (auto& column : columns_) {
        if (ffprotocol::WindowsPathEqual(column.path, path)) column.freshness.BeginRequest();
    }
    for (auto& column : columns2_) {
        if (ffprotocol::WindowsPathEqual(column.path, path)) column.freshness.BeginRequest();
    }
}

void ColumnView::OnEngineConnectionState(EngineConnectionState state) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto apply = [state](std::vector<Column>& columns) {
        for (auto& column : columns) {
            if (column.path.empty()) continue;
            if (state == EngineConnectionState::Connected) {
                column.freshness.ResetForNewSource();
            } else if (state == EngineConnectionState::Unavailable) {
                ApplyColumnFailure(column, SnapshotFailureReason::Disconnected);
            } else if (column.freshness.HasLastKnownGood()) {
                ApplyColumnFailure(column, SnapshotFailureReason::Disconnected);
            }
        }
    };
    apply(columns_);
    apply(columns2_);
}

void ColumnView::SetEngineStatus(EngineConnectionState state, bool privilegedPathActive) {
    engineState_ = state;
    privilegedPathActive_ = privilegedPathActive;
}

void ColumnView::SetRetryEngineCallback(std::function<void()> retryEngine) {
    retryEngineCallback_ = std::move(retryEngine);
}

void ColumnView::InvalidateDeviceResources() {
    resourcesCreated_ = false; // recreated together with the next paint
    backgroundBrush_.Reset(); borderBrush_.Reset(); textBrush_.Reset(); textSecondaryBrush_.Reset();
    selectionBrush_.Reset();
    folderGlyphBrush_.Reset(); fileGlyphBrush_.Reset(); errorBrush_.Reset();
    badgeActiveBrush_.Reset(); badgeActiveTextBrush_.Reset();
    badgeDegradedBrush_.Reset(); badgeDegradedTextBrush_.Reset();
    selectionSoftBrush_.Reset(); dividerBrush_.Reset(); hoverOverlayBrush_.Reset();
    focusStrokeBrush_.Reset();
    textTertiaryBrush_.Reset(); rowSubtextBrush_.Reset(); focusedColumnFillBrush_.Reset();
    rowBrushes_.Reset(); stateBrushes_.Reset();
    textFormat_.Reset(); badgeTextFormat_.Reset(); badgeLineLayout_.Reset(); glyphFormat_.Reset();
    mdl2GlyphCache_.clear();
}

void ColumnView::SetDarkTheme(bool dark) {
    if (darkTheme_ != dark) {
        darkTheme_ = dark;
        InvalidateDeviceResources();
    }
}

float ColumnView::ColumnLeftOffsetLocked(const std::vector<Column>& columns, int columnIndex) const {
    float x = 0.0f;
    const int limit = (std::min)(columnIndex, static_cast<int>(columns.size()));
    for (int i = 0; i < limit; ++i) x += columns[static_cast<size_t>(i)].widthDip;
    return x;
}

int ColumnView::ColumnIndexAtLocalXLocked(const std::vector<Column>& columns, float localX) const {
    if (localX < 0.0f) return -1;
    float x = 0.0f;
    for (int i = 0; i < static_cast<int>(columns.size()); ++i) {
        const float nextX = x + columns[static_cast<size_t>(i)].widthDip;
        if (localX < nextX) return i;
        x = nextX;
    }
    return -1;
}

int ColumnView::GridColumnsForWidth(float paneWidth) const {
    const float usable = (std::max)(kGridTileW, paneWidth - kGridPad * 2.0f);
    return (std::max)(1, static_cast<int>((usable + kGridGap) / (kGridTileW + kGridGap)));
}

void ColumnView::ApplyFilterAndSortLocked(Column& column) {
    // Keep synthetic This PC drive list intact if allItems wasn't populated.
    if (column.allItems.empty() && !column.items.empty()) {
        column.allItems = column.items;
    }
    column.items.clear();
    column.items.reserve(column.allItems.size());
    for (const auto& item : column.allItems) {
        if (!showHidden_ && !column.path.empty() && (item.attributes & FILE_ATTRIBUTE_HIDDEN) != 0) {
            continue;
        }
        if (!quickFilter_.empty() && !ContainsInsensitive(item.name, quickFilter_)) {
            continue;
        }
        column.items.push_back(item);
    }
    const BrowseSortField field = sortField_;
    const bool desc = sortDescending_;
    const bool dirsFirst = foldersFirst_;
    const bool natural = naturalSort_;
    std::sort(column.items.begin(), column.items.end(), [&](const ColumnItem& a, const ColumnItem& b) {
        if (dirsFirst && a.isDirectory != b.isDirectory) {
            return a.isDirectory > b.isDirectory;
        }
        int cmp = 0;
        switch (field) {
            case BrowseSortField::Modified:
                if (a.lastModifiedTime != b.lastModifiedTime) {
                    cmp = a.lastModifiedTime < b.lastModifiedTime ? -1 : 1;
                }
                break;
            case BrowseSortField::Size:
                if (a.sizeBytes != b.sizeBytes) {
                    cmp = a.sizeBytes < b.sizeBytes ? -1 : 1;
                }
                break;
            case BrowseSortField::Type: {
                const std::wstring ta = FriendlyTypeLabel(a);
                const std::wstring tb = FriendlyTypeLabel(b);
                cmp = _wcsicmp(ta.c_str(), tb.c_str());
                break;
            }
            case BrowseSortField::Name:
            default:
                break;
        }
        if (cmp == 0) {
            cmp = natural ? NaturalCompareWide(a.name, b.name) : _wcsicmp(a.name.c_str(), b.name.c_str());
        }
        return desc ? (cmp > 0) : (cmp < 0);
    });
}

void ColumnView::ReapplyFilterAndSortAll() {
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto resortPane = [this](std::vector<Column>& cols) {
            for (auto& col : cols) {
                std::vector<SelectionIdentity> prevIds;
                prevIds.reserve(col.items.size());
                for (const auto& it : col.items) {
                    prevIds.push_back(MakeSelectionIdentity(col.path, it.name, it.volumeRowId, it.fileIdLow, it.fileIdHigh));
                }
                const SelectionIdentityState prevSel = CaptureSelectionIdentityState(
                    prevIds, {col.selectedIndices, col.selectionAnchor, col.focusIndex});
                ApplyFilterAndSortLocked(col);
                std::vector<SelectionIdentity> nextIds;
                nextIds.reserve(col.items.size());
                for (const auto& it : col.items) {
                    nextIds.push_back(MakeSelectionIdentity(col.path, it.name, it.volumeRowId, it.fileIdLow, it.fileIdHigh));
                }
                const auto restored = RestoreSelectionIndexState(nextIds, prevSel);
                col.selectedIndices = restored.selectedIndices;
                col.selectionAnchor = restored.selectionAnchor;
                col.focusIndex = restored.focusIndex;
            }
        };
        resortPane(columns_);
        resortPane(columns2_);
    }
    if (repaint_) repaint_();
}

void ColumnView::SetDriveMetadata(std::vector<DriveMetadata> drives) {
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        driveMetadata_ = std::move(drives);
        for (int p = 0; p < 2; ++p) {
            if (homeDriveFocus_[p] >= static_cast<int>(driveMetadata_.size())) {
                homeDriveFocus_[p] = driveMetadata_.empty() ? -1 : static_cast<int>(driveMetadata_.size()) - 1;
            }
        }
    }
    if (repaint_) repaint_();
}

void ColumnView::SetViewMode(ffprotocol::BrowseViewMode mode) {
    if (viewMode_ == mode) return;
    viewMode_ = mode;
    if (repaint_) repaint_();
}

void ColumnView::SetSort(BrowseSortField field, bool descending) {
    if (sortField_ == field && sortDescending_ == descending) return;
    sortField_ = field;
    sortDescending_ = descending;
    ReapplyFilterAndSortAll();
}

void ColumnView::SetFoldersFirst(bool foldersFirst) {
    if (foldersFirst_ == foldersFirst) return;
    foldersFirst_ = foldersFirst;
    ReapplyFilterAndSortAll();
}

void ColumnView::SetNaturalSort(bool naturalSort) {
    if (naturalSort_ == naturalSort) return;
    naturalSort_ = naturalSort;
    ReapplyFilterAndSortAll();
}

void ColumnView::SetShowHiddenFiles(bool showHidden) {
    if (showHidden_ == showHidden) return;
    showHidden_ = showHidden;
    ReapplyFilterAndSortAll();
}

void ColumnView::SetQuickFilter(const std::wstring& filter) {
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (quickFilter_ == filter) return;
        quickFilter_ = filter;
    }
    ReapplyFilterAndSortAll();
}

std::wstring ColumnView::QuickFilter() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    return quickFilter_;
}

void ColumnView::OnChar(wchar_t ch) {
    if (homePane_[activePane_]) return;
    if (ch < 0x20 || ch == 0x7F) return;
    const uint64_t now = GetTickCount64();
    if (now - typeAheadLastMs_ > 1100) {
        typeAheadBuffer_.clear();
    }
    typeAheadLastMs_ = now;
    typeAheadBuffer_.push_back(ch);
    UiaSelectionSnapshot before;
    bool jumped = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = ActiveColumns();
        const int fc = ActiveFocusedColumnIndex();
        if (fc >= 0 && fc < static_cast<int>(columns.size())) {
            before = CaptureUiaSelectionLocked(activePane_, fc);
            auto& col = columns[static_cast<size_t>(fc)];
            for (int i = 0; i < static_cast<int>(col.items.size()); ++i) {
                if (StartsWithInsensitive(col.items[static_cast<size_t>(i)].name, typeAheadBuffer_)) {
                    SelectSingle(col, i);
                    jumped = true;
                    break;
                }
            }
        }
    }
    if (jumped) {
        EnsureFocusedItemVisible(lastViewportHeight_);
        NotifyUiaSelectionTransition(before, activePane_);
    }
    if (repaint_) repaint_();
}

void ColumnView::OnDoubleClick(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) {
    if (homePane_[activePane_]) return;
    if (IsOverColumnResizeEdge(clientPoint, scrollOffset, viewportWidth)) {
        AutoFitColumnAtEdge(clientPoint, scrollOffset, viewportWidth);
        return;
    }
    if (clientPoint.y < kBadgeHeight) return;
    std::wstring folderToOpen;
    bool openFile = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        const auto& columns = ActiveColumns();
        const int fc = ActiveFocusedColumnIndex();
        if (fc >= 0 && fc < static_cast<int>(columns.size())) {
            const auto& col = columns[static_cast<size_t>(fc)];
            if (col.focusIndex >= 0 && col.focusIndex < static_cast<int>(col.items.size())) {
                const auto& item = col.items[static_cast<size_t>(col.focusIndex)];
                if (item.isDirectory) {
                    folderToOpen = JoinPath(col.path, item.name);
                } else {
                    openFile = true;
                }
            }
        }
    }
    if (!folderToOpen.empty() && viewMode_ != ffprotocol::BrowseViewMode::Columns) {
        if (navigateFolderCallback_) {
            navigateFolderCallback_(folderToOpen);
        } else {
            NavigateToPath(folderToOpen);
        }
    } else if (openFile && openFocusedItemCallback_) {
        openFocusedItemCallback_();
    }
}

std::wstring ColumnView::FolderPathAtPoint(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) const {
    if (clientPoint.y < kBadgeHeight || clientPoint.x < 0.0f || clientPoint.x >= viewportWidth) return {};
    const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
    if (homePane_[pane]) return {};
    const float paneW = PaneWidth(pane, viewportWidth);
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    const float effScroll = pane == 0 ? scrollOffset : scrollOffset2_;
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto& columns = pane == 0 ? columns_ : columns2_;
    if (columns.empty()) return {};
    int colIdx = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
    int itemIdx = -1;
    if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
        if (colIdx >= 0 && colIdx < static_cast<int>(columns.size())) {
            const auto& col = columns[static_cast<size_t>(colIdx)];
            const float relY = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) + col.verticalScrollOffset;
            if (relY >= 0.0f) itemIdx = static_cast<int>(relY / BrowseRowHeight());
        }
    } else if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
        if (colIdx >= 0 && colIdx < static_cast<int>(columns.size())) {
            const auto& col = columns[static_cast<size_t>(colIdx)];
            const int cols = GridColumnsForWidth(paneW);
            const float gx = localX - kGridPad;
            const float gy = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) - kGridPad + col.verticalScrollOffset;
            if (gx >= 0.0f && gy >= 0.0f) {
                const float stepX = kGridTileW + kGridGap;
                const float stepY = kGridTileH + kGridGap;
                const int c = static_cast<int>(gx / stepX);
                const int r = static_cast<int>(gy / stepY);
                if (c >= 0 && c < cols && (gx - c * stepX) <= kGridTileW && (gy - r * stepY) <= kGridTileH) {
                    itemIdx = r * cols + c;
                }
            }
        }
    } else {
        colIdx = ColumnIndexAtLocalXLocked(columns, localX + effScroll);
        if (colIdx >= 0 && colIdx < static_cast<int>(columns.size())) {
            const auto& col = columns[static_cast<size_t>(colIdx)];
            const float relY = clientPoint.y - kBadgeHeight - ColumnContentTopInset(col.freshness.state) + col.verticalScrollOffset;
            if (relY >= 0.0f) itemIdx = static_cast<int>(relY / BrowseRowHeight());
        }
    }
    if (colIdx >= 0 && colIdx < static_cast<int>(columns.size())) {
        const auto& col = columns[static_cast<size_t>(colIdx)];
        if (itemIdx >= 0 && itemIdx < static_cast<int>(col.items.size()) && col.items[static_cast<size_t>(itemIdx)].isDirectory) {
            return JoinPath(col.path, col.items[static_cast<size_t>(itemIdx)].name);
        }
    }
    return {};
}

void ColumnView::SetDropHoverPath(const std::wstring& path) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (dropHoverPath_ != path) {
            dropHoverPath_ = path;
            changed = true;
        }
    }
    if (changed && repaint_) repaint_();
}

void ColumnView::SetDualPaneSplitRatio(float ratio) {
    dualPaneSplitRatio_ = std::clamp(ratio, 0.2f, 0.8f);
    if (repaint_) repaint_();
}

float ColumnView::PaneOriginX(int paneIndex, float viewportWidth) const {
    if (!dualPane_ || paneIndex <= 0) return 0.0f;
    return PaneWidth(0, viewportWidth);
}

float ColumnView::PaneWidth(int paneIndex, float viewportWidth) const {
    if (viewportWidth <= 0.0f) return 0.0f;
    if (!dualPane_) return paneIndex == 0 ? viewportWidth : 0.0f;
    const float minPane = (std::min)(viewportWidth * 0.5f, 160.0f);
    const float maxPane = (std::max)(viewportWidth * 0.5f, viewportWidth - 160.0f);
    const float splitX = std::clamp(viewportWidth * std::clamp(dualPaneSplitRatio_, 0.2f, 0.8f), minPane, maxPane);
    return paneIndex == 0 ? splitX : (std::max)(0.0f, viewportWidth - splitX);
}

ColumnView::DetailsColumnsLayout ColumnView::ComputeDetailsColumnsLayout(float paneX, float paneW) const {
    DetailsColumnsLayout l{};
    l.rightGutter = paneW >= 460.0f ? 88.0f : 12.0f;
    l.sizeLeft = (std::max)(paneX + 160.0f, paneX + paneW - detailsSizeColW_ - l.rightGutter);
    l.typeLeft = (std::max)(paneX + 120.0f, l.sizeLeft - detailsTypeColW_);
    l.modLeft  = (std::max)(paneX + 100.0f, l.typeLeft - detailsModifiedColW_);
    l.showSize = paneW >= 340.0f;
    l.showType = paneW >= 480.0f;
    l.showMod  = paneW >= 620.0f;
    l.nameRight = l.showMod ? (l.modLeft - 8.0f)
        : (l.showType ? (l.typeLeft - 8.0f)
                      : (l.showSize ? (l.sizeLeft - 8.0f) : (paneX + paneW - 12.0f)));
    return l;
}

bool ColumnView::IsOverColumnResizeEdge(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) const {
    if (dualPane_ && clientPoint.y >= kBadgeHeight &&
        std::abs(clientPoint.x - PaneWidth(0, viewportWidth)) <= kColumnResizeGrabDip) {
        return true;
    }
    if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
        if (clientPoint.y < 0.0f) return false;
        const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
        if (homePane_[pane]) return false;
        const DetailsColumnsLayout l = ComputeDetailsColumnsLayout(PaneOriginX(pane, viewportWidth),
                                                                   PaneWidth(pane, viewportWidth));
        if (l.showMod && std::abs(clientPoint.x - l.modLeft) <= kColumnResizeGrabDip) return true;
        if (l.showType && std::abs(clientPoint.x - l.typeLeft) <= kColumnResizeGrabDip) return true;
        if (l.showSize && std::abs(clientPoint.x - l.sizeLeft) <= kColumnResizeGrabDip) return true;
        return false;
    }
    if (viewMode_ != ffprotocol::BrowseViewMode::Columns || clientPoint.y < kBadgeHeight) return false;
    const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
    if (homePane_[pane]) return false;
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    const float effScroll = pane == 0 ? scrollOffset : scrollOffset2_;
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto& columns = pane == 0 ? columns_ : columns2_;
    float x = -effScroll;
    for (size_t i = 0; i < columns.size(); ++i) {
        x += columns[i].widthDip;
        if (std::abs(localX - x) <= kColumnResizeGrabDip) return true;
    }
    return false;
}

bool ColumnView::BeginColumnResize(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) {
    if (dualPane_ && clientPoint.y >= kBadgeHeight &&
        std::abs(clientPoint.x - PaneWidth(0, viewportWidth)) <= kColumnResizeGrabDip) {
        draggingDualSplitter_ = true;
        resizeViewportWidth_ = viewportWidth;
        return true;
    }
    if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
        if (clientPoint.y < 0.0f) return false;
        const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
        if (homePane_[pane]) return false;
        const DetailsColumnsLayout l = ComputeDetailsColumnsLayout(PaneOriginX(pane, viewportWidth),
                                                                   PaneWidth(pane, viewportWidth));
        if (l.showMod && std::abs(clientPoint.x - l.modLeft) <= kColumnResizeGrabDip) {
            resizingDetailsCol_ = 1;
            resizeStartX_ = clientPoint.x;
            resizeStartWidth_ = detailsModifiedColW_;
            return true;
        }
        if (l.showType && std::abs(clientPoint.x - l.typeLeft) <= kColumnResizeGrabDip) {
            resizingDetailsCol_ = 2;
            resizeStartX_ = clientPoint.x;
            resizeStartWidth_ = detailsTypeColW_;
            return true;
        }
        if (l.showSize && std::abs(clientPoint.x - l.sizeLeft) <= kColumnResizeGrabDip) {
            resizingDetailsCol_ = 3;
            resizeStartX_ = clientPoint.x;
            resizeStartWidth_ = detailsSizeColW_;
            return true;
        }
        return false;
    }
    if (viewMode_ != ffprotocol::BrowseViewMode::Columns || clientPoint.y < kBadgeHeight) return false;
    const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
    if (homePane_[pane]) return false;
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    const float effScroll = pane == 0 ? scrollOffset : scrollOffset2_;
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto& columns = pane == 0 ? columns_ : columns2_;
    float x = -effScroll;
    for (size_t i = 0; i < columns.size(); ++i) {
        x += columns[i].widthDip;
        if (std::abs(localX - x) <= kColumnResizeGrabDip) {
            resizingColumnIndex_ = static_cast<int>(i);
            resizingPane_ = pane;
            resizeStartX_ = clientPoint.x;
            resizeStartWidth_ = columns[i].widthDip;
            return true;
        }
    }
    return false;
}

void ColumnView::UpdateColumnResize(D2D1_POINT_2F clientPoint) {
    if (draggingDualSplitter_) {
        const float vw = (std::max)(1.0f, resizeViewportWidth_);
        dualPaneSplitRatio_ = std::clamp(clientPoint.x / vw, 0.2f, 0.8f);
        if (repaint_) repaint_();
        return;
    }
    if (resizingDetailsCol_ > 0) {
        const float delta = clientPoint.x - resizeStartX_;
        if (resizingDetailsCol_ == 1) {
            detailsModifiedColW_ = std::clamp(resizeStartWidth_ - delta, 80.0f, 320.0f);
        } else if (resizingDetailsCol_ == 2) {
            detailsTypeColW_ = std::clamp(resizeStartWidth_ - delta, 70.0f, 260.0f);
        } else if (resizingDetailsCol_ == 3) {
            detailsSizeColW_ = std::clamp(resizeStartWidth_ - delta, 64.0f, 220.0f);
        }
        if (repaint_) repaint_();
        return;
    }
    if (resizingColumnIndex_ < 0) return;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = resizingPane_ == 0 ? columns_ : columns2_;
        if (resizingColumnIndex_ < static_cast<int>(columns.size())) {
            columns[static_cast<size_t>(resizingColumnIndex_)].widthDip =
                std::clamp(resizeStartWidth_ + (clientPoint.x - resizeStartX_),
                           kMinColumnWidthDip, kMaxColumnWidthDip);
        }
    }
    if (repaint_) repaint_();
}

void ColumnView::EndColumnResize() {
    resizingColumnIndex_ = -1;
    resizingDetailsCol_ = -1;
    draggingDualSplitter_ = false;
}

void ColumnView::AutoFitColumnAtEdge(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) {
    if (dualPane_ && clientPoint.y >= kBadgeHeight &&
        std::abs(clientPoint.x - PaneWidth(0, viewportWidth)) <= kColumnResizeGrabDip) {
        dualPaneSplitRatio_ = 0.5f;
        if (repaint_) repaint_();
        return;
    }
    if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
        const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
        if (homePane_[pane]) return;
        const DetailsColumnsLayout l = ComputeDetailsColumnsLayout(PaneOriginX(pane, viewportWidth),
                                                                   PaneWidth(pane, viewportWidth));
        if (l.showMod && std::abs(clientPoint.x - l.modLeft) <= kColumnResizeGrabDip) {
            detailsModifiedColW_ = 148.0f;
            if (repaint_) repaint_();
        } else if (l.showType && std::abs(clientPoint.x - l.typeLeft) <= kColumnResizeGrabDip) {
            detailsTypeColW_ = 118.0f;
            if (repaint_) repaint_();
        } else if (l.showSize && std::abs(clientPoint.x - l.sizeLeft) <= kColumnResizeGrabDip) {
            detailsSizeColW_ = 96.0f;
            if (repaint_) repaint_();
        }
        return;
    }
    if (viewMode_ != ffprotocol::BrowseViewMode::Columns) return;
    const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
    if (homePane_[pane]) return;
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    const float effScroll = pane == 0 ? scrollOffset : scrollOffset2_;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = pane == 0 ? columns_ : columns2_;
        float x = -effScroll;
        for (size_t i = 0; i < columns.size(); ++i) {
            x += columns[i].widthDip;
            if (std::abs(localX - x) <= kColumnResizeGrabDip) {
                size_t maxChars = 12;
                for (const auto& item : columns[i].items) {
                    maxChars = (std::max)(maxChars, item.name.size());
                }
                columns[i].widthDip = std::clamp(64.0f + static_cast<float>(maxChars) * 7.8f,
                                                 kMinColumnWidthDip, kMaxColumnWidthDip);
                break;
            }
        }
    }
    if (repaint_) repaint_();
}

bool ColumnView::BeginMarquee(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) {
    if (clientPoint.y < kBadgeHeight || homePane_[activePane_]) return false;
    const int pane = (dualPane_ && clientPoint.x >= PaneWidth(0, viewportWidth)) ? 1 : 0;
    if (homePane_[pane]) return false;
    const float localX = clientPoint.x - PaneOriginX(pane, viewportWidth);
    const float effScroll = pane == 0 ? scrollOffset : scrollOffset2_;
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto& columns = pane == 0 ? columns_ : columns2_;
    if (columns.empty()) return false;
    int colIdx = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
    if (viewMode_ == ffprotocol::BrowseViewMode::Columns) {
        const int hitCol = ColumnIndexAtLocalXLocked(columns, localX + effScroll);
        if (hitCol >= 0) colIdx = hitCol;
    }
    if (colIdx < 0 || colIdx >= static_cast<int>(columns.size())) return false;
    marqueeActive_ = true;
    marqueePane_ = pane;
    marqueeColumn_ = colIdx;
    marqueeStart_ = clientPoint;
    marqueeCurrent_ = clientPoint;
    return true;
}

void ColumnView::UpdateMarquee(D2D1_POINT_2F clientPoint, float scrollOffset, float viewportWidth) {
    if (!marqueeActive_) return;
    marqueeCurrent_ = clientPoint;
    const float left = (std::min)(marqueeStart_.x, marqueeCurrent_.x);
    const float right = (std::max)(marqueeStart_.x, marqueeCurrent_.x);
    const float top = (std::min)(marqueeStart_.y, marqueeCurrent_.y);
    const float bottom = (std::max)(marqueeStart_.y, marqueeCurrent_.y);
    const float paneW = PaneWidth(marqueePane_, viewportWidth);
    const float paneX = PaneOriginX(marqueePane_, viewportWidth);
    const float effScroll = marqueePane_ == 0 ? scrollOffset : scrollOffset2_;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = marqueePane_ == 0 ? columns_ : columns2_;
        if (marqueeColumn_ >= 0 && marqueeColumn_ < static_cast<int>(columns.size())) {
            auto& col = columns[static_cast<size_t>(marqueeColumn_)];
            col.selectedIndices.clear();
            const float topInset = ColumnContentTopInset(col.freshness.state);
            const float rowH = BrowseRowHeight();
            if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
                const int gridCols = GridColumnsForWidth(paneW);
                for (int i = 0; i < static_cast<int>(col.items.size()); ++i) {
                    const int r = i / gridCols;
                    const int c = i % gridCols;
                    const float tx = paneX + kGridPad + c * (kGridTileW + kGridGap);
                    const float ty = kBadgeHeight + topInset + kGridPad + r * (kGridTileH + kGridGap) - col.verticalScrollOffset;
                    if (tx + kGridTileW >= left && tx <= right && ty + kGridTileH >= top && ty <= bottom) {
                        col.selectedIndices.insert(i);
                        col.focusIndex = i;
                    }
                }
            } else {
                const float colX = viewMode_ == ffprotocol::BrowseViewMode::Columns
                    ? paneX + ColumnLeftOffsetLocked(columns, marqueeColumn_) - effScroll
                    : paneX;
                const float colW = viewMode_ == ffprotocol::BrowseViewMode::Columns
                    ? col.widthDip : paneW;
                if (colX + colW >= left && colX <= right) {
                    for (int i = 0; i < static_cast<int>(col.items.size()); ++i) {
                        const float ry = kBadgeHeight + topInset + i * rowH - col.verticalScrollOffset;
                        if (ry + rowH >= top && ry <= bottom) {
                            col.selectedIndices.insert(i);
                            col.focusIndex = i;
                        }
                    }
                }
            }
            if (!col.selectedIndices.empty()) col.selectionAnchor = *col.selectedIndices.begin();
        }
    }
    if (repaint_) repaint_();
}

void ColumnView::EndMarquee() {
    if (!marqueeActive_) return;
    marqueeActive_ = false;
    if (repaint_) repaint_();
}

bool ColumnView::FocusedItemEditRect(float scrollOffset, float viewportWidth, D2D1_RECT_F& outRect) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (homePane_[activePane_]) return false;
    const auto& columns = ActiveColumns();
    const int fc = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    if (fc < 0 || fc >= static_cast<int>(columns.size())) return false;
    const auto& col = columns[static_cast<size_t>(fc)];
    if (col.focusIndex < 0 || col.focusIndex >= static_cast<int>(col.items.size())) return false;
    const float paneW = PaneWidth(activePane_, viewportWidth);
    const float paneX = PaneOriginX(activePane_, viewportWidth);
    const float topInset = ColumnContentTopInset(col.freshness.state);
    if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
        const int gridCols = GridColumnsForWidth(paneW);
        const int r = col.focusIndex / gridCols;
        const int c = col.focusIndex % gridCols;
        const float tx = paneX + kGridPad + c * (kGridTileW + kGridGap);
        const float ty = kBadgeHeight + topInset + kGridPad + r * (kGridTileH + kGridGap) - col.verticalScrollOffset;
        outRect = D2D1::RectF(tx + 4.0f, ty + kGridTileH - 36.0f, tx + kGridTileW - 4.0f, ty + kGridTileH - 6.0f);
        return true;
    }
    const float rowH = BrowseRowHeight();
    const float ry = kBadgeHeight + topInset + col.focusIndex * rowH - col.verticalScrollOffset;
    if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
        const DetailsColumnsLayout l = ComputeDetailsColumnsLayout(paneX, paneW);
        const float nameRight = (std::max)(paneX + 120.0f, l.nameRight);
        outRect = D2D1::RectF(paneX + 34.0f, ry + 3.0f, nameRight, ry + rowH - 3.0f);
        return true;
    }
    const float effScroll = activePane_ == 0 ? scrollOffset : scrollOffset2_;
    const float colX = paneX + ColumnLeftOffsetLocked(columns, fc) - effScroll;
    outRect = D2D1::RectF(colX + 28.0f, ry + 3.0f, colX + col.widthDip - 8.0f, ry + rowH - 3.0f);
    return true;
}

size_t ColumnView::ActiveItemCount() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (homePane_[activePane_]) return 0;
    const auto& columns = ActiveColumns();
    const int fc = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    if (fc < 0 || fc >= static_cast<int>(columns.size())) return 0;
    return columns[static_cast<size_t>(fc)].items.size();
}

std::wstring ColumnView::ActiveStatusSummary() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (homePane_[activePane_]) return L"Quick Access";
    const auto& columns = ActiveColumns();
    const int fc = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    const size_t shown = (fc >= 0 && fc < static_cast<int>(columns.size()))
        ? columns[static_cast<size_t>(fc)].items.size() : 0;
    std::wstring summary = std::to_wstring(shown) + (shown == 1 ? L" item" : L" items");
    const wchar_t* sortLabel = sortField_ == BrowseSortField::Modified ? L"Modified"
        : sortField_ == BrowseSortField::Size ? L"Size"
        : sortField_ == BrowseSortField::Type ? L"Type" : L"Name";
    summary += L"  \u2022  ";
    summary += sortLabel;
    summary += sortDescending_ ? L" \u25BE" : L" \u25B4";
    if (!quickFilter_.empty()) {
        summary += L"  \u2022  Filter: \"" + quickFilter_ + L"\"";
    }
    return summary;
}

float ColumnView::ContentWidth() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (homePane_[activePane_] || viewMode_ != ffprotocol::BrowseViewMode::Columns) {
        return lastViewportWidth_ > 0.0f ? PaneWidth(activePane_, lastViewportWidth_) : 0.0f;
    }
    const auto& columns = const_cast<ColumnView*>(this)->ActiveColumns();
    float sum = 0.0f;
    for (const auto& c : columns) sum += c.widthDip;
    return sum;
}

float ColumnView::PaneContentWidth(int paneIndex) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (paneIndex < 0 || paneIndex > 1) return 0.0f;
    if (homePane_[paneIndex] || viewMode_ != ffprotocol::BrowseViewMode::Columns) {
        return lastViewportWidth_ > 0.0f ? PaneWidth(paneIndex, lastViewportWidth_) : 0.0f;
    }
    const auto& columns = paneIndex == 0 ? columns_ : columns2_;
    float sum = 0.0f;
    for (const auto& c : columns) sum += c.widthDip;
    return sum;
}

int ColumnView::FocusedColumnIndex() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const int& focusedIndex = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    return focusedIndex;
}

std::optional<FileDescriptor> ColumnView::CurrentSelection() const {
    SelectionSummary summary = CurrentSelectionSummary();
    if (summary.items.size() != 1) {
        return std::nullopt;
    }
    return summary.items.front();
}

SelectionSummary ColumnView::CurrentSelectionSummary() const {
    SelectionSummary summary;
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto& columns = const_cast<ColumnView*>(this)->ActiveColumns();
    const int& focusedIndex = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) {
        return summary;
    }
    const Column& column = columns[focusedIndex];
    for (int index : column.selectedIndices) {
        if (index < 0 || index >= static_cast<int>(column.items.size())) {
            continue;
        }
        const ColumnItem& item = column.items[index];
        summary.items.push_back({JoinPath(column.path, item.name), item.sizeBytes,
                                  item.allocatedSizeBytes, item.allocatedSizeKnown,
                                  0, // maxBytes: provider default (Column View carries no preview limit)
                                  item.attributes, item.isDirectory,
                                  item.fileIdLow, item.fileIdHigh, item.volumeRowId});
        if (!item.isDirectory) summary.knownSizeBytes += item.sizeBytes;
    }
    return summary;
}

#ifdef _DEBUG
SelectionDiagnostics ColumnView::CurrentSelectionDiagnostics() const {
    SelectionDiagnostics diagnostics;
    const std::vector<std::wstring> operationTargets = ActiveSelectionPaths();
    if (!operationTargets.empty()) diagnostics.operationTarget = operationTargets.front();
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const auto& columns = const_cast<ColumnView*>(this)->ActiveColumns();
    const int& focusedIndex = const_cast<ColumnView*>(this)->ActiveFocusedColumnIndex();
    if (focusedIndex < 0 || focusedIndex >= static_cast<int>(columns.size())) {
        return diagnostics;
    }

    const Column& column = columns[focusedIndex];
    diagnostics.activePath = column.path;
    diagnostics.visibleItemNames.reserve(column.items.size());
    for (const auto& item : column.items) diagnostics.visibleItemNames.push_back(item.name);
    const auto makeIdentity = [&column](int itemIndex) {
        const ColumnItem& item = column.items[static_cast<size_t>(itemIndex)];
        return MakeSelectionIdentity(column.path, item.name, item.volumeRowId,
                                     item.fileIdLow, item.fileIdHigh);
    };
    for (const int index : column.selectedIndices) {
        if (index >= 0 && index < static_cast<int>(column.items.size())) {
            diagnostics.selectedIndex = index;
            diagnostics.selectedIdentity = makeIdentity(index);
            break;
        }
    }
    if (column.focusIndex >= 0 && column.focusIndex < static_cast<int>(column.items.size())) {
        diagnostics.focusedIndex = column.focusIndex;
        diagnostics.focusedIdentity = makeIdentity(column.focusIndex);
    }
    return diagnostics;
}
#endif

std::wstring ColumnView::CurrentPath() const {
    const std::wstring path = ActivePanePath();
    return path.empty() ? L"Computer" : path;
}

bool ColumnView::IsMdl2GlyphMapped(wchar_t glyph) const {
    if (glyph == L'\0') return false;
    const auto it = mdl2GlyphCache_.find(glyph);
    if (it != mdl2GlyphCache_.end()) return it->second;
    bool mapped = false;
    HDC dc = GetDC(uiaGeometry_.hwnd);
    if (dc != nullptr) {
        const wchar_t* iconFont = ffui::ResolveUiIconFontFamily();
        HFONT font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH, iconFont);
        if (font != nullptr) {
            HFONT oldFont = static_cast<HFONT>(SelectObject(dc, font));
            wchar_t face[64]{};
            GetTextFaceW(dc, static_cast<int>(std::size(face)), face);
            if (_wcsicmp(face, iconFont) == 0) {
                wchar_t codes[3] = {glyph, L'\uF8FF', L'\0'};
                WORD indices[2]{0xFFFF, 0xFFFF};
                const DWORD got = GetGlyphIndicesW(dc, codes, 2, indices, GGI_MARK_NONEXISTING_GLYPHS);
                mapped = (got == 2 && indices[0] != 0xFFFF && indices[0] != 0 && indices[0] != indices[1]);
            }
            SelectObject(dc, oldFont);
            DeleteObject(font);
        }
        ReleaseDC(uiaGeometry_.hwnd, dc);
    }
    mdl2GlyphCache_[glyph] = mapped;
    return mapped;
}

void ColumnView::EnsureCreated(ID2D1DeviceContext* context, IDWriteFactory* dwriteFactory) {
    if (resourcesCreated_) {
        return;
    }
    const bool highContrast = ffui::UiSystemHighContrast();
    resourcesHighContrast_ = highContrast;
    const ffui::UiTheme theme = ffui::GetUiTheme(darkTheme_);
    const D2D1_COLOR_F bgCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOW)) : theme.background;
    const D2D1_COLOR_F borderCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.border;
    const D2D1_COLOR_F textCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.text;
    const D2D1_COLOR_F secondaryCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textSecondary;
    const D2D1_COLOR_F tertiaryCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textTertiary;
    const D2D1_COLOR_F selCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.accent;
    const D2D1_COLOR_F softCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.selectionSoft;
    const D2D1_COLOR_F divCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.dividerSubtle;
    const D2D1_COLOR_F focusCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.focusStroke;
    const D2D1_COLOR_F colFillCol = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOW)) : theme.surfaceSubtle;

    context->CreateSolidColorBrush(bgCol, &backgroundBrush_);
    context->CreateSolidColorBrush(borderCol, &borderBrush_);
    context->CreateSolidColorBrush(textCol, &textBrush_);
    context->CreateSolidColorBrush(secondaryCol, &textSecondaryBrush_);
    context->CreateSolidColorBrush(selCol, &selectionBrush_);
    context->CreateSolidColorBrush(highContrast ? textCol : theme.folderGlyph, &folderGlyphBrush_);
    context->CreateSolidColorBrush(highContrast ? textCol : theme.fileGlyph, &fileGlyphBrush_);
    context->CreateSolidColorBrush(highContrast ? textCol : theme.error, &errorBrush_);
    context->CreateSolidColorBrush(highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_BTNFACE)) : theme.badgeActiveBg, &badgeActiveBrush_);
    context->CreateSolidColorBrush(highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_BTNTEXT)) : theme.badgeActiveText, &badgeActiveTextBrush_);
    context->CreateSolidColorBrush(highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_BTNFACE)) : theme.badgeDegradedBg, &badgeDegradedBrush_);
    context->CreateSolidColorBrush(highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_BTNTEXT)) : theme.badgeDegradedText, &badgeDegradedTextBrush_);
    context->CreateSolidColorBrush(softCol, &selectionSoftBrush_);
    context->CreateSolidColorBrush(divCol, &dividerBrush_);
    context->CreateSolidColorBrush(theme.hoverOverlay, &hoverOverlayBrush_);
    // quick-access-home 4.3: first consumer of the previously-unused focusStroke token.
    context->CreateSolidColorBrush(focusCol, &focusStrokeBrush_);
    // ui-v3 column-view: quiet tertiary text + the focused-column surface lift.
    context->CreateSolidColorBrush(tertiaryCol, &textTertiaryBrush_);
    context->CreateSolidColorBrush(colFillCol, &focusedColumnFillBrush_);

    dwriteFactory->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        ffui::UiTypeSize(ffui::UiTypeRole::Body), L"", &textFormat_);
    if (textFormat_) textFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    dwriteFactory->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        ffui::UiTypeSize(ffui::UiTypeRole::Caption), L"", &badgeTextFormat_);
    dwriteFactory->CreateTextFormat(
        ffui::ResolveUiIconFontFamily(dwriteFactory), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, ffui::UiMetrics::kIconSize, L"", &glyphFormat_);
    if (glyphFormat_) {
        glyphFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        glyphFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        glyphFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    resourcesCreated_ = true;
}

void ColumnView::DrawThinScrollbar(ID2D1DeviceContext* context, float trackRight, float trackTop,
                                   float trackHeight, float contentHeight, float scrollOffset,
                                   const ffui::UiTheme& theme, bool highContrast) {
    if (highContrast || contentHeight <= trackHeight + 1.0f || trackHeight < 24.0f) return;
    const float ratio = trackHeight / contentHeight;
    const float thumbH = (std::max)(24.0f, trackHeight * ratio);
    const float maxScroll = (std::max)(1.0f, contentHeight - trackHeight);
    const float thumbY = trackTop + (trackHeight - thumbH) * std::clamp(scrollOffset / maxScroll, 0.0f, 1.0f);
    D2D1_RECT_F thumb = D2D1::RectF(trackRight - 6.0f, thumbY + 2.0f, trackRight - 2.0f, thumbY + thumbH - 2.0f);
    D2D1_COLOR_F thumbCol = theme.textTertiary;
    thumbCol.a = 0.45f;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    if (SUCCEEDED(context->CreateSolidColorBrush(thumbCol, &brush)) && brush) {
        ffui::UiFillRoundedRect(context, thumb, brush.Get(), 2.0f);
    }
}

void ColumnView::RenderDetailsPane(ID2D1DeviceContext* context, IDWriteFactory* dwriteFactory,
                                   const std::vector<Column>& columns, int focusedColumnIndex,
                                   float paneX, float paneWidth, float viewportHeight, bool isActivePane,
                                   const ffui::UiTheme& theme, bool highContrast, bool lingerFade) {
    context->PushAxisAlignedClip(D2D1::RectF(paneX, kBadgeHeight,
        paneX + (std::max)(0.0f, paneWidth), (std::max)(kBadgeHeight, viewportHeight)),
        D2D1_ANTIALIAS_MODE_ALIASED);
    if (focusedColumnIndex < 0 || focusedColumnIndex >= static_cast<int>(columns.size())) {
        context->PopAxisAlignedClip();
        return;
    }
    const Column& column = columns[static_cast<size_t>(focusedColumnIndex)];
    const float rowHeight = BrowseRowHeight();
    const float iconSize = ffui::GetUiDensity(ffui::gUiDensityProfile).iconSize;
    EnsureHomeFormats(dwriteFactory);
    IDWriteTextFormat* captionFmt = HomeFormats().caption ? HomeFormats().caption.Get() : textFormat_.Get();

    if (column.freshness.state == SnapshotViewState::Unavailable) {
        D2D1_RECT_F panelRect = D2D1::RectF(paneX + 16.0f, kBadgeHeight + 16.0f,
                                            paneX + paneWidth - 16.0f, viewportHeight - 16.0f);
        ffui::DrawUiStatePanel(context, panelRect, badgeTextFormat_.Get(),
                               UnavailableTitle(column.freshness.failure),
                               textFormat_.Get(), UnavailableMessage(column).c_str(),
                               theme, highContrast, &stateBrushes_, dwriteFactory);
        context->PopAxisAlignedClip();
        return;
    }

    float contentTop = kBadgeHeight;
    if (column.freshness.state == SnapshotViewState::Loading ||
        column.freshness.state == SnapshotViewState::StaleWithError) {
        const std::wstring msg = StatusMessage(column);
        context->DrawText(msg.c_str(), static_cast<UINT32>(msg.size()), textFormat_.Get(),
                          D2D1::RectF(paneX + 12.0f, kBadgeHeight + 4.0f, paneX + paneWidth - 12.0f, kBadgeHeight + 24.0f),
                          column.freshness.state == SnapshotViewState::StaleWithError ? errorBrush_.Get() : textSecondaryBrush_.Get());
        contentTop += ColumnContentTopInset(column.freshness.state);
    }

    if (column.items.empty()) {
        const wchar_t* title = column.freshness.state == SnapshotViewState::Loading ? L"Loading\u2026"
            : (!quickFilter_.empty() ? L"No matching items" : L"Empty folder");
        const wchar_t* body = !quickFilter_.empty()
            ? L"No items in this folder match the current filter."
            : L"This location contains no items.";
        ffui::DrawUiStatePanel(context,
                               D2D1::RectF(paneX + 16.0f, contentTop + 16.0f, paneX + paneWidth - 16.0f, viewportHeight - 16.0f),
                               badgeTextFormat_.Get(), title, textFormat_.Get(), body,
                               theme, highContrast, &stateBrushes_, dwriteFactory);
        context->PopAxisAlignedClip();
        return;
    }

    const DetailsColumnsLayout detCols = ComputeDetailsColumnsLayout(paneX, paneWidth);
    const float sizeLeft = detCols.sizeLeft;
    const float typeLeft = detCols.typeLeft;
    const float modLeft  = detCols.modLeft;
    const bool showSize = detCols.showSize;
    const bool showType = detCols.showType;
    const bool showMod  = detCols.showMod;
    const float nameRight = detCols.nameRight;

    std::wstring cutPathBuffer;
    const float vso = column.verticalScrollOffset;
    const bool isComputerRoot = column.path.empty();
    for (int r = 0; r < static_cast<int>(column.items.size()); ++r) {
        const float y = contentTop + r * rowHeight - vso;
        if (y + rowHeight < contentTop || y > viewportHeight) continue;
        const ColumnItem& item = column.items[static_cast<size_t>(r)];
        const bool isHidden = !isComputerRoot && (item.attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
        bool cutRow = false;
        bool isDropHover = false;
        if (!column.path.empty()) {
            AppendColumnItemPath(cutPathBuffer, column.path, item.name);
            if (!cutPathSet_.empty()) cutRow = PathIsInCutSet(cutPathSet_, cutPathBuffer);
            if (!dropHoverPath_.empty() && item.isDirectory &&
                _wcsicmp(dropHoverPath_.c_str(), cutPathBuffer.c_str()) == 0) {
                isDropHover = true;
            }
        }
        const bool isSelected = column.selectedIndices.contains(r);
        const ffui::UiVisualState rowState =
            !isSelected ? ffui::UiVisualState::Rest
                        : (isActivePane ? ffui::UiVisualState::SelectedFocused
                                        : ffui::UiVisualState::SelectedUnfocused);
        const ffui::UiRowPalette palette = ffui::ResolveUiRowPalette(theme, rowState, highContrast);
        const D2D1_RECT_F rowRect = D2D1::RectF(paneX + 6.0f, y + 1.0f, paneX + paneWidth - 10.0f, y + rowHeight - 1.0f);

        if (rowState != ffui::UiVisualState::Rest) {
            ffui::DrawUiStateFill(context, rowRect, palette, ffui::UiMetrics::kRadiusSmall, &rowBrushes_);
        } else if ((r % 2) == 1 && !highContrast) {
            D2D1_COLOR_F stripe = theme.surfaceSubtle;
            stripe.a = 0.40f;
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> stripeBrush;
            if (SUCCEEDED(context->CreateSolidColorBrush(stripe, &stripeBrush)) && stripeBrush) {
                context->FillRectangle(rowRect, stripeBrush.Get());
            }
        }
        const bool hoverRow = isActivePane && hoverColumn_ == focusedColumnIndex && hoverItem_ == r &&
                              !isSelected && (hoverActive_ || lingerFade);
        if (hoverRow && !highContrast) {
            const float alpha = hoverOpacity_.Value();
            if (alpha > 0.001f) {
                D2D1_COLOR_F transparentOverlay = theme.hoverOverlay;
                transparentOverlay.a = 0.0f;
                ffui::UiFillHoverOverlay(context, rowRect, ffui::UiMetrics::kRadiusSmall,
                                         ffui::UiLerpColor(transparentOverlay, theme.hoverOverlay, alpha),
                                         &hoverOverlayBrush_);
            }
        }
        if (isDropHover && !highContrast && focusStrokeBrush_) {
            D2D1_ROUNDED_RECT rr{rowRect, ffui::UiMetrics::kRadiusSmall, ffui::UiMetrics::kRadiusSmall};
            context->DrawRoundedRectangle(&rr, focusStrokeBrush_.Get(), 2.0f);
        }

        // Icon
        const std::wstring iconKey = item.isDirectory ? std::wstring(ffui::FolderKey())
                                                      : ffui::IconKeyForExtension(FileExtensionOf(item.name));
        if (iconCache_) iconCache_->Prefetch(iconKey);
        const float iconX = paneX + 12.0f;
        const float iconY = y + (rowHeight - iconSize) * 0.5f;
        const float iconAlpha = (cutRow || isHidden) ? 0.50f : 1.0f;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> icon;
        if (iconCache_ && iconCache_->Get(context, iconKey, icon.GetAddressOf()) && icon) {
            context->DrawBitmap(icon.Get(), D2D1::RectF(iconX, iconY, iconX + iconSize, iconY + iconSize),
                                iconAlpha, D2D1_INTERPOLATION_MODE_LINEAR);
        } else {
            context->FillRectangle(D2D1::RectF(iconX + 3.0f, iconY + 3.0f, iconX + iconSize - 3.0f, iconY + iconSize - 3.0f),
                                   item.isDirectory ? folderGlyphBrush_.Get() : fileGlyphBrush_.Get());
        }

        const DriveMetadata* driveMeta = isComputerRoot ? FindDriveMetadataForPath(driveMetadata_, item.name) : nullptr;
        const std::wstring displayName = driveMeta ? driveMeta->DisplayName() : item.name;
        const D2D1_COLOR_F primaryColor = (cutRow || isHidden) && rowState != ffui::UiVisualState::SelectedFocused
            ? (highContrast ? palette.text : theme.textDisabled) : palette.text;
        const D2D1_COLOR_F secondaryColor = rowState == ffui::UiVisualState::SelectedFocused
            ? palette.text
            : (highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textSecondary);

        if (SUCCEEDED(ffui::UiEnsureSolidBrush(context, primaryColor, &rowBrushes_.text))) {
            DrawRowLabel(context, dwriteFactory, textFormat_.Get(), displayName.c_str(),
                         static_cast<UINT32>(displayName.size()),
                         D2D1::RectF(iconX + iconSize + 8.0f, y, nameRight, y + rowHeight),
                         rowBrushes_.text.Get());
        }
        if (SUCCEEDED(ffui::UiEnsureSolidBrush(context, secondaryColor, &rowSubtextBrush_))) {
            if (showMod) {
                const std::wstring modStr = driveMeta && driveMeta->spaceKnown
                    ? (ffui::FormatSize(driveMeta->freeBytes) + L" free")
                    : FormatModifiedShort(item.lastModifiedTime);
                DrawRowLabel(context, dwriteFactory, captionFmt, modStr.c_str(), static_cast<UINT32>(modStr.size()),
                             D2D1::RectF(modLeft, y, typeLeft - 8.0f, y + rowHeight), rowSubtextBrush_.Get());
            }
            if (showType) {
                const std::wstring typeStr = driveMeta
                    ? (driveMeta->fileSystem.empty() ? L"Drive" : driveMeta->fileSystem)
                    : FriendlyTypeLabel(item);
                DrawRowLabel(context, dwriteFactory, captionFmt, typeStr.c_str(), static_cast<UINT32>(typeStr.size()),
                             D2D1::RectF(typeLeft, y, sizeLeft - 8.0f, y + rowHeight), rowSubtextBrush_.Get());
            }
            if (showSize) {
                const std::wstring sizeStr = driveMeta && driveMeta->spaceKnown
                    ? ffui::FormatSize(driveMeta->totalBytes)
                    : (item.isDirectory ? L"\u2014" : ffui::FormatSize(item.sizeBytes));
                DrawRowLabel(context, dwriteFactory, captionFmt, sizeStr.c_str(), static_cast<UINT32>(sizeStr.size()),
                             D2D1::RectF(sizeLeft, y, (std::min)(paneX + paneWidth - 14.0f, sizeLeft + detailsSizeColW_), y + rowHeight),
                             rowSubtextBrush_.Get());
            }
        }
        if (isActivePane && r == column.focusIndex) {
            ffui::DrawUiFocusIndicator(context, rowRect, theme, highContrast, ffui::UiMetrics::kRadiusSmall, &rowBrushes_);
        }
    }

    DrawThinScrollbar(context, paneX + paneWidth, contentTop, viewportHeight - contentTop,
                      static_cast<float>(column.items.size()) * rowHeight, vso, theme, highContrast);
    context->PopAxisAlignedClip();
}

void ColumnView::RenderGridPane(ID2D1DeviceContext* context, IDWriteFactory* dwriteFactory,
                                const std::vector<Column>& columns, int focusedColumnIndex,
                                float paneX, float paneWidth, float viewportHeight, bool isActivePane,
                                const ffui::UiTheme& theme, bool highContrast, bool lingerFade) {
    context->PushAxisAlignedClip(D2D1::RectF(paneX, kBadgeHeight,
        paneX + (std::max)(0.0f, paneWidth), (std::max)(kBadgeHeight, viewportHeight)),
        D2D1_ANTIALIAS_MODE_ALIASED);
    if (focusedColumnIndex < 0 || focusedColumnIndex >= static_cast<int>(columns.size())) {
        context->PopAxisAlignedClip();
        return;
    }
    const Column& column = columns[static_cast<size_t>(focusedColumnIndex)];
    EnsureHomeFormats(dwriteFactory);
    IDWriteTextFormat* captionFmt = HomeFormats().caption ? HomeFormats().caption.Get() : textFormat_.Get();

    if (column.freshness.state == SnapshotViewState::Unavailable) {
        ffui::DrawUiStatePanel(context,
                               D2D1::RectF(paneX + 16.0f, kBadgeHeight + 16.0f, paneX + paneWidth - 16.0f, viewportHeight - 16.0f),
                               badgeTextFormat_.Get(), UnavailableTitle(column.freshness.failure),
                               textFormat_.Get(), UnavailableMessage(column).c_str(),
                               theme, highContrast, &stateBrushes_, dwriteFactory);
        context->PopAxisAlignedClip();
        return;
    }

    float contentTop = kBadgeHeight + ColumnContentTopInset(column.freshness.state);
    if (column.items.empty()) {
        const wchar_t* title = column.freshness.state == SnapshotViewState::Loading ? L"Loading\u2026"
            : (!quickFilter_.empty() ? L"No matching items" : L"Empty folder");
        const wchar_t* body = !quickFilter_.empty()
            ? L"No items in this folder match the current filter."
            : L"This location contains no items.";
        ffui::DrawUiStatePanel(context,
                               D2D1::RectF(paneX + 16.0f, contentTop + 16.0f, paneX + paneWidth - 16.0f, viewportHeight - 16.0f),
                               badgeTextFormat_.Get(), title, textFormat_.Get(), body,
                               theme, highContrast, &stateBrushes_, dwriteFactory);
        context->PopAxisAlignedClip();
        return;
    }

    const int cols = GridColumnsForWidth(paneWidth);
    const float vso = column.verticalScrollOffset;
    const bool isComputerRoot = column.path.empty();
    const float dpiScale = uiaGeometry_.hwnd ? ffui::UiDpiScaleForWindow(uiaGeometry_.hwnd) : ffui::UiDpiScale();
    const UINT thumbPx = static_cast<UINT>((std::max)(64.0f, 96.0f * dpiScale));
    std::wstring fullPathBuf;

    for (int i = 0; i < static_cast<int>(column.items.size()); ++i) {
        const int r = i / cols;
        const int c = i % cols;
        const float tx = paneX + kGridPad + c * (kGridTileW + kGridGap);
        const float ty = contentTop + kGridPad + r * (kGridTileH + kGridGap) - vso;
        if (ty + kGridTileH < contentTop || ty > viewportHeight) continue;

        const ColumnItem& item = column.items[static_cast<size_t>(i)];
        const bool isHidden = !isComputerRoot && (item.attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
        bool cutRow = false;
        bool isDropHover = false;
        fullPathBuf.clear();
        if (!column.path.empty()) {
            AppendColumnItemPath(fullPathBuf, column.path, item.name);
            if (!cutPathSet_.empty()) cutRow = PathIsInCutSet(cutPathSet_, fullPathBuf);
            if (!dropHoverPath_.empty() && item.isDirectory &&
                _wcsicmp(dropHoverPath_.c_str(), fullPathBuf.c_str()) == 0) {
                isDropHover = true;
            }
        }
        const bool isSelected = column.selectedIndices.contains(i);
        const ffui::UiVisualState tileState =
            !isSelected ? ffui::UiVisualState::Rest
                        : (isActivePane ? ffui::UiVisualState::SelectedFocused
                                        : ffui::UiVisualState::SelectedUnfocused);
        const ffui::UiRowPalette palette = ffui::ResolveUiRowPalette(theme, tileState, highContrast);
        const D2D1_RECT_F tileRect = D2D1::RectF(tx, ty, tx + kGridTileW, ty + kGridTileH);

        if (tileState != ffui::UiVisualState::Rest) {
            ffui::DrawUiStateFill(context, tileRect, palette, ffui::UiMetrics::kRadiusMedium, &rowBrushes_);
        } else if (!highContrast) {
            ffui::UiFillRoundedRect(context, tileRect, focusedColumnFillBrush_.Get(), ffui::UiMetrics::kRadiusMedium);
        }
        const bool hoverTile = isActivePane && hoverColumn_ == focusedColumnIndex && hoverItem_ == i &&
                               !isSelected && (hoverActive_ || lingerFade);
        if (hoverTile && !highContrast) {
            const float alpha = hoverOpacity_.Value();
            if (alpha > 0.001f) {
                D2D1_COLOR_F transparentOverlay = theme.hoverOverlay;
                transparentOverlay.a = 0.0f;
                ffui::UiFillHoverOverlay(context, tileRect, ffui::UiMetrics::kRadiusMedium,
                                         ffui::UiLerpColor(transparentOverlay, theme.hoverOverlay, alpha),
                                         &hoverOverlayBrush_);
            }
        }
        if (isDropHover && !highContrast && focusStrokeBrush_) {
            D2D1_ROUNDED_RECT rr{tileRect, ffui::UiMetrics::kRadiusMedium, ffui::UiMetrics::kRadiusMedium};
            context->DrawRoundedRectangle(&rr, focusStrokeBrush_.Get(), 2.0f);
        }

        // Thumbnail / Icon frame (top 84 DIP of tile)
        const D2D1_RECT_F thumbBox = D2D1::RectF(tx + 14.0f, ty + 8.0f, tx + kGridTileW - 14.0f, ty + 88.0f);
        const float imgAlpha = (cutRow || isHidden) ? 0.50f : 1.0f;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> thumb;
        if (!item.isDirectory && thumbnailCache_ && !fullPathBuf.empty()) {
            thumbnailCache_->Prefetch(fullPathBuf, thumbPx, item.attributes);
            thumbnailCache_->Get(context, fullPathBuf, thumbPx, thumb.GetAddressOf());
        }
        if (thumb) {
            const D2D1_SIZE_F bmpSize = thumb->GetSize();
            const D2D1_RECT_F fit = ComputeLetterboxRect(thumbBox, bmpSize.width, bmpSize.height);
            context->DrawBitmap(thumb.Get(), fit, imgAlpha, D2D1_INTERPOLATION_MODE_LINEAR);
        } else {
            const std::wstring iconKey = item.isDirectory ? std::wstring(ffui::FolderKey())
                                                          : ffui::IconKeyForExtension(FileExtensionOf(item.name));
            if (iconCache_) iconCache_->Prefetch(iconKey);
            Microsoft::WRL::ComPtr<ID2D1Bitmap1> icon;
            const float sz = 36.0f;
            const float cx = (thumbBox.left + thumbBox.right - sz) * 0.5f;
            const float cy = (thumbBox.top + thumbBox.bottom - sz) * 0.5f;
            if (iconCache_ && iconCache_->Get(context, iconKey, icon.GetAddressOf()) && icon) {
                context->DrawBitmap(icon.Get(), D2D1::RectF(cx, cy, cx + sz, cy + sz),
                                    imgAlpha, D2D1_INTERPOLATION_MODE_LINEAR);
            } else {
                ffui::UiFillRoundedRect(context, D2D1::RectF(cx + 4.0f, cy + 4.0f, cx + sz - 4.0f, cy + sz - 4.0f),
                                        item.isDirectory ? folderGlyphBrush_.Get() : fileGlyphBrush_.Get(), 6.0f);
            }
        }

        // Filename & size caption
        const DriveMetadata* driveMeta = isComputerRoot ? FindDriveMetadataForPath(driveMetadata_, item.name) : nullptr;
        const std::wstring displayName = driveMeta ? driveMeta->DisplayName() : item.name;
        const D2D1_COLOR_F labelCol = (cutRow || isHidden) && tileState != ffui::UiVisualState::SelectedFocused
            ? (highContrast ? palette.text : theme.textDisabled) : palette.text;
        if (SUCCEEDED(ffui::UiEnsureSolidBrush(context, labelCol, &rowBrushes_.text))) {
            DrawRowLabel(context, dwriteFactory, captionFmt, displayName.c_str(),
                         static_cast<UINT32>(displayName.size()),
                         D2D1::RectF(tx + 8.0f, ty + 92.0f, tx + kGridTileW - 8.0f, ty + 112.0f),
                         rowBrushes_.text.Get());
        }
        const std::wstring subText = driveMeta && driveMeta->spaceKnown
            ? (ffui::FormatSize(driveMeta->freeBytes) + L" free")
            : (item.isDirectory ? L"Folder" : ffui::FormatSize(item.sizeBytes));
        const D2D1_COLOR_F subCol = tileState == ffui::UiVisualState::SelectedFocused
            ? palette.text
            : (highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textSecondary);
        if (SUCCEEDED(ffui::UiEnsureSolidBrush(context, subCol, &rowSubtextBrush_))) {
            DrawRowLabel(context, dwriteFactory, captionFmt, subText.c_str(), static_cast<UINT32>(subText.size()),
                         D2D1::RectF(tx + 8.0f, ty + 112.0f, tx + kGridTileW - 8.0f, ty + 130.0f),
                         rowSubtextBrush_.Get());
        }
        if (isActivePane && i == column.focusIndex) {
            ffui::DrawUiFocusIndicator(context, tileRect, theme, highContrast, ffui::UiMetrics::kRadiusMedium, &rowBrushes_);
        }
    }

    const int totalRows = (static_cast<int>(column.items.size()) + cols - 1) / cols;
    const float totalH = kGridPad * 2.0f + totalRows * (kGridTileH + kGridGap);
    DrawThinScrollbar(context, paneX + paneWidth, contentTop, viewportHeight - contentTop, totalH, vso, theme, highContrast);
    context->PopAxisAlignedClip();
}

void ColumnView::Render(ID2D1DeviceContext* context, IDWriteFactory* dwriteFactory, D2D1_SIZE_F viewportSize, float scrollOffset, float scrollOffset2) {
    const bool highContrast = ffui::UiSystemHighContrast();
    if (!BrowseContentActive()) {
        context->Clear(highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOW))
                                    : ffui::GetUiTheme(darkTheme_).background);
        return;
    }
    if (resourcesCreated_ && resourcesHighContrast_ != highContrast) {
        InvalidateDeviceResources();
    }
    EnsureCreated(context, dwriteFactory);

    lastViewportWidth_ = viewportSize.width;
    lastViewportHeight_ = viewportSize.height;

    const ffui::UiTheme theme = ffui::GetUiTheme(darkTheme_);
    context->Clear(highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOW)) : theme.background);

    // Sleek 28-DIP workspace sub-header bar: hosts Details sort headers OR
    // compact sort/item summary on the left, and a quiet engine status dot on
    // the right (replacing the intrusive yellow degraded warning banner).
    if (!highContrast) {
        context->FillRectangle(D2D1::RectF(0.0f, 0.0f, viewportSize.width, kBadgeHeight), focusedColumnFillBrush_.Get());
    }
    context->DrawLine(D2D1::Point2F(0.0f, kBadgeHeight - 0.5f),
                      D2D1::Point2F(viewportSize.width, kBadgeHeight - 0.5f),
                      highContrast ? borderBrush_.Get() : dividerBrush_.Get(), 1.0f);

    const EngineStatusPresentation statusPresentation =
        GetEngineStatusPresentation(engineState_.load(), privilegedPathActive_.load());
    const EngineConnectionState connectionState = engineState_.load();
    const std::wstring compactEngineLabel = statusPresentation.privilegedPathActive ? L"Indexed"
        : (connectionState == EngineConnectionState::Unavailable ? L"Engine offline \u2022 Retry" : L"Local");
    const D2D1_COLOR_F dotColor = highContrast
        ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOWTEXT))
        : (statusPresentation.privilegedPathActive ? theme.success
           : (connectionState == EngineConnectionState::Unavailable ? theme.error : theme.textTertiary));
    const float statusReserveW = connectionState == EngineConnectionState::Unavailable ? 156.0f : 76.0f;

    // Right-aligned quiet status dot + compact label
    if (viewportSize.width > statusReserveW + 40.0f) {
        const float dotX = viewportSize.width - statusReserveW + 8.0f;
        const float dotY = kBadgeHeight * 0.5f;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> dotBrush;
        if (SUCCEEDED(context->CreateSolidColorBrush(dotColor, &dotBrush)) && dotBrush) {
            context->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, dotY), 3.5f, 3.5f), dotBrush.Get());
        }
        ID2D1SolidColorBrush* labelBrush = connectionState == EngineConnectionState::Unavailable
            ? errorBrush_.Get() : textSecondaryBrush_.Get();
        if (badgeTextFormat_ && labelBrush) {
            context->DrawTextW(compactEngineLabel.c_str(), static_cast<UINT32>(compactEngineLabel.size()),
                               badgeTextFormat_.Get(),
                               D2D1::RectF(dotX + 9.0f, 5.0f, viewportSize.width - 8.0f, kBadgeHeight - 3.0f),
                               labelBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }

    // Left-aligned header content (Details sort headers OR active summary)
    const float statusBoundRight = (std::max)(12.0f, viewportSize.width - statusReserveW - 6.0f);
    const wchar_t* arrow = sortDescending_ ? L" \u25BE" : L" \u25B4";
    auto drawDetailsHeadersForPane = [&](float paneX, float paneW, float maxRight) {
        const float hdrRight = (std::min)(paneX + paneW, maxRight);
        const DetailsColumnsLayout detCols = ComputeDetailsColumnsLayout(paneX, paneW);
        auto drawHdr = [&](float left, float right, const wchar_t* title, BrowseSortField field) {
            if (right <= left + 16.0f || !badgeTextFormat_) return;
            std::wstring label = title;
            if (sortField_ == field) label += arrow;
            ID2D1SolidColorBrush* br = sortField_ == field ? textBrush_.Get() : textSecondaryBrush_.Get();
            context->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), badgeTextFormat_.Get(),
                               D2D1::RectF(left, 5.0f, right, kBadgeHeight - 3.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        };
        drawHdr(paneX + 14.0f, (std::min)(detCols.nameRight, hdrRight), L"Name", BrowseSortField::Name);
        if (detCols.showMod) drawHdr(detCols.modLeft, (std::min)(detCols.typeLeft - 8.0f, hdrRight), L"Date Modified", BrowseSortField::Modified);
        if (detCols.showType) drawHdr(detCols.typeLeft, (std::min)(detCols.sizeLeft - 8.0f, hdrRight), L"Type", BrowseSortField::Type);
        if (detCols.showSize) drawHdr(detCols.sizeLeft, hdrRight, L"Size", BrowseSortField::Size);
    };

    if (viewMode_ == ffprotocol::BrowseViewMode::Details && (!homePane_[0] || (dualPane_ && !homePane_[1]))) {
        if (dualPane_) {
            const float p0W = PaneWidth(0, viewportSize.width);
            const float p1X = PaneOriginX(1, viewportSize.width);
            const float p1W = PaneWidth(1, viewportSize.width);
            if (!homePane_[0]) {
                drawDetailsHeadersForPane(0.0f, p0W, (std::min)(p0W - 4.0f, statusBoundRight));
            } else if (badgeTextFormat_) {
                context->DrawTextW(L"Quick Access", 12, badgeTextFormat_.Get(),
                                   D2D1::RectF(12.0f, 5.0f, (std::max)(12.0f, (std::min)(p0W - 6.0f, statusBoundRight)), kBadgeHeight - 3.0f),
                                   textSecondaryBrush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            context->DrawLine(D2D1_POINT_2F{p0W, 4.0f}, D2D1_POINT_2F{p0W, kBadgeHeight - 4.0f},
                              highContrast ? borderBrush_.Get() : dividerBrush_.Get(), 1.0f);
            if (!homePane_[1]) {
                drawDetailsHeadersForPane(p1X, p1W, statusBoundRight);
            } else if (badgeTextFormat_ && statusBoundRight > p1X + 16.0f) {
                context->DrawTextW(L"Quick Access", 12, badgeTextFormat_.Get(),
                                   D2D1::RectF(p1X + 12.0f, 5.0f, statusBoundRight, kBadgeHeight - 3.0f),
                                   textSecondaryBrush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        } else {
            drawDetailsHeadersForPane(0.0f, viewportSize.width, statusBoundRight);
        }
    } else if (badgeTextFormat_) {
        const std::wstring summary = ActiveStatusSummary();
        context->DrawTextW(summary.c_str(), static_cast<UINT32>(summary.size()), badgeTextFormat_.Get(),
                           D2D1::RectF(12.0f, 5.0f, statusBoundRight, kBadgeHeight - 3.0f),
                           textSecondaryBrush_.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }

    if (highContrast) {
        ffui::UiEnsureSolidBrush(context, ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)), &selectionBrush_);
    }

    const uint64_t nowMs = static_cast<uint64_t>(GetTickCount64());
    hoverOpacity_.Tick(nowMs);
    const bool lingerFade = hoverLeaveMs_ != 0 &&
        (nowMs - hoverLeaveMs_) < static_cast<uint64_t>(kUiAnimationDefaultMs);

    std::lock_guard<std::mutex> lock(columnsMutex_);
    std::wstring labelBuffer;
    std::wstring cutPathBuffer;

    auto RenderPane = [&](const std::vector<Column>& columns, float paneX, float paneWidth, float paneScroll,
                          float /*legacyVso*/, bool isActivePane, int focusedColumnIndex) {
        if (viewMode_ == ffprotocol::BrowseViewMode::Details) {
            RenderDetailsPane(context, dwriteFactory, columns, focusedColumnIndex,
                              paneX, paneWidth, viewportSize.height, isActivePane, theme, highContrast, lingerFade);
            return;
        }
        if (viewMode_ == ffprotocol::BrowseViewMode::Grid) {
            RenderGridPane(context, dwriteFactory, columns, focusedColumnIndex,
                           paneX, paneWidth, viewportSize.height, isActivePane, theme, highContrast, lingerFade);
            return;
        }
        context->PushAxisAlignedClip(D2D1::RectF(paneX, kBadgeHeight,
            paneX + (std::max)(0.0f, paneWidth), (std::max)(kBadgeHeight, viewportSize.height)),
            D2D1_ANTIALIAS_MODE_ALIASED);
        const float rowHeight = BrowseRowHeight();
        const float iconSize = ffui::GetUiDensity(ffui::gUiDensityProfile).iconSize;
        EnsureHomeFormats(dwriteFactory);
        IDWriteTextFormat* captionFmt = HomeFormats().caption ? HomeFormats().caption.Get() : textFormat_.Get();

        float colOffsetX = 0.0f;
        for (int i = 0; i < static_cast<int>(columns.size()); ++i) {
            const Column& column = columns[static_cast<size_t>(i)];
            const float colW = column.widthDip;
            const float x = paneX + colOffsetX - paneScroll;
            colOffsetX += colW;
            if (x + colW < paneX || x > paneX + paneWidth) {
                continue;
            }
            const float colVso = column.verticalScrollOffset;
            const bool focusedColumn = isActivePane && i == focusedColumnIndex;
            D2D1_RECT_F columnRect = D2D1::RectF(x, kBadgeHeight, x + colW, viewportSize.height);
            context->FillRectangle(columnRect,
                                   focusedColumn && !highContrast ? focusedColumnFillBrush_.Get()
                                                                  : backgroundBrush_.Get());
            context->DrawLine(D2D1_POINT_2F{x + colW, kBadgeHeight}, D2D1_POINT_2F{x + colW, viewportSize.height},
                              focusedColumn ? borderBrush_.Get() : dividerBrush_.Get(), 1.0f);

            const std::wstring unavailableMessage = UnavailableMessage(column);
            const std::wstring statusMessage = StatusMessage(column);
            if (column.freshness.state == SnapshotViewState::Unavailable) {
                D2D1_RECT_F panelRect = D2D1::RectF(x + ffui::UiMetrics::kSpaceXs, kBadgeHeight + ffui::UiMetrics::kSpaceXs,
                                                    x + colW - ffui::UiMetrics::kSpaceXs,
                                                    viewportSize.height - ffui::UiMetrics::kSpaceXs);
                ffui::DrawUiStatePanel(context, panelRect, badgeTextFormat_.Get(),
                                       UnavailableTitle(column.freshness.failure),
                                       textFormat_.Get(), unavailableMessage.c_str(),
                                       theme, highContrast, &stateBrushes_, dwriteFactory);
                continue;
            }

            float contentTop = kBadgeHeight;
            if (column.freshness.state == SnapshotViewState::Loading ||
                column.freshness.state == SnapshotViewState::StaleWithError) {
                D2D1_RECT_F statusRect = D2D1::RectF(x + 8, kBadgeHeight + 4, x + colW - 8,
                                                     kBadgeHeight + 24);
                context->DrawText(statusMessage.c_str(), static_cast<UINT32>(statusMessage.size()),
                                  textFormat_.Get(), statusRect,
                                  column.freshness.state == SnapshotViewState::StaleWithError
                                      ? errorBrush_.Get() : textSecondaryBrush_.Get());
                contentTop += ColumnContentTopInset(column.freshness.state);
            }

            if (column.items.empty()) {
                const wchar_t* stateTitle = column.freshness.state == SnapshotViewState::Loading ? L"Loading\u2026"
                    : column.freshness.state == SnapshotViewState::StaleWithError ? L"Path not available"
                    : (!quickFilter_.empty() ? L"No matching items" : L"Empty folder");
                const wchar_t* stateBody = column.freshness.state == SnapshotViewState::Loading ? nullptr
                    : column.freshness.state == SnapshotViewState::StaleWithError ? statusMessage.c_str()
                    : (!quickFilter_.empty() ? L"No items match the current filter." : L"This location contains no items.");
                D2D1_RECT_F panelRect = D2D1::RectF(x + ffui::UiMetrics::kSpaceXs, contentTop + ffui::UiMetrics::kSpaceXs,
                                                    x + colW - ffui::UiMetrics::kSpaceXs,
                                                    viewportSize.height - ffui::UiMetrics::kSpaceXs);
                ffui::DrawUiStatePanel(context, panelRect, badgeTextFormat_.Get(), stateTitle,
                                       textFormat_.Get(), stateBody, theme, highContrast, &stateBrushes_, dwriteFactory);
                continue;
            }

            const bool isComputerRoot = column.path.empty();
            const bool showInlineSize = colW >= 230.0f;
            for (int r = 0; r < static_cast<int>(column.items.size()); ++r) {
                const float y = contentTop + r * rowHeight - colVso;
                if (y + rowHeight < contentTop || y > viewportSize.height) continue;

                const ColumnItem& item = column.items[static_cast<size_t>(r)];
                const bool isHidden = !isComputerRoot && (item.attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
                bool cutRow = false;
                bool isDropHover = false;
                if (!column.path.empty()) {
                    AppendColumnItemPath(cutPathBuffer, column.path, item.name);
                    if (!cutPathSet_.empty()) cutRow = PathIsInCutSet(cutPathSet_, cutPathBuffer);
                    if (!dropHoverPath_.empty() && item.isDirectory &&
                        _wcsicmp(dropHoverPath_.c_str(), cutPathBuffer.c_str()) == 0) {
                        isDropHover = true;
                    }
                }
                const bool isSelected = column.selectedIndices.contains(r);
                const ffui::UiVisualState rowState =
                    !isSelected ? ffui::UiVisualState::Rest
                                : (focusedColumn ? ffui::UiVisualState::SelectedFocused
                                                 : ffui::UiVisualState::SelectedUnfocused);
                const ffui::UiRowPalette palette = ffui::ResolveUiRowPalette(theme, rowState, highContrast);
                const D2D1_RECT_F rowRect = D2D1::RectF(x + 4.0f, y + 2.0f, x + colW - 8.0f,
                                                        y + rowHeight - 2.0f);
                if (rowState != ffui::UiVisualState::Rest) {
                    ffui::DrawUiStateFill(context, rowRect, palette, ffui::UiMetrics::kRadiusSmall, &rowBrushes_);
                }
                const bool hoverRow = isActivePane && hoverColumn_ == i && hoverItem_ == r &&
                                      !isSelected && (hoverActive_ || lingerFade);
                if (hoverRow && !highContrast) {
                    const float alpha = hoverOpacity_.Value();
                    if (alpha > 0.001f) {
                        D2D1_COLOR_F transparentOverlay = theme.hoverOverlay;
                        transparentOverlay.a = 0.0f;
                        const D2D1_COLOR_F overlayColor = ffui::UiLerpColor(transparentOverlay, theme.hoverOverlay, alpha);
                        ffui::UiFillHoverOverlay(context, rowRect, ffui::UiMetrics::kRadiusSmall, overlayColor, &hoverOverlayBrush_);
                    }
                }
                if (isDropHover && !highContrast && focusStrokeBrush_) {
                    D2D1_ROUNDED_RECT rr{rowRect, ffui::UiMetrics::kRadiusSmall, ffui::UiMetrics::kRadiusSmall};
                    context->DrawRoundedRectangle(&rr, focusStrokeBrush_.Get(), 2.0f);
                }

                std::wstring iconKey = item.isDirectory ? std::wstring(ffui::FolderKey())
                                                        : ffui::IconKeyForExtension(FileExtensionOf(item.name));
                if (iconCache_ != nullptr) iconCache_->Prefetch(iconKey);
                Microsoft::WRL::ComPtr<ID2D1Bitmap1> icon;
                const float iconX = x + ffui::UiMetrics::kSpaceS;
                const float iconY = y + (rowHeight - iconSize) / 2.0f;
                const float iconAlpha = (cutRow || isHidden) ? 0.45f : 1.0f;
                if (iconCache_ != nullptr && iconCache_->Get(context, iconKey, icon.GetAddressOf()) && icon != nullptr) {
                    context->DrawBitmap(icon.Get(), D2D1::RectF(iconX, iconY, iconX + iconSize, iconY + iconSize),
                                        iconAlpha, D2D1_INTERPOLATION_MODE_LINEAR);
                } else {
                    const float placeholderSide = iconSize * 0.5f;
                    const float centerX = iconX + iconSize * 0.5f;
                    const float centerY = y + rowHeight * 0.5f;
                    context->FillRectangle(
                        D2D1::RectF(centerX - placeholderSide * 0.5f, centerY - placeholderSide * 0.5f,
                                    centerX + placeholderSide * 0.5f, centerY + placeholderSide * 0.5f),
                        item.isDirectory ? folderGlyphBrush_.Get() : fileGlyphBrush_.Get());
                }

                // Clean folder display names (no ugly trailing backslash) and
                // friendly drive labels with capacity bar on This PC.
                const DriveMetadata* driveMeta = isComputerRoot ? FindDriveMetadataForPath(driveMetadata_, item.name) : nullptr;
                labelBuffer = driveMeta ? driveMeta->DisplayName() : item.name;
                const bool drawInlineSize = !item.isDirectory && showInlineSize;
                const float sizeSlotW = drawInlineSize ? 62.0f : 0.0f;
                const float textRight = item.isDirectory ? (x + colW - 22.0f) : (x + colW - 10.0f - sizeSlotW);
                const bool showDriveBar = driveMeta != nullptr && driveMeta->spaceKnown && !highContrast;
                const D2D1_RECT_F textRect = D2D1::RectF(iconX + iconSize + ffui::UiMetrics::kSpaceXs, y,
                                                         textRight, showDriveBar ? (y + rowHeight - 6.0f) : (y + rowHeight));
                if (SUCCEEDED(ffui::UiEnsureSolidBrush(context,
                        (cutRow || isHidden) && rowState != ffui::UiVisualState::SelectedFocused
                            ? (highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textDisabled)
                            : palette.text,
                        &rowBrushes_.text))) {
                    DrawRowLabel(context, dwriteFactory, textFormat_.Get(), labelBuffer.c_str(),
                                 static_cast<UINT32>(labelBuffer.size()), textRect, rowBrushes_.text.Get());
                }
                if (showDriveBar) {
                    const float barLeft = textRect.left;
                    const float barRight = textRight;
                    const float barY = y + rowHeight - 6.5f;
                    if (barRight > barLeft + 16.0f) {
                        ffui::UiFillRoundedRect(context, D2D1::RectF(barLeft, barY, barRight, barY + 3.0f),
                                                borderBrush_.Get(), 1.5f);
                        const double ratio = driveMeta->UsedRatio();
                        const float fillW = (std::max)(2.0f, static_cast<float>((barRight - barLeft) * ratio));
                        D2D1_COLOR_F fillCol = ratio >= 0.90 ? theme.error : (ratio >= 0.80 ? theme.warning : theme.accent);
                        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> barBrush;
                        if (SUCCEEDED(context->CreateSolidColorBrush(fillCol, &barBrush)) && barBrush) {
                            ffui::UiFillRoundedRect(context, D2D1::RectF(barLeft, barY, (std::min)(barRight, barLeft + fillW), barY + 3.0f),
                                                    barBrush.Get(), 1.5f);
                        }
                    }
                }
                if (drawInlineSize && captionFmt) {
                    const std::wstring sz = ffui::FormatSize(item.sizeBytes);
                    const D2D1_COLOR_F szCol = rowState == ffui::UiVisualState::SelectedFocused
                        ? palette.text
                        : (highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textTertiary);
                    if (SUCCEEDED(ffui::UiEnsureSolidBrush(context, szCol, &rowSubtextBrush_))) {
                        DrawRowLabel(context, dwriteFactory, captionFmt, sz.c_str(), static_cast<UINT32>(sz.size()),
                                     D2D1::RectF(textRight + 4.0f, y, x + colW - 10.0f, y + rowHeight),
                                     rowSubtextBrush_.Get());
                    }
                }
                if (item.isDirectory) {
                    const D2D1_RECT_F chevronRect = D2D1::RectF(x + colW - 18.0f, y, x + colW - 6.0f, y + rowHeight);
                    const D2D1_COLOR_F chevCol = rowState == ffui::UiVisualState::SelectedFocused
                        ? palette.text
                        : (highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textTertiary);
                    if (SUCCEEDED(ffui::UiEnsureSolidBrush(context, chevCol, &rowSubtextBrush_))) {
                        ffui::UiDrawTextCentered(context, textFormat_.Get(), L"\u203A", chevronRect, rowSubtextBrush_.Get());
                    }
                }
                if (focusedColumn && r == column.focusIndex) {
                    ffui::DrawUiFocusIndicator(context, rowRect, theme, highContrast, ffui::UiMetrics::kRadiusSmall, &rowBrushes_);
                }
            }
            DrawThinScrollbar(context, x + colW - 1.0f, contentTop, viewportSize.height - contentTop,
                              static_cast<float>(column.items.size()) * rowHeight, colVso, theme, highContrast);
        }
        context->PopAxisAlignedClip();
    };

    // ui-v3 home: Home rows reuse `DrawRowLabel` above -- the bounded painter
    // browse rows already use (strict layout-rect clipping plus character
    // ellipsis), so long user paths can never paint across a neighboring card
    // or row (the UX-001 contract). The UIA Name/Value surface keeps every
    // full value untruncated.

    // quick-access-home 4.3: render the Home surface for one pane. Drawn in the
    // pane's rect (pane-local origin already removed via `paneX`), starting
    // below the status badge like the column surface. The vertical scroll offset
    // is applied so long lists scroll; a clip rect keeps content out of the
    // badge band and off the dual-pane divider. High Contrast suppresses the
    // token hover overlay and resolves fills through the shared row palette.
    auto RenderHomePane = [&](int paneIndex, float paneX, float paneWidth, float viewportHeight) {
        if (!homePane_[paneIndex]) return;
        const float vso = paneIndex == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
        const bool isActivePane = (activePane_ == paneIndex);
        // quick-access-home hardening (HOME-POST-03): the focus is a typed
        // target (item or a section-header Clear stop), never a bare index.
        const HomeFocusEntry focusEntry = paneIndex == 0 ? homeFocus_[0] : homeFocus_[1];

        // ui-v3 home: the layout comes from the exact seam hit-testing,
        // keyboard focus, scroll clamping, and UIA use
        // (`ComputeHomeLayoutForPane`), so painted geometry can never drift
        // from what input handling sees.
        EnsureHomeFormats(dwriteFactory);
        const HomeTextFormats& homeFormats = HomeFormats();
        IDWriteTextFormat* const titleFormat =
            homeFormats.sectionTitle ? homeFormats.sectionTitle.Get() : badgeTextFormat_.Get();
        IDWriteTextFormat* const captionFormat =
            homeFormats.caption ? homeFormats.caption.Get() : badgeTextFormat_.Get();
        const HomeLayoutResult layout = ComputeHomeLayoutForPane(paneIndex);

        static const wchar_t* kSectionTitles[] = {
            L"Pinned", L"Recent folders", L"Recent searches", L"Common locations", L"Quick actions"};

        // Clip to the pane minus the badge band.
        D2D1_RECT_F clip = D2D1::RectF(paneX, kBadgeHeight, paneX + paneWidth, viewportHeight);
        context->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);

        // ui-v3 home 4: no dead surface. Empty sections disappear entirely
        // (the seam emits neither items nor a header for them); when there is
        // nothing at all -- no pinned folders, recents, searches, known
        // locations, or actions -- one lightweight centered explanation
        // replaces the blank pane.
        if (layout.totalItemCount == 0) {
            const D2D1_RECT_F panelRect = D2D1::RectF(paneX + kHomeMargin, kBadgeHeight + kHomeMargin,
                                                      paneX + paneWidth - kHomeMargin,
                                                      viewportHeight - kHomeMargin);
            ffui::DrawUiStatePanel(context, panelRect, titleFormat, L"Nothing here yet",
                                   captionFormat,
                                   L"Pinned folders, recent locations, and recent searches will appear here as you work.",
                                   theme, highContrast, &stateBrushes_, dwriteFactory);
            context->PopAxisAlignedClip();
            return;
        }

        // ui-v3 home 6: Narrow drops the Caption-size count hints; geometry
        // (column count, wide content cap) is already reflowed by the seam
        // through ffui::ClassifyContentWidth.
        const bool narrowLayout = layout.responsiveState == UiResponsiveState::Narrow;

        // ui-v3 home 2: section headers carry the hierarchy -- Subtitle-size
        // semibold titles with a Caption-size count hint for the
        // variable-content sections (ui-v3 home 1), generous kSpaceL-sized
        // bands between sections coming from the seam itself. Recent folders /
        // Recent searches additionally expose a right-aligned "Clear" link,
        // revealed only while the pointer rests on the header band or while
        // the Clear stop owns keyboard focus (ui-v3 home 5: contextual action
        // without permanent icon clutter); its hit rect is recorded for
        // OnMouseDown only while revealed, so a hidden link is never clickable.
        homeClearButtons_[paneIndex] = {};
        for (const auto& section : layout.sections) {
            const float hx = paneX + section.headerX;
            const float hy = kBadgeHeight + section.headerY - vso;
            const wchar_t* title = (section.sectionIndex >= 0 && section.sectionIndex <= 4)
                ? kSectionTitles[section.sectionIndex] : L"";
            context->DrawText(title, static_cast<UINT32>(wcslen(title)), titleFormat,
                              D2D1::RectF(hx, hy - 2.0f, hx + section.headerWidth, hy + 24.0f),
                              textBrush_.Get());
            const bool hasClear =
                section.sectionIndex == static_cast<int>(HomeSectionKind::RecentFolders) ||
                section.sectionIndex == static_cast<int>(HomeSectionKind::RecentSearches);
            const bool counted =
                section.sectionIndex == static_cast<int>(HomeSectionKind::Pinned) || hasClear;
            if (!narrowLayout && counted) {
                wchar_t hintBuffer[32];
                swprintf(hintBuffer, 32, L"%d items", section.itemCount);
                const float hintRight = hasClear ? hx + section.headerWidth - 56.0f
                                                 : hx + section.headerWidth;
                context->DrawText(hintBuffer, static_cast<UINT32>(wcslen(hintBuffer)), captionFormat,
                                  D2D1::RectF(hx, hy + 22.0f, hintRight, hy + section.headerHeight),
                                  textSecondaryBrush_.Get());
            }
            if (!hasClear) continue;

            const float clearWidth = 44.0f;
            const D2D1_RECT_F clearRect = D2D1::RectF(hx + section.headerWidth - clearWidth, hy,
                                                      hx + section.headerWidth, hy + section.headerHeight);
            // quick-access-home hardening (HOME-POST-03): a focused Clear stop
            // keeps its focus treatment even when the pointer is elsewhere --
            // keyboard access never depends on the hover reveal.
            const bool isClearFocused = isActivePane && (
                (focusEntry.target == HomeFocusTarget::ClearRecentFolders &&
                 section.sectionIndex == static_cast<int>(HomeSectionKind::RecentFolders)) ||
                (focusEntry.target == HomeFocusTarget::ClearRecentSearches &&
                 section.sectionIndex == static_cast<int>(HomeSectionKind::RecentSearches)));
            const bool clearHovered = isActivePane && hoverColumn_ == -1 &&
                                      (hoverActive_ || lingerFade) &&
                                      ((section.sectionIndex == static_cast<int>(HomeSectionKind::RecentFolders) &&
                                        hoverItem_ == kHomeHoverClearRecentFolders) ||
                                       (section.sectionIndex == static_cast<int>(HomeSectionKind::RecentSearches) &&
                                        hoverItem_ == kHomeHoverClearRecentSearches));
            if (!isClearFocused && !clearHovered) continue;
            if (isClearFocused) {
                if (highContrast) {
                    // High Contrast: system highlight fill behind the label
                    // (the label flips to highlight text below).
                    context->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(clearRect.left - 1.0f, clearRect.top + 1.0f,
                                                      clearRect.right + 1.0f, clearRect.bottom - 1.0f),
                                          kHomeRadiusMedium, kHomeRadiusMedium),
                        selectionBrush_.Get());
                }
                // Shared keyboard-focus grammar (inset focusStroke ring).
                ffui::DrawUiFocusIndicator(context, clearRect, theme, highContrast,
                                           ffui::UiMetrics::kRadiusSmall, &rowBrushes_);
            }
            ID2D1Brush* clearLabelBrush = textBrush_.Get();
            if (isClearFocused && highContrast) {
                if (SUCCEEDED(ffui::UiEnsureSolidBrush(
                        context, ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT)), &rowBrushes_.text))) {
                    clearLabelBrush = rowBrushes_.text.Get();
                }
            } else if (!isClearFocused && !highContrast) {
                // Revealed link: the accent token reads as an action rather
                // than a heading; High Contrast keeps the theme text brush.
                clearLabelBrush = selectionBrush_.Get();
            }
            if (section.sectionIndex == static_cast<int>(HomeSectionKind::RecentFolders)) {
                homeClearButtons_[paneIndex].recentFolders = clearRect;
            } else {
                homeClearButtons_[paneIndex].recentSearches = clearRect;
            }
            ffui::UiDrawTextCentered(context, captionFormat, L"Clear", clearRect, clearLabelBrush);
        }

        // ui-v3 home: single-line item text through one helper — the caller
        // picks the format (Body for primary names, Caption for secondary
        // paths). ui-v3 hardening V3-04: both lines go through the same
        // bounded character-ellipsis trimming DrawRowLabel already provides for
        // column labels; raw DrawTextW with a NO_WRAP format used to overflow
        // long recent-folder paths across the neighboring grid column.
        const auto DrawHomeText = [&](const std::wstring& text, const D2D1_RECT_F& rect,
                                      ID2D1Brush* brush, IDWriteTextFormat* format) {
            if (text.empty() || brush == nullptr || format == nullptr) {
                return;
            }
            DrawRowLabel(context, dwriteFactory, format, text.c_str(),
                         static_cast<UINT32>(text.size()), rect, brush);
        };
        for (const auto& item : layout.items) {
            const float x = paneX + item.x;
            const float y = kBadgeHeight + item.y - vso;
            const float w = item.width;
            const float h = item.height;
            const bool isFocused = isActivePane && focusEntry.target == HomeFocusTarget::Item &&
                                   item.globalIndex == focusEntry.itemIndex;
            // quick-access-home hardening (HOME-POST-02): an unavailable known
            // folder (empty path) renders with the disabled/secondary text
            // treatment, matching the sidebar's disabled known-folder rows.
            const bool itemDisabled = !HomeItemFocusable(homeData_, item);

            std::wstring primary;
            std::wstring secondary;
            std::wstring glyph;
            bool isFolderIcon = false;
            switch (static_cast<HomeSectionKind>(item.sectionIndex)) {
                case HomeSectionKind::Pinned:
                    if (homeData_.pinned.empty()) {
                        primary = L"Pin folders to see them here."; // hint placeholder
                    } else {
                        const auto& b = homeData_.pinned[item.indexInSection];
                        primary = HomeBookmarkDisplayName(b);
                        secondary = ffui::NormalizeDisplayPath(b.path);
                        isFolderIcon = true;
                    }
                    break;
                case HomeSectionKind::RecentFolders:
                    // ui-overhaul phase 4: recent destinations read as a
                    // name + path card (matching Pinned/Common locations)
                    // instead of a single overlong path line.
                    primary = HomeLeafName(homeData_.recentFolders[item.indexInSection]);
                    secondary = ffui::NormalizeDisplayPath(homeData_.recentFolders[item.indexInSection]);
                    isFolderIcon = true;
                    break;
                case HomeSectionKind::RecentSearches:
                    primary = homeData_.recentSearches[item.indexInSection];
                    glyph = L"\uE721"; // magnifier
                    break;
                case HomeSectionKind::CommonLocations: {
                    const auto& b = homeData_.knownFolders[item.indexInSection];
                    primary = HomeBookmarkDisplayName(b);
                    secondary = ffui::NormalizeDisplayPath(b.path);
                    if (_wcsicmp(primary.c_str(), L"Desktop") == 0) glyph = L"\uE7F4";
                    else if (_wcsicmp(primary.c_str(), L"Documents") == 0) glyph = L"\uE8A5";
                    else if (_wcsicmp(primary.c_str(), L"Downloads") == 0) glyph = L"\uE896";
                    else if (_wcsicmp(primary.c_str(), L"Pictures") == 0) glyph = L"\uEB9F";
                    else if (_wcsicmp(primary.c_str(), L"Videos") == 0) glyph = L"\uE714";
                    else if (_wcsicmp(primary.c_str(), L"Music") == 0) glyph = L"\uEC4F";
                    else isFolderIcon = true;
                    break;
                }
                case HomeSectionKind::QuickActions: {
                    static const wchar_t* kLabels[] = {L"New Tab", L"Search", L"Analyze Storage", L"Open Path",
                                                       L"Settings"};
                    static const wchar_t* kGlyphs[] = {L"\uE8A7", L"\uE721", L"\uE9D2", L"\uE8B7", L"\uE713"};
                    if (item.indexInSection >= 0 && item.indexInSection < ffui::kHomeActionCount) {
                        primary = kLabels[item.indexInSection];
                        glyph = kGlyphs[item.indexInSection];
                    }
                    break;
                }
            }

            const bool hoverRow = isActivePane && !itemDisabled &&
                                  hoverItem_ == item.globalIndex && hoverColumn_ == -1 &&
                                  (hoverActive_ || lingerFade) && !highContrast;

            // Subtle elevated card backdrop + hairline border for Home cards.
            if (!highContrast && !isFocused) {
                D2D1_RECT_F cardRect = D2D1::RectF(x + 2.0f, y + 2.0f, x + w - 2.0f, y + h - 2.0f);
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> cardBg;
                if (SUCCEEDED(context->CreateSolidColorBrush(theme.surfaceElevated, &cardBg)) && cardBg) {
                    ffui::UiFillRoundedRect(context, cardRect, cardBg.Get(), kHomeRadiusMedium);
                }
                if (dividerBrush_) {
                    D2D1_ROUNDED_RECT cr{cardRect, kHomeRadiusMedium, kHomeRadiusMedium};
                    context->DrawRoundedRectangle(&cr, dividerBrush_.Get(), 1.0f);
                }
            }

            // Focused fill (selection pill equivalent). High Contrast reuses the
            // system highlight brush set up above; otherwise the soft fill.
            if (isFocused) {
                D2D1_RECT_F fillRect = D2D1::RectF(x + 2.0f, y + 2.0f, x + w - 2.0f, y + h - 2.0f);
                ID2D1SolidColorBrush* fillBrush = highContrast ? selectionBrush_.Get() : selectionSoftBrush_.Get();
                ffui::UiFillRoundedRect(context, fillRect, fillBrush, kHomeRadiusMedium);
            }

            // Hover overlay (token overlay, suppressed in High Contrast).
            if (hoverRow) {
                const float alpha = hoverOpacity_.Value();
                if (alpha > 0.001f) {
                    D2D1_RECT_F hoverRect = D2D1::RectF(x + 2.0f, y + 2.0f, x + w - 2.0f, y + h - 2.0f);
                    D2D1_COLOR_F transparentOverlay = theme.hoverOverlay;
                    transparentOverlay.a = 0.0f;
                    const D2D1_COLOR_F overlayColor = ffui::UiLerpColor(transparentOverlay, theme.hoverOverlay, alpha);
                    ffui::UiFillHoverOverlay(context, hoverRect, kHomeRadiusMedium, overlayColor, &hoverOverlayBrush_);
                }
            }

            // Focus ring: first consumer of the theme.focusStroke token; suppressed
            // in High Contrast (the filled pill already signals focus there).
            if (isFocused && !highContrast && focusStrokeBrush_ != nullptr) {
                D2D1_ROUNDED_RECT fr{D2D1::RectF(x + 1.5f, y + 1.5f, x + w - 1.5f, y + h - 1.5f),
                                     kHomeRadiusMedium, kHomeRadiusMedium};
                context->DrawRoundedRectangle(&fr, focusStrokeBrush_.Get(), 1.0f);
            }

            // Icon / glyph + text. Folder items use the shared IconCache
            // (Prefetch is cheap); everything else is a best-effort glyph char
            // drawn in the existing font (label remains the source of truth).
            float textX = x + 10.0f;
            const bool itemHighContrastFocus = highContrast && isFocused;
            ID2D1SolidColorBrush* hcSelBrush = nullptr;
            if (itemHighContrastFocus &&
                SUCCEEDED(ffui::UiEnsureSolidBrush(context, ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT)),
                                                    &rowSubtextBrush_))) {
                hcSelBrush = rowSubtextBrush_.Get();
            }
            if (isFolderIcon) {
                if (iconCache_ != nullptr) {
                    iconCache_->Prefetch(ffui::FolderKey());
                }
                Microsoft::WRL::ComPtr<ID2D1Bitmap1> icon;
                if (iconCache_ != nullptr && iconCache_->Get(context, ffui::FolderKey(), icon.GetAddressOf()) && icon != nullptr) {
                    const float iconY = y + (h - ffui::UiMetrics::kIconSize) / 2.0f;
                    context->DrawBitmap(icon.Get(),
                        D2D1::RectF(x + 10.0f, iconY, x + 10.0f + ffui::UiMetrics::kIconSize, iconY + ffui::UiMetrics::kIconSize),
                        1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
                } else {
                    D2D1_RECT_F glyphRect = D2D1::RectF(x + 10.0f, y + h / 2.0f - 4.0f, x + 18.0f, y + h / 2.0f + 4.0f);
                    context->FillRectangle(glyphRect, hcSelBrush ? hcSelBrush : folderGlyphBrush_.Get());
                }
                textX = x + 36.0f;
            } else if (!glyph.empty()) {
                D2D1_RECT_F glyphRect = D2D1::RectF(x + 10.0f, y, x + 34.0f, y + h);
                ID2D1SolidColorBrush* gBrush = hcSelBrush ? hcSelBrush
                    : ((!highContrast && (static_cast<HomeSectionKind>(item.sectionIndex) == HomeSectionKind::CommonLocations ||
                                          static_cast<HomeSectionKind>(item.sectionIndex) == HomeSectionKind::QuickActions))
                           ? selectionBrush_.Get()
                           : textSecondaryBrush_.Get());
                if (glyphFormat_ && IsMdl2GlyphMapped(glyph[0])) {
                    context->DrawText(glyph.c_str(), 1, glyphFormat_.Get(), glyphRect, gBrush);
                } else {
                    const float gcx = (glyphRect.left + glyphRect.right) * 0.5f;
                    const float gcy = (glyphRect.top + glyphRect.bottom) * 0.5f;
                    context->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gcx, gcy), 3.0f, 3.0f), gBrush);
                }
                textX = x + 36.0f;
            }

            if (!primary.empty()) {
                const float halfH = y + h / 2.0f;
                D2D1_RECT_F primaryRect = D2D1::RectF(textX, y + 2.0f, x + w - 10.0f,
                                                      secondary.empty() ? y + h - 2.0f : halfH);
                DrawHomeText(primary, primaryRect,
                             hcSelBrush ? hcSelBrush : (itemDisabled ? textSecondaryBrush_.Get() : textBrush_.Get()),
                             textFormat_.Get());
            }
            if (!secondary.empty()) {
                D2D1_RECT_F secondaryRect = D2D1::RectF(textX, y + h / 2.0f, x + w - 10.0f, y + h - 2.0f);
                DrawHomeText(secondary, secondaryRect, hcSelBrush ? hcSelBrush : textSecondaryBrush_.Get(), captionFormat);
            }
        }

        // Interactive Drive Capacity Cards below layout.contentHeight.
        float totalHomeH = layout.contentHeight;
        if (!driveMetadata_.empty()) {
            const float contentW = layout.sections.empty()
                ? (std::max)(0.0f, paneWidth - 2.0f * kHomeMargin)
                : layout.sections.front().headerWidth;
            const float contentX = paneX + (layout.sections.empty() ? kHomeMargin : layout.sections.front().headerX);
            const float secHeaderY = kBadgeHeight + layout.contentHeight + 12.0f - vso;
            const wchar_t* drivesTitle = L"Drives";
            context->DrawText(drivesTitle, static_cast<UINT32>(wcslen(drivesTitle)), titleFormat,
                              D2D1::RectF(contentX, secHeaderY, contentX + contentW, secHeaderY + 26.0f),
                              textBrush_.Get());
            const int cols = (contentW >= 540.0f) ? 2 : 1;
            const float cardGap = 12.0f;
            const float cardW = cols == 2 ? (contentW - cardGap) * 0.5f : contentW;
            const float cardH = 68.0f;
            const float cardsTop = kBadgeHeight + layout.contentHeight + 48.0f - vso;
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> cardBg;
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> trackBg;
            if (!highContrast) {
                context->CreateSolidColorBrush(theme.surfaceElevated, &cardBg);
                context->CreateSolidColorBrush(theme.dividerSubtle, &trackBg);
            }
            for (size_t di = 0; di < driveMetadata_.size(); ++di) {
                const auto& dm = driveMetadata_[di];
                const int r = static_cast<int>(di) / cols;
                const int c = static_cast<int>(di) % cols;
                const float cx = contentX + c * (cardW + cardGap);
                const float cy = cardsTop + r * (cardH + cardGap);
                if (cy + cardH < kBadgeHeight || cy > viewportHeight) continue;
                const D2D1_RECT_F cardRect = D2D1::RectF(cx, cy, cx + cardW, cy + cardH);
                const bool driveFocused = isActivePane && homeDriveFocus_[paneIndex] == static_cast<int>(di);
                if (driveFocused && highContrast) {
                    ffui::UiFillRoundedRect(context, cardRect, selectionBrush_.Get(), kHomeRadiusMedium);
                } else if (driveFocused && !highContrast && selectionSoftBrush_) {
                    ffui::UiFillRoundedRect(context, cardRect, selectionSoftBrush_.Get(), kHomeRadiusMedium);
                } else if (cardBg) {
                    ffui::UiFillRoundedRect(context, cardRect, cardBg.Get(), kHomeRadiusMedium);
                }
                const bool hoveredDrive = isActivePane && hoverColumn_ == -1 &&
                                          hoverItem_ == (-100 - static_cast<int>(di)) &&
                                          (hoverActive_ || lingerFade) && !highContrast;
                if (hoveredDrive) {
                    const float alpha = hoverOpacity_.Value();
                    if (alpha > 0.001f) {
                        D2D1_COLOR_F transparentOverlay = theme.hoverOverlay;
                        transparentOverlay.a = 0.0f;
                        ffui::UiFillHoverOverlay(context, cardRect, kHomeRadiusMedium,
                                                 ffui::UiLerpColor(transparentOverlay, theme.hoverOverlay, alpha),
                                                 &hoverOverlayBrush_);
                    }
                }
                if (borderBrush_) {
                    D2D1_ROUNDED_RECT cr{cardRect, kHomeRadiusMedium, kHomeRadiusMedium};
                    ID2D1SolidColorBrush* strokeBr = driveFocused && focusStrokeBrush_
                        ? focusStrokeBrush_.Get()
                        : (highContrast ? borderBrush_.Get()
                                        : (hoveredDrive ? selectionBrush_.Get() : dividerBrush_.Get()));
                    context->DrawRoundedRectangle(&cr, strokeBr, driveFocused ? 1.5f : 1.0f);
                }
                ID2D1SolidColorBrush* driveTextBrush = textBrush_.Get();
                ID2D1SolidColorBrush* driveMutedBrush = textSecondaryBrush_.Get();
                if (highContrast && driveFocused &&
                    SUCCEEDED(ffui::UiEnsureSolidBrush(context, ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT)),
                                                        &rowSubtextBrush_))) {
                    driveTextBrush = rowSubtextBrush_.Get();
                    driveMutedBrush = rowSubtextBrush_.Get();
                }
                const wchar_t* driveGlyph = (dm.driveType == DRIVE_REMOVABLE) ? L"\uE88E"
                    : (dm.driveType == DRIVE_REMOTE) ? L"\uE8CE" : L"\uEDA2";
                const D2D1_RECT_F driveGlyphRect = D2D1::RectF(cx + 12.0f, cy + 8.0f, cx + 38.0f, cy + 36.0f);
                ID2D1SolidColorBrush* glyphBr = highContrast ? driveTextBrush : selectionBrush_.Get();
                if (glyphFormat_ && IsMdl2GlyphMapped(driveGlyph[0])) {
                    context->DrawText(driveGlyph, 1, glyphFormat_.Get(), driveGlyphRect, glyphBr);
                } else {
                    const D2D1_ROUNDED_RECT iconBox{D2D1::RectF(cx + 14.0f, cy + 16.0f, cx + 32.0f, cy + 28.0f), 2.0f, 2.0f};
                    context->DrawRoundedRectangle(&iconBox, glyphBr, 1.4f);
                    context->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 27.0f, cy + 22.0f), 1.5f, 1.5f), glyphBr);
                }
                const std::wstring dName = dm.DisplayName();
                const float fsPillW = dm.fileSystem.empty() ? 0.0f : 44.0f;
                DrawHomeText(dName, D2D1::RectF(cx + 42.0f, cy + 8.0f, cx + cardW - 12.0f - fsPillW, cy + 28.0f),
                             driveTextBrush, textFormat_.Get());
                if (!dm.fileSystem.empty()) {
                    DrawHomeText(dm.fileSystem, D2D1::RectF(cx + cardW - 10.0f - fsPillW, cy + 10.0f, cx + cardW - 10.0f, cy + 26.0f),
                                 highContrast ? driveMutedBrush : textTertiaryBrush_.Get(), captionFormat);
                }
                if (dm.spaceKnown && dm.totalBytes > 0) {
                    const std::wstring capText = ffui::FormatSize(dm.freeBytes) + L" free of " + ffui::FormatSize(dm.totalBytes);
                    DrawHomeText(capText, D2D1::RectF(cx + 42.0f, cy + 28.0f, cx + cardW - 12.0f, cy + 44.0f),
                                 driveMutedBrush, captionFormat);
                    const float barLeft = cx + 42.0f;
                    const float barRight = cx + cardW - 14.0f;
                    const float barTop = cy + 50.0f;
                    const float barBottom = cy + 56.0f;
                    if (barRight > barLeft + 24.0f) {
                        const D2D1_RECT_F trackRect = D2D1::RectF(barLeft, barTop, barRight, barBottom);
                        if (highContrast) {
                            const D2D1_ROUNDED_RECT tr{trackRect, 3.0f, 3.0f};
                            context->DrawRoundedRectangle(&tr, driveTextBrush, 1.0f);
                        } else if (trackBg) {
                            ffui::UiFillRoundedRect(context, trackRect, trackBg.Get(), 3.0f);
                        }
                        const double ratio = dm.UsedRatio();
                        const float fillW = (std::max)(4.0f, static_cast<float>((barRight - barLeft) * ratio));
                        const D2D1_RECT_F fillRect = D2D1::RectF(barLeft, barTop, (std::min)(barRight, barLeft + fillW), barBottom);
                        if (highContrast) {
                            ffui::UiFillRoundedRect(context, fillRect, driveFocused ? driveTextBrush : selectionBrush_.Get(), 3.0f);
                        } else {
                            const D2D1_COLOR_F fillCol = ratio >= 0.90 ? theme.error : (ratio >= 0.80 ? theme.warning : theme.accent);
                            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fillB;
                            if (SUCCEEDED(context->CreateSolidColorBrush(fillCol, &fillB)) && fillB) {
                                ffui::UiFillRoundedRect(context, fillRect, fillB.Get(), 3.0f);
                            }
                        }
                    }
                }
            }
            const int rows = (static_cast<int>(driveMetadata_.size()) + cols - 1) / cols;
            totalHomeH += 48.0f + rows * (cardH + cardGap) + 16.0f;
        }

        DrawThinScrollbar(context, paneX + paneWidth, kBadgeHeight, viewportHeight - kBadgeHeight,
                          totalHomeH, vso, theme, highContrast);
        context->PopAxisAlignedClip();
    };

    if (dualPane_) {
        const float pane0W = PaneWidth(0, viewportSize.width);
        const float pane1X = PaneOriginX(1, viewportSize.width);
        const float pane1W = PaneWidth(1, viewportSize.width);
        if (homePane_[0]) RenderHomePane(0, 0.0f, pane0W, viewportSize.height);
        else RenderPane(columns_, 0.0f, pane0W, scrollOffset, verticalScrollOffset_, activePane_ == 0,
                        focusedColumnIndex_);
        if (homePane_[1]) RenderHomePane(1, pane1X, pane1W, viewportSize.height);
        else RenderPane(columns2_, pane1X, pane1W, scrollOffset2, verticalScrollOffset2_, activePane_ == 1,
                        focusedColumnIndex2_);

        // Active-pane visual indicator across all view modes (Home/Columns/Details/Grid).
        const float activeX = PaneOriginX(activePane_, viewportSize.width);
        const float activeW = PaneWidth(activePane_, viewportSize.width);
        if (activeW > 4.0f) {
            ID2D1SolidColorBrush* activeBarBrush = highContrast ? borderBrush_.Get() : selectionBrush_.Get();
            if (activeBarBrush) {
                context->FillRectangle(
                    D2D1::RectF(activeX, kBadgeHeight, activeX + activeW, kBadgeHeight + 2.0f),
                    activeBarBrush);
            }
        }
        // Dual-pane splitter divider + subtle centered grip handle.
        context->DrawLine(D2D1_POINT_2F{pane0W, kBadgeHeight}, D2D1_POINT_2F{pane0W, viewportSize.height},
                           borderBrush_.Get(), 2.0f);
        const float gripMidY = kBadgeHeight + (std::max)(0.0f, viewportSize.height - kBadgeHeight) * 0.5f;
        if (viewportSize.height > kBadgeHeight + 36.0f && selectionSoftBrush_) {
            ffui::UiFillRoundedRect(context,
                                    D2D1::RectF(pane0W - 2.0f, gripMidY - 14.0f, pane0W + 2.0f, gripMidY + 14.0f),
                                    highContrast ? borderBrush_.Get() : textTertiaryBrush_.Get(), 1.5f);
        }
    } else {
        if (homePane_[0]) RenderHomePane(0, 0.0f, viewportSize.width, viewportSize.height);
        else RenderPane(columns_, 0.0f, viewportSize.width, scrollOffset, verticalScrollOffset_, true,
                        focusedColumnIndex_);
    }

    // Rubber-band marquee selection overlay
    if (marqueeActive_ && !highContrast) {
        const D2D1_RECT_F mRect = D2D1::RectF(
            (std::min)(marqueeStart_.x, marqueeCurrent_.x),
            (std::min)(marqueeStart_.y, marqueeCurrent_.y),
            (std::max)(marqueeStart_.x, marqueeCurrent_.x),
            (std::max)(marqueeStart_.y, marqueeCurrent_.y));
        D2D1_COLOR_F fillCol = theme.accent;
        fillCol.a = 0.16f;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fillBrush;
        if (SUCCEEDED(context->CreateSolidColorBrush(fillCol, &fillBrush)) && fillBrush) {
            context->FillRectangle(mRect, fillBrush.Get());
        }
        if (focusStrokeBrush_) {
            context->DrawRectangle(mRect, focusStrokeBrush_.Get(), 1.0f);
        }
    }

    // Type-ahead jump pill (fades out after 1.1s of inactivity)
    if (!typeAheadBuffer_.empty() && (nowMs - typeAheadLastMs_) <= 1100 && badgeTextFormat_) {
        const std::wstring pillText = L"Jump: " + typeAheadBuffer_;
        const float pillW = std::clamp(64.0f + static_cast<float>(pillText.size()) * 7.2f, 96.0f, 240.0f);
        const D2D1_RECT_F pill = D2D1::RectF(
            (std::max)(8.0f, viewportSize.width - pillW - 14.0f),
            (std::max)(kBadgeHeight + 4.0f, viewportSize.height - 62.0f),
            viewportSize.width - 14.0f,
            (std::max)(kBadgeHeight + 30.0f, viewportSize.height - 34.0f));
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> bg;
        if (SUCCEEDED(context->CreateSolidColorBrush(theme.surfaceElevated, &bg)) && bg) {
            ffui::UiFillRoundedRect(context, pill, bg.Get(), ffui::UiMetrics::kRadiusSmall);
        }
        if (borderBrush_) {
            D2D1_ROUNDED_RECT rr{pill, ffui::UiMetrics::kRadiusSmall, ffui::UiMetrics::kRadiusSmall};
            context->DrawRoundedRectangle(&rr, borderBrush_.Get(), 1.0f);
        }
        ffui::UiDrawTextCentered(context, badgeTextFormat_.Get(), pillText.c_str(), pill, textBrush_.Get());
    }
}

void ColumnView::SetDualPane(bool enabled) {
    if (dualPane_ == enabled) return;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (enabled) {
            // NavigationWorkspace creates the second context at the current
            // location. Clone the visible column model so the new pane is useful
            // immediately instead of presenting an empty surface until another
            // navigation event occurs.
            // quick-access-home 4.2: if pane 0 is Home, do NOT clone its (empty)
            // column model into pane 2 -- the shell sets pane 2's state right after.
            if (homePane_[0]) {
                columns2_.clear();
            } else {
                columns2_ = columns_;
            }
            focusedColumnIndex2_ = focusedColumnIndex_;
            scrollOffset2_ = scrollOffset_;
            verticalScrollOffset2_ = verticalScrollOffset_;
        }
        dualPane_ = enabled;
        if (!enabled) {
            // NavigationWorkspace keeps whichever pane was active when the user
            // disabled dual-pane mode. Promote that pane's rendered model to the
            // single-pane slot instead of silently reverting to the old left pane.
            if (activePane_ == 1) {
                columns_ = std::move(columns2_);
                focusedColumnIndex_ = focusedColumnIndex2_;
                scrollOffset_ = scrollOffset2_;
                verticalScrollOffset_ = verticalScrollOffset2_;
                homePane_[0] = homePane_[1];
                homeFocus_[0] = homeFocus_[1];
            }
            columns2_.clear();
            homePane_[1] = false;
            homeFocus_[1] = {};
            activePane_ = 0;
        }
    }
    // semantic-uia-core-surfaces 2.6: report the actual group transition.
    // Emitting both directions for every toggle made UIA clients observe an
    // impossible remove/add pair and obscured the fragment replacement
    // boundary.
    NotifyUia({enabled ? UiaEventKind::StructureBulkAdded : UiaEventKind::StructureBulkRemoved,
               -1, -1, -1, -1, -1, /*home=*/false, /*group=*/true});
}

void ColumnView::SetBrowseContentActive(bool active) {
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (browseContentActive_ == active) return;
        browseContentActive_ = active;
    }
    // original-vision-journey-recovery: a tool replaces the complete Browse
    // presentation. Retire its fragment, including client-held Home items,
    // and mint a fresh fragment when Browse is presented again.
    NotifyUia({active ? UiaEventKind::StructureBulkAdded : UiaEventKind::StructureBulkRemoved,
               -1, -1, -1, -1, -1, /*home=*/false, /*group=*/true});
}

bool ColumnView::BrowseContentActive() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    return browseContentActive_;
}

void ColumnView::ActivatePane(int paneIndex) {
    bool changed = false;
    if (paneIndex == 0 || (dualPane_ && paneIndex == 1)) {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        changed = activePane_ != paneIndex;
        activePane_ = paneIndex;
    }
    // semantic-uia-core-surfaces 2.6: pane switch moves the logical focus.
    if (changed) {
        NotifyUia({UiaEventKind::FocusChanged});
    }
}

std::vector<Column>& ColumnView::ActiveColumns() {
    return activePane_ == 0 ? columns_ : columns2_;
}

const std::vector<Column>& ColumnView::ActiveColumns() const {
    return activePane_ == 0 ? columns_ : columns2_;
}

int& ColumnView::ActiveFocusedColumnIndex() {
    return activePane_ == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
}

float& ColumnView::ActiveScrollOffset() {
    return activePane_ == 0 ? scrollOffset_ : scrollOffset2_;
}

void ColumnView::SaveActivePaneState(std::vector<std::wstring>& outColumnPaths, int& outFocusedIndex, float& outScrollOffset) const {
    SavePaneState(activePane_, outColumnPaths, outFocusedIndex, outScrollOffset);
}

void ColumnView::SavePaneState(int paneIndex, std::vector<std::wstring>& outColumnPaths,
                               int& outFocusedIndex, float& outScrollOffset) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    // quick-access-home 4.2: a Home pane has no column model to persist, so the
    // shell treats an empty result as "re-navigate from currentPath" (which for
    // Home means staying Home). Stale column paths must never persist.
    if (paneIndex < 0 || paneIndex > 1 || (paneIndex == 1 && !dualPane_) || homePane_[paneIndex]) {
        outColumnPaths.clear();
        outFocusedIndex = 0;
        outScrollOffset = 0.0f;
        return;
    }
    const auto& columns = paneIndex == 0 ? columns_ : columns2_;
    const int focusedIndex = paneIndex == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
    const float scrollOffset = paneIndex == 0 ? scrollOffset_ : scrollOffset2_;
    outColumnPaths.clear();
    outColumnPaths.reserve(columns.size());
    for (const auto& column : columns) {
        outColumnPaths.push_back(column.path);
    }
    outFocusedIndex = focusedIndex;
    outScrollOffset = scrollOffset;
}

void ColumnView::RestoreActivePaneState(const std::vector<std::wstring>& columnPaths, int focusedIndex, float scrollOffset) {
    RestorePaneState(activePane_, columnPaths, focusedIndex, scrollOffset);
}

void ColumnView::RestorePaneState(int paneIndex, const std::vector<std::wstring>& columnPaths,
                                  int focusedIndex, float scrollOffset) {
    if (columnPaths.empty()) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        // quick-access-home 4.2: ignore restore for Home panes; the shell sets
        // Home state separately via SetPaneHome, so no stale columns reappear.
        if (paneIndex < 0 || paneIndex > 1 || (paneIndex == 1 && !dualPane_) || homePane_[paneIndex]) return;
        auto& columns = paneIndex == 0 ? columns_ : columns2_;
        int& focusedIndexRef = paneIndex == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
        float& scrollOffsetRef = paneIndex == 0 ? scrollOffset_ : scrollOffset2_;
        columns.clear();
        for (const auto& path : columnPaths) {
            Column column;
            column.path = path;
            columns.push_back(std::move(column));
        }
        focusedIndexRef = std::clamp(focusedIndex, 0, static_cast<int>(columns.size()) - 1);
        scrollOffsetRef = scrollOffset;
        changed = true;
    }
    // semantic-uia-core-surfaces 2.6: structure events fire post-lock.
    if (changed) {
        NotifyUia({UiaEventKind::StructureBulkRemoved, paneIndex, -1, -1});
        NotifyUia({UiaEventKind::StructureBulkAdded, paneIndex, -1, -1});
    }
    for (const auto& path : columnPaths) {
        if (!path.empty() && engineClient_ != nullptr) engineClient_->RequestDirectory(path);
    }
}

// ---------------------------------------------------------------------------
// semantic-uia-core-surfaces: UiaSurface implementation. Every query
// projects real render/interaction state; every action routes into the exact
// mutation logic keyboard/mouse input uses (design D3/D7-D10).
// ---------------------------------------------------------------------------

UiaViewGeometry ColumnView::UiaGeometry() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    return uiaGeometry_;
}

int ColumnView::UiaPaneCount() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    return dualPane_ ? 2 : 1;
}

int ColumnView::UiaActivePane() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    return activePane_;
}

bool ColumnView::UiaPaneIsHome(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    return (pane == 0 || pane == 1) && homePane_[static_cast<size_t>(pane)];
}

int ColumnView::UiaColumnCount(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return 0;
    return static_cast<int>((pane == 0 ? columns_ : columns2_).size());
}

UiaColumnInfo ColumnView::UiaColumnInfoOf(int pane, int col) const {
    UiaColumnInfo info;
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return info;
    const auto& columns = pane == 0 ? columns_ : columns2_;
    if (col < 0 || col >= static_cast<int>(columns.size())) return info;
    const Column& column = columns[static_cast<size_t>(col)];
    info.path = column.path;
    info.displayPath = ffui::NormalizeDisplayPath(column.path);
    info.itemCount = static_cast<int>(column.items.size());
    switch (column.freshness.state) {
        case SnapshotViewState::Unavailable:
            info.status = UiaColumnStatus::Unavailable;
            // ui-v3 column-view: announce exactly what the StatePanel paints
            // (canonical heading + detailed sentence).
            info.statusText = ColumnStateAnnouncement(column);
            break;
        case SnapshotViewState::Loading:
        case SnapshotViewState::StaleWithError:
            info.status = UiaColumnStatus::Loading;
            info.statusText = StatusMessage(column);
            break;
        case SnapshotViewState::Current:
            if (column.items.empty()) {
                info.status = UiaColumnStatus::Empty;
                info.statusText = L"Empty folder"; // ui-v3 column-view: matches the painted panel title
            }
            break;
    }
    return info;
}

UiaItemInfo ColumnView::UiaItemInfoOf(int pane, int col, int row) const {
    UiaItemInfo info;
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return info;
    const auto& columns = pane == 0 ? columns_ : columns2_;
    if (col < 0 || col >= static_cast<int>(columns.size())) return info;
    const Column& column = columns[static_cast<size_t>(col)];
    if (row < 0 || row >= static_cast<int>(column.items.size())) return info;
    const ColumnItem& item = column.items[static_cast<size_t>(row)];
    info.name = item.name;
    info.isDirectory = item.isDirectory;
    info.sizeBytes = item.sizeBytes;
    info.attributes = item.attributes;
    info.volumeRowId = item.volumeRowId;
    info.fileIdLow = item.fileIdLow;
    info.fileIdHigh = item.fileIdHigh;
    info.fullPath = JoinPath(column.path, item.name);
    info.displayFullPath = ffui::NormalizeDisplayPath(info.fullPath);
    info.selected = column.selectedIndices.contains(row);
    info.focused = column.focusIndex == row;
    return info;
}

int ColumnView::UiaFocusedColumn(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return 0;
    return pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
}

int ColumnView::UiaFocusedRow(int pane, int column) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return -1;
    const auto& columns = pane == 0 ? columns_ : columns2_;
    if (column < 0 || column >= static_cast<int>(columns.size())) return -1;
    return columns[static_cast<size_t>(column)].focusIndex;
}

float ColumnView::UiaVerticalScroll(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return 0.0f;
    return pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
}

int ColumnView::UiaHomeItemCount(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return 0;
    return ComputeHomeLayoutForPane(pane).totalItemCount;
}

UiaHomeItemInfo ColumnView::UiaHomeItemInfoOf(int pane, int globalIndex) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    UiaHomeItemInfo info;
    if (pane != 0 && pane != 1) return info;
    const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
    const HomeItemLayout* found = FindHomeItem(layout, globalIndex);
    if (found == nullptr) return info;
    info.sectionKind = found->sectionIndex;
    info.indexInSection = found->indexInSection;
    info.globalIndex = globalIndex;
    info.x = found->x;
    info.y = found->y;
    info.width = found->width;
    info.height = found->height;
    info.enabled = HomeItemFocusable(homeData_, *found);
    switch (static_cast<HomeSectionKind>(found->sectionIndex)) {
        case HomeSectionKind::Pinned: {
            // ui-v3 home 4: an empty Pinned list emits no items at all (no
            // dead hint box), so an emitted item always maps to a bookmark.
            const auto& b = homeData_.pinned[static_cast<size_t>(found->indexInSection)];
            info.primary = HomeBookmarkDisplayName(b);
            info.secondary = ffui::NormalizeDisplayPath(b.path);
            info.value = b.path;
            break;
        }
        case HomeSectionKind::RecentFolders: {
            // ui-v3 home 3: Name mirrors the painted leaf-name label while the
            // full path rides the secondary line and stays the Value, so
            // activation and identity are unchanged.
            const std::wstring& path =
                homeData_.recentFolders[static_cast<size_t>(found->indexInSection)];
            const std::wstring displayPath = ffui::NormalizeDisplayPath(path);
            info.primary = HomeLeafName(displayPath);
            if (info.primary.empty()) info.primary = displayPath;
            info.secondary = displayPath;
            info.value = path;
            break;
        }
        case HomeSectionKind::RecentSearches:
            info.primary = homeData_.recentSearches[static_cast<size_t>(found->indexInSection)];
            info.value = info.primary;
            break;
        case HomeSectionKind::CommonLocations: {
            const auto& b = homeData_.knownFolders[static_cast<size_t>(found->indexInSection)];
            info.primary = HomeBookmarkDisplayName(b);
            info.secondary = ffui::NormalizeDisplayPath(b.path);
            info.value = b.path;
            break;
        }
        case HomeSectionKind::QuickActions: {
            static const wchar_t* kLabels[] = {L"New Tab", L"Search", L"Analyze Storage", L"Open Path",
                                               L"Settings"};
            static const wchar_t* kCommands[] = {
                L"navigation.new-tab", L"search.focus", L"storage.analyze", L"navigation.focus-path",
                L"app.settings"};
            if (found->indexInSection >= 0 && found->indexInSection < ffui::kHomeActionCount) {
                info.primary = kLabels[found->indexInSection];
                info.value = kCommands[found->indexInSection];
            }
            break;
        }
    }
    return info;
}

int ColumnView::UiaHomeSectionCount(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return 0;
    return static_cast<int>(ComputeHomeLayoutForPane(pane).sections.size());
}

UiaHomeSectionInfo ColumnView::UiaHomeSectionInfoOf(int pane, int section) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    UiaHomeSectionInfo info;
    if (pane != 0 && pane != 1) return info;
    const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
    if (section < 0 || section >= static_cast<int>(layout.sections.size())) return info;
    const HomeSectionLayout& s = layout.sections[static_cast<size_t>(section)];
    info.sectionKind = s.sectionIndex;
    info.itemCount = s.itemCount;
    info.firstGlobalIndex = s.itemStart;
    info.headerX = s.headerX;
    info.headerY = s.headerY;
    info.headerWidth = s.headerWidth;
    info.headerHeight = s.headerHeight;
    info.clearAffordance = s.itemCount > 0 &&
        (s.sectionIndex == static_cast<int>(HomeSectionKind::RecentFolders) ||
         s.sectionIndex == static_cast<int>(HomeSectionKind::RecentSearches));
    return info;
}

UiaHomeScrollInfo ColumnView::UiaHomeScrollInfoOf(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    UiaHomeScrollInfo info;
    if (pane != 0 && pane != 1) return info;
    const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
    info.columnCount = layout.columnCount;
    info.contentHeightDip = layout.contentHeight;
    return info;
}

int ColumnView::UiaHomeFocusTarget(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return kUiaHomeFocusNone;
    const HomeFocusEntry focus = pane == 0 ? homeFocus_[0] : homeFocus_[1];
    switch (focus.target) {
        case HomeFocusTarget::Item: return kUiaHomeFocusItem;
        case HomeFocusTarget::ClearRecentFolders: return kUiaHomeFocusClearRecentFolders;
        case HomeFocusTarget::ClearRecentSearches: return kUiaHomeFocusClearRecentSearches;
        default: return kUiaHomeFocusNone;
    }
}

int ColumnView::UiaHomeFocusIndex(int pane) const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    if (pane != 0 && pane != 1) return -1;
    return (pane == 0 ? homeFocus_[0] : homeFocus_[1]).itemIndex;
}

void ColumnView::UiaActivatePane(int pane) {
    ActivatePane(pane);
}

void ColumnView::UiaSelectItem(int pane, int col, int row) {
    UiaSelectionSnapshot before;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        before = CaptureUiaSelectionLocked(pane, col);
    }
    if (!before.valid) return;
    if (pane != activePane_) ActivatePane(pane);
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = pane == 0 ? columns_ : columns2_;
        if (col < 0 || col >= static_cast<int>(columns.size())) return;
        Column& column = columns[static_cast<size_t>(col)];
        if (row < 0 || row >= static_cast<int>(column.items.size())) return;
        SelectSingle(column, row);
        int& focusedIndex = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
        focusedIndex = col;
    }
    NotifyUiaSelectionTransition(before, pane);
}

void ColumnView::UiaToggleItem(int pane, int col, int row) {
    UiaSelectionSnapshot before;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        before = CaptureUiaSelectionLocked(pane, col);
    }
    if (!before.valid) return;
    if (pane != activePane_) ActivatePane(pane);
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = pane == 0 ? columns_ : columns2_;
        if (col < 0 || col >= static_cast<int>(columns.size())) return;
        Column& column = columns[static_cast<size_t>(col)];
        if (row < 0 || row >= static_cast<int>(column.items.size())) return;
        ToggleSelection(column, row);
        int& focusedIndex = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
        focusedIndex = col;
    }
    NotifyUiaSelectionTransition(before, pane);
}

void ColumnView::UiaRangeSelectItem(int pane, int col, int row) {
    UiaSelectionSnapshot before;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        before = CaptureUiaSelectionLocked(pane, col);
    }
    if (!before.valid) return;
    if (pane != activePane_) ActivatePane(pane);
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        auto& columns = pane == 0 ? columns_ : columns2_;
        if (col < 0 || col >= static_cast<int>(columns.size())) return;
        Column& column = columns[static_cast<size_t>(col)];
        if (row < 0 || row >= static_cast<int>(column.items.size())) return;
        SelectRange(column, row);
        int& focusedIndex = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
        focusedIndex = col;
    }
    NotifyUiaSelectionTransition(before, pane);
}

void ColumnView::UiaActivateItem(int pane, int col, int row) {
    if (pane != activePane_) ActivatePane(pane);
    ActivateItem(col, row, false, false);
}

void ColumnView::UiaSetItemFocus(int pane, int col, int row) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (pane != 0 && pane != 1) return;
        auto& columns = pane == 0 ? columns_ : columns2_;
        if (col < 0 || col >= static_cast<int>(columns.size())) return;
        if (row < 0 || row >= static_cast<int>(columns[static_cast<size_t>(col)].items.size())) return;
        int& focusedIndex = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
        Column& column = columns[static_cast<size_t>(col)];
        changed = focusedIndex != col || column.focusIndex != row;
        if (changed) {
            focusedIndex = col;
            column.focusIndex = row;
        }
    }
    if (changed) {
        NotifyUiaFocus();
    }
}

void ColumnView::UiaSetColumnFocus(int pane, int col) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (pane != 0 && pane != 1) return;
        auto& columns = pane == 0 ? columns_ : columns2_;
        if (col < 0 || col >= static_cast<int>(columns.size())) return;
        int& focusedIndex = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
        changed = focusedIndex != col;
        focusedIndex = col;
    }
    if (changed) {
        NotifyUiaFocus();
    }
}

void ColumnView::UiaScrollPane(int pane, float deltaX, float deltaY) {
    if (pane != 0 && pane != 1) return;
    // selection-input-hardening: snapshot the shared scroll state under the
    // mutex like every other accessor (a UIA client can race UI-thread
    // updates); ClampVerticalScrollForPane / UiaSetHorizontalScroll take the
    // lock themselves, so nothing is held across them.
    float heightDip = 0.0f;
    float currentHorizontal = 0.0f;
    bool home = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        heightDip = uiaGeometry_.heightDip;
        home = homePane_[static_cast<size_t>(pane)];
        currentHorizontal = pane == 0 ? uiaGeometry_.hScroll0Dip : scrollOffset2_;
    }
    if (deltaY != 0.0f) {
        ClampVerticalScrollForPane(pane, deltaY, heightDip);
    }
    if (deltaX != 0.0f && !home) {
        UiaSetHorizontalScroll(pane, currentHorizontal + deltaX);
    }
}

void ColumnView::UiaSetHorizontalScroll(int pane, float offsetDip) {
    if (pane != 0 && pane != 1) return;
    if (homePane_[static_cast<size_t>(pane)]) return;
    float clamped = 0.0f;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        const auto& columns = pane == 0 ? columns_ : columns2_;
        const float paneWidth = PaneWidth(pane, uiaGeometry_.widthDip);
        const float maxScroll = (std::max)(0.0f,
            static_cast<float>(columns.size()) * kColumnWidth - paneWidth);
        clamped = std::clamp(offsetDip, 0.0f, maxScroll);
        if (pane == 1) {
            scrollOffset2_ = clamped;
            // selection-model-interactions click fix: the UIA providers derive
            // pane-1 BoundingRectangles from uiaGeometry_.hScroll1Dip, which is
            // otherwise only re-pushed by WindowShell::Render. A direct
            // Scroll-pattern write must move the cached geometry together with
            // scrollOffset2_, or the reported row rects (and native clicks at
            // their centers) stay at the pre-scroll position while the render
            // and hit-test paths already use the new offset.
            uiaGeometry_.hScroll1Dip = clamped;
        }
    }
    // Pane 0's horizontal offset is shell-animated (Shift+wheel path); the
    // shell registered the writer and animates the same FloatAnimation.
    if (pane == 0 && uiaHorizontalScrollWriter_) {
        uiaHorizontalScrollWriter_(clamped);
    }
    // Pane 1 has no animation bridge: request a frame directly so the painted
    // rows catch up with the offset the providers now report.
    if (pane == 1 && repaint_) {
        repaint_();
    }
}

void ColumnView::ScrollUiaItemIntoViewLocked(int pane, Column& column, int row) {
    // Same clamp math as EnsureFocusedItemVisible, without touching focus
    // (including the same status-banner inset).
    const float visibleHeight =
        (std::max)(0.0f, uiaGeometry_.heightDip - kBadgeHeight - ColumnContentTopInset(column.freshness.state));
    const float top = static_cast<float>(row) * BrowseRowHeight();
    const float bottom = top + BrowseRowHeight();
    float& offset = pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
    if (top < offset) offset = top;
    else if (bottom > offset + visibleHeight) offset = bottom - visibleHeight;
    const float maximum = (std::max)(0.0f,
        static_cast<float>(column.items.size()) * BrowseRowHeight() - visibleHeight);
    offset = std::clamp(offset, 0.0f, maximum);
}

void ColumnView::UiaScrollItemIntoView(int pane, int col, int row) {
    bool scrolled = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (pane != 0 && pane != 1) return;
        auto& columns = pane == 0 ? columns_ : columns2_;
        if (col < 0 || col >= static_cast<int>(columns.size())) return;
        Column& column = columns[static_cast<size_t>(col)];
        if (row < 0 || row >= static_cast<int>(column.items.size())) return;
        ScrollUiaItemIntoViewLocked(pane, column, row);
        scrolled = true;
    }
    // Providers query the vertical offset live (UiaVerticalScroll), but the
    // painted rows lag until the next frame; request one post-lock so a click
    // at the freshly reported bounds lands on the moved row.
    if (scrolled && repaint_) {
        repaint_();
    }
}

void ColumnView::UiaActivateHomeItem(int pane, int globalIndex, bool openInNewTab) {
    if (pane != 0 && pane != 1) return;
    ActivateHomeItem(pane, globalIndex, openInNewTab);
}

bool ColumnView::MatchesUiaBrowseTargetLocked(const UiaBrowseActionRequest& request) const {
    if (!request.ownerLifetime || !request.ownerLifetime->alive ||
        !request.fragmentLifetime || !request.fragmentLifetime->alive || !browseContentActive_ ||
        request.pane < 0 || request.pane >= (dualPane_ ? 2 : 1) || homePane_[static_cast<size_t>(request.pane)]) return false;
    const auto& columns = request.pane == 0 ? columns_ : columns2_;
    if (request.column < 0 || request.column >= static_cast<int>(columns.size())) return false;
    const auto& column = columns[static_cast<size_t>(request.column)];
    if (UiaHashWide(column.path) != request.pathHash) return false;
    if (request.kind == UiaBrowseActionKind::FocusColumn) return true;
    if (request.row < 0 || request.row >= static_cast<int>(column.items.size())) return false;
    const auto& item = column.items[static_cast<size_t>(request.row)];
    return UiaItemIdentityHash(item.volumeRowId, item.fileIdLow, item.fileIdHigh,
                               JoinPath(column.path, item.name)) == request.itemHash;
}

bool ColumnView::UiaDispatchBrowseAction(const UiaBrowseActionRequest& request) {
    const HWND owner = UiaGeometry().hwnd;
    if (owner == nullptr || !IsWindow(owner)) return false;
    const DWORD thread = GetWindowThreadProcessId(owner, nullptr);
    if (thread == 0) return false;
    // Route even same-thread callers through the shell's canonical post-action
    // reconciliation. No model lock is held across this synchronous dispatch.
    return SendMessageW(owner, WM_APP_COLUMNVIEW_BROWSE_ACTION, 0,
                        reinterpret_cast<LPARAM>(&request)) != 0;
}

bool ColumnView::HandleUiaBrowseAction(const UiaBrowseActionRequest& request) {
    const HWND owner = UiaGeometry().hwnd;
    if (owner == nullptr || GetWindowThreadProcessId(owner, nullptr) != GetCurrentThreadId() ||
        uiaProvider_ == nullptr || request.ownerLifetime != uiaState_ || !uiaState_->alive) return false;
    const auto* provider = static_cast<ColumnViewUiaProvider*>(uiaProvider_.Get());
    if (request.kind == UiaBrowseActionKind::FocusRoot) {
        if (request.fragmentLifetime && (request.fragmentLifetime != provider->FragmentState() ||
            !request.fragmentLifetime->alive || !UiaBrowseContentActive())) return false;
        ::SetFocus(owner);
        return GetFocus() == owner;
    }
    if (request.fragmentLifetime != provider->FragmentState()) return false;
    if (request.kind == UiaBrowseActionKind::FocusPane) {
        {
            std::lock_guard<std::mutex> lock(columnsMutex_);
            if (!request.fragmentLifetime || !request.fragmentLifetime->alive || !browseContentActive_ ||
                request.pane < 0 || request.pane >= (dualPane_ ? 2 : 1)) return false;
        }
        ActivatePane(request.pane);
        ::SetFocus(owner);
        return GetFocus() == owner;
    }
    if (request.kind == UiaBrowseActionKind::Invoke) {
        return ActivateItem(request.column, request.row, false, false, &request);
    }
    UiaSelectionSnapshot before;
    bool notifySelection = false;
    bool notifyFocus = false;
    bool scrolled = false;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        if (!MatchesUiaBrowseTargetLocked(request)) return false;
        auto& column = (request.pane == 0 ? columns_ : columns2_)[static_cast<size_t>(request.column)];
        int& focus = request.pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
        before = CaptureUiaSelectionLocked(request.pane, request.column);
        switch (request.kind) {
        case UiaBrowseActionKind::Select:
            SelectSingle(column, request.row);
            focus = request.column;
            notifySelection = true;
            break;
        case UiaBrowseActionKind::AddSelection:
        case UiaBrowseActionKind::RemoveSelection: {
            const bool selected = column.selectedIndices.contains(request.row);
            const bool wanted = request.kind == UiaBrowseActionKind::AddSelection;
            if (selected != wanted) {
                ToggleSelection(column, request.row);
                focus = request.column;
                notifySelection = true;
            }
            break;
        }
        case UiaBrowseActionKind::FocusColumn:
            notifyFocus = focus != request.column;
            focus = request.column;
            break;
        case UiaBrowseActionKind::FocusItem:
            notifyFocus = focus != request.column || column.focusIndex != request.row;
            focus = request.column;
            column.focusIndex = request.row;
            break;
        case UiaBrowseActionKind::ScrollItem: {
            ScrollUiaItemIntoViewLocked(request.pane, column, request.row);
            scrolled = true;
            break;
        }
        default: return false;
        }
    }
    if (notifySelection) {
        ActivatePane(request.pane);
        NotifyUiaSelectionTransition(before, request.pane);
    }
    if (request.kind == UiaBrowseActionKind::FocusItem || request.kind == UiaBrowseActionKind::FocusColumn) {
        ActivatePane(request.pane);
        ::SetFocus(owner);
        if (notifyFocus) NotifyUiaFocus();
        return GetFocus() == owner;
    }
    if (scrolled && repaint_) repaint_();
    return true;
}

bool ColumnView::UiaDispatchHomeAction(const UiaHomeActionRequest& request) {
    const HWND owner = UiaGeometry().hwnd;
    if (owner == nullptr || !IsWindow(owner)) return false;
    const DWORD ownerThread = GetWindowThreadProcessId(owner, nullptr);
    if (ownerThread == 0) return false;
    if (ownerThread == GetCurrentThreadId()) return HandleUiaHomeAction(request);
    // Synchronous dispatch keeps this closed-data request alive until the
    // owner has validated it. Never execute shell callbacks on failure.
    return SendMessageW(owner, WM_APP_COLUMNVIEW_HOME_ACTION, 0,
                        reinterpret_cast<LPARAM>(&request)) != 0;
}

bool ColumnView::HandleUiaHomeAction(const UiaHomeActionRequest& request) {
    const HWND owner = UiaGeometry().hwnd;
    if (owner == nullptr || GetWindowThreadProcessId(owner, nullptr) != GetCurrentThreadId() ||
        uiaProvider_ == nullptr || request.ownerLifetime != uiaState_) return false;
    const auto* provider = static_cast<ColumnViewUiaProvider*>(uiaProvider_.Get());
    if (request.fragmentLifetime != provider->FragmentState()) return false;
    // Validation and the canonical activation now share the UI thread. A
    // changed item, retired fragment, or hidden workspace cannot retarget.
    return UiaSurface::UiaDispatchHomeAction(request);
}

void ColumnView::UiaActivateHomeClear(int pane, int clearKind) {
    if (pane != 0 && pane != 1 || homeActivateCallback_ == nullptr) return;
    HomeActivation activation;
    activation.kind = clearKind == kUiaHomeClearRecentFolders
        ? HomeActionKind::ClearRecentFolders : HomeActionKind::ClearRecentSearches;
    homeActivateCallback_(activation);
}

void ColumnView::UiaSetHomeFocusItem(int pane, int globalIndex) {
    if (pane != 0 && pane != 1) return;
    const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
    const HomeItemLayout* found = FindHomeItem(layout, globalIndex);
    if (found == nullptr || !HomeItemFocusable(homeData_, *found)) return;
    HomeFocusEntry& focus = pane == 0 ? homeFocus_[0] : homeFocus_[1];
    homeDriveFocus_[pane] = -1;
    const HomeFocusEntry target{HomeFocusTarget::Item, globalIndex};
    if (focus == target) return;
    focus = target;
    NotifyUiaFocus();
}

void ColumnView::UiaSetHomeFocusClear(int pane, int clearKind) {
    if (pane != 0 && pane != 1) return;
    const int wantedSection = clearKind == kUiaHomeClearRecentFolders
        ? static_cast<int>(HomeSectionKind::RecentFolders)
        : static_cast<int>(HomeSectionKind::RecentSearches);
    const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
    bool present = false;
    for (const auto& section : layout.sections) {
        if (section.sectionIndex == wantedSection && section.itemCount > 0) {
            present = true;
            break;
        }
    }
    if (!present) return;
    HomeFocusEntry& focus = pane == 0 ? homeFocus_[0] : homeFocus_[1];
    homeDriveFocus_[pane] = -1;
    const HomeFocusTarget target = clearKind == kUiaHomeClearRecentFolders
        ? HomeFocusTarget::ClearRecentFolders : HomeFocusTarget::ClearRecentSearches;
    if (focus.target == target && focus.itemIndex == -1) return;
    focus = {target, -1};
    NotifyUiaFocus();
}

void ColumnView::UiaScrollHomeItemIntoView(int pane, int globalIndex) {
    if (pane != 0 && pane != 1 || !homePane_[static_cast<size_t>(pane)]) return;
    const HomeLayoutResult layout = ComputeHomeLayoutForPane(pane);
    float itemTop = 0.0f;
    float itemBottom = 0.0f;
    for (const auto& item : layout.items) {
        if (item.globalIndex == globalIndex) {
            itemTop = item.y;
            itemBottom = item.y + item.height;
            break;
        }
    }
    if (itemTop == 0.0f && itemBottom == 0.0f) return;
    std::lock_guard<std::mutex> lock(columnsMutex_);
    const float visibleHeight = (std::max)(0.0f, uiaGeometry_.heightDip - kBadgeHeight);
    float& offset = pane == 0 ? verticalScrollOffset_ : verticalScrollOffset2_;
    if (itemTop < offset) offset = itemTop;
    else if (itemBottom > offset + visibleHeight) offset = itemBottom - visibleHeight;
    const float maximum = (std::max)(0.0f, layout.contentHeight - visibleHeight);
    offset = std::clamp(offset, 0.0f, maximum);
}

// --- provider plumbing ------------------------------------------------------

std::wstring ColumnView::UiaDetailsStatus() const {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    return uiaDetailsStatus_;
}

void ColumnView::SetUiaDetailsStatus(std::wstring status) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    uiaDetailsStatus_ = std::move(status);
}

void ColumnView::SetUiaGeometry(const UiaViewGeometry& geometry) {
    std::lock_guard<std::mutex> lock(columnsMutex_);
    uiaGeometry_ = geometry;
}

void ColumnView::SetUiaKeyboardFocusOwned(bool owned) {
    // Kept in sync with the real focus owner by the shell (WM_SETFOCUS /
    // WM_KILLFOCUS and every render); providers project it into
    // HasKeyboardFocus.
    std::lock_guard<std::mutex> lock(columnsMutex_);
    uiaGeometry_.keyboardFocus = owned;
}

void ColumnView::SetUiaHorizontalScrollWriter(std::function<void(float)> writer) {
    uiaHorizontalScrollWriter_ = std::move(writer);
}

void ColumnView::SetUiaEventSink(UiaEventSink sink, void* context) {
    uiaEvents_.Set(sink, context);
}

void ColumnView::SetUiaTreemapSurface(TreemapUiaSurface* treemapSurface) {
    uiaTreemapSurface_ = treemapSurface;
    if (uiaProvider_ != nullptr) {
        auto* provider = static_cast<ColumnViewUiaProvider*>(uiaProvider_.Get());
        if (provider != nullptr) {
            provider->SetTreemapSurface(treemapSurface);
        }
    }
}

Microsoft::WRL::ComPtr<IRawElementProviderFragmentRoot> ColumnView::UiaRootProvider(HWND hwnd) {
    if (uiaProvider_ == nullptr) {
        if (!uiaState_) {
            uiaState_ = std::make_shared<UiaOwnerState>();
        }
        auto provider = Microsoft::WRL::ComPtr<ColumnViewUiaProvider>(
            new ColumnViewUiaProvider(uiaState_, this, hwnd, uiaTreemapSurface_));
        uiaProvider_ = provider;
        uiaEvents_.Set(&ColumnViewUiaProvider::SinkThunk, provider.Get());
    }
    return uiaProvider_;
}

void ColumnView::ReleaseUiaProvider() {
    // semantic-uia-core-surfaces 1.1/2.5: flip the owner-lifetime token
    // first so client-held elements become safe zombies, then drop the app's
    // own references. UIAutomationCore keeps its own references on behalf of
    // clients and disconnects them when the HWND is destroyed.
    uiaEvents_.Clear();
    if (uiaProvider_ != nullptr) {
        auto* provider = static_cast<ColumnViewUiaProvider*>(uiaProvider_.Get());
        if (provider != nullptr) {
            // Detach the treemap event subscription on the UI thread before
            // the tree is dropped (the surface outlives the provider tree).
            provider->SetTreemapSurface(nullptr);
        }
        Microsoft::WRL::ComPtr<IRawElementProviderSimple> simple;
        if (SUCCEEDED(uiaProvider_.As(&simple)) && simple != nullptr) {
            UiaDisconnectProvider(simple.Get());
        }
    }
    if (uiaState_) {
        uiaState_->alive = false;
    }
    uiaState_.reset();
    uiaProvider_.Reset();
}

void ColumnView::NotifyUia(const UiaEventNotification& notification) {
    uiaEvents_.Notify(notification);
}

void ColumnView::NotifyUiaFocus() {
    NotifyUia({UiaEventKind::FocusChanged});
}

ColumnView::UiaSelectionSnapshot ColumnView::CaptureUiaSelectionLocked(int pane, int targetColumn) const {
    UiaSelectionSnapshot snapshot;
    snapshot.targetColumn = targetColumn;
    if (pane != 0 && pane != 1) return snapshot;
    const auto& columns = pane == 0 ? columns_ : columns2_;
    snapshot.focusColumn = pane == 0 ? focusedColumnIndex_ : focusedColumnIndex2_;
    if (snapshot.focusColumn >= 0 && snapshot.focusColumn < static_cast<int>(columns.size())) {
        snapshot.focusRow = columns[static_cast<size_t>(snapshot.focusColumn)].focusIndex;
    }
    if (targetColumn < 0 || targetColumn >= static_cast<int>(columns.size())) return snapshot;
    const Column& column = columns[static_cast<size_t>(targetColumn)];
    snapshot.valid = true;
    snapshot.selected = column.selectedIndices;
    return snapshot;
}

void ColumnView::NotifyUiaSelectionTransition(const UiaSelectionSnapshot& before, int pane) {
    if (!uiaEvents_.HasSink()) return;
    UiaSelectionSnapshot now;
    {
        std::lock_guard<std::mutex> lock(columnsMutex_);
        now = CaptureUiaSelectionLocked(pane, before.targetColumn);
    }
    if (!before.valid && !now.valid) return;
    if (before.selected != now.selected) {
        NotifyUia({UiaEventKind::SelectionInvalidated, pane, before.targetColumn, -1});
        for (int row : now.selected) {
            if (!before.selected.contains(row)) {
                NotifyUia({UiaEventKind::ElementAddedToSelection, pane, before.targetColumn, row});
            }
        }
        for (int row : before.selected) {
            if (!now.selected.contains(row)) {
                NotifyUia({UiaEventKind::ElementRemovedFromSelection, pane, before.targetColumn, row});
            }
        }
    }
    if (before.focusColumn != now.focusColumn || before.focusRow != now.focusRow) {
        NotifyUia({UiaEventKind::FocusChanged, pane, before.targetColumn, -1});
    }
}

} // namespace ffui
