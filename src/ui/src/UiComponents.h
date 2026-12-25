// UI-v3 shared component primitives (docs/ui-improvement/02 §7–8).
//
// Pure, allocation-free render/state helpers for the recurring visual elements
// — selectable rows, nav items, buttons, chips, state panels, progress, focus
// rings, drop targets — so every Direct2D surface resolves interaction states
// through one grammar instead of inventing per-file variants. These are
// deliberately functions, not control classes: callers keep ownership of input,
// hit-testing, and text formats. All helpers are safe inside BeginDraw/Paint,
// consume UiTheme tokens exclusively (High Contrast falls back to system
// colors), and take brushes from a UiBrushCache so steady-state paint creates
// no D2D objects. GDI chrome (owner-draw buttons, dialogs) uses UiGdiRoundedRect.
#pragma once

#include <algorithm>
#include <d2d1_1.h>
#include <dwrite.h>
#include <windows.h>
#include <wrl/client.h>

#include "UITheme.h"
#include "UiStatePalette.h"
#include "UiStyle.h"

namespace ffui {

// ---------------------------------------------------------------------------
// State resolution
// ---------------------------------------------------------------------------

// Resolved paint colors for any selectable row-like element (file rows, search
// results, nav items, list items in panels). One resolver keeps hover,
// focused, selected-focused, and selected-unfocused visually consistent
// across browse and search surfaces.
struct UiRowPalette {
    D2D1_COLOR_F fill;
    D2D1_COLOR_F stroke;
    D2D1_COLOR_F text;
};

inline UiRowPalette ResolveUiRowPalette(const UiTheme& theme, UiVisualState state, bool highContrast) {
    // ui-overhaul phase 11: delegate to the one semantic resolver shared with
    // the sidebar and search list; this wrapper only adds the Direct2D
    // drop-target outline (shape + stroke redundancy).
    const UiStatePalette shared = ResolveUiStatePalette(theme, state, highContrast);
    UiRowPalette palette{/*fill=*/D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f),
                         /*stroke=*/D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f), /*text=*/shared.text};
    if (shared.hasFill) {
        palette.fill = shared.fill;
    }
    if (!highContrast && state == UiVisualState::DropTarget) {
        palette.stroke = theme.dropTargetStroke;
    }
    return palette;
}

// Small fixed-slot brush cache so composite helpers avoid per-frame brush
// churn without requiring every caller to manage named ComPtrs. Slots are
// recreated only when the requested color changes (theme flip / state change).
struct UiBrushCache {
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fill;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> stroke;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> text;

    void Reset() {
        fill.Reset();
        stroke.Reset();
        text.Reset();
    }
};

// ---------------------------------------------------------------------------
// Primitive painters
// ---------------------------------------------------------------------------

// Paints a row-like element's background/stroke for the resolved state. Text
// remains the caller's job (it owns the text format and string). Radius should
// be UiMetrics::kRadiusSmall for rows.
inline void DrawUiStateFill(ID2D1DeviceContext* ctx, D2D1_RECT_F rect, const UiRowPalette& palette,
                            float radius, UiBrushCache* brushes) {
    if (ctx == nullptr || brushes == nullptr) {
        return;
    }
    if (palette.fill.a > 0.0f && SUCCEEDED(UiEnsureSolidBrush(ctx, palette.fill, &brushes->fill))) {
        UiFillRoundedRect(ctx, rect, brushes->fill.Get(), radius);
    }
    if (palette.stroke.a > 0.0f && SUCCEEDED(UiEnsureSolidBrush(ctx, palette.stroke, &brushes->stroke))) {
        UiDrawRoundedRect(ctx, rect, brushes->stroke.Get(), radius, 1.5f);
    }
}

// Keyboard-focus indicator: an inset rounded outline in focusStroke, drawn
// independently of hover/selection so focus is always visible. The inset keeps
// the ring inside the element bounds (no clipping against neighbors).
inline void DrawUiFocusIndicator(ID2D1DeviceContext* ctx, D2D1_RECT_F rect, const UiTheme& theme,
                                 bool highContrast, float radius, UiBrushCache* brushes) {
    if (ctx == nullptr || brushes == nullptr) {
        return;
    }
    const float inset = UiMetrics::kSpaceXxs + 1.0f;
    const D2D1_RECT_F ring{rect.left + inset, rect.top + inset, rect.right - inset, rect.bottom - inset};
    const D2D1_COLOR_F color =
        highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.focusStroke;
    if (SUCCEEDED(UiEnsureSolidBrush(ctx, color, &brushes->stroke))) {
        UiDrawRoundedRect(ctx, ring, brushes->stroke.Get(), radius, 2.0f);
    }
}

// Drop-target affordance: soft accent wash plus a strong dropTargetStroke
// outline — shape + stroke redundancy, not color alone.
inline void DrawUiDropTargetEmphasis(ID2D1DeviceContext* ctx, D2D1_RECT_F rect, const UiTheme& theme,
                                     bool highContrast, float radius, UiBrushCache* brushes) {
    if (ctx == nullptr || brushes == nullptr) {
        return;
    }
    DrawUiStateFill(ctx, rect, ResolveUiRowPalette(theme, UiVisualState::DropTarget, highContrast),
                    radius, brushes);
}

// Draws a nav item (sidebar destinations): optional glyph + label with an
// accent leading bar when `active`. Hover must not look identical to selected:
// hover is a faint overlay while active carries selectionSoft + accent bar.
// Glyph/label formats are vertically centered in the row; the label starts
// after a fixed icon slot so callers align text across items without measuring.
inline void DrawUiNavItem(ID2D1DeviceContext* ctx, D2D1_RECT_F rect, IDWriteTextFormat* format,
                          const wchar_t* label, IDWriteTextFormat* glyphFormat, const wchar_t* glyph,
                          bool active, UiVisualState state, const UiTheme& theme, bool highContrast,
                          UiBrushCache* brushes) {
    if (ctx == nullptr || brushes == nullptr) {
        return;
    }
    const float radius = UiMetrics::kRadiusSmall;
    UiVisualState fillState = state;
    if (active && (fillState == UiVisualState::Rest || fillState == UiVisualState::Focused)) {
        fillState = UiVisualState::SelectedUnfocused;  // active destination treatment
    }
    const UiRowPalette palette = ResolveUiRowPalette(theme, fillState, highContrast);
    DrawUiStateFill(ctx, rect, palette, radius, brushes);

    float x = rect.left + UiMetrics::kSpaceS;
    if (active && !highContrast) {
        // Accent location marker: narrow rounded bar, not a full accent fill.
        const D2D1_RECT_F bar{x, rect.top + UiMetrics::kSpaceXs, x + 3.0f,
                              rect.bottom - UiMetrics::kSpaceXs};
        if (SUCCEEDED(UiEnsureSolidBrush(ctx, theme.accent, &brushes->stroke))) {
            UiFillRoundedRect(ctx, bar, brushes->stroke.Get(), 1.5f);
        }
    }
    x += UiMetrics::kSpaceXs;
    if (glyph != nullptr && glyph[0] != L'\0' && glyphFormat != nullptr) {
        if (SUCCEEDED(UiEnsureSolidBrush(ctx, palette.text.a > 0.0f ? palette.text : theme.textSecondary,
                                         &brushes->text))) {
            // Glyph occupies a fixed square slot so labels align across items.
            const D2D1_RECT_F slot{x, rect.top, x + UiMetrics::kIconSizeLg, rect.bottom};
            UiDrawTextCentered(ctx, glyphFormat, glyph, slot, brushes->text.Get());
        }
    }
    if (label != nullptr && label[0] != L'\0' && format != nullptr) {
        if (SUCCEEDED(UiEnsureSolidBrush(ctx, palette.text, &brushes->text))) {
            UiDrawTextAt(ctx, format, label, x + UiMetrics::kIconSizeLg + UiMetrics::kSpaceXs,
                         rect.top, rect.bottom, brushes->text.Get());
        }
    }
}

// Text button presentation. Primary = the single highest-priority action
// (filled accent); secondary = quiet elevated surface with border. Hover/
// pressed map onto accentHover / press overlays; disabled dims the label but
// keeps it readable.
inline void DrawUiTextButton(ID2D1DeviceContext* ctx, D2D1_RECT_F rect, IDWriteTextFormat* format,
                             const wchar_t* label, bool primary, UiVisualState state,
                             const UiTheme& theme, bool highContrast, UiBrushCache* brushes) {
    if (ctx == nullptr || brushes == nullptr) {
        return;
    }
    const float radius = UiMetrics::kRadiusSmall;
    D2D1_COLOR_F fill = theme.surfaceElevated;
    D2D1_COLOR_F stroke = theme.border;
    D2D1_COLOR_F textColor = theme.text;
    if (highContrast) {
        fill = ToD2DColor(GetSysColor(COLOR_BTNFACE));
        stroke = ToD2DColor(GetSysColor(COLOR_WINDOWTEXT));
        textColor = ToD2DColor(GetSysColor(COLOR_WINDOWTEXT));
        if (primary) {
            fill = ToD2DColor(GetSysColor(COLOR_HIGHLIGHT));
            textColor = ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT));
        }
    } else if (primary) {
        fill = theme.accent;
        stroke = theme.accent;
        textColor = theme.textOnAccent;
        if (state == UiVisualState::Hover || state == UiVisualState::Pressed) {
            fill = theme.accentHover;
        }
    } else if (state == UiVisualState::Hover || state == UiVisualState::Pressed) {
        fill = theme.surfaceSubtle;
    }
    if (state == UiVisualState::Disabled) {
        textColor = highContrast ? ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textDisabled;
    }
    if (SUCCEEDED(UiEnsureSolidBrush(ctx, fill, &brushes->fill))) {
        UiFillRoundedRect(ctx, rect, brushes->fill.Get(), radius);
    }
    if (SUCCEEDED(UiEnsureSolidBrush(ctx, stroke, &brushes->stroke))) {
        UiDrawRoundedRect(ctx, rect, brushes->stroke.Get(), radius, 1.0f);
    }
    if (label != nullptr && label[0] != L'\0' && format != nullptr) {
        if (SUCCEEDED(UiEnsureSolidBrush(ctx, textColor, &brushes->text))) {
            UiDrawTextCentered(ctx, format, label, rect, brushes->text.Get());
        }
    }
}

// Compact semantic status chip (degraded engine, analysis state). Pill form is
// reserved for chips; everything else uses kRadiusSmall.
enum class UiChipKind { Active, Degraded, Error, Info };

inline void DrawUiStatusChip(ID2D1DeviceContext* ctx, D2D1_RECT_F rect, IDWriteTextFormat* format,
                             const wchar_t* label, UiChipKind kind, const UiTheme& theme,
                             bool highContrast, UiBrushCache* brushes) {
    if (ctx == nullptr || brushes == nullptr) {
        return;
    }
    D2D1_COLOR_F bg = theme.badgeActiveBg;
    D2D1_COLOR_F fg = theme.badgeActiveText;
    switch (kind) {
        case UiChipKind::Degraded:
            bg = theme.badgeDegradedBg;
            fg = theme.badgeDegradedText;
            break;
        case UiChipKind::Error:
            bg = highContrast ? ToD2DColor(GetSysColor(COLOR_BTNFACE)) : theme.error;
            fg = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.textOnAccent;
            break;
        case UiChipKind::Info:
            bg = highContrast ? ToD2DColor(GetSysColor(COLOR_BTNFACE)) : theme.selectionSoft;
            fg = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.info;
            break;
        case UiChipKind::Active:
        default:
            break;
    }
    const float height = rect.bottom - rect.top;
    if (height <= 0.0f) {
        return;
    }
    const float radius = height * 0.5f;  // pill — chips only
    if (SUCCEEDED(UiEnsureSolidBrush(ctx, bg, &brushes->fill))) {
        UiFillRoundedRect(ctx, rect, brushes->fill.Get(), radius);
    }
    if (label != nullptr && label[0] != L'\0' && format != nullptr) {
        if (SUCCEEDED(UiEnsureSolidBrush(ctx, fg, &brushes->text))) {
            UiDrawTextCentered(ctx, format, label, rect, brushes->text.Get());
        }
    }
}

// Deliberate empty/loading/error/degraded presentation: centers an optional
// title and concise explanation. Returns the y where a recovery-action button
// may be placed so callers can add interactive actions without this helper
// owning input or hit-testing.
inline float DrawUiStatePanel(ID2D1DeviceContext* ctx, D2D1_RECT_F rect, IDWriteTextFormat* titleFormat,
                              const wchar_t* title, IDWriteTextFormat* bodyFormat, const wchar_t* message,
                              const UiTheme& theme, bool highContrast, UiBrushCache* brushes,
                              IDWriteFactory* dwriteFactory = nullptr) {
    if (ctx == nullptr || brushes == nullptr || rect.right <= rect.left || rect.bottom <= rect.top) {
        return rect.bottom;
    }
    const float maxWidth = (std::max)(1.0f, rect.right - rect.left);
    const float maxHeight = (std::max)(1.0f, rect.bottom - rect.top);
    const D2D1_COLOR_F titleColor =
        highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.text;
    const D2D1_COLOR_F bodyColor =
        highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.textSecondary;

    Microsoft::WRL::ComPtr<IDWriteTextLayout> titleLayout;
    float titleHeight = 0.0f;
    const bool hasTitle = title != nullptr && title[0] != L'\0' && titleFormat != nullptr;
    if (hasTitle) {
        if (dwriteFactory != nullptr &&
            SUCCEEDED(dwriteFactory->CreateTextLayout(title, static_cast<UINT32>(wcslen(title)), titleFormat,
                                                      maxWidth, maxHeight, &titleLayout))) {
            titleLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(titleLayout->GetMetrics(&metrics))) {
                titleHeight = metrics.height;
            }
        }
        if (titleHeight <= 0.0f) {
            titleHeight = titleFormat->GetFontSize() * 1.4f;
        }
    }

    Microsoft::WRL::ComPtr<IDWriteTextLayout> bodyLayout;
    float bodyHeight = 0.0f;
    const bool hasBody = message != nullptr && message[0] != L'\0' && bodyFormat != nullptr;
    if (hasBody) {
        const float remainingH = (std::max)(1.0f, maxHeight - (hasTitle ? titleHeight + UiMetrics::kSpaceXs : 0.0f));
        if (dwriteFactory != nullptr &&
            SUCCEEDED(dwriteFactory->CreateTextLayout(message, static_cast<UINT32>(wcslen(message)), bodyFormat,
                                                      maxWidth, remainingH, &bodyLayout))) {
            bodyLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(bodyLayout->GetMetrics(&metrics))) {
                bodyHeight = metrics.height;
            }
        }
        if (bodyHeight <= 0.0f) {
            bodyHeight = bodyFormat->GetFontSize() * 1.4f;
        }
    }

    const float totalHeight =
        (hasTitle ? titleHeight : 0.0f) + (hasTitle && hasBody ? UiMetrics::kSpaceXs : 0.0f) + (hasBody ? bodyHeight : 0.0f);
    float y = rect.top + (std::max)(0.0f, (maxHeight - totalHeight) * 0.5f);

    ctx->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (hasTitle) {
        if (SUCCEEDED(UiEnsureSolidBrush(ctx, titleColor, &brushes->text))) {
            if (titleLayout) {
                ctx->DrawTextLayout(D2D1::Point2F(rect.left, y), titleLayout.Get(), brushes->text.Get(),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            } else {
                const D2D1_RECT_F layout{rect.left, y, rect.right, (std::min)(rect.bottom, y + titleHeight)};
                ctx->DrawTextW(title, static_cast<UINT32>(wcslen(title)), titleFormat, layout,
                               brushes->text.Get(),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
        y += titleHeight + UiMetrics::kSpaceXs;
    }
    if (hasBody) {
        if (SUCCEEDED(UiEnsureSolidBrush(ctx, bodyColor, &brushes->text))) {
            if (bodyLayout) {
                ctx->DrawTextLayout(D2D1::Point2F(rect.left, y), bodyLayout.Get(), brushes->text.Get(),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            } else {
                const D2D1_RECT_F layout{rect.left, y, rect.right, (std::min)(rect.bottom, y + bodyHeight)};
                ctx->DrawTextW(message, static_cast<UINT32>(wcslen(message)), bodyFormat, layout,
                               brushes->text.Get(),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
        y += bodyHeight;
    }
    ctx->PopAxisAlignedClip();
    return (std::min)(rect.bottom, y + UiMetrics::kSpaceS);
}

// Progress surface for operations/analysis. Bounded mode: fraction in [0,1].
// Indeterminate mode: pass fraction < 0 and a caller-driven phase in [0,1]
// (the caller animates phase only while work is actually running — no timers
// are created here and no idle animation runs when nothing is in progress).
inline void DrawUiProgressSurface(ID2D1DeviceContext* ctx, D2D1_RECT_F rect, float fraction,
                                  float indeterminatePhase, const UiTheme& theme, bool highContrast,
                                  UiBrushCache* brushes) {
    if (ctx == nullptr || brushes == nullptr || rect.right <= rect.left || rect.bottom <= rect.top) {
        return;
    }
    const float radius = (rect.bottom - rect.top) * 0.5f;
    const D2D1_COLOR_F track = highContrast ? ToD2DColor(GetSysColor(COLOR_BTNFACE)) : theme.dividerSubtle;
    const D2D1_COLOR_F barColor = highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.accent;
    if (SUCCEEDED(UiEnsureSolidBrush(ctx, track, &brushes->fill))) {
        UiFillRoundedRect(ctx, rect, brushes->fill.Get(), radius);
    }
    D2D1_RECT_F bar = rect;
    if (fraction >= 0.0f) {
        const float t = std::clamp(fraction, 0.0f, 1.0f);
        bar.right = rect.left + (rect.right - rect.left) * t;
    } else {
        const float phase = std::clamp(indeterminatePhase, 0.0f, 1.0f);
        const float bandWidth = (rect.right - rect.left) * 0.25f;
        const float travel = (rect.right - rect.left) - bandWidth;
        bar.left = rect.left + travel * phase;
        bar.right = bar.left + bandWidth;
    }
    if (bar.right > bar.left && SUCCEEDED(UiEnsureSolidBrush(ctx, barColor, &brushes->stroke))) {
        UiFillRoundedRect(ctx, bar, brushes->stroke.Get(), radius);
    }
}

// ---------------------------------------------------------------------------
// GDI helper for owner-draw chrome and dialogs
// ---------------------------------------------------------------------------

// Fills a rounded rect with GDI (chrome owner-draw, dialogs). radiusPx is
// clamped to half the smaller side; DC state is restored.
inline void UiGdiRoundedRect(HDC dc, RECT rect, COLORREF fill, int radiusPx) {
    if (dc == nullptr) {
        return;
    }
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return;
    }
    radiusPx = std::clamp(radiusPx, 0, std::min(width, height) / 2);
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = static_cast<HPEN>(GetStockObject(NULL_PEN));
    if (brush == nullptr) {
        return;
    }
    HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, brush));
    HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
    RoundRect(dc, rect.left, rect.top, rect.right + 1, rect.bottom + 1, radiusPx * 2, radiusPx * 2);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
}

inline bool IsWin32CheckboxControl(HWND hwnd) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return false;
    }
    wchar_t className[32]{};
    if (GetClassNameW(hwnd, className, static_cast<int>(std::size(className))) <= 0 ||
        _wcsicmp(className, L"BUTTON") != 0) {
        return false;
    }
    const LONG_PTR buttonType = GetWindowLongPtrW(hwnd, GWL_STYLE) & BS_TYPEMASK;
    return buttonType == BS_CHECKBOX || buttonType == BS_AUTOCHECKBOX ||
           buttonType == BS_3STATE || buttonType == BS_AUTO3STATE;
}

inline void PaintDarkThemedCheckbox(HWND hwnd, HDC dc, WNDPROC origProc) {
    if (hwnd == nullptr || dc == nullptr || origProc == nullptr) {
        return;
    }
    RECT client{};
    GetClientRect(hwnd, &client);
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0) {
        return;
    }

    HDC memDc = CreateCompatibleDC(dc);
    HBITMAP backBuffer = memDc ? CreateCompatibleBitmap(dc, width, height) : nullptr;
    HGDIOBJ oldBitmap = (memDc && backBuffer) ? SelectObject(memDc, backBuffer) : nullptr;
    HDC targetDc = (memDc && backBuffer) ? memDc : dc;

    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) {
        dpi = 96;
    }
    const auto scalePx = [dpi](int dip) -> int { return MulDiv(dip, static_cast<int>(dpi), 96); };
    const UiTheme theme = GetUiTheme(true);

    HBRUSH bgBrush = CreateSolidBrush(ToColorRef(theme.background));
    if (bgBrush != nullptr) {
        const RECT localRect{0, 0, width, height};
        FillRect(targetDc, &localRect, bgBrush);
        DeleteObject(bgBrush);
    }

    const LRESULT checkState = CallWindowProcW(origProc, hwnd, BM_GETCHECK, 0, 0);
    const LRESULT btnState = CallWindowProcW(origProc, hwnd, BM_GETSTATE, 0, 0);
    const bool enabled = IsWindowEnabled(hwnd) != FALSE;
    const bool checked = (checkState == BST_CHECKED || checkState == BST_INDETERMINATE);
    const bool pushed = (btnState & BST_PUSHED) != 0;
    const bool focused = (btnState & BST_FOCUS) != 0 || GetFocus() == hwnd;

    const int boxSize = (std::max)(12, scalePx(16));
    const int boxLeft = scalePx(2);
    const int boxTop = (height - boxSize) / 2;
    const RECT box{boxLeft, boxTop, boxLeft + boxSize, boxTop + boxSize};
    const int radius = (std::max)(2, scalePx(3));

    if (checked) {
        const COLORREF boxFill =
            ToColorRef(!enabled ? theme.surfaceSubtle : (pushed ? theme.accentHover : theme.accent));
        UiGdiRoundedRect(targetDc, box, boxFill, radius);
        const COLORREF markColor = ToColorRef(enabled ? theme.textOnAccent : theme.textDisabled);
        const int penWidth = (std::max)(2, scalePx(2));
        HPEN markPen = CreatePen(PS_SOLID, penWidth, markColor);
        if (markPen != nullptr) {
            HPEN oldPen = static_cast<HPEN>(SelectObject(targetDc, markPen));
            if (checkState == BST_INDETERMINATE) {
                const int midY = box.top + boxSize / 2;
                const int x1 = box.left + (boxSize * 25) / 100;
                const int x2 = box.left + (boxSize * 75) / 100;
                MoveToEx(targetDc, x1, midY, nullptr);
                LineTo(targetDc, x2 + 1, midY);
            } else {
                const int x1 = box.left + (boxSize * 23) / 100;
                const int y1 = box.top + (boxSize * 52) / 100;
                const int x2 = box.left + (boxSize * 43) / 100;
                const int y2 = box.top + (boxSize * 73) / 100;
                const int x3 = box.left + (boxSize * 78) / 100;
                const int y3 = box.top + (boxSize * 28) / 100;
                MoveToEx(targetDc, x1, y1, nullptr);
                LineTo(targetDc, x2, y2);
                LineTo(targetDc, x3, y3);
                SetPixel(targetDc, x3, y3, markColor);
            }
            SelectObject(targetDc, oldPen);
            DeleteObject(markPen);
        }
    } else {
        const COLORREF borderCol = ToColorRef(!enabled ? theme.dividerSubtle : theme.textSecondary);
        const COLORREF innerCol = ToColorRef(pushed ? theme.surfaceSubtle : theme.surfaceElevated);
        UiGdiRoundedRect(targetDc, box, borderCol, radius);
        const RECT innerBox{box.left + 1, box.top + 1, box.right - 1, box.bottom - 1};
        if (innerBox.right > innerBox.left && innerBox.bottom > innerBox.top) {
            UiGdiRoundedRect(targetDc, innerBox, innerCol, (std::max)(1, radius - 1));
        }
    }

    const int textLen = GetWindowTextLengthW(hwnd);
    if (textLen > 0) {
        std::wstring label(static_cast<size_t>(textLen) + 1, L'\0');
        const int copied = GetWindowTextW(hwnd, label.data(), textLen + 1);
        if (copied > 0) {
            label.resize(static_cast<size_t>(copied));
            HFONT font = reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0));
            HGDIOBJ oldFont = font ? SelectObject(targetDc, font) : nullptr;
            SetBkMode(targetDc, TRANSPARENT);
            SetTextColor(targetDc, ToColorRef(enabled ? theme.text : theme.textDisabled));
            RECT textRect{box.right + scalePx(8), 0, width - scalePx(2), height};
            DrawTextW(targetDc, label.c_str(), -1, &textRect,
                      DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
            if (oldFont != nullptr && oldFont != HGDI_ERROR) {
                SelectObject(targetDc, oldFont);
            }
        }
    }

    if (focused) {
        HPEN focusPen = CreatePen(PS_SOLID, 1, ToColorRef(theme.focusStroke));
        if (focusPen != nullptr) {
            HPEN oldPen = static_cast<HPEN>(SelectObject(targetDc, focusPen));
            HBRUSH hollow = static_cast<HBRUSH>(GetStockObject(NULL_BRUSH));
            HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(targetDc, hollow));
            const int focusRadius = scalePx(4);
            RoundRect(targetDc, 0, 0, width, height, focusRadius * 2, focusRadius * 2);
            SelectObject(targetDc, oldBrush);
            SelectObject(targetDc, oldPen);
            DeleteObject(focusPen);
        }
    }

    if (targetDc == memDc) {
        BitBlt(dc, 0, 0, width, height, memDc, 0, 0, SRCCOPY);
        SelectObject(memDc, oldBitmap);
    }
    if (backBuffer != nullptr) {
        DeleteObject(backBuffer);
    }
    if (memDc != nullptr) {
        DeleteDC(memDc);
    }
}

inline LRESULT CALLBACK DarkCheckboxWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    constexpr wchar_t kOrigProcProp[] = L"FastFiles.CheckboxOrigProc";
    constexpr wchar_t kDarkActiveProp[] = L"FastFiles.CheckboxDark";
    auto origProc = reinterpret_cast<WNDPROC>(GetPropW(hwnd, kOrigProcProp));
    if (origProc == nullptr) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    if (message == WM_NCDESTROY) {
        RemovePropW(hwnd, kOrigProcProp);
        RemovePropW(hwnd, kDarkActiveProp);
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
        return CallWindowProcW(origProc, hwnd, message, wParam, lParam);
    }
    const bool darkActive = (GetPropW(hwnd, kDarkActiveProp) != nullptr) && !UiSystemHighContrast();
    if (!darkActive) {
        return CallWindowProcW(origProc, hwnd, message, wParam, lParam);
    }
    if (message == WM_ERASEBKGND) {
        return 1;
    }
    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        PaintDarkThemedCheckbox(hwnd, dc, origProc);
        EndPaint(hwnd, &paint);
        return 0;
    }
    if (message == WM_PRINTCLIENT) {
        PaintDarkThemedCheckbox(hwnd, reinterpret_cast<HDC>(wParam), origProc);
        return 0;
    }
    if (message == BM_SETCHECK || message == BM_SETSTATE || message == WM_SETTEXT ||
        message == WM_ENABLE || message == WM_SETFOCUS || message == WM_KILLFOCUS ||
        message == WM_LBUTTONDOWN || message == WM_LBUTTONUP ||
        message == WM_KEYDOWN || message == WM_KEYUP) {
        const LRESULT result = CallWindowProcW(origProc, hwnd, message, wParam, lParam);
        InvalidateRect(hwnd, nullptr, FALSE);
        if (message == BM_SETCHECK || message == WM_LBUTTONUP || message == WM_KEYUP) {
            UpdateWindow(hwnd);
        }
        return result;
    }
    return CallWindowProcW(origProc, hwnd, message, wParam, lParam);
}

inline void AttachDarkThemedCheckbox(HWND hwnd, bool dark) {
    if (!IsWin32CheckboxControl(hwnd)) {
        return;
    }
    constexpr wchar_t kOrigProcProp[] = L"FastFiles.CheckboxOrigProc";
    constexpr wchar_t kDarkActiveProp[] = L"FastFiles.CheckboxDark";
    if (GetPropW(hwnd, kOrigProcProp) == nullptr) {
        const LONG_PTR currentProc = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
        if (currentProc != 0 &&
            reinterpret_cast<WNDPROC>(currentProc) != &DarkCheckboxWndProc) {
            SetPropW(hwnd, kOrigProcProp, reinterpret_cast<HANDLE>(currentProc));
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&DarkCheckboxWndProc));
        }
    }
    if (dark && !UiSystemHighContrast()) {
        SetPropW(hwnd, kDarkActiveProp, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(1)));
    } else {
        RemovePropW(hwnd, kDarkActiveProp);
    }
    InvalidateRect(hwnd, nullptr, TRUE);
}

// Applies the Windows Explorer or ComboFlyout visual style so remaining native
// ListView/Tab/Combo/Edit chrome matches the tokenized shell. High Contrast
// resets to the system theme. Loads uxtheme on demand (same pattern as DWM).
enum class NativeExplorerTheme {
    Explorer,
    Combo,
};

inline void ApplyNativeExplorerTheme(HWND hwnd, bool dark,
                                     NativeExplorerTheme kind = NativeExplorerTheme::Explorer) {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }
    HMODULE module = GetModuleHandleW(L"uxtheme.dll");
    if (module == nullptr) {
        module = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (module == nullptr) {
        return;
    }
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    auto setWindowTheme = reinterpret_cast<SetWindowThemeFn>(GetProcAddress(module, "SetWindowTheme"));
    if (setWindowTheme == nullptr) {
        return;
    }
    if (UiSystemHighContrast()) {
        AttachDarkThemedCheckbox(hwnd, false);
        setWindowTheme(hwnd, L"", nullptr);
        return;
    }
    const wchar_t* name = (kind == NativeExplorerTheme::Combo)
                              ? (dark ? L"DarkMode_CFD" : L"CFD")
                              : (dark ? L"DarkMode_Explorer" : L"Explorer");
    setWindowTheme(hwnd, name, nullptr);
    AttachDarkThemedCheckbox(hwnd, dark);
}

// Disables visual styles so NM_CUSTOMDRAW / owner-draw can paint the control.
inline void DisableNativeWindowTheme(HWND hwnd) {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }
    HMODULE module = GetModuleHandleW(L"uxtheme.dll");
    if (module == nullptr) {
        module = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (module == nullptr) {
        return;
    }
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    auto setWindowTheme = reinterpret_cast<SetWindowThemeFn>(GetProcAddress(module, "SetWindowTheme"));
    if (setWindowTheme == nullptr) {
        return;
    }
    // SetWindowTheme sends WM_THEMECHANGED to the same HWND. The owner-paint
    // header/tab subclasses re-apply this empty theme on that message; without
    // a re-entry guard that recurses until STATUS_STACK_OVERFLOW.
    static thread_local int depth = 0;
    if (depth > 0) {
        return;
    }
    ++depth;
    setWindowTheme(hwnd, L"", L"");
    --depth;
}

}  // namespace ffui
