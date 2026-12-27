#include "ExplorerInspectorPane.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <utility>

#include "UiStyle.h"
#include "Util.h"

namespace ffui {
namespace {

constexpr float kHeaderHeightDip = 36.0f;
constexpr float kPanePadXDip = 14.0f;
constexpr float kPanePadTopDip = 12.0f;
constexpr float kPanePadBottomDip = 18.0f;
constexpr float kScrollbarTrackWidthDip = 10.0f;
constexpr float kScrollbarMinThumbDip = 28.0f;
constexpr float kHeroWellHeightDip = 168.0f;
constexpr float kMultiHeroHeightDip = 108.0f;
constexpr float kPillHeightDip = 30.0f;
constexpr float kPillGapDip = 6.0f;
constexpr float kPropertyRhythmDip = 12.0f;
constexpr float kCodeLineHeightDip = 18.0f;
constexpr float kWheelStepDip = 48.0f;

// Fluent / MDL2 glyphs (present in both Segoe Fluent Icons and Segoe MDL2 Assets).
constexpr wchar_t kGlyphInfo[] = L"\uE946";
constexpr wchar_t kGlyphPreview[] = L"\uE890";
constexpr wchar_t kGlyphClose[] = L"\uE711";
constexpr wchar_t kGlyphFolder[] = L"\uE8B7";
constexpr wchar_t kGlyphFile[] = L"\uE8A5";
constexpr wchar_t kGlyphImage[] = L"\uEB9F";
constexpr wchar_t kGlyphVideo[] = L"\uE714";
constexpr wchar_t kGlyphAudio[] = L"\uE8D6";
constexpr wchar_t kGlyphArchive[] = L"\uE7B8";
constexpr wchar_t kGlyphCode[] = L"\uE943";
constexpr wchar_t kGlyphExecutable[] = L"\uE756";
constexpr wchar_t kGlyphCloud[] = L"\uE753";
constexpr wchar_t kGlyphOpen[] = L"\uE8E5";
constexpr wchar_t kGlyphCopy[] = L"\uE8C8";
constexpr wchar_t kGlyphCheck[] = L"\uE73E";
constexpr wchar_t kGlyphDelete[] = L"\uE74D";
constexpr wchar_t kGlyphDiskMap[] = L"\uE9D2";
constexpr wchar_t kGlyphMultiSelect[] = L"\uE762";
constexpr wchar_t kGlyphLock[] = L"\uE72E";
constexpr wchar_t kGlyphWarning[] = L"\uE7BA";
constexpr wchar_t kGlyphLoading[] = L"\uE823";
constexpr wchar_t kGlyphQuickLook[] = L"\uE71E";

struct Palette {
    D2D1_COLOR_F panelBg;
    D2D1_COLOR_F headerBg;
    D2D1_COLOR_F divider;
    D2D1_COLOR_F text;
    D2D1_COLOR_F textSecondary;
    D2D1_COLOR_F textTertiary;
    D2D1_COLOR_F accent;
    D2D1_COLOR_F textOnAccent;
    D2D1_COLOR_F cardFill;
    D2D1_COLOR_F cardStroke;
    D2D1_COLOR_F controlFill;
    D2D1_COLOR_F controlHover;
    D2D1_COLOR_F controlPress;
    D2D1_COLOR_F controlStroke;
    D2D1_COLOR_F surfaceElevated;
    D2D1_COLOR_F hoverOverlay;
    D2D1_COLOR_F pressOverlay;
    D2D1_COLOR_F selectionSoft;
    D2D1_COLOR_F selectionStroke;
    D2D1_COLOR_F folderGlyph;
    D2D1_COLOR_F fileGlyph;
    D2D1_COLOR_F info;
    D2D1_COLOR_F error;
};

Palette ResolvePalette(const UiTheme& theme, bool micaActive, bool highContrast) noexcept {
    if (highContrast) {
        const D2D1_COLOR_F winBg = ToD2DColor(GetSysColor(COLOR_WINDOW));
        const D2D1_COLOR_F btnFace = ToD2DColor(GetSysColor(COLOR_BTNFACE));
        const D2D1_COLOR_F winText = ToD2DColor(GetSysColor(COLOR_WINDOWTEXT));
        const D2D1_COLOR_F grayText = ToD2DColor(GetSysColor(COLOR_GRAYTEXT));
        const D2D1_COLOR_F highlight = ToD2DColor(GetSysColor(COLOR_HIGHLIGHT));
        const D2D1_COLOR_F highlightText = ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT));
        return Palette{
            /*panelBg=*/winBg,
            /*headerBg=*/btnFace,
            /*divider=*/winText,
            /*text=*/winText,
            /*textSecondary=*/winText,
            /*textTertiary=*/grayText,
            /*accent=*/highlight,
            /*textOnAccent=*/highlightText,
            /*cardFill=*/btnFace,
            /*cardStroke=*/winText,
            /*controlFill=*/btnFace,
            /*controlHover=*/highlight,
            /*controlPress=*/highlight,
            /*controlStroke=*/winText,
            /*surfaceElevated=*/btnFace,
            /*hoverOverlay=*/highlight,
            /*pressOverlay=*/highlight,
            /*selectionSoft=*/highlight,
            /*selectionStroke=*/winText,
            /*folderGlyph=*/highlight,
            /*fileGlyph=*/winText,
            /*info=*/highlight,
            /*error=*/winText,
        };
    }

    return Palette{
        /*panelBg=*/micaActive ? theme.contentLayer : theme.contentLayerOpaque,
        /*headerBg=*/micaActive ? theme.micaPlate : theme.micaPlateOpaque,
        /*divider=*/theme.dividerSubtle,
        /*text=*/theme.text,
        /*textSecondary=*/theme.textSecondary,
        /*textTertiary=*/theme.textTertiary,
        /*accent=*/theme.accent,
        /*textOnAccent=*/theme.textOnAccent,
        /*cardFill=*/theme.cardFill,
        /*cardStroke=*/theme.cardStroke,
        /*controlFill=*/theme.controlFill,
        /*controlHover=*/theme.controlHover,
        /*controlPress=*/theme.controlPress,
        /*controlStroke=*/theme.controlStroke,
        /*surfaceElevated=*/theme.surfaceElevated,
        /*hoverOverlay=*/theme.hoverOverlay,
        /*pressOverlay=*/theme.pressOverlay,
        /*selectionSoft=*/theme.selectionSoft,
        /*selectionStroke=*/theme.selectionStroke,
        /*folderGlyph=*/theme.folderGlyph,
        /*fileGlyph=*/theme.fileGlyph,
        /*info=*/theme.info,
        /*error=*/theme.error,
    };
}

bool EqualsIgnoreCase(const std::wstring& a, const std::wstring& b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring TrimTrailingSlash(const std::wstring& path) {
    std::wstring result = path;
    while (result.size() > 3 && (result.back() == L'\\' || result.back() == L'/')) {
        result.pop_back();
    }
    return result;
}

bool PathsMatchIgnoreCase(const std::wstring& a, const std::wstring& b) {
    return EqualsIgnoreCase(TrimTrailingSlash(a), TrimTrailingSlash(b));
}

std::wstring FileNameFromPath(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }
    std::wstring trimmed = path;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }
    const size_t slash = trimmed.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash + 1 >= trimmed.size()) {
        return trimmed;
    }
    return trimmed.substr(slash + 1);
}

std::wstring ParentFolderFromPath(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }
    std::wstring trimmed = path;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }
    const size_t slash = trimmed.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    if (slash == 2 && trimmed[1] == L':') {
        return trimmed.substr(0, 3);
    }
    if (slash == 0) {
        return {};
    }
    return trimmed.substr(0, slash);
}

std::wstring FormatIntegerWithCommas(uint64_t value) {
    const std::wstring raw = std::to_wstring(value);
    if (raw.size() <= 3) {
        return raw;
    }
    std::wstring formatted;
    formatted.reserve(raw.size() + raw.size() / 3);
    const size_t firstGroup = raw.size() % 3;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (i > 0 && ((i >= firstGroup) && ((i - firstGroup) % 3 == 0))) {
            formatted.push_back(L',');
        }
        formatted.push_back(raw[i]);
    }
    return formatted;
}

std::wstring FormatFileTimeLocal(uint64_t fileTime64) {
    if (fileTime64 == 0) {
        return {};
    }
    FILETIME utc{};
    utc.dwLowDateTime = static_cast<DWORD>(fileTime64 & 0xFFFFFFFFull);
    utc.dwHighDateTime = static_cast<DWORD>(fileTime64 >> 32u);
    FILETIME local{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&utc, &local) || !FileTimeToSystemTime(&local, &st)) {
        return {};
    }
    wchar_t dateBuf[64]{};
    wchar_t timeBuf[64]{};
    const int dateLen = GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr,
                                        dateBuf, static_cast<int>(std::size(dateBuf)), nullptr);
    const int timeLen = GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr,
                                        timeBuf, static_cast<int>(std::size(timeBuf)));
    if (dateLen <= 0 && timeLen <= 0) {
        return {};
    }
    std::wstring result;
    if (dateLen > 0) {
        result += dateBuf;
    }
    if (timeLen > 0) {
        if (!result.empty()) {
            result += L" ";
        }
        result += timeBuf;
    }
    return result;
}

std::wstring DisplayNameForItem(const ExplorerFileItem& item) {
    if (!item.name.empty()) {
        return item.name;
    }
    return FileNameFromPath(item.fullPath);
}

std::wstring DisplayTypeForItem(const ExplorerFileItem& item) {
    if (!item.typeLabel.empty()) {
        return item.typeLabel;
    }
    if (item.isDirectory) {
        return L"File folder";
    }
    if (!item.extension.empty()) {
        std::wstring ext = item.extension[0] == L'.' ? item.extension.substr(1) : item.extension;
        for (wchar_t& ch : ext) {
            ch = static_cast<wchar_t>(towupper(ch));
        }
        if (!ext.empty()) {
            return ext + L" File";
        }
    }
    return L"File";
}

std::wstring LocationForItem(const ExplorerFileItem& item) {
    if (!item.parentPath.empty()) {
        return item.parentPath;
    }
    return ParentFolderFromPath(item.fullPath);
}

std::wstring LowerExtensionOf(const ExplorerFileItem& item) {
    std::wstring ext = item.extension;
    if (ext.empty() && !item.isDirectory) {
        const std::wstring name = DisplayNameForItem(item);
        const size_t dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos && dot + 1 < name.size()) {
            ext = name.substr(dot);
        }
    }
    if (!ext.empty() && ext[0] != L'.') {
        ext.insert(ext.begin(), L'.');
    }
    for (wchar_t& ch : ext) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return ext;
}

const wchar_t* FluentGlyphForItem(const ExplorerFileItem& item) {
    if (item.isDirectory) {
        return kGlyphFolder;
    }
    const std::wstring ext = LowerExtensionOf(item);
    auto matchAny = [&](std::initializer_list<const wchar_t*> list) {
        for (const wchar_t* candidate : list) {
            if (ext == candidate) {
                return true;
            }
        }
        return false;
    };
    if (matchAny({L".png", L".jpg", L".jpeg", L".gif", L".bmp", L".webp", L".ico",
                  L".tif", L".tiff", L".heic", L".heif", L".avif", L".svg", L".jfif"})) {
        return kGlyphImage;
    }
    if (matchAny({L".mp4", L".mkv", L".avi", L".mov", L".wmv", L".webm", L".m4v"})) {
        return kGlyphVideo;
    }
    if (matchAny({L".mp3", L".wav", L".flac", L".ogg", L".m4a", L".aac", L".opus", L".wma"})) {
        return kGlyphAudio;
    }
    if (matchAny({L".zip", L".7z", L".rar", L".tar", L".gz", L".xz", L".bz2", L".cab"})) {
        return kGlyphArchive;
    }
    if (matchAny({L".cpp", L".cc", L".cxx", L".c", L".h", L".hpp", L".hh", L".cs", L".py",
                  L".js", L".ts", L".tsx", L".jsx", L".rs", L".go", L".java", L".json",
                  L".xml", L".yaml", L".yml", L".toml", L".cmake", L".ps1", L".sh",
                  L".sql", L".html", L".css", L".md"})) {
        return kGlyphCode;
    }
    if (matchAny({L".exe", L".msi", L".bat", L".cmd", L".com", L".dll", L".sys"})) {
        return kGlyphExecutable;
    }
    return kGlyphFile;
}

void CopyTextToWin32Clipboard(const std::wstring& text) {
    if (text.empty()) {
        return;
    }
    if (!OpenClipboard(nullptr)) {
        return;
    }
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem != nullptr) {
        void* locked = GlobalLock(mem);
        if (locked != nullptr) {
            std::memcpy(locked, text.c_str(), bytes);
            GlobalUnlock(mem);
            if (SetClipboardData(CF_UNICODETEXT, mem) != nullptr) {
                mem = nullptr;  // Ownership transferred to the clipboard.
            }
        }
        if (mem != nullptr) {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

float MeasureSingleLineWidth(IDWriteFactory* factory, IDWriteTextFormat* format, const wchar_t* text) {
    if (factory == nullptr || format == nullptr || text == nullptr || text[0] == L'\0') {
        return 0.0f;
    }
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    const HRESULT hr = factory->CreateTextLayout(
        text, static_cast<UINT32>(wcslen(text)), format, 2048.0f, 64.0f, &layout);
    if (FAILED(hr) || !layout) {
        return static_cast<float>(wcslen(text)) * (format->GetFontSize() * 0.55f);
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) {
        return 0.0f;
    }
    return std::ceil(metrics.widthIncludingTrailingWhitespace);
}

float CreateWrappedLayout(IDWriteFactory* factory,
                          IDWriteTextFormat* format,
                          const std::wstring& text,
                          float maxWidth,
                          float maxHeight,
                          Microsoft::WRL::ComPtr<IDWriteTextLayout>* outLayout) {
    if (factory == nullptr || format == nullptr || text.empty() || maxWidth <= 1.0f || maxHeight <= 1.0f) {
        return 0.0f;
    }
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    const HRESULT hr = factory->CreateTextLayout(
        text.c_str(), static_cast<UINT32>(text.size()), format, maxWidth, maxHeight, &layout);
    if (FAILED(hr) || !layout) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) {
        return 0.0f;
    }
    const float h = (std::min)(std::ceil(metrics.height), maxHeight);
    if (outLayout != nullptr) {
        *outLayout = std::move(layout);
    }
    return h;
}

}  // namespace

void ExplorerInspectorPane::SetSelection(const std::vector<ExplorerFileItem>& items,
                                         const std::wstring& folderSummaryTitle,
                                         size_t folderItemCount,
                                         uint64_t folderSummaryTotalBytes,
                                         bool folderSummaryTotalBytesKnown,
                                         const std::wstring& folderSummaryPath) {
    bool selectionChanged = (items_.size() != items.size());
    if (!selectionChanged) {
        for (size_t i = 0; i < items_.size(); ++i) {
            if (!EqualsIgnoreCase(items_[i].fullPath, items[i].fullPath) ||
                items_[i].isDirectory != items[i].isDirectory) {
                selectionChanged = true;
                break;
            }
        }
    }
    const bool folderChanged =
        items.empty() &&
        (!EqualsIgnoreCase(folderSummaryTitle_, folderSummaryTitle) ||
         !EqualsIgnoreCase(folderSummaryPath_, folderSummaryPath));

    const std::wstring prevPrimaryPath =
        items_.size() == 1 ? items_[0].fullPath : std::wstring();
    const std::wstring nextPrimaryPath =
        items.size() == 1 ? items[0].fullPath : std::wstring();
    const bool primaryChanged = !EqualsIgnoreCase(prevPrimaryPath, nextPrimaryPath);

    items_ = items;
    folderSummaryTitle_ = folderSummaryTitle;
    folderSummaryPath_ = folderSummaryPath;
    folderSummaryItemCount_ = folderItemCount;
    if (folderSummaryTotalBytesKnown || folderChanged) {
        folderSummaryTotalBytes_ = folderSummaryTotalBytes;
        folderSummaryTotalBytesKnown_ = folderSummaryTotalBytesKnown;
    }

    if (selectionChanged || folderChanged) {
        detailsScrollY_ = 0.0f;
        copiedBodyId_ = -1;
        hoveredBodyId_ = -1;
        pressedBodyId_ = -1;
    }
    if (primaryChanged) {
        previewResult_ = {};
        previewTextLines_.clear();
        previewBitmap_.Reset();
        previewBitmapGen_ = 0;
        ++previewGen_;
        previewScrollY_ = 0.0f;
    }
}

void ExplorerInspectorPane::UpdateFolderAggregate(const std::wstring& folderPath,
                                                  uint64_t totalBytes,
                                                  uint64_t itemCount,
                                                  uint64_t allocatedBytes,
                                                  bool allocatedKnown) {
    if (folderPath.empty()) {
        return;
    }
    for (auto& item : items_) {
        if (item.isDirectory && PathsMatchIgnoreCase(item.fullPath, folderPath)) {
            item.folderSizeKnown = true;
            item.folderSizeBytes = totalBytes;
            item.folderItemCount = itemCount;
            item.allocatedSizeBytes = allocatedBytes;
            item.allocatedSizeKnown = allocatedKnown;
        }
    }
    if (items_.empty() &&
        ((!folderSummaryPath_.empty() && PathsMatchIgnoreCase(folderSummaryPath_, folderPath)) ||
         (!folderSummaryTitle_.empty() &&
          EqualsIgnoreCase(folderSummaryTitle_, FileNameFromPath(folderPath))))) {
        folderSummaryTotalBytes_ = totalBytes;
        folderSummaryTotalBytesKnown_ = true;
        if (folderSummaryItemCount_ == 0 && itemCount > 0) {
            folderSummaryItemCount_ = static_cast<size_t>(itemCount);
        }
    }
}

void ExplorerInspectorPane::SetPreviewResult(const PreviewResult& result) {
    previewResult_ = result;
    ++previewGen_;
    previewBitmap_.Reset();
    previewBitmapGen_ = 0;
    previewScrollY_ = 0.0f;
    RebuildPreviewLines();
}

void ExplorerInspectorPane::ClearPreviewBitmap() {
    previewBitmap_.Reset();
    previewBitmapGen_ = 0;
    lastBitmapCtx_ = nullptr;
}

void ExplorerInspectorPane::RebuildPreviewLines() {
    previewTextLines_.clear();
    if (previewResult_.kind != PreviewKind::Text || previewResult_.text.empty()) {
        return;
    }
    std::wstring line;
    line.reserve(128);
    for (wchar_t ch : previewResult_.text) {
        if (ch == L'\r') {
            continue;
        }
        if (ch == L'\n') {
            previewTextLines_.push_back(std::move(line));
            line.clear();
        } else if (ch == L'\t') {
            line += L"    ";
        } else {
            line.push_back(ch);
        }
    }
    if (!line.empty() || previewTextLines_.empty()) {
        previewTextLines_.push_back(std::move(line));
    }
}

ExplorerInspectorPane::HeaderLayout ExplorerInspectorPane::ComputeHeaderLayout(
    const D2D1_RECT_F& bounds) const noexcept {
    HeaderLayout hl{};
    const float h = RectHeight(bounds);
    const float headerBottom = (std::min)(bounds.top + kHeaderHeightDip, bounds.bottom);
    hl.headerRect = D2D1::RectF(bounds.left + 1.0f, bounds.top, bounds.right, headerBottom);
    hl.viewportRect = D2D1::RectF(bounds.left + 1.0f, headerBottom, bounds.right,
                                  (std::max)(headerBottom, bounds.top + h));

    const float closeW = 28.0f;
    const float closeH = 26.0f;
    const float closeTop = bounds.top + (kHeaderHeightDip - closeH) * 0.5f;
    const float closeRight = bounds.right - 8.0f;
    const float closeLeft = (std::max)(bounds.left + 10.0f, closeRight - closeW);
    hl.closeButton = D2D1::RectF(closeLeft, closeTop, closeRight, closeTop + closeH);

    const float segLeft = bounds.left + 10.0f;
    const float maxSegRight = closeLeft - 8.0f;
    const float desiredTrackW = 166.0f;
    const float availTrackW = (std::max)(0.0f, maxSegRight - segLeft);
    const float trackW = (std::min)(desiredTrackW, availTrackW);
    const float trackH = 26.0f;
    const float trackTop = bounds.top + (kHeaderHeightDip - trackH) * 0.5f;
    hl.segmentTrack = D2D1::RectF(segLeft, trackTop, segLeft + trackW, trackTop + trackH);

    const float innerPad = 2.0f;
    const float innerW = (std::max)(0.0f, trackW - innerPad * 2.0f);
    const float halfW = innerW * 0.5f;
    const float innerTop = trackTop + innerPad;
    const float innerBottom = trackTop + trackH - innerPad;
    hl.detailsTab = D2D1::RectF(segLeft + innerPad, innerTop,
                                segLeft + innerPad + halfW, innerBottom);
    hl.previewTab = D2D1::RectF(segLeft + innerPad + halfW, innerTop,
                                segLeft + innerPad + innerW, innerBottom);

    return hl;
}

ExplorerInspectorPane::ScrollbarLayout ExplorerInspectorPane::ComputeScrollbarLayout(
    const D2D1_RECT_F& viewport,
    float scrollY,
    float contentHeight) const noexcept {
    ScrollbarLayout sb{};
    const float viewH = RectHeight(viewport);
    if (viewH <= 8.0f || contentHeight <= viewH + 0.5f) {
        return sb;
    }
    sb.visible = true;
    sb.maxScroll = (std::max)(0.0f, contentHeight - viewH);
    const float trackTop = viewport.top + 4.0f;
    const float trackBottom = viewport.bottom - 4.0f;
    const float trackH = (std::max)(1.0f, trackBottom - trackTop);
    sb.trackRect = D2D1::RectF(viewport.right - kScrollbarTrackWidthDip, trackTop,
                               viewport.right - 1.0f, trackBottom);

    const float ratio = viewH / contentHeight;
    const float thumbH = std::clamp(trackH * ratio, kScrollbarMinThumbDip, trackH);
    const float clampedScroll = std::clamp(scrollY, 0.0f, sb.maxScroll);
    const float scrollFrac = sb.maxScroll > 0.0f ? (clampedScroll / sb.maxScroll) : 0.0f;
    const float thumbTop = trackTop + scrollFrac * (trackH - thumbH);
    sb.thumbRect = D2D1::RectF(sb.trackRect.left, thumbTop, sb.trackRect.right, thumbTop + thumbH);
    return sb;
}

float& ExplorerInspectorPane::ActiveScrollY() noexcept {
    return lastMode_ == InspectorPaneMode::Preview ? previewScrollY_ : detailsScrollY_;
}

float ExplorerInspectorPane::ActiveScrollY() const noexcept {
    return lastMode_ == InspectorPaneMode::Preview ? previewScrollY_ : detailsScrollY_;
}

float ExplorerInspectorPane::ActiveContentHeight() const noexcept {
    return lastMode_ == InspectorPaneMode::Preview ? previewContentHeight_ : detailsContentHeight_;
}

void ExplorerInspectorPane::ClampScroll(const D2D1_RECT_F& bounds) noexcept {
    const HeaderLayout hl = ComputeHeaderLayout(bounds);
    const float viewH = RectHeight(hl.viewportRect);
    const float maxScroll = (std::max)(0.0f, ActiveContentHeight() - viewH);
    float& scrollY = ActiveScrollY();
    scrollY = std::clamp(scrollY, 0.0f, maxScroll);
}

void ExplorerInspectorPane::EnsureTextFormats(IDWriteFactory* dwriteFactory) {
    if (dwriteFactory == nullptr) {
        return;
    }
    const wchar_t* textFamily = ResolveUiTextFontFamily(dwriteFactory);
    const wchar_t* iconFamily = ResolveUiIconFontFamily(dwriteFactory);

    auto attachEllipsis = [&](IDWriteTextFormat* fmt) {
        if (fmt == nullptr) {
            return;
        }
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dwriteFactory->CreateEllipsisTrimmingSign(fmt, &ellipsis)) && ellipsis) {
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            fmt->SetTrimming(&trimming, ellipsis.Get());
        }
    };

    if (!titleWrapFormat_) {
        if (SUCCEEDED(UiCreateTextFormat(dwriteFactory, 16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                         textFamily, &titleWrapFormat_)) && titleWrapFormat_) {
            titleWrapFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            titleWrapFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            attachEllipsis(titleWrapFormat_.Get());
        }
    }
    if (!bodyWrapFormat_) {
        if (SUCCEEDED(UiCreateTextFormat(dwriteFactory, 13.0f, DWRITE_FONT_WEIGHT_REGULAR,
                                         textFamily, &bodyWrapFormat_)) && bodyWrapFormat_) {
            bodyWrapFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            bodyWrapFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            attachEllipsis(bodyWrapFormat_.Get());
        }
    }
    if (!captionWrapFormat_) {
        if (SUCCEEDED(UiCreateTextFormat(dwriteFactory, 12.0f, DWRITE_FONT_WEIGHT_REGULAR,
                                         textFamily, &captionWrapFormat_)) && captionWrapFormat_) {
            captionWrapFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            captionWrapFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            captionWrapFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }
    if (!codeFormat_) {
        if (FAILED(dwriteFactory->CreateTextFormat(L"Cascadia Mono", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                   DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                   12.0f, L"", &codeFormat_)) || !codeFormat_) {
            dwriteFactory->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            12.0f, L"", &codeFormat_);
        }
        if (codeFormat_) {
            codeFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            codeFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!lineNumFormat_) {
        if (FAILED(dwriteFactory->CreateTextFormat(L"Cascadia Mono", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                   DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                   11.0f, L"", &lineNumFormat_)) || !lineNumFormat_) {
            dwriteFactory->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            11.0f, L"", &lineNumFormat_);
        }
        if (lineNumFormat_) {
            lineNumFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            lineNumFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            lineNumFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!centeredBodyFormat_) {
        if (SUCCEEDED(UiCreateTextFormat(dwriteFactory, 12.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                         textFamily, &centeredBodyFormat_)) && centeredBodyFormat_) {
            centeredBodyFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            centeredBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            centeredBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            attachEllipsis(centeredBodyFormat_.Get());
        }
    }
    if (!centeredCaptionFormat_) {
        if (SUCCEEDED(UiCreateTextFormat(dwriteFactory, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                         textFamily, &centeredCaptionFormat_)) && centeredCaptionFormat_) {
            centeredCaptionFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            centeredCaptionFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            centeredCaptionFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            attachEllipsis(centeredCaptionFormat_.Get());
        }
    }
    if (!centeredSubtitleFormat_) {
        if (SUCCEEDED(UiCreateTextFormat(dwriteFactory, 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                         textFamily, &centeredSubtitleFormat_)) && centeredSubtitleFormat_) {
            centeredSubtitleFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            centeredSubtitleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            centeredSubtitleFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            attachEllipsis(centeredSubtitleFormat_.Get());
        }
    }
    if (!glyph48Format_) {
        if (FAILED(dwriteFactory->CreateTextFormat(iconFamily, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                   DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                   48.0f, L"", &glyph48Format_)) || !glyph48Format_) {
            dwriteFactory->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            48.0f, L"", &glyph48Format_);
        }
        if (glyph48Format_) {
            glyph48Format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            glyph48Format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!glyph32Format_) {
        if (FAILED(dwriteFactory->CreateTextFormat(iconFamily, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                   DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                   32.0f, L"", &glyph32Format_)) || !glyph32Format_) {
            dwriteFactory->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            32.0f, L"", &glyph32Format_);
        }
        if (glyph32Format_) {
            glyph32Format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            glyph32Format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
}

void ExplorerInspectorPane::EnsurePreviewBitmap(ID2D1DeviceContext* ctx) {
    if (ctx == nullptr) {
        return;
    }
    if (lastBitmapCtx_ != static_cast<void*>(ctx)) {
        previewBitmap_.Reset();
        previewBitmapGen_ = 0;
        lastBitmapCtx_ = static_cast<void*>(ctx);
    }
    if (previewResult_.kind != PreviewKind::Image ||
        previewResult_.width == 0 ||
        previewResult_.height == 0 ||
        previewResult_.pixels.empty()) {
        previewBitmap_.Reset();
        previewBitmapGen_ = previewGen_;
        return;
    }
    if (previewBitmap_ && previewBitmapGen_ == previewGen_) {
        return;
    }
    previewBitmap_.Reset();

    const uint64_t pitch64 = static_cast<uint64_t>(previewResult_.width) * 4ull;
    const uint64_t byteCount64 = pitch64 * static_cast<uint64_t>(previewResult_.height);
    if (pitch64 > static_cast<uint64_t>((std::numeric_limits<UINT32>::max)()) ||
        byteCount64 == 0 ||
        byteCount64 > static_cast<uint64_t>(previewResult_.pixels.size())) {
        previewBitmapGen_ = previewGen_;
        return;
    }

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    const HRESULT hr = ctx->CreateBitmap(
        D2D1::SizeU(previewResult_.width, previewResult_.height),
        previewResult_.pixels.data(),
        static_cast<UINT32>(pitch64),
        props,
        &previewBitmap_);
    if (FAILED(hr)) {
        previewBitmap_.Reset();
    }
    previewBitmapGen_ = previewGen_;
}

void ExplorerInspectorPane::Render(ID2D1DeviceContext* ctx,
                                   Renderer& renderer,
                                   const UiTheme& theme,
                                   const D2D1_RECT_F& bounds,
                                   InspectorPaneMode mode,
                                   IconCache* iconCache,
                                   ThumbnailCache* thumbnailCache) {
    if (ctx == nullptr || mode == InspectorPaneMode::None ||
        RectWidth(bounds) <= 1.0f || RectHeight(bounds) <= 1.0f) {
        lastMode_ = mode;
        lastBounds_ = bounds;
        return;
    }

    lastBounds_ = bounds;
    lastMode_ = mode;
    EnsureTextFormats(renderer.DWriteFactory());

    const bool highContrast = UiSystemHighContrast();
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const HeaderLayout hl = ComputeHeaderLayout(bounds);

    ctx->PushAxisAlignedClip(bounds, D2D1_ANTIALIAS_MODE_ALIASED);

    // Panel backdrop (Rung 2 contentLayer over Mica Alt / opaque fallback).
    if (ID2D1SolidColorBrush* bgBrush = renderer.SolidBrush(pal.panelBg)) {
        ctx->FillRectangle(bounds, bgBrush);
    }

    // 1px left hairline separator dividing inspector from main content canvas.
    if (ID2D1SolidColorBrush* divBrush = renderer.SolidBrush(pal.divider)) {
        ctx->DrawLine(D2D1::Point2F(bounds.left + 0.5f, bounds.top),
                      D2D1::Point2F(bounds.left + 0.5f, bounds.bottom),
                      divBrush, 1.0f);
    }

    // Top 36 DIP segmented mode header bar.
    RenderHeader(ctx, renderer, theme, hl, mode, highContrast);

    // Scrollable body content.
    bodyHits_.clear();
    if (RectWidth(hl.viewportRect) > 1.0f && RectHeight(hl.viewportRect) > 1.0f) {
        if (ActiveContentHeight() > 0.0f) {
            ClampScroll(bounds);
        }
        ctx->PushAxisAlignedClip(hl.viewportRect, D2D1_ANTIALIAS_MODE_ALIASED);

        if (mode == InspectorPaneMode::Details) {
            RenderDetailsBody(ctx, renderer, theme, hl.viewportRect, iconCache, thumbnailCache, highContrast);
        } else {
            RenderPreviewBody(ctx, renderer, theme, hl.viewportRect, iconCache, thumbnailCache, highContrast);
        }

        // Clamp scroll offset in case content shrank or pane grew.
        ClampScroll(bounds);

        const ScrollbarLayout sb = ComputeScrollbarLayout(
            hl.viewportRect, ActiveScrollY(), ActiveContentHeight());
        if (sb.visible) {
            RenderScrollbar(ctx, renderer, theme, sb, highContrast);
        }

        ctx->PopAxisAlignedClip();
    }

    ctx->PopAxisAlignedClip();
}

void ExplorerInspectorPane::RenderHeader(ID2D1DeviceContext* ctx,
                                         Renderer& renderer,
                                         const UiTheme& theme,
                                         const HeaderLayout& hl,
                                         InspectorPaneMode mode,
                                         bool highContrast) {
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);

    // Subtle Rung 1 plate behind the 36 DIP header bar.
    if (ID2D1SolidColorBrush* hdrBrush = renderer.SolidBrush(pal.headerBg)) {
        ctx->FillRectangle(hl.headerRect, hdrBrush);
    }

    // Bottom hairline separating header bar from scrollable body.
    if (ID2D1SolidColorBrush* divBrush = renderer.SolidBrush(pal.divider)) {
        ctx->DrawLine(D2D1::Point2F(hl.headerRect.left, hl.headerRect.bottom - 0.5f),
                      D2D1::Point2F(hl.headerRect.right, hl.headerRect.bottom - 0.5f),
                      divBrush, 1.0f);
    }

    // Segmented mode switcher track.
    if (RectWidth(hl.segmentTrack) > 40.0f) {
        if (ID2D1SolidColorBrush* trackFill = renderer.SolidBrush(pal.controlFill)) {
            UiFillRoundedRect(ctx, hl.segmentTrack, trackFill, 6.0f);
        }
        if (ID2D1SolidColorBrush* trackStroke = renderer.SolidBrush(pal.controlStroke)) {
            UiDrawRoundedRect(ctx, hl.segmentTrack, trackStroke, 6.0f, 1.0f);
        }

        auto drawSegment = [&](const D2D1_RECT_F& rect, HitKind kind, bool active,
                               const wchar_t* glyph, const wchar_t* label) {
            const bool hovered = (hoveredHeader_ == kind);
            const bool pressed = (pressedHeader_ == kind);

            if (active) {
                const D2D1_COLOR_F fill = highContrast ? pal.accent : pal.surfaceElevated;
                if (ID2D1SolidColorBrush* b = renderer.SolidBrush(fill)) {
                    UiFillRoundedRect(ctx, rect, b, 4.0f);
                }
                if (!highContrast) {
                    if (ID2D1SolidColorBrush* stroke = renderer.SolidBrush(pal.controlStroke)) {
                        UiDrawRoundedRect(ctx, rect, stroke, 4.0f, 1.0f);
                    }
                    // Subtle Fluent 2 bottom accent indicator pill.
                    const float indW = (std::min)(18.0f, RectWidth(rect) * 0.4f);
                    const float cx = (rect.left + rect.right) * 0.5f;
                    const D2D1_RECT_F indicator = D2D1::RectF(
                        cx - indW * 0.5f, rect.bottom - 2.5f,
                        cx + indW * 0.5f, rect.bottom - 0.5f);
                    if (ID2D1SolidColorBrush* acc = renderer.SolidBrush(pal.accent)) {
                        UiFillRoundedRect(ctx, indicator, acc, 1.0f);
                    }
                }
            } else if (pressed) {
                if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.pressOverlay)) {
                    UiFillRoundedRect(ctx, rect, b, 4.0f);
                }
            } else if (hovered) {
                if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.hoverOverlay)) {
                    UiFillRoundedRect(ctx, rect, b, 4.0f);
                }
            }

            D2D1_COLOR_F fg = active ? (highContrast ? pal.textOnAccent : pal.text)
                                     : (hovered ? pal.text : pal.textSecondary);
            if (highContrast && (hovered || pressed) && !active) {
                fg = pal.textOnAccent;
            }

            const float segW = RectWidth(rect);
            IDWriteTextFormat* iconFmt = renderer.GetTextFormat(TextStyle::Icon12);
            IDWriteTextFormat* labelFmt = active ? centeredCaptionFormat_.Get() : centeredBodyFormat_.Get();
            if (segW >= 68.0f && iconFmt != nullptr && labelFmt != nullptr) {
                const float iconW = 14.0f;
                const float gap = 4.0f;
                const float textW = MeasureSingleLineWidth(renderer.DWriteFactory(), labelFmt, label);
                const float totalW = (std::min)(segW - 6.0f, iconW + gap + textW);
                const float startX = rect.left + (segW - totalW) * 0.5f;
                const D2D1_RECT_F iconRect = D2D1::RectF(startX, rect.top, startX + iconW, rect.bottom);
                const D2D1_RECT_F textRect = D2D1::RectF(startX + iconW + gap, rect.top,
                                                         rect.right - 2.0f, rect.bottom);
                if (ID2D1SolidColorBrush* iconBrush = renderer.SolidBrush(
                        active && !highContrast ? pal.accent : fg)) {
                    ctx->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), iconFmt, iconRect, iconBrush);
                }
                if (ID2D1SolidColorBrush* textBrush = renderer.SolidBrush(fg)) {
                    const DWRITE_TEXT_ALIGNMENT prevAlign = labelFmt->GetTextAlignment();
                    labelFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                    ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), labelFmt, textRect, textBrush);
                    labelFmt->SetTextAlignment(prevAlign);
                }
            } else if (labelFmt != nullptr) {
                if (ID2D1SolidColorBrush* textBrush = renderer.SolidBrush(fg)) {
                    ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), labelFmt, rect, textBrush);
                }
            }
        };

        drawSegment(hl.detailsTab, HitKind::HeaderDetails,
                    mode == InspectorPaneMode::Details, kGlyphInfo, L"Details");
        drawSegment(hl.previewTab, HitKind::HeaderPreview,
                    mode == InspectorPaneMode::Preview, kGlyphPreview, L"Preview");
    }

    // Close (X) button on the right.
    const bool closeHover = (hoveredHeader_ == HitKind::HeaderClose);
    const bool closePress = (pressedHeader_ == HitKind::HeaderClose);
    if (closePress) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.pressOverlay)) {
            UiFillRoundedRect(ctx, hl.closeButton, b, 4.0f);
        }
    } else if (closeHover) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.hoverOverlay)) {
            UiFillRoundedRect(ctx, hl.closeButton, b, 4.0f);
        }
    }
    if (IDWriteTextFormat* closeFmt = renderer.GetTextFormat(TextStyle::Icon10)) {
        D2D1_COLOR_F closeFg = (closeHover || closePress) ? pal.text : pal.textSecondary;
        if (highContrast && (closeHover || closePress)) {
            closeFg = pal.textOnAccent;
        }
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(closeFg)) {
            ctx->DrawTextW(kGlyphClose, static_cast<UINT32>(wcslen(kGlyphClose)),
                           closeFmt, hl.closeButton, b);
        }
    }
}

void ExplorerInspectorPane::RenderDetailsBody(ID2D1DeviceContext* ctx,
                                              Renderer& renderer,
                                              const UiTheme& theme,
                                              const D2D1_RECT_F& viewport,
                                              IconCache* iconCache,
                                              ThumbnailCache* thumbnailCache,
                                              bool highContrast) {
    if (items_.empty()) {
        RenderDetailsEmpty(ctx, renderer, theme, viewport, highContrast);
    } else if (items_.size() > 1) {
        RenderDetailsMulti(ctx, renderer, theme, viewport, highContrast);
    } else {
        RenderDetailsSingle(ctx, renderer, theme, viewport, iconCache, thumbnailCache, highContrast);
    }
}

void ExplorerInspectorPane::RenderDetailsEmpty(ID2D1DeviceContext* ctx,
                                               Renderer& renderer,
                                               const UiTheme& theme,
                                               const D2D1_RECT_F& viewport,
                                               bool highContrast) {
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const float viewW = RectWidth(viewport);
    const float viewH = RectHeight(viewport);
    const float padX = kPanePadXDip + 4.0f;
    const float availW = (std::max)(40.0f, viewW - padX * 2.0f - kScrollbarTrackWidthDip);
    const float contentLeft = viewport.left + padX;

    if (!folderSummaryTitle_.empty()) {
        float y = 28.0f;
        const float scrollY = detailsScrollY_;

        // Folder icon badge well.
        const float badgeSize = 64.0f;
        const float badgeLeft = contentLeft + (availW - badgeSize) * 0.5f;
        const D2D1_RECT_F badgeRect = D2D1::RectF(
            badgeLeft, viewport.top + y - scrollY,
            badgeLeft + badgeSize, viewport.top + y + badgeSize - scrollY);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.cardFill)) {
            UiFillRoundedRect(ctx, badgeRect, b, 12.0f);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.cardStroke)) {
            UiDrawRoundedRect(ctx, badgeRect, s, 12.0f, 1.0f);
        }
        if (glyph32Format_) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.folderGlyph)) {
                ctx->DrawTextW(kGlyphFolder, static_cast<UINT32>(wcslen(kGlyphFolder)),
                               glyph32Format_.Get(), badgeRect, b);
            }
        }
        y += badgeSize + 14.0f;

        // Current folder title.
        Microsoft::WRL::ComPtr<IDWriteTextLayout> titleLayout;
        const float titleH = CreateWrappedLayout(
            renderer.DWriteFactory(), centeredSubtitleFormat_.Get(),
            folderSummaryTitle_, availW, 44.0f, &titleLayout);
        if (titleLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.text)) {
                ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                    titleLayout.Get(), b);
            }
        }
        y += (std::max)(20.0f, titleH) + 6.0f;

        // Item count + total size if known.
        std::wstring summary = FormatIntegerWithCommas(folderSummaryItemCount_) +
            (folderSummaryItemCount_ == 1 ? L" item" : L" items");
        if (folderSummaryTotalBytesKnown_) {
            summary += L" \u00B7 " + FormatSize(folderSummaryTotalBytes_);
        }
        Microsoft::WRL::ComPtr<IDWriteTextLayout> sumLayout;
        const float sumH = CreateWrappedLayout(
            renderer.DWriteFactory(), captionWrapFormat_.Get(),
            summary, availW, 32.0f, &sumLayout);
        if (sumLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                    sumLayout.Get(), b);
            }
        }
        y += (std::max)(18.0f, sumH) + 20.0f;

        // Hairline divider.
        if (ID2D1SolidColorBrush* d = renderer.SolidBrush(pal.divider)) {
            const float divY = viewport.top + y - scrollY;
            ctx->DrawLine(D2D1::Point2F(contentLeft, divY),
                          D2D1::Point2F(contentLeft + availW, divY), d, 1.0f);
        }
        y += 20.0f;

        // Calm prompt below folder summary.
        const D2D1_RECT_F infoRect = D2D1::RectF(
            contentLeft, viewport.top + y - scrollY,
            contentLeft + availW, viewport.top + y + 24.0f - scrollY);
        if (IDWriteTextFormat* iconFmt = renderer.GetTextFormat(TextStyle::Icon20)) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textTertiary)) {
                ctx->DrawTextW(kGlyphInfo, static_cast<UINT32>(wcslen(kGlyphInfo)),
                               iconFmt, infoRect, b);
            }
        }
        y += 30.0f;

        Microsoft::WRL::ComPtr<IDWriteTextLayout> hintLayout;
        const float hintH = CreateWrappedLayout(
            renderer.DWriteFactory(), captionWrapFormat_.Get(),
            L"Select a file or folder to view its details", availW, 48.0f, &hintLayout);
        if (hintLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                    hintLayout.Get(), b);
            }
        }
        y += (std::max)(20.0f, hintH) + kPanePadBottomDip;
        detailsContentHeight_ = y;
        return;
    }

    // Pure empty state (calm vertically centered glyph + message).
    Microsoft::WRL::ComPtr<IDWriteTextLayout> msgLayout;
    const float msgH = CreateWrappedLayout(
        renderer.DWriteFactory(), captionWrapFormat_.Get(),
        L"Select a file or folder to view its details", availW, 60.0f, &msgLayout);
    const float blockH = 38.0f + 10.0f + (std::max)(20.0f, msgH);
    const float startY = (std::max)(24.0f, (viewH - blockH) * 0.42f);

    const D2D1_RECT_F glyphRect = D2D1::RectF(
        contentLeft, viewport.top + startY,
        contentLeft + availW, viewport.top + startY + 38.0f);
    if (glyph32Format_) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textTertiary)) {
            ctx->DrawTextW(kGlyphInfo, static_cast<UINT32>(wcslen(kGlyphInfo)),
                           glyph32Format_.Get(), glyphRect, b);
        }
    }
    if (msgLayout) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
            ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + startY + 48.0f),
                                msgLayout.Get(), b);
        }
    }
    detailsContentHeight_ = startY + blockH + kPanePadBottomDip;
}

void ExplorerInspectorPane::RenderDetailsMulti(ID2D1DeviceContext* ctx,
                                               Renderer& renderer,
                                               const UiTheme& theme,
                                               const D2D1_RECT_F& viewport,
                                               bool highContrast) {
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const float viewW = RectWidth(viewport);
    const float padX = kPanePadXDip;
    const float availW = (std::max)(60.0f, viewW - padX * 2.0f - kScrollbarTrackWidthDip);
    const float scrollY = detailsScrollY_;
    const float contentLeft = viewport.left + padX;
    float y = kPanePadTopDip;
    int nextHitId = 1;

    // Stacked icon badge hero well.
    const D2D1_RECT_F wellRect = D2D1::RectF(
        contentLeft, viewport.top + y - scrollY,
        contentLeft + availW, viewport.top + y + kMultiHeroHeightDip - scrollY);
    if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.cardFill)) {
        UiFillRoundedRect(ctx, wellRect, b, UiMetrics::kRadiusSurface);
    }
    if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.cardStroke)) {
        UiDrawRoundedRect(ctx, wellRect, s, UiMetrics::kRadiusSurface, 1.0f);
    }

    const float cx = (wellRect.left + wellRect.right) * 0.5f;
    const float cy = (wellRect.top + wellRect.bottom) * 0.5f;
    const float cardW = 46.0f;
    const float cardH = 54.0f;

    // Back stacked sheet 1
    const D2D1_RECT_F back1 = D2D1::RectF(
        cx - cardW * 0.5f - 8.0f, cy - cardH * 0.5f - 5.0f,
        cx + cardW * 0.5f - 8.0f, cy + cardH * 0.5f - 5.0f);
    if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.controlFill)) {
        UiFillRoundedRect(ctx, back1, b, 6.0f);
    }
    if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.controlStroke)) {
        UiDrawRoundedRect(ctx, back1, s, 6.0f, 1.0f);
    }

    // Back stacked sheet 2
    const D2D1_RECT_F back2 = D2D1::RectF(
        cx - cardW * 0.5f + 6.0f, cy - cardH * 0.5f + 4.0f,
        cx + cardW * 0.5f + 6.0f, cy + cardH * 0.5f + 4.0f);
    if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.controlFill)) {
        UiFillRoundedRect(ctx, back2, b, 6.0f);
    }
    if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.controlStroke)) {
        UiDrawRoundedRect(ctx, back2, s, 6.0f, 1.0f);
    }

    // Front stacked card with icon.
    const D2D1_RECT_F front = D2D1::RectF(
        cx - cardW * 0.5f, cy - cardH * 0.5f,
        cx + cardW * 0.5f, cy + cardH * 0.5f);
    if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.surfaceElevated)) {
        UiFillRoundedRect(ctx, front, b, 6.0f);
    }
    if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.controlStroke)) {
        UiDrawRoundedRect(ctx, front, s, 6.0f, 1.0f);
    }
    if (IDWriteTextFormat* iconFmt = renderer.GetTextFormat(TextStyle::Icon24)) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.accent)) {
            ctx->DrawTextW(kGlyphMultiSelect, static_cast<UINT32>(wcslen(kGlyphMultiSelect)),
                           iconFmt, front, b);
        }
    }

    // Count pill overlaid top-right of stack.
    const std::wstring countStr = std::to_wstring(items_.size());
    const float countTextW = MeasureSingleLineWidth(
        renderer.DWriteFactory(), centeredCaptionFormat_.Get(), countStr.c_str());
    const float countPillW = (std::max)(22.0f, countTextW + 12.0f);
    const float countPillH = 20.0f;
    const D2D1_RECT_F countPill = D2D1::RectF(
        front.right - countPillW * 0.45f, front.top - countPillH * 0.35f,
        front.right + countPillW * 0.55f, front.top + countPillH * 0.65f);
    if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.accent)) {
        UiFillRoundedRect(ctx, countPill, b, countPillH * 0.5f);
    }
    if (centeredCaptionFormat_) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textOnAccent)) {
            ctx->DrawTextW(countStr.c_str(), static_cast<UINT32>(countStr.size()),
                           centeredCaptionFormat_.Get(), countPill, b);
        }
    }

    y += kMultiHeroHeightDip + 12.0f;

    // Aggregate multi-selection statistics.
    size_t folderCount = 0;
    size_t fileCount = 0;
    size_t cloudCount = 0;
    uint64_t totalLogicalBytes = 0;
    uint64_t totalAllocatedBytes = 0;
    size_t allocatedKnownCount = 0;
    bool hasPendingFolderSize = false;
    std::wstring commonParent;
    bool sameParent = true;

    for (size_t i = 0; i < items_.size(); ++i) {
        const auto& it = items_[i];
        if (it.isDirectory) {
            ++folderCount;
            if (it.folderSizeKnown) {
                totalLogicalBytes += it.folderSizeBytes;
            } else {
                hasPendingFolderSize = true;
            }
        } else {
            ++fileCount;
            totalLogicalBytes += it.sizeBytes;
        }
        if (it.allocatedSizeKnown) {
            totalAllocatedBytes += it.allocatedSizeBytes;
            ++allocatedKnownCount;
        }
        if (it.isCloudPlaceholder || IsCloudPlaceholderAttributes(it.attributes)) {
            ++cloudCount;
        }
        const std::wstring parent = LocationForItem(it);
        if (i == 0) {
            commonParent = parent;
        } else if (sameParent && !PathsMatchIgnoreCase(commonParent, parent)) {
            sameParent = false;
        }
    }

    // Title: "N items selected"
    const std::wstring title = FormatIntegerWithCommas(items_.size()) + L" items selected";
    Microsoft::WRL::ComPtr<IDWriteTextLayout> titleLayout;
    const float titleH = CreateWrappedLayout(
        renderer.DWriteFactory(), titleWrapFormat_.Get(), title, availW, 44.0f, &titleLayout);
    if (titleLayout) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.text)) {
            ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                titleLayout.Get(), b);
        }
    }
    y += (std::max)(22.0f, titleH) + 3.0f;

    // Breakdown subtitle ("X folders, Y files").
    std::wstring breakdown;
    if (folderCount > 0) {
        breakdown += FormatIntegerWithCommas(folderCount) +
            (folderCount == 1 ? L" folder" : L" folders");
    }
    if (fileCount > 0) {
        if (!breakdown.empty()) {
            breakdown += L", ";
        }
        breakdown += FormatIntegerWithCommas(fileCount) +
            (fileCount == 1 ? L" file" : L" files");
    }
    if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
        const D2D1_RECT_F subRect = D2D1::RectF(
            contentLeft, viewport.top + y - scrollY,
            contentLeft + availW, viewport.top + y + 18.0f - scrollY);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
            ctx->DrawTextW(breakdown.c_str(), static_cast<UINT32>(breakdown.size()),
                           capFmt, subRect, b);
        }
    }
    y += 24.0f;

    // Quick action pills: Copy paths, Properties, Delete.
    std::vector<ActionPillSpec> pills;
    pills.push_back({HitKind::ActionCopyPath, kGlyphCopy, L"Copy paths", false, {}});
    pills.push_back({HitKind::ActionProperties, kGlyphInfo, L"Properties", false, {}});
    pills.push_back({HitKind::ActionDelete, kGlyphDelete, L"Delete", true, {}});
    y = DrawActionPills(ctx, renderer, theme, viewport, y, padX, availW, pills, highContrast, nextHitId);

    // Hairline divider.
    y += 6.0f;
    if (ID2D1SolidColorBrush* d = renderer.SolidBrush(pal.divider)) {
        const float divY = viewport.top + y - scrollY;
        ctx->DrawLine(D2D1::Point2F(contentLeft, divY),
                      D2D1::Point2F(contentLeft + availW, divY), d, 1.0f);
    }
    y += 12.0f;

    // Combined logical size.
    std::wstring sizeText;
    if (hasPendingFolderSize && fileCount == 0 && totalLogicalBytes == 0) {
        sizeText = L"Calculating\u2026";
    } else {
        sizeText = FormatSize(totalLogicalBytes) + L" (" +
            FormatIntegerWithCommas(totalLogicalBytes) + L" bytes)";
        if (hasPendingFolderSize) {
            sizeText += L" + calculating folders\u2026";
        }
    }
    y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                        L"Total size", sizeText, true, false,
                        hasPendingFolderSize && totalLogicalBytes == 0, highContrast, nextHitId);

    // Combined allocated size on disk (when known).
    if (allocatedKnownCount > 0) {
        std::wstring allocText;
        if (cloudCount == items_.size() && totalAllocatedBytes == 0) {
            allocText = L"Cloud-only (0 B on disk)";
        } else {
            allocText = FormatSize(totalAllocatedBytes) + L" (" +
                FormatIntegerWithCommas(totalAllocatedBytes) + L" bytes)";
            if (allocatedKnownCount < items_.size()) {
                allocText += L" (partial)";
            }
        }
        y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                            L"Size on disk", allocText, true, false, false, highContrast, nextHitId);
    }

    // Items breakdown.
    std::wstring itemsDetail = breakdown;
    if (cloudCount > 0) {
        itemsDetail += L" \u00B7 " + FormatIntegerWithCommas(cloudCount) + L" cloud-only";
    }
    y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                        L"Contains", itemsDetail, true, false, false, highContrast, nextHitId);

    // Common location (clickable) or "Multiple locations".
    if (sameParent && !commonParent.empty()) {
        y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                            L"Location", commonParent, true, true, false, highContrast, nextHitId);
    } else if (!sameParent) {
        y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                            L"Location", L"Multiple locations", false, false, true, highContrast, nextHitId);
    }

    detailsContentHeight_ = y + kPanePadBottomDip;
}

void ExplorerInspectorPane::RenderDetailsSingle(ID2D1DeviceContext* ctx,
                                                Renderer& renderer,
                                                const UiTheme& theme,
                                                const D2D1_RECT_F& viewport,
                                                IconCache* iconCache,
                                                ThumbnailCache* thumbnailCache,
                                                bool highContrast) {
    const ExplorerFileItem& item = items_[0];
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const float viewW = RectWidth(viewport);
    const float padX = kPanePadXDip;
    const float availW = (std::max)(60.0f, viewW - padX * 2.0f - kScrollbarTrackWidthDip);
    const float scrollY = detailsScrollY_;
    const float contentLeft = viewport.left + padX;
    float y = kPanePadTopDip;
    int nextHitId = 1;

    // 1. Hero Preview / Icon Well (168 DIP height, 8 DIP radius).
    const D2D1_RECT_F wellRect = D2D1::RectF(
        contentLeft, viewport.top + y - scrollY,
        contentLeft + availW, viewport.top + y + kHeroWellHeightDip - scrollY);
    if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.cardFill)) {
        UiFillRoundedRect(ctx, wellRect, b, UiMetrics::kRadiusSurface);
    }
    if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.cardStroke)) {
        UiDrawRoundedRect(ctx, wellRect, s, UiMetrics::kRadiusSurface, 1.0f);
    }

    DrawHeroIconOrThumb(ctx, renderer, theme, wellRect, item, iconCache, thumbnailCache,
                        /*allowPreviewImage=*/true, highContrast);
    y += kHeroWellHeightDip + 12.0f;

    // 2. Title (wraps cleanly up to 2 lines) & Subtitle (type label).
    const std::wstring displayName = DisplayNameForItem(item);
    Microsoft::WRL::ComPtr<IDWriteTextLayout> titleLayout;
    const float titleH = CreateWrappedLayout(
        renderer.DWriteFactory(), titleWrapFormat_.Get(), displayName, availW, 44.0f, &titleLayout);
    if (titleLayout) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.text)) {
            ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                titleLayout.Get(), b);
        }
    }
    y += (std::max)(22.0f, titleH) + 3.0f;

    const std::wstring typeLabel = DisplayTypeForItem(item);
    if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
        const D2D1_RECT_F typeRect = D2D1::RectF(
            contentLeft, viewport.top + y - scrollY,
            contentLeft + availW, viewport.top + y + 18.0f - scrollY);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
            ctx->DrawTextW(typeLabel.c_str(), static_cast<UINT32>(typeLabel.size()),
                           capFmt, typeRect, b);
        }
    }
    y += 24.0f;

    // 3. Quick Action Pills Row (Open, Copy path, Properties, + Disk Map for folders).
    std::vector<ActionPillSpec> pills;
    pills.push_back({HitKind::ActionOpen, kGlyphOpen, L"Open", false, item.fullPath});
    pills.push_back({HitKind::ActionCopyPath, kGlyphCopy, L"Copy path", false, item.fullPath});
    pills.push_back({HitKind::ActionProperties, kGlyphInfo, L"Properties", false, item.fullPath});
    if (item.isDirectory) {
        pills.push_back({HitKind::ActionDiskMap, kGlyphDiskMap, L"Disk Map", false, item.fullPath});
    }
    y = DrawActionPills(ctx, renderer, theme, viewport, y, padX, availW, pills, highContrast, nextHitId);

    // Hairline divider.
    y += 6.0f;
    if (ID2D1SolidColorBrush* d = renderer.SolidBrush(pal.divider)) {
        const float divY = viewport.top + y - scrollY;
        ctx->DrawLine(D2D1::Point2F(contentLeft, divY),
                      D2D1::Point2F(contentLeft + availW, divY), d, 1.0f);
    }
    y += 12.0f;

    // 4. Interactive Properties Key-Value List.
    // Size
    if (item.isDirectory) {
        if (item.folderSizeKnown) {
            const std::wstring folderSizeStr = FormatSize(item.folderSizeBytes) + L" (" +
                FormatIntegerWithCommas(item.folderItemCount) +
                (item.folderItemCount == 1 ? L" item)" : L" items)");
            y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                                L"Size", folderSizeStr, true, false, false, highContrast, nextHitId);
        } else {
            y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                                L"Size", L"Calculating\u2026", false, false, true, highContrast, nextHitId);
        }
    } else {
        const std::wstring sizeStr = FormatSize(item.sizeBytes) + L" (" +
            FormatIntegerWithCommas(item.sizeBytes) + L" bytes)";
        y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                            L"Size", sizeStr, true, false, false, highContrast, nextHitId);
    }

    // Size on disk
    const bool isCloud = item.isCloudPlaceholder || IsCloudPlaceholderAttributes(item.attributes);
    if (!item.isDirectory && isCloud && item.allocatedSizeBytes == 0) {
        y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                            L"Size on disk", L"Cloud-only (0 B on disk)",
                            true, false, false, highContrast, nextHitId);
    } else if (item.allocatedSizeKnown) {
        const std::wstring allocStr = FormatSize(item.allocatedSizeBytes) + L" (" +
            FormatIntegerWithCommas(item.allocatedSizeBytes) + L" bytes)";
        y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                            L"Size on disk", allocStr, true, false, false, highContrast, nextHitId);
    }

    // Image dimensions (bonus metadata when preview bitmap dimensions are known).
    if (!item.isDirectory && previewResult_.kind == PreviewKind::Image) {
        const uint32_t dimW = previewResult_.sourceWidth > 0 ? previewResult_.sourceWidth : previewResult_.width;
        const uint32_t dimH = previewResult_.sourceHeight > 0 ? previewResult_.sourceHeight : previewResult_.height;
        if (dimW > 0 && dimH > 0) {
            const std::wstring dimStr = std::to_wstring(dimW) + L" \u00D7 " + std::to_wstring(dimH) + L" px";
            y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                                L"Dimensions", dimStr, true, false, false, highContrast, nextHitId);
        }
    }

    // Date modified
    if (item.modifiedTime != 0) {
        const std::wstring modStr = FormatFileTimeLocal(item.modifiedTime);
        if (!modStr.empty()) {
            y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                                L"Date modified", modStr, true, false, false, highContrast, nextHitId);
        }
    }

    // Date created
    if (item.createdTime != 0) {
        const std::wstring createdStr = FormatFileTimeLocal(item.createdTime);
        if (!createdStr.empty()) {
            y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                                L"Date created", createdStr, true, false, false, highContrast, nextHitId);
        }
    }

    // Location (clickable to navigate / reveal in folder + hover copy badge).
    const std::wstring location = LocationForItem(item);
    if (!location.empty()) {
        y = DrawPropertyRow(ctx, renderer, theme, viewport, y, padX, availW,
                            L"Location", location, true, true, false, highContrast, nextHitId);
    }

    // Attributes badges.
    std::vector<std::pair<std::wstring, bool>> attrBadges;
    if ((item.attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        attrBadges.emplace_back(L"Read-only", false);
    }
    if (item.isHidden || (item.attributes & FILE_ATTRIBUTE_HIDDEN) != 0) {
        attrBadges.emplace_back(L"Hidden", false);
    }
    if ((item.attributes & FILE_ATTRIBUTE_SYSTEM) != 0) {
        attrBadges.emplace_back(L"System", false);
    }
    if ((item.attributes & FILE_ATTRIBUTE_COMPRESSED) != 0) {
        attrBadges.emplace_back(L"Compressed", false);
    }
    if ((item.attributes & FILE_ATTRIBUTE_ENCRYPTED) != 0) {
        attrBadges.emplace_back(L"Encrypted", false);
    }
    if (isCloud) {
        attrBadges.emplace_back(L"Cloud placeholder", true);
    }
    if (!attrBadges.empty()) {
        y = DrawAttributeBadgesRow(ctx, renderer, theme, viewport, y, padX, availW, attrBadges, highContrast);
    }

    detailsContentHeight_ = y + kPanePadBottomDip;
}

void ExplorerInspectorPane::RenderPreviewBody(ID2D1DeviceContext* ctx,
                                              Renderer& renderer,
                                              const UiTheme& theme,
                                              const D2D1_RECT_F& viewport,
                                              IconCache* iconCache,
                                              ThumbnailCache* thumbnailCache,
                                              bool highContrast) {
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const float viewW = RectWidth(viewport);
    const float viewH = RectHeight(viewport);
    const float padX = kPanePadXDip;
    const float availW = (std::max)(60.0f, viewW - padX * 2.0f - kScrollbarTrackWidthDip);
    const float contentLeft = viewport.left + padX;
    const float scrollY = previewScrollY_;
    int nextHitId = 1;

    // Case 1: No selection.
    if (items_.empty()) {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> msgLayout;
        const float msgH = CreateWrappedLayout(
            renderer.DWriteFactory(), captionWrapFormat_.Get(),
            L"Select a file to preview", availW, 48.0f, &msgLayout);
        const float blockH = 38.0f + 10.0f + (std::max)(20.0f, msgH);
        const float startY = (std::max)(24.0f, (viewH - blockH) * 0.42f);

        const D2D1_RECT_F glyphRect = D2D1::RectF(
            contentLeft, viewport.top + startY,
            contentLeft + availW, viewport.top + startY + 38.0f);
        if (glyph32Format_) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textTertiary)) {
                ctx->DrawTextW(kGlyphPreview, static_cast<UINT32>(wcslen(kGlyphPreview)),
                               glyph32Format_.Get(), glyphRect, b);
            }
        }
        if (msgLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + startY + 48.0f),
                                    msgLayout.Get(), b);
            }
        }
        previewContentHeight_ = startY + blockH + kPanePadBottomDip;
        return;
    }

    // Case 2: Multi-selection.
    if (items_.size() > 1) {
        float y = (std::max)(28.0f, (viewH - 160.0f) * 0.35f);
        const D2D1_RECT_F glyphRect = D2D1::RectF(
            contentLeft, viewport.top + y - scrollY,
            contentLeft + availW, viewport.top + y + 36.0f - scrollY);
        if (glyph32Format_) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textTertiary)) {
                ctx->DrawTextW(kGlyphMultiSelect, static_cast<UINT32>(wcslen(kGlyphMultiSelect)),
                               glyph32Format_.Get(), glyphRect, b);
            }
        }
        y += 46.0f;

        const std::wstring title = FormatIntegerWithCommas(items_.size()) + L" items selected";
        Microsoft::WRL::ComPtr<IDWriteTextLayout> titleLayout;
        const float titleH = CreateWrappedLayout(
            renderer.DWriteFactory(), centeredSubtitleFormat_.Get(), title, availW, 44.0f, &titleLayout);
        if (titleLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.text)) {
                ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                    titleLayout.Get(), b);
            }
        }
        y += (std::max)(20.0f, titleH) + 6.0f;

        Microsoft::WRL::ComPtr<IDWriteTextLayout> subLayout;
        const float subH = CreateWrappedLayout(
            renderer.DWriteFactory(), captionWrapFormat_.Get(),
            L"Select a single file to preview its contents.", availW, 40.0f, &subLayout);
        if (subLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                    subLayout.Get(), b);
            }
        }
        y += (std::max)(18.0f, subH) + 16.0f;

        std::vector<ActionPillSpec> pills;
        pills.push_back({HitKind::ActionSwitchToDetails, kGlyphInfo, L"Switch to Details", false, {}});
        y = DrawActionPills(ctx, renderer, theme, viewport, y, padX, availW, pills, highContrast, nextHitId);
        previewContentHeight_ = y + kPanePadBottomDip;
        return;
    }

    // Single item selected.
    const ExplorerFileItem& item = items_[0];
    const bool isCloud = item.isCloudPlaceholder ||
        IsCloudPlaceholderAttributes(item.attributes) ||
        previewResult_.state == PreviewState::CloudPlaceholder;

    // Case 3: Single Directory (cannot preview file contents).
    if (item.isDirectory) {
        float y = kPanePadTopDip;
        const D2D1_RECT_F wellRect = D2D1::RectF(
            contentLeft, viewport.top + y - scrollY,
            contentLeft + availW, viewport.top + y + kHeroWellHeightDip - scrollY);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.cardFill)) {
            UiFillRoundedRect(ctx, wellRect, b, UiMetrics::kRadiusSurface);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.cardStroke)) {
            UiDrawRoundedRect(ctx, wellRect, s, UiMetrics::kRadiusSurface, 1.0f);
        }
        DrawHeroIconOrThumb(ctx, renderer, theme, wellRect, item, iconCache, thumbnailCache,
                            /*allowPreviewImage=*/false, highContrast);
        y += kHeroWellHeightDip + 14.0f;

        Microsoft::WRL::ComPtr<IDWriteTextLayout> nameLayout;
        const float nameH = CreateWrappedLayout(
            renderer.DWriteFactory(), centeredSubtitleFormat_.Get(),
            DisplayNameForItem(item), availW, 44.0f, &nameLayout);
        if (nameLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.text)) {
                ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                    nameLayout.Get(), b);
            }
        }
        y += (std::max)(20.0f, nameH) + 6.0f;

        std::wstring meta = L"File folder";
        if (item.folderSizeKnown) {
            meta += L" \u00B7 " + FormatSize(item.folderSizeBytes) + L" \u00B7 " +
                FormatIntegerWithCommas(item.folderItemCount) +
                (item.folderItemCount == 1 ? L" item" : L" items");
        }
        Microsoft::WRL::ComPtr<IDWriteTextLayout> metaLayout;
        const float metaH = CreateWrappedLayout(
            renderer.DWriteFactory(), captionWrapFormat_.Get(), meta, availW, 36.0f, &metaLayout);
        if (metaLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                    metaLayout.Get(), b);
            }
        }
        y += (std::max)(18.0f, metaH) + 16.0f;

        std::vector<ActionPillSpec> pills;
        pills.push_back({HitKind::ActionOpen, kGlyphOpen, L"Open", false, item.fullPath});
        pills.push_back({HitKind::ActionDiskMap, kGlyphDiskMap, L"Disk Map", false, item.fullPath});
        y = DrawActionPills(ctx, renderer, theme, viewport, y, padX, availW, pills, highContrast, nextHitId);
        previewContentHeight_ = y + kPanePadBottomDip;
        return;
    }

    // Case 4: Cloud Placeholder — NEVER hydrate!
    if (isCloud) {
        float y = kPanePadTopDip;
        const float cardH = 192.0f;
        const D2D1_RECT_F cardRect = D2D1::RectF(
            contentLeft, viewport.top + y - scrollY,
            contentLeft + availW, viewport.top + y + cardH - scrollY);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.cardFill)) {
            UiFillRoundedRect(ctx, cardRect, b, UiMetrics::kRadiusSurface);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.cardStroke)) {
            UiDrawRoundedRect(ctx, cardRect, s, UiMetrics::kRadiusSurface, 1.0f);
        }

        const float innerPad = 14.0f;
        const float innerW = (std::max)(40.0f, availW - innerPad * 2.0f);
        float cy = cardRect.top + 24.0f;

        const D2D1_RECT_F iconRect = D2D1::RectF(
            cardRect.left + innerPad, cy, cardRect.right - innerPad, cy + 40.0f);
        if (glyph32Format_) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.info)) {
                ctx->DrawTextW(kGlyphCloud, static_cast<UINT32>(wcslen(kGlyphCloud)),
                               glyph32Format_.Get(), iconRect, b);
            }
        }
        cy += 48.0f;

        Microsoft::WRL::ComPtr<IDWriteTextLayout> titleLayout;
        const float titleH = CreateWrappedLayout(
            renderer.DWriteFactory(), centeredSubtitleFormat_.Get(),
            L"Online-only cloud file", innerW, 28.0f, &titleLayout);
        if (titleLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.text)) {
                ctx->DrawTextLayout(D2D1::Point2F(cardRect.left + innerPad, cy), titleLayout.Get(), b);
            }
        }
        cy += (std::max)(20.0f, titleH) + 6.0f;

        Microsoft::WRL::ComPtr<IDWriteTextLayout> msgLayout;
        CreateWrappedLayout(
            renderer.DWriteFactory(), captionWrapFormat_.Get(),
            L"Online-only cloud file \u2014 open to download", innerW, 48.0f, &msgLayout);
        if (msgLayout) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextLayout(D2D1::Point2F(cardRect.left + innerPad, cy), msgLayout.Get(), b);
            }
        }

        y += cardH + 14.0f;

        std::vector<ActionPillSpec> pills;
        pills.push_back({HitKind::ActionOpen, kGlyphOpen, L"Open", false, item.fullPath});
        pills.push_back({HitKind::ActionProperties, kGlyphInfo, L"Properties", false, item.fullPath});
        y = DrawActionPills(ctx, renderer, theme, viewport, y, padX, availW, pills, highContrast, nextHitId);
        previewContentHeight_ = y + kPanePadBottomDip;
        return;
    }

    // Case 5: Decoded Image Preview.
    if (previewResult_.kind == PreviewKind::Image &&
        previewResult_.width > 0 && previewResult_.height > 0 && !previewResult_.pixels.empty()) {
        EnsurePreviewBitmap(ctx);
        float y = kPanePadTopDip;

        // Reserve room for metadata footer + action pills so image fits cleanly in viewport.
        const float footerReserve = 96.0f;
        const float imageBoxH = std::clamp(viewH - footerReserve - kPanePadTopDip - kPanePadBottomDip,
                                           180.0f, 520.0f);
        const D2D1_RECT_F imageBox = D2D1::RectF(
            contentLeft, viewport.top + y - scrollY,
            contentLeft + availW, viewport.top + y + imageBoxH - scrollY);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.cardFill)) {
            UiFillRoundedRect(ctx, imageBox, b, UiMetrics::kRadiusSurface);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.cardStroke)) {
            UiDrawRoundedRect(ctx, imageBox, s, UiMetrics::kRadiusSurface, 1.0f);
        }

        if (previewBitmap_) {
            const float inset = 8.0f;
            const D2D1_RECT_F innerBox = D2D1::RectF(
                imageBox.left + inset, imageBox.top + inset,
                imageBox.right - inset, imageBox.bottom - inset);
            const D2D1_RECT_F destRect = ComputeLetterboxRect(
                innerBox,
                static_cast<float>(previewResult_.width),
                static_cast<float>(previewResult_.height));
            ctx->DrawBitmap(previewBitmap_.Get(), destRect, 1.0f,
                            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        y += imageBoxH + 10.0f;

        // Dimensions & file size footer ("1920 x 1080 · 2.4 MB").
        const uint32_t dimW = previewResult_.sourceWidth > 0 ? previewResult_.sourceWidth : previewResult_.width;
        const uint32_t dimH = previewResult_.sourceHeight > 0 ? previewResult_.sourceHeight : previewResult_.height;
        const std::wstring footerText = std::to_wstring(dimW) + L" \u00D7 " +
            std::to_wstring(dimH) + L" \u00B7 " + FormatSize(item.sizeBytes);
        if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
            const D2D1_RECT_F footerRect = D2D1::RectF(
                contentLeft, viewport.top + y - scrollY,
                contentLeft + availW, viewport.top + y + 18.0f - scrollY);
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextW(footerText.c_str(), static_cast<UINT32>(footerText.size()),
                               capFmt, footerRect, b);
            }
        }
        y += 24.0f;

        std::vector<ActionPillSpec> pills;
        pills.push_back({HitKind::ActionQuickLook, kGlyphQuickLook, L"Quick Look (Space)", false, item.fullPath});
        pills.push_back({HitKind::ActionOpen, kGlyphOpen, L"Open", false, item.fullPath});
        y = DrawActionPills(ctx, renderer, theme, viewport, y, padX, availW, pills, highContrast, nextHitId);
        previewContentHeight_ = y + kPanePadBottomDip;
        return;
    }

    // Case 6: Bounded Text / Code Preview (scrollable, virtualized line rendering).
    if (previewResult_.kind == PreviewKind::Text) {
        float y = kPanePadTopDip;

        // Metadata header row + quick action pills.
        std::wstring meta = FormatIntegerWithCommas(previewTextLines_.size()) +
            (previewTextLines_.size() == 1 ? L" line" : L" lines") +
            L" \u00B7 " + FormatSize(item.sizeBytes);
        if (previewResult_.truncated) {
            meta += L" (truncated)";
        }
        if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
            const D2D1_RECT_F metaRect = D2D1::RectF(
                contentLeft, viewport.top + y - scrollY,
                contentLeft + availW, viewport.top + y + 18.0f - scrollY);
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextW(meta.c_str(), static_cast<UINT32>(meta.size()),
                               capFmt, metaRect, b);
            }
        }
        y += 22.0f;

        std::vector<ActionPillSpec> pills;
        pills.push_back({HitKind::ActionQuickLook, kGlyphQuickLook, L"Quick Look (Space)", false, item.fullPath});
        pills.push_back({HitKind::ActionOpen, kGlyphOpen, L"Open", false, item.fullPath});
        y = DrawActionPills(ctx, renderer, theme, viewport, y, padX, availW, pills, highContrast, nextHitId);
        y += 6.0f;

        // Monospace code surface spanning all lines in content-space.
        const size_t lineCount = previewTextLines_.size();
        const float codePadY = 8.0f;
        const float truncFooterH = previewResult_.truncated ? 28.0f : 0.0f;
        const float minCodeH = (std::max)(120.0f, viewH - y - kPanePadBottomDip);
        const float naturalCodeH = static_cast<float>((std::max<size_t>)(1, lineCount)) * kCodeLineHeightDip +
            codePadY * 2.0f + truncFooterH;
        const float codeBoxH = (std::max)(minCodeH, naturalCodeH);

        const float codeBoxTopScreen = viewport.top + y - scrollY;
        const D2D1_RECT_F codeBox = D2D1::RectF(
            contentLeft, codeBoxTopScreen,
            contentLeft + availW, codeBoxTopScreen + codeBoxH);

        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.cardFill)) {
            UiFillRoundedRect(ctx, codeBox, b, 6.0f);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.cardStroke)) {
            UiDrawRoundedRect(ctx, codeBox, s, 6.0f, 1.0f);
        }

        const float gutterW = lineCount >= 1000 ? 44.0f : 34.0f;
        const float codeTextLeft = codeBox.left + gutterW + 8.0f;
        const float codeTextRight = codeBox.right - 8.0f;

        // Gutter divider line.
        if (ID2D1SolidColorBrush* d = renderer.SolidBrush(pal.divider)) {
            const float divTop = (std::max)(codeBox.top + 1.0f, viewport.top);
            const float divBottom = (std::min)(codeBox.bottom - 1.0f, viewport.bottom);
            if (divBottom > divTop) {
                ctx->DrawLine(D2D1::Point2F(codeBox.left + gutterW + 0.5f, divTop),
                              D2D1::Point2F(codeBox.left + gutterW + 0.5f, divBottom),
                              d, 1.0f);
            }
        }

        // Virtualized line rendering: draw only lines intersecting viewport.
        if (lineCount > 0 && codeTextRight > codeTextLeft + 4.0f) {
            const float firstLineTopScreen = codeBox.top + codePadY;
            const float relTop = viewport.top - firstLineTopScreen;
            const float relBottom = viewport.bottom - firstLineTopScreen;
            const size_t firstLine = relTop > 0.0f
                ? static_cast<size_t>(relTop / kCodeLineHeightDip)
                : 0;
            const size_t lastLine = relBottom > 0.0f
                ? (std::min)(lineCount, static_cast<size_t>(relBottom / kCodeLineHeightDip) + 1)
                : 0;

            const D2D1_RECT_F textClip = D2D1::RectF(
                codeTextLeft, (std::max)(codeBox.top + 1.0f, viewport.top),
                codeTextRight, (std::min)(codeBox.bottom - 1.0f, viewport.bottom));

            if (firstLine < lastLine) {
                // Draw line numbers in gutter.
                if (lineNumFormat_) {
                    for (size_t i = firstLine; i < lastLine; ++i) {
                        const float ly = firstLineTopScreen + static_cast<float>(i) * kCodeLineHeightDip;
                        const D2D1_RECT_F numRect = D2D1::RectF(
                            codeBox.left + 2.0f, ly,
                            codeBox.left + gutterW - 6.0f, ly + kCodeLineHeightDip);
                        const std::wstring numStr = std::to_wstring(i + 1);
                        if (ID2D1SolidColorBrush* nb = renderer.SolidBrush(pal.textTertiary)) {
                            ctx->DrawTextW(numStr.c_str(), static_cast<UINT32>(numStr.size()),
                                           lineNumFormat_.Get(), numRect, nb);
                        }
                    }
                }

                // Draw code text clipped inside the code column.
                if (codeFormat_ && RectWidth(textClip) > 1.0f && RectHeight(textClip) > 1.0f) {
                    ctx->PushAxisAlignedClip(textClip, D2D1_ANTIALIAS_MODE_ALIASED);
                    for (size_t i = firstLine; i < lastLine; ++i) {
                        const std::wstring& lineStr = previewTextLines_[i];
                        if (lineStr.empty()) {
                            continue;
                        }
                        const float ly = firstLineTopScreen + static_cast<float>(i) * kCodeLineHeightDip;
                        // Cap per-line draw length to 1024 chars so pathological minified lines stay instant.
                        const UINT32 drawLen = static_cast<UINT32>((std::min<size_t>)(lineStr.size(), 1024));
                        const D2D1_RECT_F lineRect = D2D1::RectF(
                            codeTextLeft, ly, codeTextLeft + 8192.0f, ly + kCodeLineHeightDip);
                        if (ID2D1SolidColorBrush* tb = renderer.SolidBrush(pal.text)) {
                            ctx->DrawTextW(lineStr.c_str(), drawLen, codeFormat_.Get(), lineRect, tb);
                        }
                    }
                    ctx->PopAxisAlignedClip();
                }
            }
        } else if (lineCount == 0 && captionWrapFormat_) {
            const D2D1_RECT_F emptyRect = D2D1::RectF(
                codeBox.left + 12.0f, codeBox.top + 24.0f,
                codeBox.right - 12.0f, codeBox.top + 56.0f);
            if (ID2D1SolidColorBrush* tb = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextW(L"(Empty file)", 12, captionWrapFormat_.Get(), emptyRect, tb);
            }
        }

        if (previewResult_.truncated) {
            if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
                const D2D1_RECT_F bannerRect = D2D1::RectF(
                    codeBox.left + 10.0f, codeBox.bottom - truncFooterH,
                    codeBox.right - 10.0f, codeBox.bottom - 4.0f);
                if (ID2D1SolidColorBrush* tb = renderer.SolidBrush(pal.textSecondary)) {
                    const wchar_t* truncMsg = L"Preview truncated \u2014 open or press Space for Quick Look";
                    ctx->DrawTextW(truncMsg, static_cast<UINT32>(wcslen(truncMsg)),
                                   capFmt, bannerRect, tb);
                }
            }
        }

        previewContentHeight_ = y + codeBoxH + kPanePadBottomDip;
        return;
    }

    // Case 7: Non-Ready state (Loading / TooLarge / PermissionDenied / Unavailable / Disabled / Unsupported).
    const PreviewState effectiveState = previewResult_.state;
    const PreviewStatePresentation pres = ResolvePreviewStatePresentation(effectiveState);
    float y = kPanePadTopDip;

    const D2D1_RECT_F cardRect = D2D1::RectF(
        contentLeft, viewport.top + y - scrollY,
        contentLeft + availW, viewport.top + y + kHeroWellHeightDip - scrollY);
    if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.cardFill)) {
        UiFillRoundedRect(ctx, cardRect, b, UiMetrics::kRadiusSurface);
    }
    if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.cardStroke)) {
        UiDrawRoundedRect(ctx, cardRect, s, UiMetrics::kRadiusSurface, 1.0f);
    }

    if (effectiveState == PreviewState::Unsupported) {
        DrawHeroIconOrThumb(ctx, renderer, theme, cardRect, item, iconCache, thumbnailCache,
                            /*allowPreviewImage=*/false, highContrast);
    } else {
        const wchar_t* stateGlyph = kGlyphFile;
        D2D1_COLOR_F glyphColor = pal.textSecondary;
        switch (effectiveState) {
            case PreviewState::Loading:
                stateGlyph = kGlyphLoading;
                glyphColor = pal.accent;
                break;
            case PreviewState::PermissionDenied:
                stateGlyph = kGlyphLock;
                glyphColor = pal.error;
                break;
            case PreviewState::TooLarge:
            case PreviewState::Unavailable:
                stateGlyph = kGlyphWarning;
                glyphColor = pal.textSecondary;
                break;
            case PreviewState::Disabled:
                stateGlyph = kGlyphPreview;
                glyphColor = pal.textTertiary;
                break;
            default:
                break;
        }
        if (glyph48Format_) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(glyphColor)) {
                ctx->DrawTextW(stateGlyph, static_cast<UINT32>(wcslen(stateGlyph)),
                               glyph48Format_.Get(), cardRect, b);
            }
        }
    }
    y += kHeroWellHeightDip + 14.0f;

    const std::wstring stateTitle = pres.title != nullptr ? std::wstring(pres.title)
                                                          : L"No preview available";
    const std::wstring stateMsg = pres.message != nullptr ? std::wstring(pres.message)
                                                          : L"Open the file to view its contents.";

    Microsoft::WRL::ComPtr<IDWriteTextLayout> titleLayout;
    const float titleH = CreateWrappedLayout(
        renderer.DWriteFactory(), centeredSubtitleFormat_.Get(), stateTitle, availW, 44.0f, &titleLayout);
    if (titleLayout) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.text)) {
            ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                titleLayout.Get(), b);
        }
    }
    y += (std::max)(20.0f, titleH) + 6.0f;

    Microsoft::WRL::ComPtr<IDWriteTextLayout> msgLayout;
    const float msgH = CreateWrappedLayout(
        renderer.DWriteFactory(), captionWrapFormat_.Get(), stateMsg, availW, 56.0f, &msgLayout);
    if (msgLayout) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
            ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                msgLayout.Get(), b);
        }
    }
    y += (std::max)(18.0f, msgH) + 8.0f;

    // Show filename + size context line.
    const std::wstring fileMeta = DisplayNameForItem(item) + L" \u00B7 " + FormatSize(item.sizeBytes);
    Microsoft::WRL::ComPtr<IDWriteTextLayout> fileMetaLayout;
    const float fileMetaH = CreateWrappedLayout(
        renderer.DWriteFactory(), captionWrapFormat_.Get(), fileMeta, availW, 36.0f, &fileMetaLayout);
    if (fileMetaLayout) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textTertiary)) {
            ctx->DrawTextLayout(D2D1::Point2F(contentLeft, viewport.top + y - scrollY),
                                fileMetaLayout.Get(), b);
        }
    }
    y += (std::max)(18.0f, fileMetaH) + 14.0f;

    if (effectiveState != PreviewState::Loading) {
        std::vector<ActionPillSpec> pills;
        pills.push_back({HitKind::ActionOpen, kGlyphOpen, L"Open", false, item.fullPath});
        pills.push_back({HitKind::ActionQuickLook, kGlyphQuickLook, L"Quick Look (Space)", false, item.fullPath});
        y = DrawActionPills(ctx, renderer, theme, viewport, y, padX, availW, pills, highContrast, nextHitId);
    }

    previewContentHeight_ = y + kPanePadBottomDip;
}

void ExplorerInspectorPane::DrawHeroIconOrThumb(ID2D1DeviceContext* ctx,
                                                Renderer& renderer,
                                                const UiTheme& theme,
                                                const D2D1_RECT_F& wellRect,
                                                const ExplorerFileItem& item,
                                                IconCache* iconCache,
                                                ThumbnailCache* thumbnailCache,
                                                bool allowPreviewImage,
                                                bool highContrast) {
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const bool isCloud = item.isCloudPlaceholder || IsCloudPlaceholderAttributes(item.attributes);

    bool drewBitmap = false;
    const float inset = 10.0f;
    const D2D1_RECT_F innerRect = D2D1::RectF(
        wellRect.left + inset, wellRect.top + inset,
        wellRect.right - inset, wellRect.bottom - inset);

    // 1. Decoded WIC image preview bitmap when already loaded and non-cloud.
    if (allowPreviewImage && !item.isDirectory && !isCloud &&
        previewResult_.kind == PreviewKind::Image &&
        previewResult_.width > 0 && previewResult_.height > 0 &&
        !previewResult_.pixels.empty()) {
        EnsurePreviewBitmap(ctx);
        if (previewBitmap_) {
            const D2D1_RECT_F destRect = ComputeLetterboxRect(
                innerRect,
                static_cast<float>(previewResult_.width),
                static_cast<float>(previewResult_.height));
            ctx->DrawBitmap(previewBitmap_.Get(), destRect, 1.0f,
                            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            drewBitmap = true;
        }
    }

    // 2. Cloud-safe shell thumbnail via ThumbnailCache (enforces SIIGBF_INCACHEONLY for placeholders).
    if (!drewBitmap && !item.isDirectory && thumbnailCache != nullptr && !item.fullPath.empty()) {
        const UINT targetPx = renderer.DpiScale() >= 1.5f ? 256u : 192u;
        uint32_t effectiveAttrs = item.attributes;
        if (isCloud) {
            effectiveAttrs |= FILE_ATTRIBUTE_OFFLINE;
        }
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> thumbBmp;
        if (thumbnailCache->Get(ctx, item.fullPath, targetPx, &thumbBmp) && thumbBmp) {
            const D2D1_SIZE_F bmpSize = thumbBmp->GetSize();
            const D2D1_RECT_F destRect = ComputeLetterboxRect(innerRect, bmpSize.width, bmpSize.height);
            ctx->DrawBitmap(thumbBmp.Get(), destRect, 1.0f,
                            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            drewBitmap = true;
        } else {
            thumbnailCache->Prefetch(item.fullPath, targetPx, effectiveAttrs);
        }
    }

    // 3. Large 48px shell/Fluent icon fallback.
    if (!drewBitmap) {
        bool drewIconBmp = false;
        if (iconCache != nullptr) {
            const std::wstring iconKey = item.isDirectory
                ? std::wstring(FolderKey())
                : IconKeyForExtension(item.extension);
            Microsoft::WRL::ComPtr<ID2D1Bitmap1> iconBmp;
            if (iconCache->Get(ctx, iconKey, &iconBmp) && iconBmp) {
                const D2D1_SIZE_U pxSize = iconBmp->GetPixelSize();
                // Only upscale a shell bitmap to 48 DIP when its native pixel size is crisp enough;
                // otherwise prefer the razor-sharp 48 DIP vector Fluent glyph below.
                if (pxSize.width >= 40u && pxSize.height >= 40u) {
                    const float sizeDip = 48.0f;
                    const float cx = (wellRect.left + wellRect.right) * 0.5f;
                    const float cy = (wellRect.top + wellRect.bottom) * 0.5f;
                    const D2D1_RECT_F destRect = D2D1::RectF(
                        cx - sizeDip * 0.5f, cy - sizeDip * 0.5f,
                        cx + sizeDip * 0.5f, cy + sizeDip * 0.5f);
                    ctx->DrawBitmap(iconBmp.Get(), destRect, 1.0f,
                                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    drewIconBmp = true;
                }
            } else {
                iconCache->Prefetch(iconKey);
            }
        }
        if (!drewIconBmp && glyph48Format_) {
            const wchar_t* glyph = FluentGlyphForItem(item);
            const D2D1_COLOR_F glyphColor = item.isDirectory ? pal.folderGlyph : pal.fileGlyph;
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(glyphColor)) {
                ctx->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)),
                               glyph48Format_.Get(), wellRect, b);
            }
        }
    }

    // Subtle cloud-only badge in bottom-right of hero well for online-only files.
    if (isCloud && !item.isDirectory) {
        const float badgeH = 22.0f;
        const float badgeW = 92.0f;
        const D2D1_RECT_F badgeRect = D2D1::RectF(
            wellRect.right - badgeW - 8.0f, wellRect.bottom - badgeH - 8.0f,
            wellRect.right - 8.0f, wellRect.bottom - 8.0f);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.surfaceElevated)) {
            UiFillRoundedRect(ctx, badgeRect, b, 4.0f);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.controlStroke)) {
            UiDrawRoundedRect(ctx, badgeRect, s, 4.0f, 1.0f);
        }
        if (IDWriteTextFormat* icFmt = renderer.GetTextFormat(TextStyle::Icon12)) {
            const D2D1_RECT_F icRect = D2D1::RectF(
                badgeRect.left + 6.0f, badgeRect.top,
                badgeRect.left + 20.0f, badgeRect.bottom);
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.info)) {
                ctx->DrawTextW(kGlyphCloud, static_cast<UINT32>(wcslen(kGlyphCloud)), icFmt, icRect, b);
            }
        }
        if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
            const D2D1_RECT_F txtRect = D2D1::RectF(
                badgeRect.left + 22.0f, badgeRect.top,
                badgeRect.right - 4.0f, badgeRect.bottom);
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
                ctx->DrawTextW(L"Online-only", 11, capFmt, txtRect, b);
            }
        }
    }
}

float ExplorerInspectorPane::DrawActionPills(ID2D1DeviceContext* ctx,
                                             Renderer& renderer,
                                             const UiTheme& theme,
                                             const D2D1_RECT_F& viewport,
                                             float startYContent,
                                             float padX,
                                             float availW,
                                             const std::vector<ActionPillSpec>& pills,
                                             bool highContrast,
                                             int& nextHitId) {
    if (pills.empty()) {
        return startYContent;
    }
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const float scrollY = ActiveScrollY();
    const float contentLeft = viewport.left + padX;
    float curX = 0.0f;
    float curY = startYContent;

    IDWriteTextFormat* iconFmt = renderer.GetTextFormat(TextStyle::Icon12);
    IDWriteTextFormat* labelFmt = centeredBodyFormat_.Get();

    for (const auto& pill : pills) {
        const float textW = MeasureSingleLineWidth(renderer.DWriteFactory(), labelFmt, pill.label);
        const float iconW = (pill.glyph != nullptr) ? 14.0f : 0.0f;
        const float iconGap = (pill.glyph != nullptr) ? 5.0f : 0.0f;
        const float pillW = (std::min)(availW, (std::max)(64.0f, 20.0f + iconW + iconGap + textW));

        if (curX > 0.0f && curX + pillW > availW + 0.5f) {
            curX = 0.0f;
            curY += kPillHeightDip + kPillGapDip;
        }

        const int hitId = nextHitId++;
        const D2D1_RECT_F contentRect = D2D1::RectF(
            padX + curX, curY,
            padX + curX + pillW, curY + kPillHeightDip);
        bodyHits_.push_back({hitId, pill.kind, contentRect, pill.payload});

        const D2D1_RECT_F screenRect = D2D1::RectF(
            contentLeft + curX, viewport.top + curY - scrollY,
            contentLeft + curX + pillW, viewport.top + curY + kPillHeightDip - scrollY);

        const bool hovered = (hoveredBodyId_ == hitId);
        const bool pressed = (pressedBodyId_ == hitId);

        D2D1_COLOR_F fill = pal.controlFill;
        if (pressed) {
            fill = pal.controlPress;
        } else if (hovered) {
            fill = pal.controlHover;
        }
        D2D1_COLOR_F fg = pal.text;
        if (highContrast && (hovered || pressed)) {
            fg = pal.textOnAccent;
        } else if (pill.destructive && (hovered || pressed) && !highContrast) {
            fg = pal.error;
        }

        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(fill)) {
            UiFillRoundedRect(ctx, screenRect, b, UiMetrics::kRadiusControl);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.controlStroke)) {
            UiDrawRoundedRect(ctx, screenRect, s, UiMetrics::kRadiusControl, 1.0f);
        }

        const float innerW = iconW + iconGap + textW;
        const float startInnerX = screenRect.left + (std::max)(6.0f, (pillW - innerW) * 0.5f);
        if (pill.glyph != nullptr && iconFmt != nullptr) {
            const D2D1_RECT_F icRect = D2D1::RectF(
                startInnerX, screenRect.top,
                startInnerX + iconW, screenRect.bottom);
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(fg)) {
                ctx->DrawTextW(pill.glyph, static_cast<UINT32>(wcslen(pill.glyph)),
                               iconFmt, icRect, b);
            }
        }
        if (pill.label != nullptr && labelFmt != nullptr) {
            const D2D1_RECT_F txtRect = D2D1::RectF(
                startInnerX + iconW + iconGap, screenRect.top,
                screenRect.right - 6.0f, screenRect.bottom);
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(fg)) {
                const DWRITE_TEXT_ALIGNMENT prevAlign = labelFmt->GetTextAlignment();
                labelFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                ctx->DrawTextW(pill.label, static_cast<UINT32>(wcslen(pill.label)),
                               labelFmt, txtRect, b);
                labelFmt->SetTextAlignment(prevAlign);
            }
        }

        curX += pillW + kPillGapDip;
    }

    return curY + kPillHeightDip + 8.0f;
}

float ExplorerInspectorPane::DrawPropertyRow(ID2D1DeviceContext* ctx,
                                             Renderer& renderer,
                                             const UiTheme& theme,
                                             const D2D1_RECT_F& viewport,
                                             float startYContent,
                                             float padX,
                                             float availW,
                                             const wchar_t* label,
                                             const std::wstring& value,
                                             bool copyable,
                                             bool isLink,
                                             bool mutedValue,
                                             bool highContrast,
                                             int& nextHitId) {
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const float scrollY = ActiveScrollY();
    const float contentLeft = viewport.left + padX;

    const float padV = 4.0f;
    const float padH = 6.0f;
    const float labelH = 16.0f;
    const float valGap = 2.0f;
    const float textW = (std::max)(40.0f, availW);

    Microsoft::WRL::ComPtr<IDWriteTextLayout> valLayout;
    const float valH = (std::max)(18.0f, CreateWrappedLayout(
        renderer.DWriteFactory(), bodyWrapFormat_.Get(), value, textW, 72.0f, &valLayout));
    const float rowH = padV + labelH + valGap + valH + padV;

    const int rowHitId = (copyable || isLink) ? nextHitId++ : -1;
    const int badgeHitId = (isLink && copyable) ? nextHitId++ : -1;

    const D2D1_RECT_F rowContentRect = D2D1::RectF(
        padX - padH, startYContent - padV,
        padX + availW + padH, startYContent - padV + rowH);
    const D2D1_RECT_F rowScreenRect = D2D1::RectF(
        contentLeft - padH, viewport.top + startYContent - padV - scrollY,
        contentLeft + availW + padH, viewport.top + startYContent - padV + rowH - scrollY);

    if (rowHitId != -1) {
        bodyHits_.push_back({
            rowHitId,
            isLink ? HitKind::LocationNavigate : HitKind::PropertyCopy,
            rowContentRect,
            value});
    }

    const bool rowHovered = (rowHitId != -1 && (hoveredBodyId_ == rowHitId ||
                                                (badgeHitId != -1 && hoveredBodyId_ == badgeHitId)));
    const bool rowPressed = (rowHitId != -1 && pressedBodyId_ == rowHitId);
    const bool showCopied = (copiedBodyId_ != -1 &&
                             (copiedBodyId_ == rowHitId || copiedBodyId_ == badgeHitId));

    // Subtle row hover / press surface.
    if (rowPressed) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.pressOverlay)) {
            UiFillRoundedRect(ctx, rowScreenRect, b, 4.0f);
        }
    } else if (rowHovered) {
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.hoverOverlay)) {
            UiFillRoundedRect(ctx, rowScreenRect, b, 4.0f);
        }
    }

    // Reserve right side of label line for subtle Copy / Copied affordance on hover.
    const float badgeW = showCopied ? 56.0f : 48.0f;
    const float badgeH = 18.0f;
    const bool showBadge = copyable && (rowHovered || showCopied);
    const float labelRight = showBadge ? (contentLeft + availW - badgeW - 4.0f) : (contentLeft + availW);

    // Label (12px textSecondary).
    if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
        const D2D1_RECT_F labelRect = D2D1::RectF(
            contentLeft, viewport.top + startYContent - scrollY,
            (std::max)(contentLeft + 20.0f, labelRight),
            viewport.top + startYContent + labelH - scrollY);
        D2D1_COLOR_F labelColor = pal.textSecondary;
        if (highContrast && (rowHovered || rowPressed)) {
            labelColor = pal.textOnAccent;
        }
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(labelColor)) {
            ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), capFmt, labelRect, b);
        }
    }

    // Subtle "Copy" / "Copied" affordance pill in top-right of row.
    if (showBadge) {
        const D2D1_RECT_F badgeContentRect = D2D1::RectF(
            padX + availW - badgeW, startYContent - 1.0f,
            padX + availW, startYContent - 1.0f + badgeH);
        const D2D1_RECT_F badgeScreenRect = D2D1::RectF(
            contentLeft + availW - badgeW, viewport.top + startYContent - 1.0f - scrollY,
            contentLeft + availW, viewport.top + startYContent - 1.0f + badgeH - scrollY);

        if (badgeHitId != -1) {
            bodyHits_.push_back({badgeHitId, HitKind::LocationCopyBadge, badgeContentRect, value});
        }

        const bool badgeHovered = (badgeHitId != -1 && hoveredBodyId_ == badgeHitId);
        const D2D1_COLOR_F badgeBg = showCopied
            ? pal.selectionSoft
            : (badgeHovered ? pal.controlHover : pal.controlFill);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(badgeBg)) {
            UiFillRoundedRect(ctx, badgeScreenRect, b, 3.0f);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(pal.controlStroke)) {
            UiDrawRoundedRect(ctx, badgeScreenRect, s, 3.0f, 1.0f);
        }

        const wchar_t* badgeGlyph = showCopied ? kGlyphCheck : kGlyphCopy;
        const wchar_t* badgeText = showCopied ? L"Copied" : L"Copy";
        const D2D1_COLOR_F badgeFg = showCopied
            ? (highContrast ? pal.textOnAccent : pal.accent)
            : (highContrast ? pal.text : pal.textSecondary);

        if (IDWriteTextFormat* icFmt = renderer.GetTextFormat(TextStyle::Icon10)) {
            const D2D1_RECT_F icRect = D2D1::RectF(
                badgeScreenRect.left + 4.0f, badgeScreenRect.top,
                badgeScreenRect.left + 15.0f, badgeScreenRect.bottom);
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(badgeFg)) {
                ctx->DrawTextW(badgeGlyph, static_cast<UINT32>(wcslen(badgeGlyph)), icFmt, icRect, b);
            }
        }
        if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
            const D2D1_RECT_F txtRect = D2D1::RectF(
                badgeScreenRect.left + 16.0f, badgeScreenRect.top,
                badgeScreenRect.right - 2.0f, badgeScreenRect.bottom);
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(badgeFg)) {
                ctx->DrawTextW(badgeText, static_cast<UINT32>(wcslen(badgeText)), capFmt, txtRect, b);
            }
        }
    }

    // Value (13px text / accent link).
    if (valLayout) {
        if (isLink && rowHovered && !(badgeHitId != -1 && hoveredBodyId_ == badgeHitId)) {
            const DWRITE_TEXT_RANGE range{0, static_cast<UINT32>(value.size())};
            valLayout->SetUnderline(TRUE, range);
        }
        D2D1_COLOR_F valColor = mutedValue ? pal.textSecondary : (isLink ? pal.accent : pal.text);
        if (highContrast && (rowHovered || rowPressed)) {
            valColor = pal.textOnAccent;
        }
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(valColor)) {
            ctx->DrawTextLayout(
                D2D1::Point2F(contentLeft, viewport.top + startYContent + labelH + valGap - scrollY),
                valLayout.Get(), b);
        }
    }

    return startYContent + (labelH + valGap + valH) + kPropertyRhythmDip;
}

float ExplorerInspectorPane::DrawAttributeBadgesRow(
    ID2D1DeviceContext* ctx,
    Renderer& renderer,
    const UiTheme& theme,
    const D2D1_RECT_F& viewport,
    float startYContent,
    float padX,
    float availW,
    const std::vector<std::pair<std::wstring, bool>>& badges,
    bool highContrast) {
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const float scrollY = ActiveScrollY();
    const float contentLeft = viewport.left + padX;
    float y = startYContent;

    if (IDWriteTextFormat* capFmt = renderer.GetTextFormat(TextStyle::Caption)) {
        const D2D1_RECT_F labelRect = D2D1::RectF(
            contentLeft, viewport.top + y - scrollY,
            contentLeft + availW, viewport.top + y + 16.0f - scrollY);
        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(pal.textSecondary)) {
            ctx->DrawTextW(L"Attributes", 10, capFmt, labelRect, b);
        }
    }
    y += 20.0f;

    const float chipH = 22.0f;
    const float chipGap = 6.0f;
    float curX = 0.0f;
    IDWriteTextFormat* chipFmt = centeredBodyFormat_.Get();

    for (const auto& entry : badges) {
        const std::wstring& text = entry.first;
        const bool accentTint = entry.second;
        const float textW = MeasureSingleLineWidth(renderer.DWriteFactory(), chipFmt, text.c_str());
        const float chipW = (std::min)(availW, textW + 16.0f);

        if (curX > 0.0f && curX + chipW > availW + 0.5f) {
            curX = 0.0f;
            y += chipH + chipGap;
        }

        const D2D1_RECT_F chipRect = D2D1::RectF(
            contentLeft + curX, viewport.top + y - scrollY,
            contentLeft + curX + chipW, viewport.top + y + chipH - scrollY);

        const D2D1_COLOR_F bg = (accentTint && !highContrast) ? pal.selectionSoft : pal.controlFill;
        const D2D1_COLOR_F stroke = (accentTint && !highContrast) ? pal.selectionStroke : pal.controlStroke;
        const D2D1_COLOR_F fg = (accentTint && !highContrast) ? pal.info : pal.textSecondary;

        if (ID2D1SolidColorBrush* b = renderer.SolidBrush(bg)) {
            UiFillRoundedRect(ctx, chipRect, b, 4.0f);
        }
        if (ID2D1SolidColorBrush* s = renderer.SolidBrush(stroke)) {
            UiDrawRoundedRect(ctx, chipRect, s, 4.0f, 1.0f);
        }
        if (chipFmt != nullptr) {
            if (ID2D1SolidColorBrush* b = renderer.SolidBrush(fg)) {
                ctx->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), chipFmt, chipRect, b);
            }
        }
        curX += chipW + chipGap;
    }

    return y + chipH + kPropertyRhythmDip;
}

void ExplorerInspectorPane::RenderScrollbar(ID2D1DeviceContext* ctx,
                                            Renderer& renderer,
                                            const UiTheme& theme,
                                            const ScrollbarLayout& sb,
                                            bool highContrast) {
    const Palette pal = ResolvePalette(theme, renderer.MicaActive(), highContrast);
    const bool active = scrollbarHovered_ || draggingScrollbar_;

    if (active && !highContrast) {
        if (ID2D1SolidColorBrush* trackBrush = renderer.SolidBrush(pal.hoverOverlay)) {
            UiFillRoundedRect(ctx, sb.trackRect, trackBrush, 4.0f);
        }
    }

    const float thumbW = active ? 6.0f : 3.5f;
    const float cx = (sb.thumbRect.left + sb.thumbRect.right) * 0.5f;
    const D2D1_RECT_F pill = D2D1::RectF(
        cx - thumbW * 0.5f, sb.thumbRect.top,
        cx + thumbW * 0.5f, sb.thumbRect.bottom);

    D2D1_COLOR_F thumbColor = highContrast ? pal.text : pal.textSecondary;
    if (!highContrast) {
        thumbColor.a = draggingScrollbar_ ? 0.90f : (scrollbarHovered_ ? 0.72f : 0.42f);
    }
    if (ID2D1SolidColorBrush* thumbBrush = renderer.SolidBrush(thumbColor)) {
        UiFillRoundedRect(ctx, pill, thumbBrush, thumbW * 0.5f);
    }
}

ExplorerInspectorPane::ResolvedHit ExplorerInspectorPane::HitTestPoint(
    float xDip, float yDip, const D2D1_RECT_F& bounds) const {
    if (!RectContainsPoint(bounds, xDip, yDip)) {
        return {};
    }
    const HeaderLayout hl = ComputeHeaderLayout(bounds);
    if (RectContainsPoint(hl.closeButton, xDip, yDip)) {
        return {HitKind::HeaderClose, -1, {}};
    }
    if (RectContainsPoint(hl.detailsTab, xDip, yDip)) {
        return {HitKind::HeaderDetails, -1, {}};
    }
    if (RectContainsPoint(hl.previewTab, xDip, yDip)) {
        return {HitKind::HeaderPreview, -1, {}};
    }
    if (!RectContainsPoint(hl.viewportRect, xDip, yDip)) {
        return {};
    }

    const float scrollY = ActiveScrollY();
    const float contentX = xDip - hl.viewportRect.left;
    const float contentY = (yDip - hl.viewportRect.top) + scrollY;

    // Reverse iteration ensures overlaid targets (e.g. Location Copy badge) win over row background.
    for (auto it = bodyHits_.rbegin(); it != bodyHits_.rend(); ++it) {
        if (RectContainsPoint(it->contentRect, contentX, contentY)) {
            return {it->kind, it->id, it->payload};
        }
    }
    return {};
}

bool ExplorerInspectorPane::OnMouseMove(float xDip, float yDip, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    const HeaderLayout hl = ComputeHeaderLayout(bounds);
    const ScrollbarLayout sb = ComputeScrollbarLayout(
        hl.viewportRect, ActiveScrollY(), ActiveContentHeight());

    if (draggingScrollbar_) {
        if (sb.visible) {
            const float trackH = RectHeight(sb.trackRect);
            const float thumbH = RectHeight(sb.thumbRect);
            const float travel = (std::max)(1.0f, trackH - thumbH);
            const float deltaY = yDip - dragStartY_;
            const float nextScroll = std::clamp(
                dragStartScrollY_ + (deltaY / travel) * sb.maxScroll,
                0.0f, sb.maxScroll);
            float& scrollY = ActiveScrollY();
            if (std::fabs(nextScroll - scrollY) > 0.25f) {
                scrollY = nextScroll;
                return true;
            }
        }
        return false;
    }

    const bool prevSbHover = scrollbarHovered_;
    const HitKind prevHdr = hoveredHeader_;
    const int prevBody = hoveredBodyId_;

    scrollbarHovered_ = sb.visible && RectContainsPoint(sb.trackRect, xDip, yDip);
    if (scrollbarHovered_) {
        hoveredHeader_ = HitKind::None;
        hoveredBodyId_ = -1;
    } else {
        const ResolvedHit hit = HitTestPoint(xDip, yDip, bounds);
        if (hit.kind == HitKind::HeaderDetails ||
            hit.kind == HitKind::HeaderPreview ||
            hit.kind == HitKind::HeaderClose) {
            hoveredHeader_ = hit.kind;
            hoveredBodyId_ = -1;
        } else {
            hoveredHeader_ = HitKind::None;
            hoveredBodyId_ = hit.bodyId;
        }
    }

    if (copiedBodyId_ != -1 && hoveredBodyId_ != copiedBodyId_) {
        copiedBodyId_ = -1;
    }

    return prevSbHover != scrollbarHovered_ ||
           prevHdr != hoveredHeader_ ||
           prevBody != hoveredBodyId_;
}

void ExplorerInspectorPane::OnMouseLeave() {
    hoveredHeader_ = HitKind::None;
    hoveredBodyId_ = -1;
    copiedBodyId_ = -1;
    scrollbarHovered_ = false;
    if (!draggingScrollbar_) {
        pressedHeader_ = HitKind::None;
        pressedBodyId_ = -1;
    }
}

bool ExplorerInspectorPane::OnLButtonDown(float xDip, float yDip, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    if (!RectContainsPoint(bounds, xDip, yDip)) {
        return false;
    }

    const HeaderLayout hl = ComputeHeaderLayout(bounds);
    const ScrollbarLayout sb = ComputeScrollbarLayout(
        hl.viewportRect, ActiveScrollY(), ActiveContentHeight());

    if (sb.visible && RectContainsPoint(sb.trackRect, xDip, yDip)) {
        if (RectContainsPoint(sb.thumbRect, xDip, yDip)) {
            draggingScrollbar_ = true;
            dragStartY_ = yDip;
            dragStartScrollY_ = ActiveScrollY();
            return true;
        }
        // Page up/down when clicking on the scrollbar track outside the thumb.
        const float page = RectHeight(hl.viewportRect) * 0.85f;
        float& scrollY = ActiveScrollY();
        if (yDip < sb.thumbRect.top) {
            scrollY = (std::max)(0.0f, scrollY - page);
        } else {
            scrollY = (std::min)(sb.maxScroll, scrollY + page);
        }
        return true;
    }

    const ResolvedHit hit = HitTestPoint(xDip, yDip, bounds);
    if (hit.kind == HitKind::None) {
        return false;
    }
    if (hit.kind == HitKind::HeaderDetails ||
        hit.kind == HitKind::HeaderPreview ||
        hit.kind == HitKind::HeaderClose) {
        pressedHeader_ = hit.kind;
        pressedBodyId_ = -1;
    } else {
        pressedHeader_ = HitKind::None;
        pressedBodyId_ = hit.bodyId;
    }
    return true;
}

bool ExplorerInspectorPane::OnLButtonUp(float xDip, float yDip) {
    if (draggingScrollbar_) {
        draggingScrollbar_ = false;
        return true;
    }

    const HitKind wasPressedHeader = pressedHeader_;
    const int wasPressedBody = pressedBodyId_;
    pressedHeader_ = HitKind::None;
    pressedBodyId_ = -1;

    if (wasPressedHeader == HitKind::None && wasPressedBody == -1) {
        return false;
    }

    const ResolvedHit hit = HitTestPoint(xDip, yDip, lastBounds_);
    const bool matchesHeader = (wasPressedHeader != HitKind::None && hit.kind == wasPressedHeader);
    const bool matchesBody = (wasPressedBody != -1 && hit.bodyId == wasPressedBody);
    if (matchesHeader || matchesBody) {
        DispatchHit(hit);
    }
    return true;
}

bool ExplorerInspectorPane::OnMouseWheel(float xDip, float yDip, float wheelDelta, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    if (!RectContainsPoint(bounds, xDip, yDip)) {
        return false;
    }
    const HeaderLayout hl = ComputeHeaderLayout(bounds);
    const ScrollbarLayout sb = ComputeScrollbarLayout(
        hl.viewportRect, ActiveScrollY(), ActiveContentHeight());
    if (!sb.visible) {
        return false;
    }
    const float steps = wheelDelta / 120.0f;
    float& scrollY = ActiveScrollY();
    const float nextScroll = std::clamp(scrollY - steps * kWheelStepDip, 0.0f, sb.maxScroll);
    if (std::fabs(nextScroll - scrollY) <= 0.1f) {
        return false;
    }
    scrollY = nextScroll;
    return true;
}

bool ExplorerInspectorPane::WantsHandCursor() const noexcept {
    return hoveredHeader_ != HitKind::None || hoveredBodyId_ != -1;
}

void ExplorerInspectorPane::DispatchHit(const ResolvedHit& hit) {
    switch (hit.kind) {
        case HitKind::HeaderDetails:
            if (onSetMode) {
                onSetMode(InspectorPaneMode::Details);
            }
            break;
        case HitKind::HeaderPreview:
            if (onSetMode) {
                onSetMode(InspectorPaneMode::Preview);
            }
            break;
        case HitKind::HeaderClose:
            if (onClose) {
                onClose();
            }
            break;
        case HitKind::ActionSwitchToDetails:
            if (onSetMode) {
                onSetMode(InspectorPaneMode::Details);
            }
            break;
        case HitKind::ActionOpen:
            if (onOpenItem && !hit.payload.empty()) {
                const std::wstring path = hit.payload;
                onOpenItem(path);
            }
            break;
        case HitKind::ActionCopyPath: {
            std::wstring pathsText;
            if (!hit.payload.empty()) {
                pathsText = hit.payload;
            } else {
                for (size_t i = 0; i < items_.size(); ++i) {
                    if (i > 0) {
                        pathsText += L"\r\n";
                    }
                    pathsText += items_[i].fullPath;
                }
            }
            if (!pathsText.empty()) {
                if (onCopyPath) {
                    onCopyPath(pathsText);
                } else {
                    CopyTextToWin32Clipboard(pathsText);
                }
            }
            break;
        }
        case HitKind::ActionProperties: {
            if (onProperties) {
                std::vector<std::wstring> paths;
                if (!hit.payload.empty()) {
                    paths.push_back(hit.payload);
                } else {
                    paths.reserve(items_.size());
                    for (const auto& it : items_) {
                        if (!it.fullPath.empty()) {
                            paths.push_back(it.fullPath);
                        }
                    }
                }
                if (!paths.empty()) {
                    onProperties(paths);
                }
            }
            break;
        }
        case HitKind::ActionDiskMap:
            if (onOpenDiskMap && !hit.payload.empty()) {
                const std::wstring folder = hit.payload;
                onOpenDiskMap(folder);
            }
            break;
        case HitKind::ActionDelete: {
            if (onDeleteItems) {
                std::vector<std::wstring> paths;
                paths.reserve(items_.size());
                for (const auto& it : items_) {
                    if (!it.fullPath.empty()) {
                        paths.push_back(it.fullPath);
                    }
                }
                if (!paths.empty()) {
                    onDeleteItems(paths);
                }
            }
            break;
        }
        case HitKind::ActionQuickLook:
            if (onQuickLook && !hit.payload.empty()) {
                const std::wstring path = hit.payload;
                onQuickLook(path);
            }
            break;
        case HitKind::LocationNavigate:
            if (onNavigateLocation && !hit.payload.empty()) {
                const std::wstring folder = hit.payload;
                onNavigateLocation(folder);
            }
            break;
        case HitKind::PropertyCopy:
        case HitKind::LocationCopyBadge: {
            if (!hit.payload.empty()) {
                copiedBodyId_ = hit.bodyId;
                const std::wstring text = hit.payload;
                if (onCopyText) {
                    onCopyText(text);
                } else {
                    CopyTextToWin32Clipboard(text);
                }
            }
            break;
        }
        case HitKind::None:
        default:
            break;
    }
}

}  // namespace ffui
