// FastFiles UI design tokens — the single source of truth for colors,
// typography, and metrics across the shell (Direct2D surfaces and Win32
// chrome). All UI surfaces should source their palette from GetUiTheme()
// instead of file-local literals, so dark/light themes stay coherent.
//
// Windows 11 23H2 / 24H2 Fluent 2 Mica Alt design system: neutral charcoal
// dark and crisp Fluent 2 light elevation rungs over tabbed Mica Alt, paired
// with disciplined Windows accent colors and strong WCAG contrast.
#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <uxtheme.h>
#include <mutex>
#include <vector>

namespace ffui {

struct UiTheme {
    // Surfaces
    D2D1_COLOR_F background;     // column/canvas background
    D2D1_COLOR_F surface;        // panels, details pane
    D2D1_COLOR_F border;         // borders and dividers
    // Text
    D2D1_COLOR_F text;           // primary text
    D2D1_COLOR_F textSecondary;  // muted/secondary text
    D2D1_COLOR_F textOnAccent;   // text painted on the accent (selection)
    // Accent / selection
    D2D1_COLOR_F accent;         // selection, focus, links
    D2D1_COLOR_F accentHover;    // hover variant
    // Glyphs
    D2D1_COLOR_F folderGlyph;
    D2D1_COLOR_F fileGlyph;
    // Status
    D2D1_COLOR_F error;
    D2D1_COLOR_F badgeActiveBg;
    D2D1_COLOR_F badgeActiveText;
    D2D1_COLOR_F badgeDegradedBg;
    D2D1_COLOR_F badgeDegradedText;
    D2D1_COLOR_F treemapCalculating;
    // Search edit (Win32-custom-painted)
    D2D1_COLOR_F searchBorder;
    D2D1_COLOR_F searchText;
    D2D1_COLOR_F searchPlaceholder;
    // Surface hierarchy and interaction overlays. Alpha-bearing tokens are
    // consumed as-is by Direct2D and composited for GDI owner-drawn chrome.
    D2D1_COLOR_F surfaceElevated;  // dialogs, details cards, elevated panels
    D2D1_COLOR_F surfaceSubtle;    // active tabs, wells, quiet grouped regions
    D2D1_COLOR_F hoverOverlay;     // restrained pointer feedback
    D2D1_COLOR_F pressOverlay;     // immediate stronger pointer feedback
    D2D1_COLOR_F selectionSoft;    // inactive/unfocused selection
    D2D1_COLOR_F dividerSubtle;    // hairline structural separator
    D2D1_COLOR_F focusStroke;      // keyboard focus ring
    // Semantic extensions. Status colors must always be paired with a non-color
    // cue at call sites — icon/text/shape — never used as the sole carrier.
    D2D1_COLOR_F textTertiary;
    D2D1_COLOR_F textDisabled;
    D2D1_COLOR_F success;
    D2D1_COLOR_F warning;
    D2D1_COLOR_F info;
    D2D1_COLOR_F dropTargetStroke;
    // Windows 11 Fluent 2 Mica Alt elevation rungs & Explorer semantic tokens.
    D2D1_COLOR_F micaFallback;        // opaque fallback when Mica Alt unavailable
    D2D1_COLOR_F micaPlate;           // Rung 1: active tab, nav bar, command bar, status bar
    D2D1_COLOR_F micaPlateOpaque;     // flattened Rung 1 fallback when Mica off
    D2D1_COLOR_F contentLayer;        // Rung 2: crisp readable main canvas over Mica Alt
    D2D1_COLOR_F contentLayerOpaque;  // flattened Rung 2 fallback when Mica off
    D2D1_COLOR_F cardFill;            // Rung 3: Home / Drive / Details cards
    D2D1_COLOR_F cardStroke;          // Rung 3 hairline card border
    D2D1_COLOR_F controlFill;         // subtle resting control surface
    D2D1_COLOR_F controlHover;        // control hover surface
    D2D1_COLOR_F controlPress;        // control pressed surface
    D2D1_COLOR_F controlStroke;       // control outline stroke
    D2D1_COLOR_F inputActiveBg;       // focused address / search input fill
    D2D1_COLOR_F tabActiveFill;       // active tab fill (matches micaPlate)
    D2D1_COLOR_F tabInactiveHover;    // inactive tab hover highlight
    D2D1_COLOR_F selectionFill;       // Fluent 2 tinted row/item selection fill
    D2D1_COLOR_F selectionStroke;     // Fluent 2 selection outline
    D2D1_COLOR_F closeHoverBg;        // window caption close hover red
    D2D1_COLOR_F driveBarNormal;      // drive usage bar (<75%)
    D2D1_COLOR_F driveBarCaution;     // drive usage bar (75%-90%)
    D2D1_COLOR_F driveBarCritical;    // drive usage bar (>90%)
};

// Windows 11 23H2 / 24H2 Fluent 2 palette with WCAG-verified contrast across
// dark and light modes. The two modes share the same semantic hierarchy.
inline UiTheme GetUiTheme(bool dark) {
    UiTheme t{};
    if (dark) {
        // Authentic Windows 11 Fluent 2 neutral charcoal dark hierarchy.
        t.background         = D2D1::ColorF(0x191919);
        t.surface            = D2D1::ColorF(0x202020);
        t.border             = D2D1::ColorF(0x3D3D3D);
        t.text               = D2D1::ColorF(0xFFFFFF);
        t.textSecondary      = D2D1::ColorF(0xC8C8C8);
        t.textOnAccent       = D2D1::ColorF(0x000000);
        t.accent             = D2D1::ColorF(0x60CDFF);
        t.accentHover        = D2D1::ColorF(0x76D4FF);
        t.folderGlyph        = D2D1::ColorF(0x60CDFF);
        t.fileGlyph          = D2D1::ColorF(0xC8C8C8);
        t.error              = D2D1::ColorF(0xFF99A4);
        t.badgeActiveBg      = D2D1::ColorF(0x183525);
        t.badgeActiveText    = D2D1::ColorF(0x6CCB5F);
        t.badgeDegradedBg    = D2D1::ColorF(0x3D3112);
        t.badgeDegradedText  = D2D1::ColorF(0xFCE100);
        t.treemapCalculating = D2D1::ColorF(0x4A3B14);
        t.searchBorder       = D2D1::ColorF(0x484848);
        t.searchText         = D2D1::ColorF(0xFFFFFF);
        t.searchPlaceholder  = D2D1::ColorF(0xA6A6A6);
        t.surfaceElevated    = D2D1::ColorF(0x2C2C2C);
        t.surfaceSubtle      = D2D1::ColorF(0x242424);
        t.hoverOverlay       = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.060f);
        t.pressOverlay       = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.100f);
        t.selectionSoft      = D2D1::ColorF(0x60CDFF, 0.16f);
        t.dividerSubtle      = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.084f);
        t.focusStroke        = D2D1::ColorF(0x60CDFF);
        t.textTertiary       = D2D1::ColorF(0x9E9E9E);
        t.textDisabled       = D2D1::ColorF(0x787878);
        t.success            = D2D1::ColorF(0x6CCB5F);
        t.warning            = D2D1::ColorF(0xFCE100);
        t.info               = D2D1::ColorF(0x60CDFF);
        t.dropTargetStroke   = D2D1::ColorF(0x60CDFF);
        // Fluent 2 Mica Alt rungs & Explorer tokens (dark)
        t.micaFallback       = D2D1::ColorF(0x0A0A0A);
        t.micaPlate          = D2D1::ColorF(0x3A3A3A, 0.45f);
        t.micaPlateOpaque    = D2D1::ColorF(0x202020);
        t.contentLayer       = D2D1::ColorF(0x262626, 0.72f);
        t.contentLayerOpaque = D2D1::ColorF(0x1E1E1E);
        t.cardFill           = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f);
        t.cardStroke         = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.075f);
        t.controlFill        = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.060f);
        t.controlHover       = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.085f);
        t.controlPress       = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.035f);
        t.controlStroke      = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.080f);
        t.inputActiveBg      = D2D1::ColorF(0x1C1C1C, 0.88f);
        t.tabActiveFill      = t.micaPlate;
        t.tabInactiveHover   = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.060f);
        t.selectionFill      = D2D1::ColorF(0x60CDFF, 0.16f);
        t.selectionStroke    = D2D1::ColorF(0x60CDFF, 0.45f);
        t.closeHoverBg       = D2D1::ColorF(0xC42B1C);
        t.driveBarNormal     = D2D1::ColorF(0x60CDFF);
        t.driveBarCaution    = D2D1::ColorF(0xFCE100);
        t.driveBarCritical   = D2D1::ColorF(0xFF6B70);
    } else {
        // Crisp Windows 11 Fluent 2 light hierarchy.
        t.background         = D2D1::ColorF(0xF3F3F3);
        t.surface            = D2D1::ColorF(0xFFFFFF);
        t.border             = D2D1::ColorF(0xDCDCDC);
        t.text               = D2D1::ColorF(0x1A1A1A);
        t.textSecondary      = D2D1::ColorF(0x5C5C5C);
        t.textOnAccent       = D2D1::ColorF(0xFFFFFF);
        t.accent             = D2D1::ColorF(0x005FB8);
        t.accentHover        = D2D1::ColorF(0x0052A3);
        t.folderGlyph        = D2D1::ColorF(0x005FB8);
        t.fileGlyph          = D2D1::ColorF(0x5C5C5C);
        t.error              = D2D1::ColorF(0xC42B1C);
        t.badgeActiveBg      = D2D1::ColorF(0xDFF6DD);
        t.badgeActiveText    = D2D1::ColorF(0x0F7B0F);
        t.badgeDegradedBg    = D2D1::ColorF(0xFFF4CE);
        t.badgeDegradedText  = D2D1::ColorF(0x835B00);
        t.treemapCalculating = D2D1::ColorF(0xFFF4CE);
        t.searchBorder       = D2D1::ColorF(0xCCCCCC);
        t.searchText         = D2D1::ColorF(0x1A1A1A);
        t.searchPlaceholder  = D2D1::ColorF(0x616161);
        t.surfaceElevated    = D2D1::ColorF(0xFFFFFF);
        t.surfaceSubtle      = D2D1::ColorF(0xEAEAEA);
        t.hoverOverlay       = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.038f);
        t.pressOverlay       = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.068f);
        t.selectionSoft      = D2D1::ColorF(0x005FB8, 0.11f);
        t.dividerSubtle      = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.058f);
        t.focusStroke        = D2D1::ColorF(0x005FB8);
        t.textTertiary       = D2D1::ColorF(0x6B6B6B);
        t.textDisabled       = D2D1::ColorF(0x9E9E9E);
        t.success            = D2D1::ColorF(0x0F7B0F);
        t.warning            = D2D1::ColorF(0x9D5D00);
        t.info               = D2D1::ColorF(0x005FB8);
        t.dropTargetStroke   = D2D1::ColorF(0x005FB8);
        // Fluent 2 Mica Alt rungs & Explorer tokens (light)
        t.micaFallback       = D2D1::ColorF(0xDADADA);
        t.micaPlate          = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.70f);
        t.micaPlateOpaque    = D2D1::ColorF(0xF4F4F4);
        t.contentLayer       = D2D1::ColorF(0xFCFCFC, 0.86f);
        t.contentLayerOpaque = D2D1::ColorF(0xFFFFFF);
        t.cardFill           = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.80f);
        t.cardStroke         = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.065f);
        t.controlFill        = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f);
        t.controlHover       = D2D1::ColorF(0xF9F9F9, 0.55f);
        t.controlPress       = D2D1::ColorF(0xF9F9F9, 0.35f);
        t.controlStroke      = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.080f);
        t.inputActiveBg      = D2D1::ColorF(0xFFFFFF);
        t.tabActiveFill      = t.micaPlate;
        t.tabInactiveHover   = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f);
        t.selectionFill      = D2D1::ColorF(0x005FB8, 0.11f);
        t.selectionStroke    = D2D1::ColorF(0x005FB8, 0.40f);
        t.closeHoverBg       = D2D1::ColorF(0xC42B1C);
        t.driveBarNormal     = D2D1::ColorF(0x0078D4);
        t.driveBarCaution    = D2D1::ColorF(0xD88A00);
        t.driveBarCritical   = D2D1::ColorF(0xC42B1C);
    }
    return t;
}

// Centralized layout metrics. All values are in DIPs (96-DPI units); callers
// that position Win32 controls in physical pixels multiply by UiDpiScale().
namespace UiMetrics {
constexpr float kChromeHeight = 72.0f;
constexpr float kColumnWidth = 240.0f;
constexpr float kRowHeight = 38.0f;
constexpr float kBadgeHeight = 28.0f;
constexpr float kControlHeight = 32.0f;
// fit-native-command-palette-to-results: maximum envelope; sparse lists shrink
// inside it while the query keeps the same anchor.
constexpr float kPaletteWidth = 560.0f;
constexpr float kPaletteMaxHeight = 360.0f;
constexpr float kPaletteMargin = 20.0f;
constexpr float kPaletteVerticalClearance = 80.0f;
constexpr float kPaletteQueryExtraHeight = 6.0f;
// Corner radii: small geometry keeps a desktop-tool character; pills are
// reserved for semantically pill-shaped chips.
constexpr float kRadiusSmall = 6.0f;
constexpr float kRadiusMedium = 8.0f;
// Spacing scale (DIPs)
constexpr float kSpaceXxs = 2.0f;
constexpr float kSpaceXs = 4.0f;
constexpr float kSpaceS = 8.0f;
constexpr float kSpaceSm = 12.0f;
constexpr float kSpaceM = 16.0f;
constexpr float kSpaceL = 24.0f;
constexpr float kSpaceXl = 32.0f;
// Content (DIPs)
constexpr float kIconSize = 16.0f;
constexpr float kIconSizeLg = 20.0f;
constexpr float kTargetMinSize = 28.0f;
constexpr float kRadiusField = 7.0f;
// Typography ramp (DIPs)
constexpr float kFontSizeCaption = 12.0f;
constexpr float kFontSizeBody = 14.0f;
constexpr float kFontSizeSubtitle = 16.0f;
constexpr float kFontSizeTitle = 20.0f;
constexpr float kFontSizeLargeTitle = 28.0f;
// Windows 11 Explorer shell chrome & canvas metrics (DIPs)
constexpr float kTabBarHeight = 40.0f;
constexpr float kTabBarHeightMaximized = 32.0f;
constexpr float kNavBarHeight = 44.0f;
constexpr float kCommandBarHeight = 44.0f;
constexpr float kStatusBarHeight = 28.0f;
constexpr float kSidebarDefaultWidth = 240.0f;
constexpr float kDetailsPaneDefaultWidth = 300.0f;
constexpr float kExplorerRowHeight = 34.0f;
constexpr float kExplorerHeaderHeight = 32.0f;
constexpr float kRadiusControl = 4.0f;
constexpr float kRadiusSurface = 8.0f;
}  // namespace UiMetrics

enum class UiTypeRole { Caption, Body, BodyStrong, Subtitle, PageTitle, LargeTitle };

inline float UiTypeSize(UiTypeRole role) {
    switch (role) {
        case UiTypeRole::Caption: return UiMetrics::kFontSizeCaption;
        case UiTypeRole::BodyStrong:
        case UiTypeRole::Body: return UiMetrics::kFontSizeBody;
        case UiTypeRole::Subtitle: return UiMetrics::kFontSizeSubtitle;
        case UiTypeRole::PageTitle: return UiMetrics::kFontSizeTitle;
        case UiTypeRole::LargeTitle: return UiMetrics::kFontSizeLargeTitle;
    }
    return UiMetrics::kFontSizeBody;
}

inline bool UiTypeSemibold(UiTypeRole role) {
    switch (role) {
        case UiTypeRole::BodyStrong:
        case UiTypeRole::Subtitle:
        case UiTypeRole::PageTitle:
        case UiTypeRole::LargeTitle: return true;
        default: return false;
    }
}

// One coherent density structure so row height, command targets, icon size,
// and list rhythm never drift into unrelated per-file constants.
enum class UiDensityProfile { Compact, Comfortable };

struct UiDensity {
    float rowHeight;
    float controlHeight;
    float iconSize;
    float rowGap;
    float commandGap;
};

inline UiDensity GetUiDensity(UiDensityProfile profile) {
    if (profile == UiDensityProfile::Comfortable) {
        return {/*rowHeight=*/44.0f, /*controlHeight=*/36.0f, /*iconSize=*/20.0f,
                /*rowGap=*/8.0f, /*commandGap=*/8.0f};
    }
    return {/*rowHeight=*/UiMetrics::kRowHeight, /*controlHeight=*/UiMetrics::kControlHeight,
            /*iconSize=*/UiMetrics::kIconSize, /*rowGap=*/UiMetrics::kSpaceXs,
            /*commandGap=*/UiMetrics::kSpaceXs};
}

inline UiDensityProfile gUiDensityProfile = UiDensityProfile::Compact;

enum class UiVisualState {
    Rest,
    Hover,
    Pressed,
    Focused,
    SelectedFocused,
    SelectedUnfocused,
    Disabled,
    Busy,
    DropTarget,
};

// Returns the current DPI scale factor (1.0 at 96 DPI). Uses the system DPI as
// the process-wide fallback; per-window shell layout carries explicit DPI where
// geometry depends on monitor transitions.
inline float UiDpiScale() {
    UINT dpi = 96;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using GetDpiForSystemFn = UINT(WINAPI*)();
        auto getDpi = reinterpret_cast<GetDpiForSystemFn>(GetProcAddress(user32, "GetDpiForSystem"));
        if (getDpi) {
            dpi = getDpi();
        }
    }
    return static_cast<float>(dpi) / 96.0f;
}

// Per-window DPI scale factor (1.0 at 96 DPI) for multi-monitor heterogeneous
// DPI correctness (FF-P1-28). Falls back to UiDpiScale() when hwnd is null or
// GetDpiForWindow is unavailable.
inline float UiDpiScaleForWindow(HWND hwnd) {
    if (hwnd != nullptr && IsWindow(hwnd)) {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (user32) {
            using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
            auto getDpi = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(user32, "GetDpiForWindow"));
            if (getDpi) {
                const UINT dpi = getDpi(hwnd);
                if (dpi != 0) {
                    return static_cast<float>(dpi) / 96.0f;
                }
            }
        }
    }
    return UiDpiScale();
}

inline float UiScale(float dipValue) { return dipValue * UiDpiScale(); }
inline float UiScaleForWindow(HWND hwnd, float dipValue) { return dipValue * UiDpiScaleForWindow(hwnd); }

inline COLORREF ToColorRef(D2D1_COLOR_F color) {
    auto clampByte = [](float channel) -> BYTE {
        if (channel < 0.0f) channel = 0.0f;
        if (channel > 1.0f) channel = 1.0f;
        return static_cast<BYTE>(static_cast<UINT>(channel * 255.0f + 0.5f));
    };
    return RGB(clampByte(color.r), clampByte(color.g), clampByte(color.b));
}

inline bool gUiDarkTheme = false;

inline bool UiSystemHighContrast() {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != 0 &&
           (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

inline D2D1_COLOR_F ToD2DColor(COLORREF color) {
    return D2D1::ColorF(static_cast<float>(GetRValue(color)) / 255.0f,
                        static_cast<float>(GetGValue(color)) / 255.0f,
                        static_cast<float>(GetBValue(color)) / 255.0f, 1.0f);
}

// Queues same-parent child HWND repositions and commits them atomically via
// BeginDeferWindowPos / DeferWindowPos / EndDeferWindowPos. If any Win32 batch
// call fails, all queued moves fall back cleanly to SetWindowPos in order.
// Callers MUST ensure every HWND in one batch shares the same parent HWND.
class DeferredWindowPosBatch {
public:
    explicit DeferredWindowPosBatch(size_t reserveCount = 0) {
        if (reserveCount > 0) {
            moves_.reserve(reserveCount);
        }
    }

    void Add(HWND control, HWND insertAfter, int x, int y, int cx, int cy, UINT flags) {
        if (control == nullptr) return;
        moves_.push_back({control, insertAfter, x, y, cx, cy, flags});
    }

    void Add(HWND control, int x, int y, int cx, int cy, UINT flags = SWP_NOZORDER | SWP_NOACTIVATE) {
        Add(control, nullptr, x, y, cx, cy, flags);
    }

    void Commit() {
        if (moves_.empty()) return;
        HDWP hdwp = BeginDeferWindowPos(static_cast<int>(moves_.size()));
        if (hdwp != nullptr) {
            for (const auto& move : moves_) {
                HDWP next = DeferWindowPos(hdwp, move.control, move.insertAfter,
                                           move.x, move.y, move.cx, move.cy, move.flags);
                if (next == nullptr) {
                    hdwp = nullptr;
                    break;
                }
                hdwp = next;
            }
            if (hdwp != nullptr && EndDeferWindowPos(hdwp)) {
                moves_.clear();
                return;
            }
        }
        for (const auto& move : moves_) {
            SetWindowPos(move.control, move.insertAfter, move.x, move.y, move.cx, move.cy, move.flags);
        }
        moves_.clear();
    }

private:
    struct Move {
        HWND control;
        HWND insertAfter;
        int x;
        int y;
        int cx;
        int cy;
        UINT flags;
    };
    std::vector<Move> moves_;
};

// Probes IDWriteFontCollection once for Windows 11's "Segoe UI Variable Text",
// falling back to "Segoe UI Variable" and then "Segoe UI".
inline const wchar_t* ResolveUiTextFontFamily(IDWriteFactory* dwriteFactory = nullptr) {
    static const wchar_t* cachedFamily = nullptr;
    static std::once_flag probeOnce;
    std::call_once(probeOnce, [dwriteFactory]() {
        cachedFamily = L"Segoe UI";
        IDWriteFactory* factory = dwriteFactory;
        IDWriteFactory* ownedFactory = nullptr;
        if (factory == nullptr) {
            if (HMODULE dwriteDll = LoadLibraryExW(L"dwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                using DWriteCreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
                auto createFactory = reinterpret_cast<DWriteCreateFactoryFn>(
                    GetProcAddress(dwriteDll, "DWriteCreateFactory"));
                if (createFactory != nullptr) {
                    IUnknown* rawFactory = nullptr;
                    if (SUCCEEDED(createFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &rawFactory)) &&
                        rawFactory != nullptr) {
                        ownedFactory = static_cast<IDWriteFactory*>(rawFactory);
                        factory = ownedFactory;
                    }
                }
            }
        }
        if (factory != nullptr) {
            IDWriteFontCollection* collection = nullptr;
            if (SUCCEEDED(factory->GetSystemFontCollection(&collection, FALSE)) && collection != nullptr) {
                UINT32 index = 0;
                BOOL exists = FALSE;
                if (SUCCEEDED(collection->FindFamilyName(L"Segoe UI Variable Text", &index, &exists)) && exists) {
                    cachedFamily = L"Segoe UI Variable Text";
                } else if (SUCCEEDED(collection->FindFamilyName(L"Segoe UI Variable", &index, &exists)) && exists) {
                    cachedFamily = L"Segoe UI Variable";
                }
                collection->Release();
            }
        }
        if (ownedFactory != nullptr) {
            ownedFactory->Release();
        }
    });
    return cachedFamily;
}

// Reads Windows HKCU\Software\Microsoft\Windows\DWM AccentColor (ABGR DWORD)
// safely with contrast-preserving lift/darken and fallback to Fluent 2 defaults
// (#60CDFF dark / #005FB8 light).
inline D2D1_COLOR_F QuerySystemAccentColor(bool dark) {
    const D2D1_COLOR_F fallback = dark ? D2D1::ColorF(0x60CDFF) : D2D1::ColorF(0x005FB8);
    DWORD abgr = 0;
    DWORD dataSize = sizeof(abgr);
    const LONG status = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\DWM",
        L"AccentColor",
        RRF_RT_REG_DWORD,
        nullptr,
        &abgr,
        &dataSize);
    if (status != ERROR_SUCCESS || dataSize != sizeof(abgr) || (abgr & 0x00FFFFFFu) == 0u) {
        return fallback;
    }

    float r = static_cast<float>(abgr & 0xFFu) / 255.0f;
    float g = static_cast<float>((abgr >> 8u) & 0xFFu) / 255.0f;
    float b = static_cast<float>((abgr >> 16u) & 0xFFu) / 255.0f;

    const float luminance = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    if (dark && luminance < 0.35f) {
        // Lift dark primary accents toward white for legibility on dark charcoal.
        constexpr float kLift = 0.45f;
        r = r + (1.0f - r) * kLift;
        g = g + (1.0f - g) * kLift;
        b = b + (1.0f - b) * kLift;
    } else if (!dark && luminance > 0.65f) {
        // Deepen very bright accents for legibility on light Fluent surfaces.
        constexpr float kScale = 0.65f;
        r *= kScale;
        g *= kScale;
        b *= kScale;
    }
    return D2D1::ColorF(r, g, b, 1.0f);
}

// Probes IDWriteFontCollection once for Windows 11's "Segoe Fluent Icons"
// and falls back to "Segoe MDL2 Assets" on Windows 10 or stripped systems.
inline const wchar_t* ResolveUiIconFontFamily(IDWriteFactory* dwriteFactory = nullptr) {
    static const wchar_t* cachedFamily = nullptr;
    static std::once_flag probeOnce;
    std::call_once(probeOnce, [dwriteFactory]() {
        cachedFamily = L"Segoe MDL2 Assets";
        IDWriteFactory* factory = dwriteFactory;
        IDWriteFactory* ownedFactory = nullptr;
        if (factory == nullptr) {
            if (HMODULE dwriteDll = LoadLibraryExW(L"dwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                using DWriteCreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
                auto createFactory = reinterpret_cast<DWriteCreateFactoryFn>(
                    GetProcAddress(dwriteDll, "DWriteCreateFactory"));
                if (createFactory != nullptr) {
                    IUnknown* rawFactory = nullptr;
                    if (SUCCEEDED(createFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &rawFactory)) &&
                        rawFactory != nullptr) {
                        ownedFactory = static_cast<IDWriteFactory*>(rawFactory);
                        factory = ownedFactory;
                    }
                }
            }
        }
        if (factory != nullptr) {
            IDWriteFontCollection* collection = nullptr;
            if (SUCCEEDED(factory->GetSystemFontCollection(&collection, FALSE)) && collection != nullptr) {
                UINT32 index = 0;
                BOOL exists = FALSE;
                if (SUCCEEDED(collection->FindFamilyName(L"Segoe Fluent Icons", &index, &exists)) && exists) {
                    cachedFamily = L"Segoe Fluent Icons";
                }
                collection->Release();
            }
        }
        if (ownedFactory != nullptr) {
            ownedFactory->Release();
        }
    });
    return cachedFamily;
}

// Enables Windows 10 1903+ / Windows 11 dark-mode native popup menus and title
// bars safely via System32-only loading (DLL search-order hardening).
inline void EnableNativeDarkPopupMenus(bool dark) {
    static HMODULE uxtheme = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!uxtheme) return;
    using SetPreferredAppModeFn = int(WINAPI*)(int);
    using FlushMenuThemesFn = void(WINAPI*)();
    // Ordinal 135 = SetPreferredAppMode (1 = AllowDark, 2 = ForceDark, 0 = Default)
    // Ordinal 136 = FlushMenuThemes
    auto setPreferred = reinterpret_cast<SetPreferredAppModeFn>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(135)));
    auto flushMenus = reinterpret_cast<FlushMenuThemesFn>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(136)));
    if (setPreferred) {
        setPreferred(dark ? 2 : 0);
    }
    if (flushMenus) {
        flushMenus();
    }
}

inline void ApplyImmersiveDarkTitleBar(HWND hwnd, bool dark) {
    if (!hwnd || !IsWindow(hwnd)) return;
    static HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dwm) return;
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto setAttr = reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (!setAttr) return;
    const BOOL darkValue = dark ? TRUE : FALSE;
    // Attribute 20 on Win10 2004+/Win11, attribute 19 on Win10 1809-1909.
    if (FAILED(setAttr(hwnd, 20, &darkValue, sizeof(darkValue)))) {
        setAttr(hwnd, 19, &darkValue, sizeof(darkValue));
    }
    // Rounded corners on Windows 11 (DWMWA_WINDOW_CORNER_PREFERENCE = 33, DWMWCP_ROUND = 2).
    const DWORD cornerPref = 2;
    setAttr(hwnd, 33, &cornerPref, sizeof(cornerPref));
}

// Configures Windows 11 Mica Alt (DWMSBT_TABBEDWINDOW) backdrop on a top-level
// HWND via System32-only dwmapi.dll lookup. Returns true when OS Mica Alt /
// Mica backdrop + full-client frame extension succeeded (renderer should clear
// transparent), or false when unavailable or High Contrast is active (renderer
// paints opaque micaFallback).
inline bool ApplyMicaAltBackdrop(HWND hwnd, bool dark) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    static HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dwm) return false;
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    using DwmExtendFrameIntoClientAreaFn = HRESULT(WINAPI*)(HWND, const MARGINS*);
    auto setAttr = reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
    auto extendFrame = reinterpret_cast<DwmExtendFrameIntoClientAreaFn>(
        GetProcAddress(dwm, "DwmExtendFrameIntoClientArea"));
    if (!setAttr) return false;

    const BOOL darkValue = dark ? TRUE : FALSE;
    // DWMWA_USE_IMMERSIVE_DARK_MODE (20 on Win10 2004+/Win11, fallback 19).
    if (FAILED(setAttr(hwnd, 20, &darkValue, sizeof(darkValue)))) {
        setAttr(hwnd, 19, &darkValue, sizeof(darkValue));
    }
    // DWMWA_WINDOW_CORNER_PREFERENCE (33) = DWMWCP_ROUND (2).
    const DWORD cornerPref = 2;
    setAttr(hwnd, 33, &cornerPref, sizeof(cornerPref));

    if (UiSystemHighContrast()) {
        const DWORD backdropNone = 1; // DWMSBT_NONE
        setAttr(hwnd, 38, &backdropNone, sizeof(backdropNone));
        return false;
    }

    // DWMWA_SYSTEMBACKDROP_TYPE (38): 4 = DWMSBT_TABBEDWINDOW (Mica Alt),
    // fallback 2 = DWMSBT_MAINWINDOW (Mica), fallback undocumented 1029 (Win11 22000).
    bool backdropApplied = false;
    const DWORD micaAlt = 4;
    if (SUCCEEDED(setAttr(hwnd, 38, &micaAlt, sizeof(micaAlt)))) {
        backdropApplied = true;
    } else {
        const DWORD micaMain = 2;
        if (SUCCEEDED(setAttr(hwnd, 38, &micaMain, sizeof(micaMain)))) {
            backdropApplied = true;
        } else {
            const BOOL micaLegacy = TRUE;
            if (SUCCEEDED(setAttr(hwnd, 1029, &micaLegacy, sizeof(micaLegacy)))) {
                backdropApplied = true;
            }
        }
    }

    if (!backdropApplied || !extendFrame) {
        return false;
    }

    const MARGINS fullSheet{-1, -1, -1, -1};
    return SUCCEEDED(extendFrame(hwnd, &fullSheet));
}

// Harmonious category accent palette for Storage Analysis Treemap tiles.
inline D2D1_COLOR_F UiCategoryTileColor(const wchar_t* categoryId, bool dark) {
    if (!categoryId || categoryId[0] == L'\0') {
        return dark ? D2D1::ColorF(0x283242) : D2D1::ColorF(0xDCE4F0);
    }
    auto eq = [&](const wchar_t* name) { return _wcsicmp(categoryId, name) == 0; };
    if (eq(L"video") || eq(L"videos"))          return dark ? D2D1::ColorF(0x6E2B3E) : D2D1::ColorF(0xF8B4C4);
    if (eq(L"image") || eq(L"images"))          return dark ? D2D1::ColorF(0x4D3175) : D2D1::ColorF(0xD8C2F8);
    if (eq(L"audio") || eq(L"music"))           return dark ? D2D1::ColorF(0x1B5668) : D2D1::ColorF(0xA8E0F0);
    if (eq(L"document") || eq(L"documents"))    return dark ? D2D1::ColorF(0x1D5945) : D2D1::ColorF(0xAEE8D2);
    if (eq(L"archive") || eq(L"archives"))      return dark ? D2D1::ColorF(0x6B4B19) : D2D1::ColorF(0xF8D99E);
    if (eq(L"development") || eq(L"code") || eq(L"dev")) return dark ? D2D1::ColorF(0x1E467A) : D2D1::ColorF(0xB3D4FC);
    if (eq(L"executable") || eq(L"executables")) return dark ? D2D1::ColorF(0x70391D) : D2D1::ColorF(0xFAC4A6);
    if (eq(L"vm") || eq(L"vm-image") || eq(L"vms")) return dark ? D2D1::ColorF(0x3B4B6B) : D2D1::ColorF(0xC5D2EA);
    if (eq(L"game") || eq(L"games"))            return dark ? D2D1::ColorF(0x5B2F5E) : D2D1::ColorF(0xE8BCEB);
    if (eq(L"folder"))                          return dark ? D2D1::ColorF(0x243044) : D2D1::ColorF(0xD5E2F5);
    return dark ? D2D1::ColorF(0x2B3340) : D2D1::ColorF(0xDFE6F0);
}

}  // namespace ffui
