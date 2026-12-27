#include "ExplorerSpecialViews.h"

#include "ExtendedPath.h"
#include "Preview.h"
#include "UiStyle.h"
#include "Util.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <unordered_set>
#include <wrl/client.h>

namespace ffui {
namespace {

using Microsoft::WRL::ComPtr;

// Segoe Fluent Icons / Segoe MDL2 Assets codepoints.
constexpr const wchar_t* kGlyphChevronDown = L"\uE70D";
constexpr const wchar_t* kGlyphChevronRight = L"\uE76C";
constexpr const wchar_t* kGlyphPin = L"\uE718";
constexpr const wchar_t* kGlyphStar = L"\uE734";
constexpr const wchar_t* kGlyphStarSolid = L"\uE735";
constexpr const wchar_t* kGlyphRefresh = L"\uE72C";
constexpr const wchar_t* kGlyphCloud = L"\uE753";
constexpr const wchar_t* kGlyphPictures = L"\uEB9F";
constexpr const wchar_t* kGlyphFolder = L"\uE8B7";
constexpr const wchar_t* kGlyphFile = L"\uE8A5";
constexpr const wchar_t* kGlyphDesktop = L"\uE8FC";
constexpr const wchar_t* kGlyphDownloads = L"\uE896";
constexpr const wchar_t* kGlyphDocuments = L"\uE8A5";
constexpr const wchar_t* kGlyphMusic = L"\uE8D6";
constexpr const wchar_t* kGlyphVideos = L"\uE714";
constexpr const wchar_t* kGlyphDriveFixed = L"\uEDA2";
constexpr const wchar_t* kGlyphDriveRemovable = L"\uE88E";
constexpr const wchar_t* kGlyphDriveNetwork = L"\uE8CE";
constexpr const wchar_t* kGlyphDriveOptical = L"\uE958";
constexpr const wchar_t* kGlyphShield = L"\uEA18";
constexpr const wchar_t* kGlyphCheck = L"\uE73E";

// RAII guard for temporarily overriding text alignment on a shared cached
// IDWriteTextFormat without leaking alignment state to other surfaces.
class ScopedTextAlignment {
public:
    ScopedTextAlignment(IDWriteTextFormat* format, DWRITE_TEXT_ALIGNMENT alignment) noexcept
        : format_(format) {
        if (format_ != nullptr) {
            previous_ = format_->GetTextAlignment();
            if (previous_ != alignment) {
                format_->SetTextAlignment(alignment);
                changed_ = true;
            }
        }
    }

    ~ScopedTextAlignment() {
        if (changed_ && format_ != nullptr) {
            format_->SetTextAlignment(previous_);
        }
    }

    ScopedTextAlignment(const ScopedTextAlignment&) = delete;
    ScopedTextAlignment& operator=(const ScopedTextAlignment&) = delete;

private:
    IDWriteTextFormat* format_ = nullptr;
    DWRITE_TEXT_ALIGNMENT previous_ = DWRITE_TEXT_ALIGNMENT_LEADING;
    bool changed_ = false;
};

UiTheme ResolveEffectiveTheme(const UiTheme& base) {
    if (!UiSystemHighContrast()) {
        return base;
    }
    UiTheme hc = base;
    const D2D1_COLOR_F winBg = ToD2DColor(GetSysColor(COLOR_WINDOW));
    const D2D1_COLOR_F winText = ToD2DColor(GetSysColor(COLOR_WINDOWTEXT));
    const D2D1_COLOR_F hiBg = ToD2DColor(GetSysColor(COLOR_HIGHLIGHT));
    const D2D1_COLOR_F hiText = ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT));
    const D2D1_COLOR_F grayText = ToD2DColor(GetSysColor(COLOR_GRAYTEXT));

    hc.background = winBg;
    hc.surface = winBg;
    hc.surfaceElevated = winBg;
    hc.surfaceSubtle = winBg;
    hc.contentLayer = winBg;
    hc.contentLayerOpaque = winBg;
    hc.cardFill = winBg;
    hc.cardStroke = winText;
    hc.controlFill = winBg;
    hc.controlHover = hiBg;
    hc.controlPress = hiBg;
    hc.controlStroke = winText;
    hc.border = winText;
    hc.dividerSubtle = winText;
    hc.text = winText;
    hc.textSecondary = winText;
    hc.textTertiary = grayText;
    hc.textDisabled = grayText;
    hc.textOnAccent = hiText;
    hc.accent = hiBg;
    hc.accentHover = hiBg;
    hc.selectionFill = hiBg;
    hc.selectionStroke = hiText;
    hc.focusStroke = hiText;
    hc.hoverOverlay = hiBg;
    hc.pressOverlay = hiBg;
    hc.folderGlyph = hiBg;
    hc.fileGlyph = winText;
    hc.driveBarNormal = hiBg;
    hc.driveBarCaution = hiBg;
    hc.driveBarCritical = hiBg;
    return hc;
}

void DrawClippedText(ID2D1DeviceContext* ctx,
                     IDWriteTextFormat* format,
                     const std::wstring& text,
                     const D2D1_RECT_F& rect,
                     ID2D1Brush* brush) {
    if (ctx == nullptr || format == nullptr || brush == nullptr || text.empty()) {
        return;
    }
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return;
    }
    ctx->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), format, rect, brush,
                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void DrawClippedLiteral(ID2D1DeviceContext* ctx,
                        IDWriteTextFormat* format,
                        const wchar_t* text,
                        const D2D1_RECT_F& rect,
                        ID2D1Brush* brush) {
    if (ctx == nullptr || format == nullptr || brush == nullptr || text == nullptr || text[0] == L'\0') {
        return;
    }
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return;
    }
    ctx->DrawTextW(text, static_cast<UINT32>(wcslen(text)), format, rect, brush,
                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

std::wstring NormalizePathKey(const std::wstring& path) {
    std::wstring norm = StripExtendedLengthPrefix(path);
    std::replace(norm.begin(), norm.end(), L'/', L'\\');
    while (norm.size() > 3 && norm.back() == L'\\') {
        norm.pop_back();
    }
    std::transform(norm.begin(), norm.end(), norm.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return norm;
}

std::wstring LeafNameFromPath(const std::wstring& path) {
    if (path.empty()) {
        return L"";
    }
    std::wstring trimmed = path;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }
    const size_t sep = trimmed.find_last_of(L"\\/");
    if (sep == std::wstring::npos) {
        return trimmed;
    }
    if (sep + 1 >= trimmed.size()) {
        return trimmed;
    }
    return trimmed.substr(sep + 1);
}

std::wstring ParentDirFromPath(const std::wstring& path) {
    if (path.empty()) {
        return L"";
    }
    std::wstring trimmed = path;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }
    const size_t sep = trimmed.find_last_of(L"\\/");
    if (sep == std::wstring::npos) {
        return L"";
    }
    if (sep == 2 && trimmed.size() >= 3 && trimmed[1] == L':') {
        return trimmed.substr(0, 3);
    }
    if (sep == 0) {
        return L"";
    }
    return trimmed.substr(0, sep);
}

std::wstring CompactParentCaption(const std::wstring& path) {
    const std::wstring parent = ParentDirFromPath(path);
    if (parent.empty()) {
        return L"This PC";
    }
    const std::wstring leaf = LeafNameFromPath(parent);
    if (!leaf.empty()) {
        return leaf;
    }
    return parent;
}

std::wstring LowerExtensionOf(const std::wstring& nameOrPath) {
    const size_t dot = nameOrPath.find_last_of(L'.');
    const size_t sep = nameOrPath.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (sep != std::wstring::npos && dot < sep)) {
        return L"";
    }
    std::wstring ext = nameOrPath.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return ext;
}

std::wstring TypeLabelForItem(bool isDirectory, const std::wstring& ext) {
    if (isDirectory) {
        return L"File folder";
    }
    if (ext.size() <= 1) {
        return L"File";
    }
    std::wstring upper = ext.substr(1);
    std::transform(upper.begin(), upper.end(), upper.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towupper(ch));
    });
    return upper + L" File";
}

uint64_t FileTimeToU64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

bool FileTimeToLocalSystemTime(uint64_t ft64, SYSTEMTIME& outLocal) noexcept {
    if (ft64 == 0) {
        return false;
    }
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ft64 & 0xFFFFFFFFu);
    ft.dwHighDateTime = static_cast<DWORD>(ft64 >> 32);
    FILETIME localFt{};
    if (!FileTimeToLocalFileTime(&ft, &localFt)) {
        return false;
    }
    return FileTimeToSystemTime(&localFt, &outLocal) != FALSE;
}

std::wstring FormatModifiedDateTime(uint64_t ft64) {
    SYSTEMTIME st{};
    if (!FileTimeToLocalSystemTime(ft64, st)) {
        return L"";
    }
    wchar_t dateBuf[64]{};
    wchar_t timeBuf[64]{};
    const int dLen = GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr,
                                    dateBuf, static_cast<int>(std::size(dateBuf)));
    const int tLen = GetTimeFormatW(LOCALE_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr,
                                    timeBuf, static_cast<int>(std::size(timeBuf)));
    if (dLen > 0 && tLen > 0) {
        return std::wstring(dateBuf) + L" " + std::wstring(timeBuf);
    }
    wchar_t fallback[64]{};
    swprintf_s(fallback, L"%04u-%02u-%02u %02u:%02u",
               static_cast<unsigned>(st.wYear),
               static_cast<unsigned>(st.wMonth),
               static_cast<unsigned>(st.wDay),
               static_cast<unsigned>(st.wHour),
               static_cast<unsigned>(st.wMinute));
    return fallback;
}

std::wstring FormatMonthYearLabel(uint16_t year, uint16_t month) {
    static constexpr const wchar_t* kMonths[12] = {
        L"January", L"February", L"March",     L"April",   L"May",      L"June",
        L"July",    L"August",   L"September", L"October", L"November", L"December",
    };
    if (year == 0 || month < 1 || month > 12) {
        return L"Undated";
    }
    return std::wstring(kMonths[month - 1]) + L" " + std::to_wstring(year);
}

std::wstring QueryKnownFolderPath(REFKNOWNFOLDERID folderId) {
    PWSTR rawPath = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(folderId, KF_FLAG_DEFAULT, nullptr, &rawPath);
    if (FAILED(hr) || rawPath == nullptr) {
        return L"";
    }
    std::wstring result(rawPath);
    CoTaskMemFree(rawPath);
    return result;
}

std::vector<HomeQuickAccessItem> QueryStandardKnownFolders() {
    struct FolderSpec {
        const KNOWNFOLDERID* id;
        const wchar_t* label;
        const wchar_t* glyph;
    };
    static const FolderSpec kSpecs[] = {
        {&FOLDERID_Desktop,   L"Desktop",   kGlyphDesktop},
        {&FOLDERID_Downloads, L"Downloads", kGlyphDownloads},
        {&FOLDERID_Documents, L"Documents", kGlyphDocuments},
        {&FOLDERID_Pictures,  L"Pictures",  kGlyphPictures},
        {&FOLDERID_Music,     L"Music",     kGlyphMusic},
        {&FOLDERID_Videos,    L"Videos",    kGlyphVideos},
    };

    std::vector<HomeQuickAccessItem> items;
    items.reserve(std::size(kSpecs));
    for (const auto& spec : kSpecs) {
        std::wstring path = QueryKnownFolderPath(*spec.id);
        if (path.empty()) {
            continue;
        }
        HomeQuickAccessItem entry;
        entry.name = spec.label;
        entry.path = std::move(path);
        entry.parentCaption = CompactParentCaption(entry.path);
        entry.iconGlyph = spec.glyph;
        entry.pinned = true;
        items.push_back(std::move(entry));
    }
    return items;
}

const wchar_t* SemanticGlyphForFolderName(const std::wstring& name) {
    if (_wcsicmp(name.c_str(), L"Desktop") == 0) return kGlyphDesktop;
    if (_wcsicmp(name.c_str(), L"Downloads") == 0) return kGlyphDownloads;
    if (_wcsicmp(name.c_str(), L"Documents") == 0) return kGlyphDocuments;
    if (_wcsicmp(name.c_str(), L"Pictures") == 0) return kGlyphPictures;
    if (_wcsicmp(name.c_str(), L"Music") == 0) return kGlyphMusic;
    if (_wcsicmp(name.c_str(), L"Videos") == 0) return kGlyphVideos;
    return kGlyphFolder;
}

bool IsLocalDrivePath(const std::wstring& path) noexcept {
    return path.size() >= 3 && std::iswalpha(path[0]) != 0 && path[1] == L':' &&
           (path[2] == L'\\' || path[2] == L'/');
}

// Safely probes local file/folder metadata without opening file contents or
// hydrating cloud placeholders. Skips UNC/network paths to avoid UI stalls.
bool TryPopulateListItemFromPath(const std::wstring& rawPath, HomeListItem& outItem) {
    const std::wstring cleanPath = StripExtendedLengthPrefix(rawPath);
    if (cleanPath.empty() || !IsLocalDrivePath(cleanPath)) {
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const std::wstring extPath = ExtendedLengthPath(cleanPath);
    if (!GetFileAttributesExW(extPath.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }

    outItem.fullPath = cleanPath;
    outItem.name = LeafNameFromPath(cleanPath);
    if (outItem.name.empty()) {
        outItem.name = cleanPath;
    }
    outItem.parentPath = ParentDirFromPath(cleanPath);
    outItem.isDirectory = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    outItem.extension = outItem.isDirectory ? L"" : LowerExtensionOf(outItem.name);
    outItem.modifiedTime = FileTimeToU64(fad.ftLastWriteTime);
    outItem.sizeBytes = outItem.isDirectory
        ? 0
        : ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow));
    outItem.attributes = fad.dwFileAttributes;
    outItem.isCloudPlaceholder = !outItem.isDirectory && IsCloudPlaceholderAttributes(fad.dwFileAttributes);
    return true;
}

// Reads target path from a .lnk shortcut WITHOUT invoking IShellLinkW::Resolve
// (which could block on network paths or hydrate cloud files).
std::wstring ReadShortcutTargetNoResolve(const std::wstring& lnkPath) {
    ComPtr<IShellLinkW> shellLink;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shellLink))) ||
        !shellLink) {
        return L"";
    }
    ComPtr<IPersistFile> persistFile;
    if (FAILED(shellLink.As(&persistFile)) || !persistFile) {
        return L"";
    }
    if (FAILED(persistFile->Load(lnkPath.c_str(), STGM_READ))) {
        return L"";
    }
    wchar_t targetBuf[1024]{};
    if (FAILED(shellLink->GetPath(targetBuf, static_cast<int>(std::size(targetBuf)), nullptr, SLGP_RAWPATH))) {
        return L"";
    }
    return std::wstring(targetBuf);
}

std::vector<HomeListItem> LoadWindowsRecentItems(size_t maxItems) {
    std::vector<HomeListItem> results;
    const std::wstring recentDir = QueryKnownFolderPath(FOLDERID_Recent);
    if (recentDir.empty()) {
        return results;
    }

    struct LnkCandidate {
        std::wstring path;
        uint64_t writeTime = 0;
    };
    std::vector<LnkCandidate> candidates;
    const std::wstring pattern = ExtendedLengthPath(JoinPath(recentDir, L"*.lnk"));
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) {
        return results;
    }
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        candidates.push_back({JoinPath(recentDir, fd.cFileName), FileTimeToU64(fd.ftLastWriteTime)});
    } while (FindNextFileW(hFind, &fd) != FALSE && candidates.size() < 256);
    FindClose(hFind);

    std::sort(candidates.begin(), candidates.end(), [](const LnkCandidate& a, const LnkCandidate& b) {
        return a.writeTime > b.writeTime;
    });

    std::unordered_set<std::wstring> seen;
    const size_t inspectLimit = (std::min)(candidates.size(), maxItems * 3);
    for (size_t idx = 0; idx < inspectLimit && results.size() < maxItems; ++idx) {
        const std::wstring target = ReadShortcutTargetNoResolve(candidates[idx].path);
        if (target.empty() || !IsLocalDrivePath(target)) {
            continue;
        }
        const std::wstring key = NormalizePathKey(target);
        if (seen.contains(key)) {
            continue;
        }
        HomeListItem item;
        if (!TryPopulateListItemFromPath(target, item)) {
            continue;
        }
        if (item.modifiedTime == 0) {
            item.modifiedTime = candidates[idx].writeTime;
        }
        seen.insert(key);
        results.push_back(std::move(item));
    }
    return results;
}

bool IsSupportedGalleryImageExtension(const std::wstring& ext) noexcept {
    static constexpr const wchar_t* kExts[] = {
        L".jpg", L".jpeg", L".png", L".webp", L".bmp", L".gif", L".heic", L".tiff", L".tif",
    };
    for (const wchar_t* candidate : kExts) {
        if (ext == candidate) {
            return true;
        }
    }
    return false;
}

// Verifies a directory root can be opened with FILE_FLAG_OPEN_NO_RECALL so
// cloud-synced folders are never hydrated during Gallery enumeration.
bool VerifyFolderAccessibleNoRecall(const std::wstring& folderPath) {
    if (folderPath.empty()) {
        return false;
    }
    const std::wstring extPath = ExtendedLengthPath(folderPath);
    HANDLE hDir = CreateFileW(
        extPath.c_str(),
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL,
        nullptr);
    if (hDir == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(hDir);
    return true;
}

void DrawCollapsibleSectionHeader(ID2D1DeviceContext* ctx,
                                  Renderer& renderer,
                                  const UiTheme& theme,
                                  const D2D1_RECT_F& rect,
                                  const std::wstring& title,
                                  bool expanded,
                                  bool hovered,
                                  bool pressed) {
    if (hovered || pressed) {
        const D2D1_COLOR_F bg = pressed ? theme.controlPress : theme.hoverOverlay;
        UiFillRoundedRect(ctx, rect, renderer.SolidBrush(bg), UiMetrics::kRadiusControl);
    }

    const D2D1_RECT_F chevRect = D2D1::RectF(rect.left + 4.0f, rect.top, rect.left + 22.0f, rect.bottom);
    if (IDWriteTextFormat* iconFmt = renderer.GetTextFormat(TextStyle::Icon12)) {
        DrawClippedLiteral(ctx, iconFmt, expanded ? kGlyphChevronDown : kGlyphChevronRight,
                           chevRect, renderer.SolidBrush(theme.textSecondary));
    }

    const D2D1_RECT_F titleRect = D2D1::RectF(rect.left + 26.0f, rect.top, rect.right - 8.0f, rect.bottom);
    if (IDWriteTextFormat* titleFmt = renderer.GetTextFormat(TextStyle::BodySemibold)) {
        DrawClippedText(ctx, titleFmt, title, titleRect, renderer.SolidBrush(theme.text));
    }

    // Subtle hairline separator beneath the section header.
    const float lineY = rect.bottom - 1.0f;
    ctx->DrawLine(D2D1::Point2F(rect.left + 4.0f, lineY),
                  D2D1::Point2F(rect.right - 4.0f, lineY),
                  renderer.SolidBrush(theme.dividerSubtle),
                  1.0f);
}

D2D1_RECT_F OffsetRectY(const D2D1_RECT_F& rect, float dy) noexcept {
    return D2D1::RectF(rect.left, rect.top + dy, rect.right, rect.bottom + dy);
}

bool RectIntersectsY(const D2D1_RECT_F& rect, float topY, float bottomY) noexcept {
    return rect.bottom >= topY && rect.top <= bottomY;
}

D2D1_RECT_F ComputeCenterCropSourceRect(D2D1_SIZE_F bmpSize, float destW, float destH) noexcept {
    if (bmpSize.width <= 0.0f || bmpSize.height <= 0.0f || destW <= 0.0f || destH <= 0.0f) {
        return D2D1::RectF(0.0f, 0.0f, bmpSize.width, bmpSize.height);
    }
    const float srcAspect = bmpSize.width / bmpSize.height;
    const float dstAspect = destW / destH;
    if (srcAspect > dstAspect) {
        const float cropW = bmpSize.height * dstAspect;
        const float left = (bmpSize.width - cropW) * 0.5f;
        return D2D1::RectF(left, 0.0f, left + cropW, bmpSize.height);
    }
    const float cropH = bmpSize.width / dstAspect;
    const float top = (bmpSize.height - cropH) * 0.5f;
    return D2D1::RectF(0.0f, top, bmpSize.width, top + cropH);
}

} // namespace

// ===========================================================================
// SpecialViewScrollbar
// ===========================================================================

void SpecialViewScrollbar::SetMetrics(const D2D1_RECT_F& viewportRect, float contentHeightDip) noexcept {
    viewport_ = viewportRect;
    contentHeight_ = (std::max)(0.0f, contentHeightDip);
    const float viewH = RectHeight(viewport_);
    maxScrollY_ = (std::max)(0.0f, contentHeight_ - viewH);
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);
    if (!Visible()) {
        dragging_ = false;
        hovered_ = false;
    }
}

void SpecialViewScrollbar::SetOffset(float offsetDip) noexcept {
    scrollY_ = std::clamp(offsetDip, 0.0f, maxScrollY_);
}

bool SpecialViewScrollbar::ScrollBy(float deltaDip) noexcept {
    if (!Visible()) {
        return false;
    }
    const float prev = scrollY_;
    scrollY_ = std::clamp(scrollY_ + deltaDip, 0.0f, maxScrollY_);
    return std::fabs(scrollY_ - prev) > 0.01f;
}

bool SpecialViewScrollbar::ScrollByWheel(int wheelDelta, float stepDip) noexcept {
    if (!Visible() || wheelDelta == 0) {
        return false;
    }
    const float notches = static_cast<float>(wheelDelta) / static_cast<float>(WHEEL_DELTA);
    return ScrollBy(-notches * stepDip * 2.0f);
}

bool SpecialViewScrollbar::EnsureVisible(float itemTopDip, float itemBottomDip, float paddingDip) noexcept {
    if (!Visible()) {
        return false;
    }
    const float viewH = RectHeight(viewport_);
    if (viewH <= 0.0f) {
        return false;
    }
    float next = scrollY_;
    if (itemTopDip - paddingDip < next) {
        next = itemTopDip - paddingDip;
    } else if (itemBottomDip + paddingDip > next + viewH) {
        next = itemBottomDip + paddingDip - viewH;
    }
    next = std::clamp(next, 0.0f, maxScrollY_);
    if (std::fabs(next - scrollY_) > 0.01f) {
        scrollY_ = next;
        return true;
    }
    return false;
}

D2D1_RECT_F SpecialViewScrollbar::TrackRect() const noexcept {
    return D2D1::RectF(viewport_.right - kTrackHitWidth, viewport_.top + 4.0f,
                       viewport_.right - 2.0f, viewport_.bottom - 4.0f);
}

D2D1_RECT_F SpecialViewScrollbar::ThumbRect() const noexcept {
    const D2D1_RECT_F track = TrackRect();
    const float trackH = RectHeight(track);
    if (!Visible() || trackH <= 0.0f || contentHeight_ <= 0.0f) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float viewH = RectHeight(viewport_);
    const float minThumbH = 28.0f;
    const float rawThumbH = trackH * (viewH / contentHeight_);
    const float thumbH = std::clamp(rawThumbH, minThumbH, trackH);
    const float travel = (std::max)(0.0f, trackH - thumbH);
    const float ratio = maxScrollY_ > 0.0f ? (scrollY_ / maxScrollY_) : 0.0f;
    const float thumbTop = track.top + travel * ratio;
    const float barWidth = (hovered_ || dragging_) ? 8.0f : 4.0f;
    const float right = track.right - 1.0f;
    return D2D1::RectF(right - barWidth, thumbTop, right, thumbTop + thumbH);
}

bool SpecialViewScrollbar::HitTestTrack(float xDip, float yDip) const noexcept {
    if (!Visible()) {
        return false;
    }
    const D2D1_RECT_F hitZone = D2D1::RectF(viewport_.right - kTrackHitWidth, viewport_.top,
                                            viewport_.right, viewport_.bottom);
    return RectContainsPoint(hitZone, xDip, yDip);
}

bool SpecialViewScrollbar::OnMouseMove(float xDip, float yDip) noexcept {
    if (!Visible()) {
        return false;
    }
    if (dragging_) {
        const D2D1_RECT_F track = TrackRect();
        const D2D1_RECT_F thumb = ThumbRect();
        const float thumbH = RectHeight(thumb);
        const float travel = (std::max)(1.0f, RectHeight(track) - thumbH);
        const float targetTop = std::clamp(yDip - dragGrabOffsetY_, track.top, track.top + travel);
        const float ratio = (targetTop - track.top) / travel;
        const float nextScroll = std::clamp(ratio * maxScrollY_, 0.0f, maxScrollY_);
        const bool changed = std::fabs(nextScroll - scrollY_) > 0.01f;
        scrollY_ = nextScroll;
        return changed;
    }
    const bool nextHover = HitTestTrack(xDip, yDip);
    if (nextHover != hovered_) {
        hovered_ = nextHover;
        return true;
    }
    return false;
}

bool SpecialViewScrollbar::OnMouseLeave() noexcept {
    if (dragging_) {
        return false;
    }
    if (hovered_) {
        hovered_ = false;
        return true;
    }
    return false;
}

bool SpecialViewScrollbar::OnLButtonDown(float xDip, float yDip) noexcept {
    if (!Visible() || !HitTestTrack(xDip, yDip)) {
        return false;
    }
    const D2D1_RECT_F thumb = ThumbRect();
    const D2D1_RECT_F hitThumb = D2D1::RectF(viewport_.right - kTrackHitWidth, thumb.top,
                                             viewport_.right, thumb.bottom);
    if (RectContainsPoint(hitThumb, xDip, yDip)) {
        dragging_ = true;
        hovered_ = true;
        dragGrabOffsetY_ = yDip - thumb.top;
        return true;
    }
    // Page scroll toward clicked point on track and immediately begin drag.
    const float pageStep = (std::max)(48.0f, RectHeight(viewport_) * 0.85f);
    if (yDip < thumb.top) {
        ScrollBy(-pageStep);
    } else {
        ScrollBy(pageStep);
    }
    hovered_ = true;
    return true;
}

bool SpecialViewScrollbar::OnLButtonUp() noexcept {
    if (!dragging_) {
        return false;
    }
    dragging_ = false;
    return true;
}

void SpecialViewScrollbar::Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme) const {
    if (ctx == nullptr || !Visible()) {
        return;
    }
    const D2D1_RECT_F track = TrackRect();
    if (hovered_ || dragging_) {
        const D2D1_RECT_F trackBg = D2D1::RectF(track.right - 10.0f, track.top, track.right, track.bottom);
        UiFillRoundedRect(ctx, trackBg, renderer.SolidBrush(theme.hoverOverlay), 5.0f);
    }
    const D2D1_RECT_F thumb = ThumbRect();
    const float radius = RectWidth(thumb) * 0.5f;
    D2D1_COLOR_F thumbColor = (hovered_ || dragging_) ? theme.textSecondary : theme.textTertiary;
    if (!UiSystemHighContrast()) {
        thumbColor.a = dragging_ ? 0.85f : (hovered_ ? 0.65f : 0.45f);
    }
    UiFillRoundedRect(ctx, thumb, renderer.SolidBrush(thumbColor), radius);
}

// ===========================================================================
// 1. HomeView (Windows 11 Explorer Home)
// ===========================================================================

HomeView::HomeView() {
    PopulateDefaults();
}

void HomeView::SetCallbacks(HomeViewCallbacks callbacks) {
    callbacks_ = std::move(callbacks);
}

void HomeView::SetQuickAccessItems(std::vector<HomeQuickAccessItem> items) {
    quickAccess_ = std::move(items);
    if (selectedKind_ == HitKind::QuickAccessCard &&
        (selectedIndex_ < 0 || static_cast<size_t>(selectedIndex_) >= quickAccess_.size())) {
        selectedKind_ = HitKind::None;
        selectedIndex_ = -1;
    }
    layoutDirty_ = true;
    NotifyRepaint();
}

void HomeView::SetFavoriteItems(std::vector<HomeListItem> items) {
    favorites_ = std::move(items);
    if (selectedKind_ == HitKind::FavoriteRow &&
        (selectedIndex_ < 0 || static_cast<size_t>(selectedIndex_) >= favorites_.size())) {
        selectedKind_ = HitKind::None;
        selectedIndex_ = -1;
    }
    layoutDirty_ = true;
    NotifyRepaint();
}

void HomeView::SetRecentItems(std::vector<HomeListItem> items) {
    recent_ = std::move(items);
    if (selectedKind_ == HitKind::RecentRow &&
        (selectedIndex_ < 0 || static_cast<size_t>(selectedIndex_) >= recent_.size())) {
        selectedKind_ = HitKind::None;
        selectedIndex_ = -1;
    }
    layoutDirty_ = true;
    NotifyRepaint();
}

void HomeView::PopulateDefaults(const std::vector<std::wstring>& pinnedFolders,
                                const std::vector<std::wstring>& recentFolders,
                                const std::vector<HomeListItem>& favoriteItems) {
    lastPinnedFolders_ = pinnedFolders;
    lastRecentFolders_ = recentFolders;
    lastFavoriteItems_ = favoriteItems;

    // 1. Quick Access: Desktop, Downloads, Documents, Pictures, Music, Videos + user pinned.
    std::vector<HomeQuickAccessItem> qa = QueryStandardKnownFolders();
    std::unordered_set<std::wstring> seenQa;
    for (const auto& item : qa) {
        seenQa.insert(NormalizePathKey(item.path));
    }
    for (const auto& extraPath : pinnedFolders) {
        if (extraPath.empty()) {
            continue;
        }
        const std::wstring key = NormalizePathKey(extraPath);
        if (seenQa.contains(key)) {
            continue;
        }
        seenQa.insert(key);
        HomeQuickAccessItem card;
        card.path = StripExtendedLengthPrefix(extraPath);
        card.name = LeafNameFromPath(card.path);
        if (card.name.empty()) {
            card.name = card.path;
        }
        card.parentCaption = CompactParentCaption(card.path);
        card.iconGlyph = SemanticGlyphForFolderName(card.name);
        card.pinned = true;
        qa.push_back(std::move(card));
    }
    quickAccess_ = std::move(qa);

    // 2. Favorites.
    favorites_ = favoriteItems;

    // 3. Recent: merge caller-provided recentFolders + Windows Recent shortcuts.
    std::vector<HomeListItem> recents;
    std::unordered_set<std::wstring> seenRecent;
    for (const auto& folderPath : recentFolders) {
        if (folderPath.empty()) {
            continue;
        }
        const std::wstring key = NormalizePathKey(folderPath);
        if (seenRecent.contains(key)) {
            continue;
        }
        HomeListItem entry;
        if (!TryPopulateListItemFromPath(folderPath, entry)) {
            entry.fullPath = StripExtendedLengthPrefix(folderPath);
            entry.name = LeafNameFromPath(entry.fullPath);
            entry.parentPath = ParentDirFromPath(entry.fullPath);
            entry.isDirectory = true;
        }
        seenRecent.insert(key);
        recents.push_back(std::move(entry));
        if (recents.size() >= 24) {
            break;
        }
    }
    if (recents.size() < 24) {
        std::vector<HomeListItem> winRecent = LoadWindowsRecentItems(24 - recents.size());
        for (auto& entry : winRecent) {
            const std::wstring key = NormalizePathKey(entry.fullPath);
            if (!seenRecent.contains(key)) {
                seenRecent.insert(key);
                recents.push_back(std::move(entry));
            }
        }
    }
    recent_ = std::move(recents);

    layoutDirty_ = true;
    NotifyRepaint();
}

void HomeView::Refresh() {
    PopulateDefaults(lastPinnedFolders_, lastRecentFolders_, lastFavoriteItems_);
}

void HomeView::SetBounds(const D2D1_RECT_F& bounds) {
    if (bounds_.left == bounds.left && bounds_.top == bounds.top &&
        bounds_.right == bounds.right && bounds_.bottom == bounds.bottom) {
        return;
    }
    bounds_ = bounds;
    layoutDirty_ = true;
}

void HomeView::RebuildLayout() {
    layoutEntries_.clear();
    const float padX = 24.0f;
    const float padY = 20.0f;
    const float sectionGap = 20.0f;
    const float headerH = 32.0f;
    const float sbReserve = SpecialViewScrollbar::kTrackHitWidth + 4.0f;

    const float leftX = bounds_.left + padX;
    const float rightX = (std::max)(leftX + 180.0f, bounds_.right - padX - sbReserve);
    const float availW = rightX - leftX;

    float y = padY;

    // Section 1: Quick access
    headerQuickAccessRect_ = D2D1::RectF(leftX, y, rightX, y + headerH);
    y += headerH;
    if (quickAccessExpanded_) {
        y += 10.0f;
        const float cardGap = 12.0f;
        const float minCardW = 216.0f;
        const float cardH = 60.0f;
        int cols = static_cast<int>(std::floor((availW + cardGap) / (minCardW + cardGap)));
        cols = std::clamp(cols, 1, 4);
        quickAccessCols_ = cols;
        const float cardW = (availW - cardGap * static_cast<float>(cols - 1)) / static_cast<float>(cols);

        for (size_t idx = 0; idx < quickAccess_.size(); ++idx) {
            const int row = static_cast<int>(idx) / cols;
            const int col = static_cast<int>(idx) % cols;
            const float cx = leftX + static_cast<float>(col) * (cardW + cardGap);
            const float cy = y + static_cast<float>(row) * (cardH + cardGap);
            const D2D1_RECT_F cardRect = D2D1::RectF(cx, cy, cx + cardW, cy + cardH);
            const D2D1_RECT_F pinRect = D2D1::RectF(cardRect.right - 30.0f, cardRect.top + 16.0f,
                                                    cardRect.right - 6.0f, cardRect.bottom - 16.0f);
            layoutEntries_.push_back({HitKind::QuickAccessCard, static_cast<int>(idx), cardRect, pinRect});
        }
        if (!quickAccess_.empty()) {
            const int rows = (static_cast<int>(quickAccess_.size()) + cols - 1) / cols;
            y += static_cast<float>(rows) * cardH + static_cast<float>(rows - 1) * cardGap;
        }
    }

    y += sectionGap;

    // Section 2: Favorites
    headerFavoritesRect_ = D2D1::RectF(leftX, y, rightX, y + headerH);
    y += headerH;
    favoritesEmptyRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    if (favoritesExpanded_) {
        y += 8.0f;
        const float rowH = UiMetrics::kExplorerRowHeight;
        const float rowGap = 2.0f;
        if (favorites_.empty()) {
            favoritesEmptyRect_ = D2D1::RectF(leftX, y, rightX, y + 36.0f);
            y += 36.0f;
        } else {
            for (size_t idx = 0; idx < favorites_.size(); ++idx) {
                const D2D1_RECT_F rowRect = D2D1::RectF(leftX, y, rightX, y + rowH);
                layoutEntries_.push_back({HitKind::FavoriteRow, static_cast<int>(idx), rowRect, {}});
                y += rowH + rowGap;
            }
        }
    }

    y += sectionGap;

    // Section 3: Recent
    headerRecentRect_ = D2D1::RectF(leftX, y, rightX, y + headerH);
    y += headerH;
    recentColumnHeaderRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    recentEmptyRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    if (recentExpanded_) {
        y += 6.0f;
        const float rowH = UiMetrics::kExplorerRowHeight;
        const float rowGap = 2.0f;
        if (recent_.empty()) {
            recentEmptyRect_ = D2D1::RectF(leftX, y, rightX, y + 36.0f);
            y += 36.0f;
        } else {
            recentColumnHeaderRect_ = D2D1::RectF(leftX, y, rightX, y + 26.0f);
            y += 28.0f;
            for (size_t idx = 0; idx < recent_.size(); ++idx) {
                const D2D1_RECT_F rowRect = D2D1::RectF(leftX, y, rightX, y + rowH);
                layoutEntries_.push_back({HitKind::RecentRow, static_cast<int>(idx), rowRect, {}});
                y += rowH + rowGap;
            }
        }
    }

    contentHeight_ = y + padY;
    scrollbar_.SetMetrics(bounds_, contentHeight_);
    layoutDirty_ = false;
}

void HomeView::Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& rawTheme, IconCache* iconCache) {
    if (ctx == nullptr || RectWidth(bounds_) <= 0.0f || RectHeight(bounds_) <= 0.0f) {
        return;
    }
    if (layoutDirty_) {
        RebuildLayout();
    }

    const UiTheme theme = ResolveEffectiveTheme(rawTheme);
    const float scrollOffset = scrollbar_.Offset();
    const float originY = bounds_.top - scrollOffset;

    ctx->PushAxisAlignedClip(bounds_, D2D1_ANTIALIAS_MODE_ALIASED);

    IDWriteTextFormat* bodyFmt = renderer.GetTextFormat(TextStyle::Body);
    IDWriteTextFormat* bodySemiFmt = renderer.GetTextFormat(TextStyle::BodySemibold);
    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon12Fmt = renderer.GetTextFormat(TextStyle::Icon12);
    IDWriteTextFormat* icon16Fmt = renderer.GetTextFormat(TextStyle::Icon16);
    IDWriteTextFormat* icon24Fmt = renderer.GetTextFormat(TextStyle::Icon24);

    // Draw collapsible section headers.
    {
        const D2D1_RECT_F qaHdr = OffsetRectY(headerQuickAccessRect_, originY);
        if (RectIntersectsY(qaHdr, bounds_.top, bounds_.bottom)) {
            DrawCollapsibleSectionHeader(
                ctx, renderer, theme, qaHdr, L"Quick access", quickAccessExpanded_,
                hovered_.kind == HitKind::HeaderQuickAccess,
                pressed_.kind == HitKind::HeaderQuickAccess);
        }

        const D2D1_RECT_F favHdr = OffsetRectY(headerFavoritesRect_, originY);
        if (RectIntersectsY(favHdr, bounds_.top, bounds_.bottom)) {
            DrawCollapsibleSectionHeader(
                ctx, renderer, theme, favHdr, L"Favorites", favoritesExpanded_,
                hovered_.kind == HitKind::HeaderFavorites,
                pressed_.kind == HitKind::HeaderFavorites);
        }

        const D2D1_RECT_F recHdr = OffsetRectY(headerRecentRect_, originY);
        if (RectIntersectsY(recHdr, bounds_.top, bounds_.bottom)) {
            DrawCollapsibleSectionHeader(
                ctx, renderer, theme, recHdr, L"Recent", recentExpanded_,
                hovered_.kind == HitKind::HeaderRecent,
                pressed_.kind == HitKind::HeaderRecent);
        }
    }

    // Empty hints and Recent column headers.
    if (favoritesExpanded_ && favorites_.empty()) {
        const D2D1_RECT_F emptyR = OffsetRectY(favoritesEmptyRect_, originY);
        if (RectIntersectsY(emptyR, bounds_.top, bounds_.bottom)) {
            const D2D1_RECT_F starR = D2D1::RectF(emptyR.left + 8.0f, emptyR.top, emptyR.left + 28.0f, emptyR.bottom);
            DrawClippedLiteral(ctx, icon16Fmt, kGlyphStar, starR, renderer.SolidBrush(theme.textTertiary));
            const D2D1_RECT_F txtR = D2D1::RectF(emptyR.left + 34.0f, emptyR.top, emptyR.right - 8.0f, emptyR.bottom);
            DrawClippedLiteral(ctx, captionFmt, L"Pin files or folders to Favorites for quick access.",
                               txtR, renderer.SolidBrush(theme.textSecondary));
        }
    }

    if (recentExpanded_ && recent_.empty()) {
        const D2D1_RECT_F emptyR = OffsetRectY(recentEmptyRect_, originY);
        if (RectIntersectsY(emptyR, bounds_.top, bounds_.bottom)) {
            const D2D1_RECT_F txtR = D2D1::RectF(emptyR.left + 8.0f, emptyR.top, emptyR.right - 8.0f, emptyR.bottom);
            DrawClippedLiteral(ctx, captionFmt, L"No recent files or folders yet.",
                               txtR, renderer.SolidBrush(theme.textSecondary));
        }
    } else if (recentExpanded_ && !recent_.empty()) {
        const D2D1_RECT_F colHdr = OffsetRectY(recentColumnHeaderRect_, originY);
        if (RectIntersectsY(colHdr, bounds_.top, bounds_.bottom)) {
            const float w = RectWidth(colHdr);
            const float dateW = (std::min)(148.0f, w * 0.24f);
            const float locW = (std::min)(240.0f, w * 0.32f);
            const float nameRight = colHdr.right - dateW - locW - 16.0f;
            const D2D1_RECT_F nameH = D2D1::RectF(colHdr.left + 36.0f, colHdr.top, nameRight, colHdr.bottom);
            const D2D1_RECT_F locH = D2D1::RectF(nameRight + 8.0f, colHdr.top, colHdr.right - dateW - 12.0f, colHdr.bottom);
            const D2D1_RECT_F dateH = D2D1::RectF(colHdr.right - dateW - 8.0f, colHdr.top, colHdr.right - 10.0f, colHdr.bottom);
            DrawClippedLiteral(ctx, captionFmt, L"Name", nameH, renderer.SolidBrush(theme.textTertiary));
            DrawClippedLiteral(ctx, captionFmt, L"Location", locH, renderer.SolidBrush(theme.textTertiary));
            if (captionFmt != nullptr) {
                ScopedTextAlignment rightAlign(captionFmt, DWRITE_TEXT_ALIGNMENT_TRAILING);
                DrawClippedLiteral(ctx, captionFmt, L"Date modified", dateH, renderer.SolidBrush(theme.textTertiary));
            }
        }
    }

    // Draw cards & rows.
    for (const auto& entry : layoutEntries_) {
        const D2D1_RECT_F r = OffsetRectY(entry.rect, originY);
        if (!RectIntersectsY(r, bounds_.top, bounds_.bottom)) {
            continue;
        }

        const bool isSelected = (selectedKind_ == entry.kind && selectedIndex_ == entry.index);
        const bool isHovered = (hovered_.kind == entry.kind && hovered_.index == entry.index) ||
                               (entry.kind == HitKind::QuickAccessCard &&
                                hovered_.kind == HitKind::QuickAccessPin && hovered_.index == entry.index);
        const bool isPressed = (pressed_.kind == entry.kind && pressed_.index == entry.index);

        if (entry.kind == HitKind::QuickAccessCard) {
            if (entry.index < 0 || static_cast<size_t>(entry.index) >= quickAccess_.size()) {
                continue;
            }
            const HomeQuickAccessItem& card = quickAccess_[static_cast<size_t>(entry.index)];

            const D2D1_COLOR_F fill = isSelected
                ? theme.selectionFill
                : (isPressed ? theme.controlPress : (isHovered ? theme.controlHover : theme.cardFill));
            const D2D1_COLOR_F stroke = isSelected ? theme.selectionStroke : theme.cardStroke;
            UiFillRoundedRect(ctx, r, renderer.SolidBrush(fill), UiMetrics::kRadiusSurface);
            UiDrawRoundedRect(ctx, r, renderer.SolidBrush(stroke), UiMetrics::kRadiusSurface, 1.0f);

            // 32x32 folder icon via IconCache (fallback to semantic Fluent glyph).
            const float iconTop = r.top + (RectHeight(r) - 32.0f) * 0.5f;
            const D2D1_RECT_F iconRect = D2D1::RectF(r.left + 12.0f, iconTop, r.left + 44.0f, iconTop + 32.0f);
            bool drewBitmap = false;
            if (iconCache != nullptr) {
                ComPtr<ID2D1Bitmap1> folderBmp;
                const std::wstring key = FolderKey();
                if (iconCache->Get(ctx, key, &folderBmp) && folderBmp) {
                    ctx->DrawBitmap(folderBmp.Get(), iconRect, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    drewBitmap = true;
                } else {
                    iconCache->Prefetch(key);
                }
            }
            if (!drewBitmap) {
                const wchar_t* glyph = card.iconGlyph.empty() ? kGlyphFolder : card.iconGlyph.c_str();
                DrawClippedLiteral(ctx, icon24Fmt, glyph, iconRect, renderer.SolidBrush(theme.folderGlyph));
            }

            // Text stack: Folder Name (BodySemibold) + muted parent caption (Caption).
            const float textLeft = r.left + 54.0f;
            const float textRight = r.right - 34.0f;
            const D2D1_RECT_F nameRect = D2D1::RectF(textLeft, r.top + 10.0f, textRight, r.top + 32.0f);
            const D2D1_RECT_F capRect = D2D1::RectF(textLeft, r.top + 31.0f, textRight, r.bottom - 9.0f);
            const D2D1_COLOR_F primaryText = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.text;
            const D2D1_COLOR_F secondaryText = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.textSecondary;
            DrawClippedText(ctx, bodySemiFmt, card.name, nameRect, renderer.SolidBrush(primaryText));
            DrawClippedText(ctx, captionFmt, card.parentCaption, capRect, renderer.SolidBrush(secondaryText));

            // Right-side subtle pin glyph (U+E718).
            const D2D1_RECT_F pinR = OffsetRectY(entry.pinRect, originY);
            const bool pinHovered = (hovered_.kind == HitKind::QuickAccessPin && hovered_.index == entry.index);
            if (pinHovered) {
                UiFillRoundedRect(ctx, pinR, renderer.SolidBrush(theme.hoverOverlay), UiMetrics::kRadiusControl);
            }
            if (card.pinned || isHovered || isSelected) {
                const D2D1_COLOR_F pinColor = pinHovered ? theme.accent : theme.textTertiary;
                DrawClippedLiteral(ctx, icon12Fmt, kGlyphPin, pinR, renderer.SolidBrush(pinColor));
            }
            continue;
        }

        // Favorites or Recent Details-style row (34 DIP).
        const HomeListItem* rowItem = nullptr;
        if (entry.kind == HitKind::FavoriteRow &&
            entry.index >= 0 && static_cast<size_t>(entry.index) < favorites_.size()) {
            rowItem = &favorites_[static_cast<size_t>(entry.index)];
        } else if (entry.kind == HitKind::RecentRow &&
                   entry.index >= 0 && static_cast<size_t>(entry.index) < recent_.size()) {
            rowItem = &recent_[static_cast<size_t>(entry.index)];
        }
        if (rowItem == nullptr) {
            continue;
        }

        if (isSelected) {
            UiFillRoundedRect(ctx, r, renderer.SolidBrush(theme.selectionFill), UiMetrics::kRadiusControl);
            UiDrawRoundedRect(ctx, r, renderer.SolidBrush(theme.selectionStroke), UiMetrics::kRadiusControl, 1.0f);
        } else if (isPressed) {
            UiFillRoundedRect(ctx, r, renderer.SolidBrush(theme.controlPress), UiMetrics::kRadiusControl);
        } else if (isHovered) {
            UiFillRoundedRect(ctx, r, renderer.SolidBrush(theme.hoverOverlay), UiMetrics::kRadiusControl);
        }

        // 16x16 shell icon via IconCache.
        const float iconY = r.top + (RectHeight(r) - 16.0f) * 0.5f;
        const D2D1_RECT_F iconR = D2D1::RectF(r.left + 10.0f, iconY, r.left + 26.0f, iconY + 16.0f);
        bool drewIcon = false;
        if (iconCache != nullptr) {
            const std::wstring key = rowItem->isDirectory
                ? std::wstring(FolderKey())
                : IconKeyForExtension(rowItem->extension);
            ComPtr<ID2D1Bitmap1> bmp;
            if (iconCache->Get(ctx, key, &bmp) && bmp) {
                ctx->DrawBitmap(bmp.Get(), iconR, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                drewIcon = true;
            } else {
                iconCache->Prefetch(key);
            }
        }
        if (!drewIcon) {
            const wchar_t* glyph = rowItem->isDirectory ? kGlyphFolder : kGlyphFile;
            const D2D1_COLOR_F glyphCol = rowItem->isDirectory ? theme.folderGlyph : theme.fileGlyph;
            DrawClippedLiteral(ctx, icon16Fmt, glyph, iconR, renderer.SolidBrush(glyphCol));
        }

        const float w = RectWidth(r);
        const float dateW = (std::min)(148.0f, w * 0.24f);
        const float locW = (std::min)(240.0f, w * 0.32f);
        const float rightPad = (entry.kind == HitKind::FavoriteRow) ? 28.0f : 10.0f;
        const float nameRight = r.right - dateW - locW - 16.0f;

        const D2D1_COLOR_F primaryText = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.text;
        const D2D1_COLOR_F mutedText = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.textSecondary;

        const D2D1_RECT_F nameR = D2D1::RectF(r.left + 36.0f, r.top, nameRight, r.bottom);
        const D2D1_RECT_F locR = D2D1::RectF(nameRight + 8.0f, r.top, r.right - dateW - rightPad - 4.0f, r.bottom);
        const D2D1_RECT_F dateR = D2D1::RectF(r.right - dateW - rightPad, r.top, r.right - rightPad, r.bottom);

        DrawClippedText(ctx, bodyFmt, rowItem->name, nameR, renderer.SolidBrush(primaryText));
        DrawClippedText(ctx, captionFmt, rowItem->parentPath, locR, renderer.SolidBrush(mutedText));

        const std::wstring dateStr = FormatModifiedDateTime(rowItem->modifiedTime);
        if (!dateStr.empty() && captionFmt != nullptr) {
            ScopedTextAlignment rightAlign(captionFmt, DWRITE_TEXT_ALIGNMENT_TRAILING);
            DrawClippedText(ctx, captionFmt, dateStr, dateR, renderer.SolidBrush(mutedText));
        }

        if (entry.kind == HitKind::FavoriteRow) {
            const D2D1_RECT_F starR = D2D1::RectF(r.right - 24.0f, r.top, r.right - 6.0f, r.bottom);
            DrawClippedLiteral(ctx, icon12Fmt, kGlyphStarSolid, starR, renderer.SolidBrush(theme.accent));
        }
    }

    scrollbar_.Render(ctx, renderer, theme);
    ctx->PopAxisAlignedClip();
}

HomeView::HitResult HomeView::HitTest(float xDip, float yDip) const noexcept {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return {};
    }
    const float contentY = yDip - bounds_.top + scrollbar_.Offset();
    if (RectContainsPoint(headerQuickAccessRect_, xDip, contentY)) {
        return {HitKind::HeaderQuickAccess, -1};
    }
    if (RectContainsPoint(headerFavoritesRect_, xDip, contentY)) {
        return {HitKind::HeaderFavorites, -1};
    }
    if (RectContainsPoint(headerRecentRect_, xDip, contentY)) {
        return {HitKind::HeaderRecent, -1};
    }
    for (const auto& entry : layoutEntries_) {
        if (entry.kind == HitKind::QuickAccessCard && RectContainsPoint(entry.pinRect, xDip, contentY)) {
            return {HitKind::QuickAccessPin, entry.index};
        }
        if (RectContainsPoint(entry.rect, xDip, contentY)) {
            return {entry.kind, entry.index};
        }
    }
    return {};
}

bool HomeView::OnMouseMove(float xDip, float yDip) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (scrollbar_.IsDragging()) {
        if (scrollbar_.OnMouseMove(xDip, yDip)) {
            NotifyRepaint();
        }
        return true;
    }
    bool dirty = scrollbar_.OnMouseMove(xDip, yDip);
    const HitResult next = scrollbar_.HitTestTrack(xDip, yDip) ? HitResult{} : HitTest(xDip, yDip);
    if (next.kind != hovered_.kind || next.index != hovered_.index) {
        hovered_ = next;
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty || RectContainsPoint(bounds_, xDip, yDip);
}

bool HomeView::OnMouseLeave() {
    bool dirty = scrollbar_.OnMouseLeave();
    if (hovered_.kind != HitKind::None) {
        hovered_ = {};
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty;
}

bool HomeView::OnLButtonDown(float xDip, float yDip, bool /*ctrlDown*/, bool /*shiftDown*/) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (scrollbar_.OnLButtonDown(xDip, yDip)) {
        NotifyRepaint();
        return true;
    }
    const HitResult hit = HitTest(xDip, yDip);
    pressed_ = hit;
    switch (hit.kind) {
        case HitKind::HeaderQuickAccess:
            quickAccessExpanded_ = !quickAccessExpanded_;
            layoutDirty_ = true;
            NotifyRepaint();
            return true;
        case HitKind::HeaderFavorites:
            favoritesExpanded_ = !favoritesExpanded_;
            layoutDirty_ = true;
            NotifyRepaint();
            return true;
        case HitKind::HeaderRecent:
            recentExpanded_ = !recentExpanded_;
            layoutDirty_ = true;
            NotifyRepaint();
            return true;
        case HitKind::QuickAccessPin:
            if (hit.index >= 0 && static_cast<size_t>(hit.index) < quickAccess_.size()) {
                auto& item = quickAccess_[static_cast<size_t>(hit.index)];
                item.pinned = !item.pinned;
                if (callbacks_.onTogglePin) {
                    callbacks_.onTogglePin(item.path, item.pinned);
                }
                NotifyRepaint();
            }
            return true;
        case HitKind::QuickAccessCard:
        case HitKind::FavoriteRow:
        case HitKind::RecentRow:
            SelectItem(hit.kind, hit.index, false);
            return true;
        case HitKind::None:
            ClearSelection();
            return true;
    }
    return false;
}

bool HomeView::OnLButtonUp(float /*xDip*/, float /*yDip*/) {
    bool dirty = scrollbar_.OnLButtonUp();
    if (pressed_.kind != HitKind::None) {
        pressed_ = {};
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty;
}

bool HomeView::OnLButtonDblClk(float xDip, float yDip) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip) || scrollbar_.HitTestTrack(xDip, yDip)) {
        return false;
    }
    const HitResult hit = HitTest(xDip, yDip);
    if (hit.kind == HitKind::QuickAccessCard || hit.kind == HitKind::FavoriteRow || hit.kind == HitKind::RecentRow) {
        SelectItem(hit.kind, hit.index, false);
        ActivateItem(hit.kind, hit.index);
        return true;
    }
    return false;
}

bool HomeView::OnRButtonUp(float xDip, float yDip, POINT screenPt) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    const HitResult hit = HitTest(xDip, yDip);
    HitKind targetKind = hit.kind;
    if (targetKind == HitKind::QuickAccessPin) {
        targetKind = HitKind::QuickAccessCard;
    }
    if (targetKind == HitKind::QuickAccessCard || targetKind == HitKind::FavoriteRow || targetKind == HitKind::RecentRow) {
        SelectItem(targetKind, hit.index, false);
        const std::wstring path = PathForHit(targetKind, hit.index);
        if (!path.empty() && callbacks_.onContextMenu) {
            callbacks_.onContextMenu(path, screenPt);
        }
        return true;
    }
    return false;
}

bool HomeView::OnMouseWheel(float xDip, float yDip, int wheelDelta) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (scrollbar_.ScrollByWheel(wheelDelta)) {
        NotifyRepaint();
        return true;
    }
    return false;
}

bool HomeView::OnKeyDown(UINT vk) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (layoutEntries_.empty()) {
        return false;
    }

    int curPos = -1;
    for (size_t idx = 0; idx < layoutEntries_.size(); ++idx) {
        if (layoutEntries_[idx].kind == selectedKind_ && layoutEntries_[idx].index == selectedIndex_) {
            curPos = static_cast<int>(idx);
            break;
        }
    }

    if (vk == VK_RETURN) {
        if (curPos >= 0) {
            ActivateItem(selectedKind_, selectedIndex_);
            return true;
        }
        return false;
    }

    int nextPos = curPos;
    const int count = static_cast<int>(layoutEntries_.size());
    switch (vk) {
        case VK_HOME:
            nextPos = 0;
            break;
        case VK_END:
            nextPos = count - 1;
            break;
        case VK_LEFT:
            nextPos = (curPos <= 0) ? 0 : (curPos - 1);
            break;
        case VK_RIGHT:
            nextPos = (curPos < 0) ? 0 : (std::min)(count - 1, curPos + 1);
            break;
        case VK_UP:
            if (curPos < 0) {
                nextPos = 0;
            } else if (layoutEntries_[static_cast<size_t>(curPos)].kind == HitKind::QuickAccessCard) {
                nextPos = (std::max)(0, curPos - quickAccessCols_);
            } else {
                nextPos = (std::max)(0, curPos - 1);
            }
            break;
        case VK_DOWN:
            if (curPos < 0) {
                nextPos = 0;
            } else if (layoutEntries_[static_cast<size_t>(curPos)].kind == HitKind::QuickAccessCard) {
                const int candidate = curPos + quickAccessCols_;
                if (candidate < count &&
                    layoutEntries_[static_cast<size_t>(candidate)].kind == HitKind::QuickAccessCard) {
                    nextPos = candidate;
                } else {
                    nextPos = (std::min)(count - 1, static_cast<int>(quickAccess_.size()));
                }
            } else {
                nextPos = (std::min)(count - 1, curPos + 1);
            }
            break;
        case VK_PRIOR:
            if (scrollbar_.ScrollBy(-RectHeight(bounds_) * 0.85f)) {
                NotifyRepaint();
            }
            return true;
        case VK_NEXT:
            if (scrollbar_.ScrollBy(RectHeight(bounds_) * 0.85f)) {
                NotifyRepaint();
            }
            return true;
        default:
            return false;
    }

    if (nextPos >= 0 && nextPos < count) {
        const auto& target = layoutEntries_[static_cast<size_t>(nextPos)];
        SelectItem(target.kind, target.index, true);
        return true;
    }
    return false;
}

void HomeView::SelectItem(HitKind kind, int index, bool ensureVisible) {
    const bool changed = (selectedKind_ != kind || selectedIndex_ != index);
    selectedKind_ = kind;
    selectedIndex_ = index;
    if (ensureVisible) {
        for (const auto& entry : layoutEntries_) {
            if (entry.kind == kind && entry.index == index) {
                scrollbar_.EnsureVisible(entry.rect.top, entry.rect.bottom);
                break;
            }
        }
    }
    if (changed && callbacks_.onSelectionChanged) {
        callbacks_.onSelectionChanged(SelectedItem());
    }
    NotifyRepaint();
}

void HomeView::ActivateItem(HitKind kind, int index) {
    if (kind == HitKind::QuickAccessCard) {
        if (index >= 0 && static_cast<size_t>(index) < quickAccess_.size()) {
            if (callbacks_.onOpenFolder) {
                callbacks_.onOpenFolder(quickAccess_[static_cast<size_t>(index)].path);
            }
        }
        return;
    }
    const HomeListItem* item = nullptr;
    if (kind == HitKind::FavoriteRow && index >= 0 && static_cast<size_t>(index) < favorites_.size()) {
        item = &favorites_[static_cast<size_t>(index)];
    } else if (kind == HitKind::RecentRow && index >= 0 && static_cast<size_t>(index) < recent_.size()) {
        item = &recent_[static_cast<size_t>(index)];
    }
    if (item == nullptr) {
        return;
    }
    if (item->isDirectory) {
        if (callbacks_.onOpenFolder) {
            callbacks_.onOpenFolder(item->fullPath);
        }
    } else {
        if (callbacks_.onOpenFile) {
            callbacks_.onOpenFile(item->fullPath);
        }
    }
}

std::optional<ExplorerFileItem> HomeView::BuildFileItem(HitKind kind, int index) const {
    if (kind == HitKind::QuickAccessCard && index >= 0 && static_cast<size_t>(index) < quickAccess_.size()) {
        const auto& qa = quickAccess_[static_cast<size_t>(index)];
        ExplorerFileItem out;
        out.name = qa.name;
        out.fullPath = qa.path;
        out.parentPath = ParentDirFromPath(qa.path);
        out.typeLabel = L"File folder";
        out.isDirectory = true;
        out.attributes = FILE_ATTRIBUTE_DIRECTORY;
        return out;
    }
    const HomeListItem* src = nullptr;
    if (kind == HitKind::FavoriteRow && index >= 0 && static_cast<size_t>(index) < favorites_.size()) {
        src = &favorites_[static_cast<size_t>(index)];
    } else if (kind == HitKind::RecentRow && index >= 0 && static_cast<size_t>(index) < recent_.size()) {
        src = &recent_[static_cast<size_t>(index)];
    }
    if (src == nullptr) {
        return std::nullopt;
    }
    ExplorerFileItem out;
    out.name = src->name;
    out.fullPath = src->fullPath;
    out.parentPath = src->parentPath;
    out.extension = src->extension;
    out.typeLabel = TypeLabelForItem(src->isDirectory, src->extension);
    out.sizeBytes = src->sizeBytes;
    out.modifiedTime = src->modifiedTime;
    out.attributes = src->attributes;
    out.isDirectory = src->isDirectory;
    out.isCloudPlaceholder = src->isCloudPlaceholder;
    return out;
}

std::wstring HomeView::PathForHit(HitKind kind, int index) const {
    if (kind == HitKind::QuickAccessCard && index >= 0 && static_cast<size_t>(index) < quickAccess_.size()) {
        return quickAccess_[static_cast<size_t>(index)].path;
    }
    if (kind == HitKind::FavoriteRow && index >= 0 && static_cast<size_t>(index) < favorites_.size()) {
        return favorites_[static_cast<size_t>(index)].fullPath;
    }
    if (kind == HitKind::RecentRow && index >= 0 && static_cast<size_t>(index) < recent_.size()) {
        return recent_[static_cast<size_t>(index)].fullPath;
    }
    return L"";
}

std::optional<ExplorerFileItem> HomeView::SelectedItem() const {
    return BuildFileItem(selectedKind_, selectedIndex_);
}

std::wstring HomeView::SelectedPath() const {
    return PathForHit(selectedKind_, selectedIndex_);
}

size_t HomeView::TotalItemCount() const noexcept {
    return quickAccess_.size() + favorites_.size() + recent_.size();
}

void HomeView::ClearSelection() {
    if (selectedKind_ == HitKind::None && selectedIndex_ == -1) {
        return;
    }
    selectedKind_ = HitKind::None;
    selectedIndex_ = -1;
    if (callbacks_.onSelectionChanged) {
        callbacks_.onSelectionChanged(std::nullopt);
    }
    NotifyRepaint();
}

void HomeView::NotifyRepaint() {
    if (callbacks_.onRequestRepaint) {
        callbacks_.onRequestRepaint();
    }
}

// ===========================================================================
// 2. ThisPcView (Windows 11 Explorer This PC)
// ===========================================================================

ThisPcView::ThisPcView() {
    wchar_t winDir[MAX_PATH]{};
    const UINT len = GetWindowsDirectoryW(winDir, static_cast<UINT>(std::size(winDir)));
    if (len >= 2 && winDir[1] == L':') {
        systemDriveLetter_ = static_cast<wchar_t>(std::towupper(winDir[0]));
    }
    RefreshDrives();
}

void ThisPcView::SetCallbacks(ThisPcViewCallbacks callbacks) {
    callbacks_ = std::move(callbacks);
}

void ThisPcView::RefreshDrives() {
    drives_ = QueryAllDriveMetadata();
    folders_ = QueryStandardKnownFolders();

    if (selectedKind_ == HitKind::DriveCard &&
        (selectedIndex_ < 0 || static_cast<size_t>(selectedIndex_) >= drives_.size())) {
        selectedKind_ = HitKind::None;
        selectedIndex_ = -1;
    } else if (selectedKind_ == HitKind::FolderCard &&
               (selectedIndex_ < 0 || static_cast<size_t>(selectedIndex_) >= folders_.size())) {
        selectedKind_ = HitKind::None;
        selectedIndex_ = -1;
    }

    layoutDirty_ = true;
    NotifyRepaint();
}

void ThisPcView::SetDrives(std::vector<DriveMetadata> drives) {
    drives_ = std::move(drives);
    layoutDirty_ = true;
    NotifyRepaint();
}

void ThisPcView::SetFolders(std::vector<HomeQuickAccessItem> folders) {
    folders_ = std::move(folders);
    layoutDirty_ = true;
    NotifyRepaint();
}

void ThisPcView::SetBounds(const D2D1_RECT_F& bounds) {
    if (bounds_.left == bounds.left && bounds_.top == bounds.top &&
        bounds_.right == bounds.right && bounds_.bottom == bounds.bottom) {
        return;
    }
    bounds_ = bounds;
    layoutDirty_ = true;
}

bool ThisPcView::IsSystemDrive(const DriveMetadata& drive) const noexcept {
    return drive.rootPath.size() >= 2 &&
           static_cast<wchar_t>(std::towupper(drive.rootPath[0])) == systemDriveLetter_;
}

void ThisPcView::RebuildLayout() {
    driveLayouts_.clear();
    folderLayouts_.clear();

    const float padX = 24.0f;
    const float padY = 20.0f;
    const float sectionGap = 24.0f;
    const float headerH = 32.0f;
    const float sbReserve = SpecialViewScrollbar::kTrackHitWidth + 4.0f;

    const float leftX = bounds_.left + padX;
    const float rightX = (std::max)(leftX + 200.0f, bounds_.right - padX - sbReserve);
    const float availW = rightX - leftX;

    float y = padY;

    // Section 1: Devices and drives (N)
    headerDrivesRect_ = D2D1::RectF(leftX, y, rightX, y + headerH);
    y += headerH;
    if (drivesExpanded_) {
        y += 12.0f;
        const float cardGap = 12.0f;
        const float targetCardW = 276.0f;
        const float cardH = 82.0f;
        const float cardW = (availW < targetCardW) ? availW : targetCardW;
        int cols = static_cast<int>(std::floor((availW + cardGap) / (cardW + cardGap)));
        cols = (std::max)(1, cols);
        driveCols_ = cols;

        for (size_t idx = 0; idx < drives_.size(); ++idx) {
            const int row = static_cast<int>(idx) / cols;
            const int col = static_cast<int>(idx) % cols;
            const float cx = leftX + static_cast<float>(col) * (cardW + cardGap);
            const float cy = y + static_cast<float>(row) * (cardH + cardGap);
            const D2D1_RECT_F cardRect = D2D1::RectF(cx, cy, cx + cardW, cy + cardH);
            const D2D1_RECT_F diskMapRect = D2D1::RectF(cardRect.right - 74.0f, cardRect.bottom - 26.0f,
                                                        cardRect.right - 10.0f, cardRect.bottom - 6.0f);
            driveLayouts_.push_back({static_cast<int>(idx), cardRect, diskMapRect});
        }
        if (!drives_.empty()) {
            const int rows = (static_cast<int>(drives_.size()) + cols - 1) / cols;
            y += static_cast<float>(rows) * cardH + static_cast<float>(rows - 1) * cardGap;
        }
    }

    y += sectionGap;

    // Section 2: Folders
    headerFoldersRect_ = D2D1::RectF(leftX, y, rightX, y + headerH);
    y += headerH;
    if (foldersExpanded_) {
        y += 12.0f;
        const float cardGap = 12.0f;
        const float minCardW = 216.0f;
        const float cardH = 56.0f;
        int cols = static_cast<int>(std::floor((availW + cardGap) / (minCardW + cardGap)));
        cols = std::clamp(cols, 1, 4);
        folderCols_ = cols;
        const float cardW = (availW - cardGap * static_cast<float>(cols - 1)) / static_cast<float>(cols);

        for (size_t idx = 0; idx < folders_.size(); ++idx) {
            const int row = static_cast<int>(idx) / cols;
            const int col = static_cast<int>(idx) % cols;
            const float cx = leftX + static_cast<float>(col) * (cardW + cardGap);
            const float cy = y + static_cast<float>(row) * (cardH + cardGap);
            folderLayouts_.push_back({static_cast<int>(idx), D2D1::RectF(cx, cy, cx + cardW, cy + cardH)});
        }
        if (!folders_.empty()) {
            const int rows = (static_cast<int>(folders_.size()) + cols - 1) / cols;
            y += static_cast<float>(rows) * cardH + static_cast<float>(rows - 1) * cardGap;
        }
    }

    contentHeight_ = y + padY;
    scrollbar_.SetMetrics(bounds_, contentHeight_);
    layoutDirty_ = false;
}

void ThisPcView::Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& rawTheme, IconCache* iconCache) {
    if (ctx == nullptr || RectWidth(bounds_) <= 0.0f || RectHeight(bounds_) <= 0.0f) {
        return;
    }
    if (layoutDirty_) {
        RebuildLayout();
    }

    const UiTheme theme = ResolveEffectiveTheme(rawTheme);
    const float originY = bounds_.top - scrollbar_.Offset();

    ctx->PushAxisAlignedClip(bounds_, D2D1_ANTIALIAS_MODE_ALIASED);

    IDWriteTextFormat* bodySemiFmt = renderer.GetTextFormat(TextStyle::BodySemibold);
    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon10Fmt = renderer.GetTextFormat(TextStyle::Icon10);
    IDWriteTextFormat* icon24Fmt = renderer.GetTextFormat(TextStyle::Icon24);
    IDWriteTextFormat* icon40Fmt = renderer.GetTextFormat(TextStyle::Icon40);

    // Section 1 header: Devices and drives (N)
    const D2D1_RECT_F drivesHdr = OffsetRectY(headerDrivesRect_, originY);
    if (RectIntersectsY(drivesHdr, bounds_.top, bounds_.bottom)) {
        const std::wstring headerTitle = L"Devices and drives (" + std::to_wstring(drives_.size()) + L")";
        DrawCollapsibleSectionHeader(
            ctx, renderer, theme, drivesHdr, headerTitle, drivesExpanded_,
            hovered_.kind == HitKind::HeaderDrives,
            pressed_.kind == HitKind::HeaderDrives);
    }

    // Drive Cards (276 x 82 DIP, 8 DIP radius)
    for (const auto& layout : driveLayouts_) {
        if (layout.driveIndex < 0 || static_cast<size_t>(layout.driveIndex) >= drives_.size()) {
            continue;
        }
        const D2D1_RECT_F r = OffsetRectY(layout.cardRect, originY);
        if (!RectIntersectsY(r, bounds_.top, bounds_.bottom)) {
            continue;
        }
        const DriveMetadata& drive = drives_[static_cast<size_t>(layout.driveIndex)];
        const bool isSelected = (selectedKind_ == HitKind::DriveCard && selectedIndex_ == layout.driveIndex);
        const bool isCardHovered = (hovered_.kind == HitKind::DriveCard && hovered_.index == layout.driveIndex) ||
                                   (hovered_.kind == HitKind::DriveDiskMapButton && hovered_.index == layout.driveIndex);
        const bool isCardPressed = (pressed_.kind == HitKind::DriveCard && pressed_.index == layout.driveIndex);

        const D2D1_COLOR_F fill = isSelected
            ? theme.selectionFill
            : (isCardPressed ? theme.controlPress : (isCardHovered ? theme.controlHover : theme.cardFill));
        const D2D1_COLOR_F stroke = isSelected ? theme.selectionStroke : theme.cardStroke;
        UiFillRoundedRect(ctx, r, renderer.SolidBrush(fill), UiMetrics::kRadiusSurface);
        UiDrawRoundedRect(ctx, r, renderer.SolidBrush(stroke), UiMetrics::kRadiusSurface, 1.0f);

        // Left: 40x40 DIP drive icon + OS accent shield badge on system drive.
        const D2D1_RECT_F iconR = D2D1::RectF(r.left + 12.0f, r.top + 21.0f, r.left + 52.0f, r.top + 61.0f);
        const wchar_t* driveGlyph = kGlyphDriveFixed;
        if (drive.driveType == DRIVE_REMOVABLE) driveGlyph = kGlyphDriveRemovable;
        else if (drive.driveType == DRIVE_REMOTE) driveGlyph = kGlyphDriveNetwork;
        else if (drive.driveType == DRIVE_CDROM) driveGlyph = kGlyphDriveOptical;
        const D2D1_COLOR_F iconColor = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.textSecondary;
        DrawClippedLiteral(ctx, icon40Fmt != nullptr ? icon40Fmt : icon24Fmt,
                           driveGlyph, iconR, renderer.SolidBrush(iconColor));

        if (IsSystemDrive(drive)) {
            const D2D1_RECT_F badgeR = D2D1::RectF(iconR.left - 1.0f, iconR.top - 1.0f,
                                                   iconR.left + 15.0f, iconR.top + 15.0f);
            UiFillRoundedRect(ctx, badgeR, renderer.SolidBrush(theme.accent), 4.0f);
            DrawClippedLiteral(ctx, icon10Fmt, kGlyphShield, badgeR, renderer.SolidBrush(theme.textOnAccent));
        }

        // Right stack:
        const float stackLeft = r.left + 62.0f;
        const float stackRight = r.right - 10.0f;

        // Line 1: Volume name (BodySemibold) + subtle filesystem pill on right.
        float nameRight = stackRight;
        if (!drive.fileSystem.empty()) {
            const float pillW = (std::min)(54.0f, (std::max)(36.0f, static_cast<float>(drive.fileSystem.size()) * 7.2f + 12.0f));
            const D2D1_RECT_F fsPill = D2D1::RectF(stackRight - pillW, r.top + 11.0f, stackRight, r.top + 29.0f);
            UiFillRoundedRect(ctx, fsPill, renderer.SolidBrush(theme.surfaceSubtle), UiMetrics::kRadiusControl);
            UiDrawRoundedRect(ctx, fsPill, renderer.SolidBrush(theme.controlStroke), UiMetrics::kRadiusControl, 1.0f);
            if (captionFmt != nullptr) {
                ScopedTextAlignment centerAlign(captionFmt, DWRITE_TEXT_ALIGNMENT_CENTER);
                DrawClippedText(ctx, captionFmt, drive.fileSystem, fsPill, renderer.SolidBrush(theme.textSecondary));
            }
            nameRight = fsPill.left - 6.0f;
        }
        const D2D1_RECT_F titleR = D2D1::RectF(stackLeft, r.top + 9.0f, nameRight, r.top + 31.0f);
        const D2D1_COLOR_F titleColor = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.text;
        DrawClippedText(ctx, bodySemiFmt, drive.DisplayName(), titleR, renderer.SolidBrush(titleColor));

        // Line 2: Windows 11 Storage Progress Bar (6 DIP height, 3 DIP radius).
        const D2D1_RECT_F barTrack = D2D1::RectF(stackLeft, r.top + 38.0f, stackRight, r.top + 44.0f);
        UiFillRoundedRect(ctx, barTrack, renderer.SolidBrush(theme.controlStroke), 3.0f);
        if (drive.spaceKnown && drive.totalBytes > 0) {
            const double ratio = drive.UsedRatio();
            const float trackW = RectWidth(barTrack);
            float fillW = static_cast<float>(ratio * static_cast<double>(trackW));
            if (ratio > 0.0 && fillW < 4.0f) {
                fillW = (std::min)(4.0f, trackW);
            }
            if (fillW > 0.0f) {
                const D2D1_COLOR_F barColor = (ratio >= 0.90)
                    ? theme.driveBarCritical
                    : ((ratio >= 0.80) ? theme.driveBarCaution : theme.driveBarNormal);
                const D2D1_RECT_F barFill = D2D1::RectF(barTrack.left, barTrack.top,
                                                        barTrack.left + fillW, barTrack.bottom);
                UiFillRoundedRect(ctx, barFill, renderer.SolidBrush(barColor), 3.0f);
            }
        }

        // Line 3: Capacity caption + right-aligned clickable Disk Map pill button.
        const D2D1_RECT_F dmRect = OffsetRectY(layout.diskMapRect, originY);
        const D2D1_RECT_F capR = D2D1::RectF(stackLeft, r.bottom - 26.0f, dmRect.left - 6.0f, r.bottom - 6.0f);
        std::wstring capText;
        if (drive.spaceKnown) {
            capText = FormatSize(drive.freeBytes) + L" free of " + FormatSize(drive.totalBytes);
        } else if (drive.driveType == DRIVE_REMOTE) {
            capText = L"Network location";
        } else {
            capText = L"Space unavailable";
        }
        const D2D1_COLOR_F capColor = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.textSecondary;
        DrawClippedText(ctx, captionFmt, capText, capR, renderer.SolidBrush(capColor));

        // Clickable "Disk Map" pill button.
        const bool dmHovered = (hovered_.kind == HitKind::DriveDiskMapButton && hovered_.index == layout.driveIndex);
        const bool dmPressed = (pressed_.kind == HitKind::DriveDiskMapButton && pressed_.index == layout.driveIndex);
        const D2D1_COLOR_F dmFill = dmPressed ? theme.controlPress
                                              : (dmHovered ? theme.selectionFill : theme.controlFill);
        const D2D1_COLOR_F dmStroke = (dmHovered || dmPressed) ? theme.accent : theme.controlStroke;
        const D2D1_COLOR_F dmTextColor = dmHovered ? theme.accentHover : theme.accent;
        UiFillRoundedRect(ctx, dmRect, renderer.SolidBrush(dmFill), UiMetrics::kRadiusControl);
        UiDrawRoundedRect(ctx, dmRect, renderer.SolidBrush(dmStroke), UiMetrics::kRadiusControl, 1.0f);
        if (captionFmt != nullptr) {
            ScopedTextAlignment centerAlign(captionFmt, DWRITE_TEXT_ALIGNMENT_CENTER);
            DrawClippedLiteral(ctx, captionFmt, L"Disk Map", dmRect, renderer.SolidBrush(dmTextColor));
        }
    }

    // Section 2 header: Folders
    const D2D1_RECT_F foldersHdr = OffsetRectY(headerFoldersRect_, originY);
    if (RectIntersectsY(foldersHdr, bounds_.top, bounds_.bottom)) {
        DrawCollapsibleSectionHeader(
            ctx, renderer, theme, foldersHdr, L"Folders", foldersExpanded_,
            hovered_.kind == HitKind::HeaderFolders,
            pressed_.kind == HitKind::HeaderFolders);
    }

    // Quick Folder Cards
    for (const auto& layout : folderLayouts_) {
        if (layout.folderIndex < 0 || static_cast<size_t>(layout.folderIndex) >= folders_.size()) {
            continue;
        }
        const D2D1_RECT_F r = OffsetRectY(layout.cardRect, originY);
        if (!RectIntersectsY(r, bounds_.top, bounds_.bottom)) {
            continue;
        }
        const HomeQuickAccessItem& folder = folders_[static_cast<size_t>(layout.folderIndex)];
        const bool isSelected = (selectedKind_ == HitKind::FolderCard && selectedIndex_ == layout.folderIndex);
        const bool isHovered = (hovered_.kind == HitKind::FolderCard && hovered_.index == layout.folderIndex);
        const bool isPressed = (pressed_.kind == HitKind::FolderCard && pressed_.index == layout.folderIndex);

        const D2D1_COLOR_F fill = isSelected
            ? theme.selectionFill
            : (isPressed ? theme.controlPress : (isHovered ? theme.controlHover : theme.cardFill));
        const D2D1_COLOR_F stroke = isSelected ? theme.selectionStroke : theme.cardStroke;
        UiFillRoundedRect(ctx, r, renderer.SolidBrush(fill), UiMetrics::kRadiusSurface);
        UiDrawRoundedRect(ctx, r, renderer.SolidBrush(stroke), UiMetrics::kRadiusSurface, 1.0f);

        const float iconTop = r.top + (RectHeight(r) - 28.0f) * 0.5f;
        const D2D1_RECT_F iconR = D2D1::RectF(r.left + 12.0f, iconTop, r.left + 40.0f, iconTop + 28.0f);
        bool drewBitmap = false;
        if (iconCache != nullptr) {
            ComPtr<ID2D1Bitmap1> folderBmp;
            const std::wstring key = FolderKey();
            if (iconCache->Get(ctx, key, &folderBmp) && folderBmp) {
                ctx->DrawBitmap(folderBmp.Get(), iconR, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                drewBitmap = true;
            } else {
                iconCache->Prefetch(key);
            }
        }
        if (!drewBitmap) {
            const wchar_t* glyph = folder.iconGlyph.empty() ? kGlyphFolder : folder.iconGlyph.c_str();
            DrawClippedLiteral(ctx, icon24Fmt, glyph, iconR, renderer.SolidBrush(theme.folderGlyph));
        }

        const D2D1_COLOR_F primaryText = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.text;
        const D2D1_COLOR_F mutedText = (isSelected && UiSystemHighContrast()) ? theme.textOnAccent : theme.textSecondary;
        const D2D1_RECT_F nameR = D2D1::RectF(r.left + 48.0f, r.top + 8.0f, r.right - 10.0f, r.top + 30.0f);
        const D2D1_RECT_F capR = D2D1::RectF(r.left + 48.0f, r.top + 29.0f, r.right - 10.0f, r.bottom - 8.0f);
        DrawClippedText(ctx, bodySemiFmt, folder.name, nameR, renderer.SolidBrush(primaryText));
        DrawClippedText(ctx, captionFmt, folder.parentCaption, capR, renderer.SolidBrush(mutedText));
    }

    scrollbar_.Render(ctx, renderer, theme);
    ctx->PopAxisAlignedClip();
}

ThisPcView::HitResult ThisPcView::HitTest(float xDip, float yDip) const noexcept {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return {};
    }
    const float contentY = yDip - bounds_.top + scrollbar_.Offset();
    if (RectContainsPoint(headerDrivesRect_, xDip, contentY)) {
        return {HitKind::HeaderDrives, -1};
    }
    if (RectContainsPoint(headerFoldersRect_, xDip, contentY)) {
        return {HitKind::HeaderFolders, -1};
    }
    for (const auto& dl : driveLayouts_) {
        if (RectContainsPoint(dl.diskMapRect, xDip, contentY)) {
            return {HitKind::DriveDiskMapButton, dl.driveIndex};
        }
        if (RectContainsPoint(dl.cardRect, xDip, contentY)) {
            return {HitKind::DriveCard, dl.driveIndex};
        }
    }
    for (const auto& fl : folderLayouts_) {
        if (RectContainsPoint(fl.cardRect, xDip, contentY)) {
            return {HitKind::FolderCard, fl.folderIndex};
        }
    }
    return {};
}

bool ThisPcView::OnMouseMove(float xDip, float yDip) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (scrollbar_.IsDragging()) {
        if (scrollbar_.OnMouseMove(xDip, yDip)) {
            NotifyRepaint();
        }
        return true;
    }
    bool dirty = scrollbar_.OnMouseMove(xDip, yDip);
    const HitResult next = scrollbar_.HitTestTrack(xDip, yDip) ? HitResult{} : HitTest(xDip, yDip);
    if (next.kind != hovered_.kind || next.index != hovered_.index) {
        hovered_ = next;
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty || RectContainsPoint(bounds_, xDip, yDip);
}

bool ThisPcView::OnMouseLeave() {
    bool dirty = scrollbar_.OnMouseLeave();
    if (hovered_.kind != HitKind::None) {
        hovered_ = {};
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty;
}

bool ThisPcView::OnLButtonDown(float xDip, float yDip, bool /*ctrlDown*/, bool /*shiftDown*/) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (scrollbar_.OnLButtonDown(xDip, yDip)) {
        NotifyRepaint();
        return true;
    }
    const HitResult hit = HitTest(xDip, yDip);
    pressed_ = hit;
    switch (hit.kind) {
        case HitKind::HeaderDrives:
            drivesExpanded_ = !drivesExpanded_;
            layoutDirty_ = true;
            NotifyRepaint();
            return true;
        case HitKind::HeaderFolders:
            foldersExpanded_ = !foldersExpanded_;
            layoutDirty_ = true;
            NotifyRepaint();
            return true;
        case HitKind::DriveDiskMapButton:
            SelectItem(HitKind::DriveCard, hit.index, false);
            if (hit.index >= 0 && static_cast<size_t>(hit.index) < drives_.size() && callbacks_.onOpenDiskMap) {
                callbacks_.onOpenDiskMap(drives_[static_cast<size_t>(hit.index)].rootPath);
            }
            return true;
        case HitKind::DriveCard:
        case HitKind::FolderCard:
            SelectItem(hit.kind, hit.index, false);
            return true;
        case HitKind::None:
            ClearSelection();
            return true;
    }
    return false;
}

bool ThisPcView::OnLButtonUp(float /*xDip*/, float /*yDip*/) {
    bool dirty = scrollbar_.OnLButtonUp();
    if (pressed_.kind != HitKind::None) {
        pressed_ = {};
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty;
}

bool ThisPcView::OnLButtonDblClk(float xDip, float yDip) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip) || scrollbar_.HitTestTrack(xDip, yDip)) {
        return false;
    }
    const HitResult hit = HitTest(xDip, yDip);
    if (hit.kind == HitKind::DriveDiskMapButton) {
        return true;
    }
    if (hit.kind == HitKind::DriveCard || hit.kind == HitKind::FolderCard) {
        SelectItem(hit.kind, hit.index, false);
        ActivateItem(hit.kind, hit.index);
        return true;
    }
    return false;
}

bool ThisPcView::OnRButtonUp(float xDip, float yDip, POINT screenPt) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    const HitResult hit = HitTest(xDip, yDip);
    HitKind targetKind = hit.kind;
    if (targetKind == HitKind::DriveDiskMapButton) {
        targetKind = HitKind::DriveCard;
    }
    if (targetKind == HitKind::DriveCard || targetKind == HitKind::FolderCard) {
        SelectItem(targetKind, hit.index, false);
        const std::wstring path = PathForHit(targetKind, hit.index);
        if (!path.empty() && callbacks_.onContextMenu) {
            callbacks_.onContextMenu(path, screenPt);
        }
        return true;
    }
    return false;
}

bool ThisPcView::OnMouseWheel(float xDip, float yDip, int wheelDelta) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (scrollbar_.ScrollByWheel(wheelDelta)) {
        NotifyRepaint();
        return true;
    }
    return false;
}

bool ThisPcView::OnKeyDown(UINT vk) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    const int dCount = drivesExpanded_ ? static_cast<int>(driveLayouts_.size()) : 0;
    const int fCount = foldersExpanded_ ? static_cast<int>(folderLayouts_.size()) : 0;
    const int total = dCount + fCount;
    if (total == 0) {
        return false;
    }

    int linear = -1;
    if (selectedKind_ == HitKind::DriveCard && selectedIndex_ >= 0 && selectedIndex_ < dCount) {
        linear = selectedIndex_;
    } else if (selectedKind_ == HitKind::FolderCard && selectedIndex_ >= 0 && selectedIndex_ < fCount) {
        linear = dCount + selectedIndex_;
    }

    if (vk == VK_RETURN) {
        if (linear >= 0) {
            ActivateItem(selectedKind_, selectedIndex_);
            return true;
        }
        return false;
    }

    int next = linear;
    switch (vk) {
        case VK_HOME:
            next = 0;
            break;
        case VK_END:
            next = total - 1;
            break;
        case VK_LEFT:
            next = (linear <= 0) ? 0 : (linear - 1);
            break;
        case VK_RIGHT:
            next = (linear < 0) ? 0 : (std::min)(total - 1, linear + 1);
            break;
        case VK_UP:
            if (linear < 0) {
                next = 0;
            } else if (linear < dCount) {
                next = (std::max)(0, linear - driveCols_);
            } else {
                const int fIdx = linear - dCount;
                next = (fIdx >= folderCols_) ? (linear - folderCols_) : (std::max)(0, dCount - 1);
            }
            break;
        case VK_DOWN:
            if (linear < 0) {
                next = 0;
            } else if (linear < dCount) {
                next = (linear + driveCols_ < dCount) ? (linear + driveCols_)
                                                      : ((fCount > 0) ? dCount : (dCount - 1));
            } else {
                next = (std::min)(total - 1, linear + folderCols_);
            }
            break;
        case VK_PRIOR:
            if (scrollbar_.ScrollBy(-RectHeight(bounds_) * 0.85f)) {
                NotifyRepaint();
            }
            return true;
        case VK_NEXT:
            if (scrollbar_.ScrollBy(RectHeight(bounds_) * 0.85f)) {
                NotifyRepaint();
            }
            return true;
        default:
            return false;
    }

    if (next >= 0 && next < total) {
        if (next < dCount) {
            SelectItem(HitKind::DriveCard, next, true);
        } else {
            SelectItem(HitKind::FolderCard, next - dCount, true);
        }
        return true;
    }
    return false;
}

void ThisPcView::SelectItem(HitKind kind, int index, bool ensureVisible) {
    const bool changed = (selectedKind_ != kind || selectedIndex_ != index);
    selectedKind_ = kind;
    selectedIndex_ = index;
    if (ensureVisible) {
        if (kind == HitKind::DriveCard && index >= 0 && static_cast<size_t>(index) < driveLayouts_.size()) {
            const auto& rect = driveLayouts_[static_cast<size_t>(index)].cardRect;
            scrollbar_.EnsureVisible(rect.top, rect.bottom);
        } else if (kind == HitKind::FolderCard && index >= 0 && static_cast<size_t>(index) < folderLayouts_.size()) {
            const auto& rect = folderLayouts_[static_cast<size_t>(index)].cardRect;
            scrollbar_.EnsureVisible(rect.top, rect.bottom);
        }
    }
    if (changed && callbacks_.onSelectionChanged) {
        callbacks_.onSelectionChanged(SelectedItem());
    }
    NotifyRepaint();
}

void ThisPcView::ActivateItem(HitKind kind, int index) {
    const std::wstring path = PathForHit(kind, index);
    if (!path.empty() && callbacks_.onOpenPath) {
        callbacks_.onOpenPath(path);
    }
}

std::optional<ExplorerFileItem> ThisPcView::BuildFileItem(HitKind kind, int index) const {
    if (kind == HitKind::DriveCard && index >= 0 && static_cast<size_t>(index) < drives_.size()) {
        const DriveMetadata& d = drives_[static_cast<size_t>(index)];
        ExplorerFileItem out;
        out.name = d.DisplayName();
        out.fullPath = d.rootPath;
        out.parentPath = L"This PC";
        out.typeLabel = d.fileSystem.empty() ? L"Drive" : (d.fileSystem + L" Drive");
        out.sizeBytes = d.totalBytes;
        out.folderSizeKnown = d.spaceKnown;
        out.folderSizeBytes = d.usedBytes;
        out.isDirectory = true;
        out.attributes = FILE_ATTRIBUTE_DIRECTORY;
        return out;
    }
    if (kind == HitKind::FolderCard && index >= 0 && static_cast<size_t>(index) < folders_.size()) {
        const auto& f = folders_[static_cast<size_t>(index)];
        ExplorerFileItem out;
        out.name = f.name;
        out.fullPath = f.path;
        out.parentPath = ParentDirFromPath(f.path);
        out.typeLabel = L"File folder";
        out.isDirectory = true;
        out.attributes = FILE_ATTRIBUTE_DIRECTORY;
        return out;
    }
    return std::nullopt;
}

std::wstring ThisPcView::PathForHit(HitKind kind, int index) const {
    if (kind == HitKind::DriveCard && index >= 0 && static_cast<size_t>(index) < drives_.size()) {
        return drives_[static_cast<size_t>(index)].rootPath;
    }
    if (kind == HitKind::FolderCard && index >= 0 && static_cast<size_t>(index) < folders_.size()) {
        return folders_[static_cast<size_t>(index)].path;
    }
    return L"";
}

std::optional<ExplorerFileItem> ThisPcView::SelectedItem() const {
    return BuildFileItem(selectedKind_, selectedIndex_);
}

std::wstring ThisPcView::SelectedPath() const {
    return PathForHit(selectedKind_, selectedIndex_);
}

void ThisPcView::ClearSelection() {
    if (selectedKind_ == HitKind::None && selectedIndex_ == -1) {
        return;
    }
    selectedKind_ = HitKind::None;
    selectedIndex_ = -1;
    if (callbacks_.onSelectionChanged) {
        callbacks_.onSelectionChanged(std::nullopt);
    }
    NotifyRepaint();
}

void ThisPcView::NotifyRepaint() {
    if (callbacks_.onRequestRepaint) {
        callbacks_.onRequestRepaint();
    }
}

// ===========================================================================
// 3. GalleryView (Windows 11 Explorer Gallery)
// ===========================================================================

GalleryView::GalleryView(HWND notifyHwnd) : notifyHwnd_(notifyHwnd) {}

GalleryView::~GalleryView() {
    StopScan();
}

void GalleryView::SetNotifyHwnd(HWND hwnd) noexcept {
    notifyHwnd_.store(hwnd);
}

void GalleryView::SetCallbacks(GalleryViewCallbacks callbacks) {
    callbacks_ = std::move(callbacks);
}

void GalleryView::SetSourceFolders(std::vector<std::wstring> folders, std::wstring sourceLabel) {
    customSourceFolders_ = std::move(folders);
    customSourceLabel_ = std::move(sourceLabel);
    layoutDirty_ = true;
    StartRefresh();
}

void GalleryView::SetIncludeDownloads(bool includeDownloads) {
    if (includeDownloads_ == includeDownloads) {
        return;
    }
    includeDownloads_ = includeDownloads;
    layoutDirty_ = true;
    StartRefresh();
}

void GalleryView::SetTileSize(GalleryTileSize size) {
    if (tileSize_ == size) {
        return;
    }
    tileSize_ = size;
    layoutDirty_ = true;
    NotifyRepaint();
}

float GalleryView::TileDipSize() const noexcept {
    switch (tileSize_) {
        case GalleryTileSize::Small:  return 104.0f;
        case GalleryTileSize::Medium: return 144.0f;
        case GalleryTileSize::Large:  return 200.0f;
    }
    return 144.0f;
}

UINT GalleryView::ThumbnailTargetPx(float dpiScale) const noexcept {
    const float rawPx = TileDipSize() * (dpiScale > 0.5f ? dpiScale : 1.0f);
    if (rawPx <= 128.0f) return 128;
    if (rawPx <= 192.0f) return 192;
    return 256;
}

std::vector<std::wstring> GalleryView::ResolveActiveRoots() const {
    if (!customSourceFolders_.empty()) {
        return customSourceFolders_;
    }
    std::vector<std::wstring> roots;
    const std::wstring pictures = QueryKnownFolderPath(FOLDERID_Pictures);
    if (!pictures.empty()) {
        roots.push_back(pictures);
    }
    const std::wstring screenshots = QueryKnownFolderPath(FOLDERID_Screenshots);
    if (!screenshots.empty()) {
        const std::wstring scKey = NormalizePathKey(screenshots);
        const std::wstring picKey = NormalizePathKey(pictures);
        // Only add Screenshots separately if it is not already inside Pictures.
        if (picKey.empty() ||
            !(scKey.size() >= picKey.size() && scKey.compare(0, picKey.size(), picKey) == 0)) {
            roots.push_back(screenshots);
        }
    }
    if (includeDownloads_) {
        const std::wstring downloads = QueryKnownFolderPath(FOLDERID_Downloads);
        if (!downloads.empty()) {
            roots.push_back(downloads);
        }
    }
    return roots;
}

std::wstring GalleryView::ActiveSourceLabel() const {
    if (!customSourceFolders_.empty()) {
        if (!customSourceLabel_.empty()) {
            return customSourceLabel_;
        }
        const std::wstring leaf = LeafNameFromPath(customSourceFolders_.front());
        return leaf.empty() ? L"Custom" : leaf;
    }
    return includeDownloads_ ? L"Pictures + Downloads" : L"Pictures";
}

void GalleryView::StartRefresh() {
    StopScan();
    std::vector<std::wstring> roots = ResolveActiveRoots();
    const uint64_t nextGen = scanGeneration_.fetch_add(1) + 1;
    scanning_.store(true);
    NotifyRepaint();
    scanThread_ = std::jthread(&GalleryView::ScanWorker, nextGen, std::move(roots), this);
}

void GalleryView::StopScan() {
    scanGeneration_.fetch_add(1);
    if (scanThread_.joinable()) {
        scanThread_.request_stop();
        scanThread_.join();
    }
    scanning_.store(false);
}

void GalleryView::ScanWorker(std::stop_token stopToken,
                             uint64_t generation,
                             std::vector<std::wstring> roots,
                             GalleryView* owner) {
    constexpr int kMaxDepth = 8;
    constexpr size_t kMaxImages = 16000;

    struct DirFrame {
        std::wstring path;
        int depth = 0;
    };

    std::vector<ExplorerFileItem> discovered;
    discovered.reserve(512);
    std::unordered_set<std::wstring> visitedDirs;
    std::unordered_set<std::wstring> seenFiles;

    std::vector<DirFrame> stack;
    for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
        if (!it->empty()) {
            stack.push_back({StripExtendedLengthPrefix(*it), 0});
        }
    }

    size_t pollCounter = 0;
    while (!stack.empty() && !stopToken.stop_requested() && discovered.size() < kMaxImages) {
        DirFrame current = std::move(stack.back());
        stack.pop_back();

        const std::wstring dirKey = NormalizePathKey(current.path);
        if (dirKey.empty() || visitedDirs.contains(dirKey)) {
            continue;
        }
        visitedDirs.insert(dirKey);

        // Strictly cloud-placeholder safe root access check using FILE_FLAG_OPEN_NO_RECALL.
        if (current.depth == 0 && !VerifyFolderAccessibleNoRecall(current.path)) {
            continue;
        }

        const std::wstring pattern = ExtendedLengthPath(JoinPath(current.path, L"*"));
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &fd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) {
            continue;
        }

        do {
            if ((++pollCounter & 63u) == 0 && stopToken.stop_requested()) {
                break;
            }
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                continue;
            }

            const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (isDir) {
                if (current.depth >= kMaxDepth) {
                    continue;
                }
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) != 0) {
                    continue;
                }
                // Skip symlink/mount-point directory loops while allowing OneDrive
                // cloud-filter folders (never hydrating files).
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
                    (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT)) {
                    continue;
                }
                stack.push_back({JoinPath(current.path, fd.cFileName), current.depth + 1});
                continue;
            }

            const std::wstring fileName(fd.cFileName);
            const std::wstring ext = LowerExtensionOf(fileName);
            if (!IsSupportedGalleryImageExtension(ext)) {
                continue;
            }

            const std::wstring fullPath = JoinPath(current.path, fileName);
            const std::wstring fileKey = NormalizePathKey(fullPath);
            if (seenFiles.contains(fileKey)) {
                continue;
            }
            seenFiles.insert(fileKey);

            ExplorerFileItem item;
            item.name = fileName;
            item.fullPath = fullPath;
            item.parentPath = current.path;
            item.extension = ext;
            item.typeLabel = TypeLabelForItem(false, ext);
            item.sizeBytes = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) |
                             static_cast<uint64_t>(fd.nFileSizeLow);
            item.modifiedTime = FileTimeToU64(fd.ftLastWriteTime);
            item.createdTime = FileTimeToU64(fd.ftCreationTime);
            if (item.modifiedTime == 0) {
                item.modifiedTime = item.createdTime;
            }
            item.attributes = fd.dwFileAttributes;
            item.isDirectory = false;
            item.isHidden = (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
            item.isCloudPlaceholder =
                IsCloudPlaceholderAttributes(fd.dwFileAttributes) ||
                IsDehydratedCloudPlaceholder(fd.dwFileAttributes, fd.dwReserved0);
            if (item.isCloudPlaceholder) {
                // Guarantee ThumbnailCache enforces SIIGBF_INCACHEONLY for dehydrated files.
                item.attributes |= FILE_ATTRIBUTE_OFFLINE;
            }

            discovered.push_back(std::move(item));
            if (discovered.size() >= kMaxImages) {
                break;
            }
        } while (FindNextFileW(hFind, &fd) != FALSE);

        FindClose(hFind);
    }

    if (stopToken.stop_requested()) {
        return;
    }

    // Sort newest-first, tie-break by filename ascending.
    std::sort(discovered.begin(), discovered.end(), [](const ExplorerFileItem& a, const ExplorerFileItem& b) {
        if (a.modifiedTime != b.modifiedTime) {
            return a.modifiedTime > b.modifiedTime;
        }
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    // Build Month & Year groups in newest-first order.
    std::vector<GalleryMonthGroup> builtGroups;
    for (size_t idx = 0; idx < discovered.size(); ++idx) {
        SYSTEMTIME st{};
        uint16_t year = 0;
        uint16_t month = 0;
        if (FileTimeToLocalSystemTime(discovered[idx].modifiedTime, st)) {
            year = st.wYear;
            month = st.wMonth;
        }
        if (builtGroups.empty() || builtGroups.back().year != year || builtGroups.back().month != month) {
            GalleryMonthGroup grp;
            grp.year = year;
            grp.month = month;
            grp.headerLabel = FormatMonthYearLabel(year, month);
            grp.startItemIndex = idx;
            grp.itemCount = 1;
            builtGroups.push_back(std::move(grp));
        } else {
            ++builtGroups.back().itemCount;
        }
    }

    if (stopToken.stop_requested() || owner == nullptr) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(owner->pendingMutex_);
        if (generation == owner->scanGeneration_.load()) {
            ScanPayload payload;
            payload.generation = generation;
            payload.items = std::move(discovered);
            payload.groups = std::move(builtGroups);
            owner->pendingPayload_ = std::move(payload);
            owner->scanning_.store(false);
        }
    }

    const HWND hwnd = owner->notifyHwnd_.load();
    if (hwnd != nullptr && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_APP_GALLERY_ITEMS_READY, 0, 0);
    }
}

bool GalleryView::ConsumePendingResults() {
    std::optional<ScanPayload> ready;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (pendingPayload_.has_value()) {
            ready = std::move(pendingPayload_);
            pendingPayload_.reset();
        }
    }
    if (!ready.has_value()) {
        return false;
    }

    const std::wstring prevSelectedPath = SelectedPath();
    items_ = std::move(ready->items);
    groups_ = std::move(ready->groups);

    selectedIndex_ = -1;
    if (!prevSelectedPath.empty()) {
        const std::wstring prevKey = NormalizePathKey(prevSelectedPath);
        for (size_t idx = 0; idx < items_.size(); ++idx) {
            if (NormalizePathKey(items_[idx].fullPath) == prevKey) {
                selectedIndex_ = static_cast<int>(idx);
                break;
            }
        }
    }

    layoutDirty_ = true;
    NotifyRepaint();
    return true;
}

void GalleryView::SetBounds(const D2D1_RECT_F& bounds) {
    if (bounds_.left == bounds.left && bounds_.top == bounds.top &&
        bounds_.right == bounds.right && bounds_.bottom == bounds.bottom) {
        return;
    }
    bounds_ = bounds;
    layoutDirty_ = true;
}

void GalleryView::RebuildLayout() {
    groupLayouts_.clear();

    const float topBarH = 44.0f;
    topBarRect_ = D2D1::RectF(bounds_.left, bounds_.top, bounds_.right,
                              (std::min)(bounds_.bottom, bounds_.top + topBarH));
    gridViewport_ = D2D1::RectF(bounds_.left, topBarRect_.bottom, bounds_.right, bounds_.bottom);

    // Top bar interactive controls (window DIP coordinates).
    const float ctrlH = 28.0f;
    const float ctrlTop = topBarRect_.top + (RectHeight(topBarRect_) - ctrlH) * 0.5f;
    const float ctrlBottom = ctrlTop + ctrlH;

    // Right side: [Small | Medium | Large]  [Refresh]
    const float rightPad = 24.0f;
    const float refreshW = 84.0f;
    const float refreshLeft = topBarRect_.right - rightPad - refreshW;
    if (refreshLeft > topBarRect_.left + 120.0f) {
        refreshButtonRect_ = D2D1::RectF(refreshLeft, ctrlTop, topBarRect_.right - rightPad, ctrlBottom);
    } else {
        refreshButtonRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    const float segSmallW = 52.0f;
    const float segMedW = 62.0f;
    const float segLargeW = 52.0f;
    const float segTotalW = segSmallW + segMedW + segLargeW;
    const float segRight = refreshLeft - 10.0f;
    const float segLeft = segRight - segTotalW;
    if (segLeft > topBarRect_.left + 180.0f) {
        sizeSegmentedRect_ = D2D1::RectF(segLeft, ctrlTop, segRight, ctrlBottom);
        sizeSmallRect_ = D2D1::RectF(segLeft, ctrlTop, segLeft + segSmallW, ctrlBottom);
        sizeMediumRect_ = D2D1::RectF(sizeSmallRect_.right, ctrlTop, sizeSmallRect_.right + segMedW, ctrlBottom);
        sizeLargeRect_ = D2D1::RectF(sizeMediumRect_.right, ctrlTop, segRight, ctrlBottom);
    } else {
        sizeSegmentedRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
        sizeSmallRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
        sizeMediumRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
        sizeLargeRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    // Left side: Title + count + Source pill ("Pictures")
    const std::wstring srcLabel = ActiveSourceLabel();
    const float pillW = std::clamp(static_cast<float>(srcLabel.size()) * 7.2f + 34.0f, 84.0f, 196.0f);
    const float pillLeft = topBarRect_.left + 24.0f + 168.0f;
    const float pillLimit = (RectWidth(sizeSegmentedRect_) > 0.0f) ? sizeSegmentedRect_.left : refreshLeft;
    if (pillLeft + pillW + 12.0f < pillLimit) {
        sourcePillRect_ = D2D1::RectF(pillLeft, ctrlTop, pillLeft + pillW, ctrlBottom);
    } else {
        sourcePillRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    // Grid layout inside gridViewport_.
    const float padX = 24.0f;
    const float padY = 16.0f;
    const float gap = 8.0f;
    const float tileDip = TileDipSize();
    const float sbReserve = SpecialViewScrollbar::kTrackHitWidth + 4.0f;
    const float availW = (std::max)(tileDip, RectWidth(gridViewport_) - padX * 2.0f - sbReserve);

    gridCols_ = (std::max)(1, static_cast<int>(std::floor((availW + gap) / (tileDip + gap))));
    gridLeftPadding_ = padX;

    float y = padY;
    const float groupHeaderH = 34.0f;
    const float groupGap = 20.0f;

    groupLayouts_.reserve(groups_.size());
    for (size_t gIdx = 0; gIdx < groups_.size(); ++gIdx) {
        const auto& grp = groups_[gIdx];
        const int rows = (grp.itemCount == 0)
            ? 0
            : static_cast<int>((grp.itemCount + static_cast<size_t>(gridCols_) - 1) /
                               static_cast<size_t>(gridCols_));
        const float gridTop = y + groupHeaderH + 6.0f;
        const float gridH = (rows > 0)
            ? (static_cast<float>(rows) * tileDip + static_cast<float>(rows - 1) * gap)
            : 0.0f;
        GroupLayout gl;
        gl.groupIndex = gIdx;
        gl.headerTopY = y;
        gl.gridTopY = gridTop;
        gl.bottomY = gridTop + gridH;
        gl.rows = rows;
        groupLayouts_.push_back(gl);
        y = gl.bottomY + groupGap;
    }

    contentHeight_ = y + padY;
    scrollbar_.SetMetrics(gridViewport_, contentHeight_);
    layoutDirty_ = false;
}

D2D1_RECT_F GalleryView::TileContentRect(size_t itemIndex) const noexcept {
    const float tileDip = TileDipSize();
    const float gap = 8.0f;
    const float leftBase = gridViewport_.left + gridLeftPadding_;

    for (const auto& gl : groupLayouts_) {
        const auto& grp = groups_[gl.groupIndex];
        if (itemIndex >= grp.startItemIndex && itemIndex < grp.startItemIndex + grp.itemCount) {
            const size_t local = itemIndex - grp.startItemIndex;
            const int row = static_cast<int>(local / static_cast<size_t>(gridCols_));
            const int col = static_cast<int>(local % static_cast<size_t>(gridCols_));
            const float x = leftBase + static_cast<float>(col) * (tileDip + gap);
            const float y = gl.gridTopY + static_cast<float>(row) * (tileDip + gap);
            return D2D1::RectF(x, y, x + tileDip, y + tileDip);
        }
    }
    return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
}

void GalleryView::Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& rawTheme,
                         ThumbnailCache* thumbnailCache, IconCache* iconCache) {
    if (ctx == nullptr || RectWidth(bounds_) <= 0.0f || RectHeight(bounds_) <= 0.0f) {
        return;
    }
    // Lazily consume any background scan results even if WM_APP_GALLERY_ITEMS_READY
    // was coalesced or not yet dispatched.
    ConsumePendingResults();
    if (layoutDirty_) {
        RebuildLayout();
    }

    const UiTheme theme = ResolveEffectiveTheme(rawTheme);

    IDWriteTextFormat* subtitleFmt = renderer.GetTextFormat(TextStyle::Subtitle);
    IDWriteTextFormat* bodySemiFmt = renderer.GetTextFormat(TextStyle::BodySemibold);
    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon12Fmt = renderer.GetTextFormat(TextStyle::Icon12);
    IDWriteTextFormat* icon24Fmt = renderer.GetTextFormat(TextStyle::Icon24);

    // -----------------------------------------------------------------------
    // Sticky Top Bar (44 DIP)
    // -----------------------------------------------------------------------
    ctx->PushAxisAlignedClip(topBarRect_, D2D1_ANTIALIAS_MODE_ALIASED);

    const D2D1_RECT_F titleR = D2D1::RectF(topBarRect_.left + 24.0f, topBarRect_.top,
                                           topBarRect_.left + 100.0f, topBarRect_.bottom);
    DrawClippedLiteral(ctx, subtitleFmt, L"Gallery", titleR, renderer.SolidBrush(theme.text));

    const std::wstring countStr = scanning_.load()
        ? L"Scanning\u2026"
        : (items_.size() == 1 ? L"1 item" : (std::to_wstring(items_.size()) + L" items"));
    const D2D1_RECT_F countR = D2D1::RectF(topBarRect_.left + 98.0f, topBarRect_.top + 1.0f,
                                           topBarRect_.left + 188.0f, topBarRect_.bottom);
    DrawClippedText(ctx, captionFmt, countStr, countR, renderer.SolidBrush(theme.textSecondary));

    // Source pill ("Pictures")
    if (RectWidth(sourcePillRect_) > 0.0f) {
        const bool srcHover = (hovered_.kind == HitKind::SourcePill);
        const bool srcPress = (pressed_.kind == HitKind::SourcePill);
        const D2D1_COLOR_F bg = srcPress ? theme.controlPress
                                         : (srcHover ? theme.controlHover : theme.controlFill);
        UiFillRoundedRect(ctx, sourcePillRect_, renderer.SolidBrush(bg), UiMetrics::kRadiusSmall);
        UiDrawRoundedRect(ctx, sourcePillRect_, renderer.SolidBrush(theme.controlStroke), UiMetrics::kRadiusSmall, 1.0f);

        const D2D1_RECT_F picIconR = D2D1::RectF(sourcePillRect_.left + 6.0f, sourcePillRect_.top,
                                                 sourcePillRect_.left + 24.0f, sourcePillRect_.bottom);
        DrawClippedLiteral(ctx, icon12Fmt, kGlyphPictures, picIconR, renderer.SolidBrush(theme.accent));

        const D2D1_RECT_F srcTextR = D2D1::RectF(sourcePillRect_.left + 26.0f, sourcePillRect_.top,
                                                 sourcePillRect_.right - 8.0f, sourcePillRect_.bottom);
        DrawClippedText(ctx, captionFmt, ActiveSourceLabel(), srcTextR, renderer.SolidBrush(theme.text));
    }

    // Tile Size Segmented Toggle (Small / Medium / Large)
    if (RectWidth(sizeSegmentedRect_) > 0.0f) {
        UiFillRoundedRect(ctx, sizeSegmentedRect_, renderer.SolidBrush(theme.controlFill), UiMetrics::kRadiusSmall);
        UiDrawRoundedRect(ctx, sizeSegmentedRect_, renderer.SolidBrush(theme.controlStroke), UiMetrics::kRadiusSmall, 1.0f);

        auto drawSeg = [&](const D2D1_RECT_F& segRect, const wchar_t* label, GalleryTileSize segSize, HitKind hk) {
            const bool active = (tileSize_ == segSize);
            const bool hov = (hovered_.kind == hk);
            const bool prs = (pressed_.kind == hk);
            if (active || hov || prs) {
                const D2D1_RECT_F inset = D2D1::RectF(segRect.left + 2.0f, segRect.top + 2.0f,
                                                      segRect.right - 2.0f, segRect.bottom - 2.0f);
                const D2D1_COLOR_F segBg = active
                    ? theme.selectionFill
                    : (prs ? theme.controlPress : theme.controlHover);
                UiFillRoundedRect(ctx, inset, renderer.SolidBrush(segBg), UiMetrics::kRadiusControl);
                if (active) {
                    UiDrawRoundedRect(ctx, inset, renderer.SolidBrush(theme.selectionStroke),
                                      UiMetrics::kRadiusControl, 1.0f);
                }
            }
            const D2D1_COLOR_F txtCol = active
                ? (UiSystemHighContrast() ? theme.textOnAccent : theme.accent)
                : theme.textSecondary;
            if (captionFmt != nullptr) {
                ScopedTextAlignment centerAlign(captionFmt, DWRITE_TEXT_ALIGNMENT_CENTER);
                DrawClippedLiteral(ctx, captionFmt, label, segRect, renderer.SolidBrush(txtCol));
            }
        };

        drawSeg(sizeSmallRect_, L"Small", GalleryTileSize::Small, HitKind::SizeSmall);
        drawSeg(sizeMediumRect_, L"Medium", GalleryTileSize::Medium, HitKind::SizeMedium);
        drawSeg(sizeLargeRect_, L"Large", GalleryTileSize::Large, HitKind::SizeLarge);
    }

    // Refresh button
    if (RectWidth(refreshButtonRect_) > 0.0f) {
        const bool refHover = (hovered_.kind == HitKind::RefreshButton);
        const bool refPress = (pressed_.kind == HitKind::RefreshButton);
        const D2D1_COLOR_F bg = refPress ? theme.controlPress
                                         : (refHover ? theme.controlHover : theme.controlFill);
        UiFillRoundedRect(ctx, refreshButtonRect_, renderer.SolidBrush(bg), UiMetrics::kRadiusSmall);
        UiDrawRoundedRect(ctx, refreshButtonRect_, renderer.SolidBrush(theme.controlStroke), UiMetrics::kRadiusSmall, 1.0f);

        const D2D1_RECT_F refIconR = D2D1::RectF(refreshButtonRect_.left + 6.0f, refreshButtonRect_.top,
                                                 refreshButtonRect_.left + 24.0f, refreshButtonRect_.bottom);
        DrawClippedLiteral(ctx, icon12Fmt, kGlyphRefresh, refIconR, renderer.SolidBrush(theme.text));

        const D2D1_RECT_F refTxtR = D2D1::RectF(refreshButtonRect_.left + 24.0f, refreshButtonRect_.top,
                                                refreshButtonRect_.right - 6.0f, refreshButtonRect_.bottom);
        DrawClippedLiteral(ctx, captionFmt, L"Refresh", refTxtR, renderer.SolidBrush(theme.text));
    }

    // Top bar bottom divider
    ctx->DrawLine(D2D1::Point2F(topBarRect_.left, topBarRect_.bottom - 1.0f),
                  D2D1::Point2F(topBarRect_.right, topBarRect_.bottom - 1.0f),
                  renderer.SolidBrush(theme.dividerSubtle),
                  1.0f);

    ctx->PopAxisAlignedClip();

    // -----------------------------------------------------------------------
    // Scrollable Month-Grouped Square Thumbnail Grid
    // -----------------------------------------------------------------------
    ctx->PushAxisAlignedClip(gridViewport_, D2D1_ANTIALIAS_MODE_ALIASED);

    if (items_.empty()) {
        const D2D1_RECT_F centerR = D2D1::RectF(
            gridViewport_.left + 24.0f,
            gridViewport_.top + RectHeight(gridViewport_) * 0.35f,
            gridViewport_.right - 24.0f,
            gridViewport_.top + RectHeight(gridViewport_) * 0.35f + 72.0f);
        const D2D1_RECT_F iconR = D2D1::RectF(centerR.left, centerR.top, centerR.right, centerR.top + 32.0f);
        DrawClippedLiteral(ctx, icon24Fmt, kGlyphPictures, iconR, renderer.SolidBrush(theme.textTertiary));

        const D2D1_RECT_F msgR = D2D1::RectF(centerR.left, centerR.top + 36.0f, centerR.right, centerR.bottom);
        const wchar_t* msg = scanning_.load()
            ? L"Scanning Pictures for photos\u2026"
            : L"No photos found in this location.";
        if (bodySemiFmt != nullptr) {
            ScopedTextAlignment centerAlign(bodySemiFmt, DWRITE_TEXT_ALIGNMENT_CENTER);
            DrawClippedLiteral(ctx, bodySemiFmt, msg, msgR, renderer.SolidBrush(theme.textSecondary));
        }
        ctx->PopAxisAlignedClip();
        return;
    }

    const float scrollY = scrollbar_.Offset();
    const float originY = gridViewport_.top - scrollY;
    const float tileDip = TileDipSize();
    const float gap = 8.0f;
    const float leftBase = gridViewport_.left + gridLeftPadding_;
    const float rightLimit = gridViewport_.right - 24.0f - SpecialViewScrollbar::kTrackHitWidth;
    const UINT targetPx = ThumbnailTargetPx(renderer.DpiScale());
    const float prefetchMargin = (tileDip + gap) * 2.0f;

    for (const auto& gl : groupLayouts_) {
        const auto& grp = groups_[gl.groupIndex];
        const float groupTopWin = gl.headerTopY + originY;
        const float groupBotWin = gl.bottomY + originY;
        if (groupBotWin < gridViewport_.top - prefetchMargin ||
            groupTopWin > gridViewport_.bottom + prefetchMargin) {
            continue;
        }

        // Month & Year header ("December 2026")
        const D2D1_RECT_F hdrR = D2D1::RectF(leftBase, groupTopWin, rightLimit, groupTopWin + 32.0f);
        if (RectIntersectsY(hdrR, gridViewport_.top, gridViewport_.bottom)) {
            DrawClippedText(ctx, subtitleFmt, grp.headerLabel, hdrR, renderer.SolidBrush(theme.text));

            const std::wstring grpCount = grp.itemCount == 1
                ? L"1 photo"
                : (std::to_wstring(grp.itemCount) + L" photos");
            if (captionFmt != nullptr) {
                ScopedTextAlignment rightAlign(captionFmt, DWRITE_TEXT_ALIGNMENT_TRAILING);
                DrawClippedText(ctx, captionFmt, grpCount, hdrR, renderer.SolidBrush(theme.textTertiary));
            }
        }

        // Visible rows within this group.
        const float firstRowOffset = gridViewport_.top - prefetchMargin - (gl.gridTopY + originY);
        const float lastRowOffset = gridViewport_.bottom + prefetchMargin - (gl.gridTopY + originY);
        const float rowPitch = tileDip + gap;
        const int firstRow = (std::max)(0, static_cast<int>(std::floor(firstRowOffset / rowPitch)));
        const int lastRow = (std::min)(gl.rows - 1, static_cast<int>(std::floor(lastRowOffset / rowPitch)));

        for (int row = firstRow; row <= lastRow; ++row) {
            for (int col = 0; col < gridCols_; ++col) {
                const size_t localIdx = static_cast<size_t>(row) * static_cast<size_t>(gridCols_) +
                                        static_cast<size_t>(col);
                if (localIdx >= grp.itemCount) {
                    break;
                }
                const size_t itemIdx = grp.startItemIndex + localIdx;
                const ExplorerFileItem& item = items_[itemIdx];

                const float tx = leftBase + static_cast<float>(col) * (tileDip + gap);
                const float ty = gl.gridTopY + static_cast<float>(row) * rowPitch + originY;
                const D2D1_RECT_F tileR = D2D1::RectF(tx, ty, tx + tileDip, ty + tileDip);

                const bool visibleOnScreen = RectIntersectsY(tileR, gridViewport_.top, gridViewport_.bottom);

                // Fetch or prefetch thumbnail (strictly cloud-placeholder safe:
                // dehydrated placeholders carry FILE_ATTRIBUTE_OFFLINE so ThumbnailCache
                // enforces SIIGBF_INCACHEONLY and never hydrates OneDrive files).
                ComPtr<ID2D1Bitmap1> thumbBmp;
                bool hasThumb = false;
                if (thumbnailCache != nullptr) {
                    hasThumb = thumbnailCache->Get(ctx, item.fullPath, targetPx, &thumbBmp) && thumbBmp != nullptr;
                    if (!hasThumb) {
                        const uint32_t safeAttrs = item.isCloudPlaceholder
                            ? (item.attributes | FILE_ATTRIBUTE_OFFLINE)
                            : item.attributes;
                        thumbnailCache->Prefetch(item.fullPath, targetPx, safeAttrs);
                    }
                }

                if (!visibleOnScreen) {
                    continue;
                }

                const bool isSelected = (selectedIndex_ == static_cast<int>(itemIdx));
                const bool isHovered = (hovered_.kind == HitKind::Tile && hovered_.index == static_cast<int>(itemIdx));
                const bool isPressed = (pressed_.kind == HitKind::Tile && pressed_.index == static_cast<int>(itemIdx));

                // Tile background surface.
                UiFillRoundedRect(ctx, tileR, renderer.SolidBrush(theme.cardFill), UiMetrics::kRadiusSurface);

                // Thumbnail or fallback icon.
                const D2D1_RECT_F mediaR = D2D1::RectF(tileR.left + 2.0f, tileR.top + 2.0f,
                                                       tileR.right - 2.0f, tileR.bottom - 2.0f);
                if (hasThumb) {
                    const D2D1_SIZE_F bmpSize = thumbBmp->GetSize();
                    const D2D1_RECT_F srcR = ComputeCenterCropSourceRect(
                        bmpSize, RectWidth(mediaR), RectHeight(mediaR));
                    ctx->DrawBitmap(thumbBmp.Get(), mediaR, 1.0f,
                                    D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &srcR);
                } else {
                    UiFillRoundedRect(ctx, mediaR, renderer.SolidBrush(theme.surfaceSubtle),
                                      UiMetrics::kRadiusSmall);
                    bool drewFallbackIcon = false;
                    if (iconCache != nullptr) {
                        ComPtr<ID2D1Bitmap1> fileIcon;
                        const std::wstring iconKey = IconKeyForExtension(item.extension);
                        if (iconCache->Get(ctx, iconKey, &fileIcon) && fileIcon) {
                            const float iconSide = 32.0f;
                            const float ix = tileR.left + (tileDip - iconSide) * 0.5f;
                            const float iy = tileR.top + (tileDip - iconSide) * 0.5f;
                            ctx->DrawBitmap(fileIcon.Get(), D2D1::RectF(ix, iy, ix + iconSide, iy + iconSide),
                                            1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                            drewFallbackIcon = true;
                        } else {
                            iconCache->Prefetch(iconKey);
                        }
                    }
                    if (!drewFallbackIcon) {
                        DrawClippedLiteral(ctx, icon24Fmt, kGlyphPictures, tileR,
                                           renderer.SolidBrush(theme.textTertiary));
                    }
                }

                // Hover/press subtle scrim.
                if (isPressed) {
                    UiFillRoundedRect(ctx, tileR, renderer.SolidBrush(theme.pressOverlay), UiMetrics::kRadiusSurface);
                } else if (isHovered && !isSelected) {
                    UiFillRoundedRect(ctx, tileR, renderer.SolidBrush(theme.hoverOverlay), UiMetrics::kRadiusSurface);
                }

                // Cloud placeholder badge (top-right) when online-only.
                if (item.isCloudPlaceholder) {
                    const D2D1_RECT_F cloudR = D2D1::RectF(tileR.right - 26.0f, tileR.top + 6.0f,
                                                           tileR.right - 6.0f, tileR.top + 24.0f);
                    D2D1_COLOR_F badgeBg = theme.surfaceElevated;
                    if (!UiSystemHighContrast()) {
                        badgeBg.a = 0.86f;
                    }
                    UiFillRoundedRect(ctx, cloudR, renderer.SolidBrush(badgeBg), UiMetrics::kRadiusControl);
                    DrawClippedLiteral(ctx, icon12Fmt, kGlyphCloud, cloudR, renderer.SolidBrush(theme.info));
                }

                // Selection checkmark badge (top-left) on selected or hovered tiles.
                if (isSelected || isHovered) {
                    const D2D1_RECT_F checkR = D2D1::RectF(tileR.left + 7.0f, tileR.top + 7.0f,
                                                           tileR.left + 25.0f, tileR.top + 25.0f);
                    if (isSelected) {
                        UiFillRoundedRect(ctx, checkR, renderer.SolidBrush(theme.accent), 4.0f);
                        DrawClippedLiteral(ctx, icon12Fmt, kGlyphCheck, checkR,
                                           renderer.SolidBrush(theme.textOnAccent));
                    } else {
                        D2D1_COLOR_F checkBg = theme.surfaceElevated;
                        if (!UiSystemHighContrast()) {
                            checkBg.a = 0.78f;
                        }
                        UiFillRoundedRect(ctx, checkR, renderer.SolidBrush(checkBg), 4.0f);
                        UiDrawRoundedRect(ctx, checkR, renderer.SolidBrush(theme.border), 4.0f, 1.0f);
                    }
                }

                // Subtle filename caption bar on hover or selection.
                if (isHovered || isSelected) {
                    const D2D1_RECT_F capBg = D2D1::RectF(tileR.left + 4.0f, tileR.bottom - 26.0f,
                                                          tileR.right - 4.0f, tileR.bottom - 4.0f);
                    D2D1_COLOR_F scrim = theme.surfaceElevated;
                    if (!UiSystemHighContrast()) {
                        scrim.a = 0.88f;
                    }
                    UiFillRoundedRect(ctx, capBg, renderer.SolidBrush(scrim), UiMetrics::kRadiusControl);
                    const D2D1_RECT_F capTxt = D2D1::RectF(capBg.left + 6.0f, capBg.top,
                                                           capBg.right - 6.0f, capBg.bottom);
                    DrawClippedText(ctx, captionFmt, item.name, capTxt, renderer.SolidBrush(theme.text));
                }

                // Tile outline border (2 DIP accent when selected).
                if (isSelected) {
                    UiDrawRoundedRect(ctx, tileR, renderer.SolidBrush(theme.accent),
                                      UiMetrics::kRadiusSurface, 2.0f);
                } else {
                    UiDrawRoundedRect(ctx, tileR, renderer.SolidBrush(theme.cardStroke),
                                      UiMetrics::kRadiusSurface, 1.0f);
                }
            }
        }
    }

    scrollbar_.Render(ctx, renderer, theme);
    ctx->PopAxisAlignedClip();
}

GalleryView::HitResult GalleryView::HitTest(float xDip, float yDip) const noexcept {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return {};
    }
    if (RectContainsPoint(topBarRect_, xDip, yDip)) {
        if (RectWidth(sourcePillRect_) > 0.0f && RectContainsPoint(sourcePillRect_, xDip, yDip)) {
            return {HitKind::SourcePill, -1};
        }
        if (RectContainsPoint(refreshButtonRect_, xDip, yDip)) {
            return {HitKind::RefreshButton, -1};
        }
        if (RectContainsPoint(sizeSmallRect_, xDip, yDip)) {
            return {HitKind::SizeSmall, -1};
        }
        if (RectContainsPoint(sizeMediumRect_, xDip, yDip)) {
            return {HitKind::SizeMedium, -1};
        }
        if (RectContainsPoint(sizeLargeRect_, xDip, yDip)) {
            return {HitKind::SizeLarge, -1};
        }
        return {};
    }

    if (!RectContainsPoint(gridViewport_, xDip, yDip) || scrollbar_.HitTestTrack(xDip, yDip)) {
        return {};
    }

    const float contentY = yDip - gridViewport_.top + scrollbar_.Offset();
    const float tileDip = TileDipSize();
    const float gap = 8.0f;
    const float leftBase = gridViewport_.left + gridLeftPadding_;
    if (xDip < leftBase) {
        return {};
    }
    const float colPitch = tileDip + gap;
    const float relX = xDip - leftBase;
    const int col = static_cast<int>(std::floor(relX / colPitch));
    if (col < 0 || col >= gridCols_) {
        return {};
    }
    if (relX - static_cast<float>(col) * colPitch > tileDip) {
        return {};
    }

    for (const auto& gl : groupLayouts_) {
        if (contentY < gl.gridTopY || contentY >= gl.bottomY) {
            continue;
        }
        const float relY = contentY - gl.gridTopY;
        const int row = static_cast<int>(std::floor(relY / colPitch));
        if (row < 0 || row >= gl.rows) {
            return {};
        }
        if (relY - static_cast<float>(row) * colPitch > tileDip) {
            return {};
        }
        const size_t localIdx = static_cast<size_t>(row) * static_cast<size_t>(gridCols_) +
                                static_cast<size_t>(col);
        const auto& grp = groups_[gl.groupIndex];
        if (localIdx < grp.itemCount) {
            return {HitKind::Tile, static_cast<int>(grp.startItemIndex + localIdx)};
        }
        return {};
    }
    return {};
}

bool GalleryView::OnMouseMove(float xDip, float yDip) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (scrollbar_.IsDragging()) {
        if (scrollbar_.OnMouseMove(xDip, yDip)) {
            NotifyRepaint();
        }
        return true;
    }
    bool dirty = scrollbar_.OnMouseMove(xDip, yDip);
    const HitResult next = HitTest(xDip, yDip);
    if (next.kind != hovered_.kind || next.index != hovered_.index) {
        hovered_ = next;
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty || RectContainsPoint(bounds_, xDip, yDip);
}

bool GalleryView::OnMouseLeave() {
    bool dirty = scrollbar_.OnMouseLeave();
    if (hovered_.kind != HitKind::None) {
        hovered_ = {};
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty;
}

bool GalleryView::OnLButtonDown(float xDip, float yDip, bool /*ctrlDown*/, bool /*shiftDown*/) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (scrollbar_.OnLButtonDown(xDip, yDip)) {
        NotifyRepaint();
        return true;
    }
    const HitResult hit = HitTest(xDip, yDip);
    pressed_ = hit;
    switch (hit.kind) {
        case HitKind::SourcePill:
            if (customSourceFolders_.empty()) {
                SetIncludeDownloads(!includeDownloads_);
            } else {
                StartRefresh();
            }
            return true;
        case HitKind::RefreshButton:
            StartRefresh();
            return true;
        case HitKind::SizeSmall:
            SetTileSize(GalleryTileSize::Small);
            return true;
        case HitKind::SizeMedium:
            SetTileSize(GalleryTileSize::Medium);
            return true;
        case HitKind::SizeLarge:
            SetTileSize(GalleryTileSize::Large);
            return true;
        case HitKind::Tile:
            SelectTile(hit.index, false);
            return true;
        case HitKind::None:
            if (RectContainsPoint(gridViewport_, xDip, yDip)) {
                ClearSelection();
            }
            return true;
    }
    return false;
}

bool GalleryView::OnLButtonUp(float /*xDip*/, float /*yDip*/) {
    bool dirty = scrollbar_.OnLButtonUp();
    if (pressed_.kind != HitKind::None) {
        pressed_ = {};
        dirty = true;
    }
    if (dirty) {
        NotifyRepaint();
    }
    return dirty;
}

bool GalleryView::OnLButtonDblClk(float xDip, float yDip) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(gridViewport_, xDip, yDip) || scrollbar_.HitTestTrack(xDip, yDip)) {
        return false;
    }
    const HitResult hit = HitTest(xDip, yDip);
    if (hit.kind == HitKind::Tile && hit.index >= 0 && static_cast<size_t>(hit.index) < items_.size()) {
        SelectTile(hit.index, false);
        if (callbacks_.onOpenFile) {
            callbacks_.onOpenFile(items_[static_cast<size_t>(hit.index)].fullPath);
        }
        return true;
    }
    return false;
}

bool GalleryView::OnRButtonUp(float xDip, float yDip, POINT screenPt) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(gridViewport_, xDip, yDip)) {
        return false;
    }
    const HitResult hit = HitTest(xDip, yDip);
    if (hit.kind == HitKind::Tile && hit.index >= 0 && static_cast<size_t>(hit.index) < items_.size()) {
        SelectTile(hit.index, false);
        if (callbacks_.onContextMenu) {
            callbacks_.onContextMenu(items_[static_cast<size_t>(hit.index)].fullPath, screenPt);
        }
        return true;
    }
    return false;
}

bool GalleryView::OnMouseWheel(float xDip, float yDip, int wheelDelta) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (scrollbar_.ScrollByWheel(wheelDelta, 64.0f)) {
        NotifyRepaint();
        return true;
    }
    return false;
}

bool GalleryView::OnKeyDown(UINT vk) {
    if (layoutDirty_) {
        RebuildLayout();
    }
    if (items_.empty()) {
        return false;
    }

    switch (vk) {
        case VK_SPACE:
            if (selectedIndex_ >= 0 && static_cast<size_t>(selectedIndex_) < items_.size()) {
                if (callbacks_.onQuickLook) {
                    callbacks_.onQuickLook(items_[static_cast<size_t>(selectedIndex_)]);
                }
                return true;
            }
            return false;
        case VK_RETURN:
            if (selectedIndex_ >= 0 && static_cast<size_t>(selectedIndex_) < items_.size()) {
                if (callbacks_.onOpenFile) {
                    callbacks_.onOpenFile(items_[static_cast<size_t>(selectedIndex_)].fullPath);
                }
                return true;
            }
            return false;
        case VK_LEFT:
            MoveSelectionHorizontal(-1);
            return true;
        case VK_RIGHT:
            MoveSelectionHorizontal(1);
            return true;
        case VK_UP:
            MoveSelectionVertical(-1);
            return true;
        case VK_DOWN:
            MoveSelectionVertical(1);
            return true;
        case VK_HOME:
            SelectTile(0, true);
            return true;
        case VK_END:
            SelectTile(static_cast<int>(items_.size()) - 1, true);
            return true;
        case VK_PRIOR:
            if (scrollbar_.ScrollBy(-RectHeight(gridViewport_) * 0.85f)) {
                NotifyRepaint();
            }
            return true;
        case VK_NEXT:
            if (scrollbar_.ScrollBy(RectHeight(gridViewport_) * 0.85f)) {
                NotifyRepaint();
            }
            return true;
        default:
            return false;
    }
}

void GalleryView::SelectTile(int index, bool ensureVisible) {
    if (index < 0 || static_cast<size_t>(index) >= items_.size()) {
        ClearSelection();
        return;
    }
    const bool changed = (selectedIndex_ != index);
    selectedIndex_ = index;
    if (ensureVisible) {
        const D2D1_RECT_F tileRect = TileContentRect(static_cast<size_t>(index));
        if (RectHeight(tileRect) > 0.0f) {
            scrollbar_.EnsureVisible(tileRect.top, tileRect.bottom, 16.0f);
        }
    }
    if (changed && callbacks_.onSelectionChanged) {
        callbacks_.onSelectionChanged(SelectedItem());
    }
    NotifyRepaint();
}

void GalleryView::MoveSelectionHorizontal(int delta) {
    if (items_.empty()) {
        return;
    }
    if (selectedIndex_ < 0) {
        SelectTile(0, true);
        return;
    }
    const int next = std::clamp(selectedIndex_ + delta, 0, static_cast<int>(items_.size()) - 1);
    SelectTile(next, true);
}

void GalleryView::MoveSelectionVertical(int rowDelta) {
    if (items_.empty()) {
        return;
    }
    if (selectedIndex_ < 0) {
        SelectTile(0, true);
        return;
    }

    // Locate current group, row, and column.
    const size_t curIdx = static_cast<size_t>(selectedIndex_);
    size_t curGroup = 0;
    size_t curLocal = 0;
    for (size_t g = 0; g < groups_.size(); ++g) {
        if (curIdx >= groups_[g].startItemIndex &&
            curIdx < groups_[g].startItemIndex + groups_[g].itemCount) {
            curGroup = g;
            curLocal = curIdx - groups_[g].startItemIndex;
            break;
        }
    }

    const int cols = (std::max)(1, gridCols_);
    const int curRow = static_cast<int>(curLocal) / cols;
    const int curCol = static_cast<int>(curLocal) % cols;
    const int grpRows = static_cast<int>((groups_[curGroup].itemCount + static_cast<size_t>(cols) - 1) /
                                         static_cast<size_t>(cols));

    const int targetRow = curRow + rowDelta;
    if (targetRow >= 0 && targetRow < grpRows) {
        const size_t desiredLocal = static_cast<size_t>(targetRow) * static_cast<size_t>(cols) +
                                    static_cast<size_t>(curCol);
        const size_t clampedLocal = (std::min)(desiredLocal, groups_[curGroup].itemCount - 1);
        SelectTile(static_cast<int>(groups_[curGroup].startItemIndex + clampedLocal), true);
        return;
    }

    if (rowDelta < 0 && curGroup > 0) {
        const auto& prevGrp = groups_[curGroup - 1];
        const int prevRows = static_cast<int>((prevGrp.itemCount + static_cast<size_t>(cols) - 1) /
                                              static_cast<size_t>(cols));
        const size_t desiredLocal = static_cast<size_t>(prevRows - 1) * static_cast<size_t>(cols) +
                                    static_cast<size_t>(curCol);
        const size_t clampedLocal = (std::min)(desiredLocal, prevGrp.itemCount - 1);
        SelectTile(static_cast<int>(prevGrp.startItemIndex + clampedLocal), true);
    } else if (rowDelta > 0 && curGroup + 1 < groups_.size()) {
        const auto& nextGrp = groups_[curGroup + 1];
        const size_t clampedLocal = (std::min)(static_cast<size_t>(curCol), nextGrp.itemCount - 1);
        SelectTile(static_cast<int>(nextGrp.startItemIndex + clampedLocal), true);
    }
}

std::optional<ExplorerFileItem> GalleryView::SelectedItem() const {
    if (selectedIndex_ < 0 || static_cast<size_t>(selectedIndex_) >= items_.size()) {
        return std::nullopt;
    }
    return items_[static_cast<size_t>(selectedIndex_)];
}

std::wstring GalleryView::SelectedPath() const {
    if (selectedIndex_ < 0 || static_cast<size_t>(selectedIndex_) >= items_.size()) {
        return L"";
    }
    return items_[static_cast<size_t>(selectedIndex_)].fullPath;
}

void GalleryView::ClearSelection() {
    if (selectedIndex_ == -1) {
        return;
    }
    selectedIndex_ = -1;
    if (callbacks_.onSelectionChanged) {
        callbacks_.onSelectionChanged(std::nullopt);
    }
    NotifyRepaint();
}

void GalleryView::NotifyRepaint() {
    if (callbacks_.onRequestRepaint) {
        callbacks_.onRequestRepaint();
    }
}

} // namespace ffui
