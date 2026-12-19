// FastFiles UI design tokens — the single source of truth for colors,
// typography, and metrics across the shell (Direct2D surfaces and Win32
// chrome). All UI surfaces should source their palette from GetUiTheme()
// instead of file-local literals, so dark/light themes stay coherent.
//
// UI v3 reference lock: the palette intentionally follows an information-first
// productivity-tool direction validated against Refero research (Cal.com,
// Perplexity, shadcn/ui, Dropbox/Cake-style file managers, and Linear): quiet
// neutral surfaces, minimal border contrast, one disciplined blue accent, and
// stronger hierarchy through typography/spacing rather than decoration.
#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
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
};

// Calm productivity palette. Contrast is validated by tests/ui/test_ui_style.cpp.
// The two modes intentionally share the same semantic hierarchy rather than
// behaving as unrelated skins.
inline UiTheme GetUiTheme(bool dark) {
    UiTheme t{};
    if (dark) {
        // Refined obsidian-slate hierarchy: clear tonal separation between
        // chrome/sidebar, active canvas, elevated cards/details, and popups.
        t.background         = D2D1::ColorF(0x12151A);
        t.surface            = D2D1::ColorF(0x1B2028);
        t.border             = D2D1::ColorF(0x2E3644);
        t.text               = D2D1::ColorF(0xF1F5F9);
        t.textSecondary      = D2D1::ColorF(0xA6B3C6);
        t.textOnAccent       = D2D1::ColorF(0x0B111C);
        t.accent             = D2D1::ColorF(0x4F93FF);
        t.accentHover        = D2D1::ColorF(0x6BA6FF);
        t.folderGlyph        = D2D1::ColorF(0x6BA6FF);
        t.fileGlyph          = D2D1::ColorF(0xA6B3C6);
        t.error              = D2D1::ColorF(0xFF7B72);
        t.badgeActiveBg      = D2D1::ColorF(0x163827);
        t.badgeActiveText    = D2D1::ColorF(0x8BE0A8);
        t.badgeDegradedBg    = D2D1::ColorF(0x3F3216);
        t.badgeDegradedText  = D2D1::ColorF(0xFFD470);
        t.treemapCalculating = D2D1::ColorF(0x524018);
        t.searchBorder       = D2D1::ColorF(0x3B4556);
        t.searchText         = D2D1::ColorF(0xF4F7FB);
        t.searchPlaceholder  = D2D1::ColorF(0x98A5B9);
        t.surfaceElevated    = D2D1::ColorF(0x222833);
        t.surfaceSubtle      = D2D1::ColorF(0x171B22);
        t.hoverOverlay       = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.065f);
        t.pressOverlay       = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.115f);
        t.selectionSoft      = D2D1::ColorF(0x4F93FF, 0.18f);
        t.dividerSubtle      = D2D1::ColorF(0xF1F5F9, 0.085f);
        t.focusStroke        = D2D1::ColorF(0x6BA6FF);
        t.textTertiary       = D2D1::ColorF(0x8694A8);
        t.textDisabled       = D2D1::ColorF(0x6C7787);
        t.success            = D2D1::ColorF(0x6EE7B7);
        t.warning            = D2D1::ColorF(0xFBBF24);
        t.info               = D2D1::ColorF(0x93C5FD);
        t.dropTargetStroke   = D2D1::ColorF(0x7CB2FF);
    } else {
        // Crisp alabaster precision light mode with clear surface separation.
        t.background         = D2D1::ColorF(0xF6F8FB);
        t.surface            = D2D1::ColorF(0xFFFFFF);
        t.border             = D2D1::ColorF(0xD8E0EB);
        t.text               = D2D1::ColorF(0x181C24);
        t.textSecondary      = D2D1::ColorF(0x556274);
        t.textOnAccent       = D2D1::ColorF(0xFFFFFF);
        t.accent             = D2D1::ColorF(0x2563EB);
        t.accentHover        = D2D1::ColorF(0x1D4ED8);
        t.folderGlyph        = D2D1::ColorF(0x2563EB);
        t.fileGlyph          = D2D1::ColorF(0x5F6C7E);
        t.error              = D2D1::ColorF(0xB42318);
        t.badgeActiveBg      = D2D1::ColorF(0xE6F7ED);
        t.badgeActiveText    = D2D1::ColorF(0x146C38);
        t.badgeDegradedBg    = D2D1::ColorF(0xFEF3C7);
        t.badgeDegradedText  = D2D1::ColorF(0x7C4D00);
        t.treemapCalculating = D2D1::ColorF(0xFEF3C7);
        t.searchBorder       = D2D1::ColorF(0xC2CBD8);
        t.searchText         = D2D1::ColorF(0x181C24);
        t.searchPlaceholder  = D2D1::ColorF(0x5B6778);
        t.surfaceElevated    = D2D1::ColorF(0xFFFFFF);
        t.surfaceSubtle      = D2D1::ColorF(0xEDF1F7);
        t.hoverOverlay       = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.042f);
        t.pressOverlay       = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.080f);
        t.selectionSoft      = D2D1::ColorF(0x2563EB, 0.12f);
        t.dividerSubtle      = D2D1::ColorF(0x181C24, 0.080f);
        t.focusStroke        = D2D1::ColorF(0x2563EB);
        t.textTertiary       = D2D1::ColorF(0x5C687A);
        t.textDisabled       = D2D1::ColorF(0x8D99A8);
        t.success            = D2D1::ColorF(0x15803D);
        t.warning            = D2D1::ColorF(0xB45309);
        t.info               = D2D1::ColorF(0x2563EB);
        t.dropTargetStroke   = D2D1::ColorF(0x2563EB);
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
