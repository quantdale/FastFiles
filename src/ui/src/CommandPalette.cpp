#include "CommandPalette.h"
#include "UITheme.h"
#include "UiComponents.h"
#include "ffui/NativeOverlayLayout.h"
#include "ffui/PaletteFocus.h"

#include <algorithm>
#include <commctrl.h>

namespace ffui {
namespace {
constexpr wchar_t kPaletteFrameClassName[] = L"FastFilesCommandPaletteFrame";
constexpr int kPaletteEditId = 6301;
constexpr int kPaletteListId = 6302;

// Alpha-composites a Fluent 2 translucent token over an opaque backdrop for GDI
// surfaces (GDI COLORREF ignores alpha, so uncomposited translucent tokens
// would otherwise flatten to solid white/black/accent).
D2D1_COLOR_F CompositeOver(D2D1_COLOR_F fg, D2D1_COLOR_F bg) {
    const float a = std::clamp(fg.a, 0.0f, 1.0f);
    return D2D1::ColorF(
        fg.r * a + bg.r * (1.0f - a),
        fg.g * a + bg.g * (1.0f - a),
        fg.b * a + bg.b * (1.0f - a),
        1.0f);
}

// Lazily creates (once) a GDI brush for a theme color. Cached brushes are
// invalidated on theme changes (SetDarkTheme) and freed by the destructor so
// each theme color holds at most one live brush.
HBRUSH LazyThemeBrush(D2D1_COLOR_F color, HBRUSH& cache) {
    if (cache == nullptr) {
        cache = CreateSolidBrush(ffui::ToColorRef(color));
    }
    return cache;
}

// Deletes a cached GDI brush and resets the cache slot.
void DeleteBrush(HBRUSH& brush) {
    if (brush != nullptr) {
        DeleteObject(brush);
        brush = nullptr;
    }
}

void DrawGdiRoundedOutline(HDC dc, RECT rect, COLORREF strokeColor, int radiusPx, int penWidth = 1) {
    if (dc == nullptr) return;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return;
    radiusPx = std::clamp(radiusPx, 0, (std::min)(width, height) / 2);
    HPEN pen = CreatePen(PS_SOLID, penWidth, strokeColor);
    if (pen == nullptr) return;
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radiusPx * 2, radiusPx * 2);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

} // namespace

CommandPalette::~CommandPalette() {
    if (list_ != nullptr && IsWindow(list_) != FALSE) {
        RemoveWindowSubclass(list_, ListSubclassProc, 1);
    }
    if (frame_ != nullptr && IsWindow(frame_) != FALSE) {
        DestroyWindow(frame_);
    }
    frame_ = nullptr;
    edit_ = nullptr;
    list_ = nullptr;
    ResetThemeBrushes();
    if (paletteFont_ != nullptr) { DeleteObject(paletteFont_); paletteFont_ = nullptr; }
    if (glyphFont_ != nullptr) { DeleteObject(glyphFont_); glyphFont_ = nullptr; }
    if (badgeFont_ != nullptr) { DeleteObject(badgeFont_); badgeFont_ = nullptr; }
}

void CommandPalette::ResetThemeBrushes() {
    DeleteBrush(ctlEditBrush_);
    DeleteBrush(ctlListBrush_);
}

void CommandPalette::ApplyWindowChrome() {
    if (frame_ == nullptr || IsWindow(frame_) == FALSE) return;
    const bool highContrast = ffui::UiSystemHighContrast();
    ffui::ApplyImmersiveDarkTitleBar(frame_, darkTheme_ && !highContrast);
    static HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dwm == nullptr) return;
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto setAttr = reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (setAttr == nullptr) return;
    // Windows 11 Fluent 2 overlay corners: DWMWA_WINDOW_CORNER_PREFERENCE (33) = DWMWCP_ROUND (2).
    constexpr DWORD kDwmwaWindowCornerPreference = 33;
    constexpr DWORD kDwmwcpRound = 2;
    setAttr(frame_, kDwmwaWindowCornerPreference, &kDwmwcpRound, sizeof(kDwmwcpRound));
    // Harmonize outer DWM border with Fluent 2 cardStroke/border.
    constexpr DWORD kDwmwaBorderColor = 34;
    constexpr DWORD kDwmwaColorDefault = 0xFFFFFFFFu;
    if (highContrast) {
        setAttr(frame_, kDwmwaBorderColor, &kDwmwaColorDefault, sizeof(kDwmwaColorDefault));
    } else {
        const ffui::UiTheme theme = ffui::GetUiTheme(darkTheme_);
        const COLORREF borderColor = ffui::ToColorRef(theme.border);
        setAttr(frame_, kDwmwaBorderColor, &borderColor, sizeof(borderColor));
    }
}

bool CommandPalette::Initialize(HWND owner, const CommandRegistry* registry, const ShortcutMap* shortcuts,
                                std::function<void(const std::wstring&)> execute) {
    owner_ = owner;
    registry_ = registry;
    shortcuts_ = shortcuts;
    execute_ = std::move(execute);
    darkTheme_ = ffui::gUiDarkTheme;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &CommandPalette::FrameWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kPaletteFrameClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.style = CS_DROPSHADOW;
    RegisterClassExW(&wc);

    frame_ = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kPaletteFrameClassName,
        L"Command Palette",
        WS_POPUP | WS_CLIPCHILDREN,
        0, 0, 0, 0,
        owner_,
        nullptr,
        GetModuleHandleW(nullptr),
        this);
    if (frame_ == nullptr) return false;
    ApplyWindowChrome();

    edit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL,
                            0, 0, 0, 0, frame_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPaletteEditId)), nullptr, nullptr);
    list_ = CreateWindowExW(0, L"LISTBOX", L"",
                            WS_CHILD | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
                            0, 0, 0, 0, frame_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPaletteListId)), nullptr, nullptr);
    if (edit_ == nullptr || list_ == nullptr) {
        DestroyWindow(frame_);
        frame_ = nullptr;
        edit_ = nullptr;
        list_ = nullptr;
        return false;
    }
    RebuildFonts();
    ApplyDensityMetrics();
    SetWindowSubclass(list_, ListSubclassProc, 1, reinterpret_cast<DWORD_PTR>(this));
    SendMessageW(edit_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Type a command\u2026"));
    ApplyNativeExplorerTheme(edit_, darkTheme_, NativeExplorerTheme::Combo);
    ApplyNativeExplorerTheme(list_, darkTheme_);
    return true;
}

LRESULT CALLBACK CommandPalette::FrameWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    auto* self = reinterpret_cast<CommandPalette*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self != nullptr ? self->HandleFrameMessage(hwnd, message, wParam, lParam)
                           : DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT CommandPalette::HandleFrameMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            PaintFrame(dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DRAWITEM:
            if (HandleDrawItem(lParam)) return TRUE;
            break;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            const LRESULT brush = HandleCtlColor(message, wParam, lParam);
            if (brush != 0) return brush;
            break;
        }
        case WM_COMMAND:
            if (HandleOwnerCommand(wParam, lParam)) return 0;
            break;
        case WM_ACTIVATE: {
            if (LOWORD(wParam) == WA_INACTIVE && visible_) {
                const HWND activating = reinterpret_cast<HWND>(lParam);
                // Dismiss when switching to another app; clicks inside owner_ are
                // intercepted and consumed by HandleMessage so background controls
                // do not receive the dismissal click.
                if (activating != frame_ && activating != owner_ &&
                    (activating == nullptr || IsChild(frame_, activating) == FALSE)) {
                    Hide();
                }
            }
            return 0;
        }
        case WM_THEMECHANGED:
        case WM_SETTINGCHANGE:
            ResetThemeBrushes();
            ApplyWindowChrome();
            InvalidateRect(hwnd, nullptr, TRUE);
            return 0;
        case WM_NCDESTROY:
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            frame_ = nullptr;
            break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void CommandPalette::PaintFrame(HDC dc) {
    if (dc == nullptr || frame_ == nullptr) return;
    RECT client{};
    GetClientRect(frame_, &client);
    const int width = static_cast<int>(client.right - client.left);
    const int height = static_cast<int>(client.bottom - client.top);
    if (width <= 0 || height <= 0) return;

    HDC memDc = CreateCompatibleDC(dc);
    HBITMAP backBuffer = memDc != nullptr ? CreateCompatibleBitmap(dc, width, height) : nullptr;
    HGDIOBJ oldBitmap = (memDc != nullptr && backBuffer != nullptr) ? SelectObject(memDc, backBuffer) : nullptr;
    HDC targetDc = (memDc != nullptr && backBuffer != nullptr) ? memDc : dc;

    const bool highContrast = ffui::UiSystemHighContrast();
    const ffui::UiTheme theme = ffui::GetUiTheme(darkTheme_);
    const D2D1_COLOR_F surfaceCol = theme.contentLayerOpaque;
    const COLORREF bgColor = highContrast ? GetSysColor(COLOR_WINDOW) : ffui::ToColorRef(surfaceCol);
    const COLORREF borderColor = highContrast
        ? GetSysColor(COLOR_WINDOWTEXT)
        : ffui::ToColorRef(CompositeOver(theme.cardStroke, surfaceCol));
    const COLORREF dividerColor = highContrast
        ? GetSysColor(COLOR_WINDOWTEXT)
        : ffui::ToColorRef(CompositeOver(theme.dividerSubtle, surfaceCol));
    const COLORREF inputFillColor = highContrast
        ? GetSysColor(COLOR_WINDOW)
        : ffui::ToColorRef(CompositeOver(theme.inputActiveBg, surfaceCol));
    const COLORREF inputStrokeColor = highContrast
        ? GetSysColor(COLOR_WINDOWTEXT)
        : ffui::ToColorRef(CompositeOver(theme.controlStroke, surfaceCol));
    const COLORREF accentColor = highContrast ? GetSysColor(COLOR_HIGHLIGHT) : ffui::ToColorRef(theme.accent);
    const COLORREF secondaryTextColor = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.textSecondary);
    const COLORREF statusGlyphColor = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.warning);

    // Overlay backdrop
    const RECT fullRect{0, 0, width, height};
    HBRUSH bgBrush = CreateSolidBrush(bgColor);
    if (bgBrush != nullptr) {
        FillRect(targetDc, &fullRect, bgBrush);
        DeleteObject(bgBrush);
    }

    // Subtle 1px outer border (reinforces DWM border and keeps Win10 crisp)
    {
        HPEN framePen = CreatePen(PS_SOLID, 1, borderColor);
        if (framePen != nullptr) {
            HGDIOBJ oldPen = SelectObject(targetDc, framePen);
            HGDIOBJ oldBrush = SelectObject(targetDc, GetStockObject(NULL_BRUSH));
            Rectangle(targetDc, 0, 0, width, height);
            SelectObject(targetDc, oldBrush);
            SelectObject(targetDc, oldPen);
            DeleteObject(framePen);
        }
    }

    // Fluent 2 search input well
    if (inputBoxRect_.right > inputBoxRect_.left && inputBoxRect_.bottom > inputBoxRect_.top) {
        const int radius = Scaled(static_cast<int>(UiMetrics::kRadiusControl));
        UiGdiRoundedRect(targetDc, inputBoxRect_, inputFillColor, radius);
        DrawGdiRoundedOutline(targetDc, inputBoxRect_, inputStrokeColor, radius, 1);

        // Windows 11 WinUI 3 bottom accent focus bar
        if (EditHasFocus() || visible_) {
            const int barH = (std::max)(2, Scaled(2));
            const int insetX = (std::max)(2, radius / 2);
            const RECT barRect{inputBoxRect_.left + insetX, inputBoxRect_.bottom - barH,
                               inputBoxRect_.right - insetX, inputBoxRect_.bottom};
            if (barRect.right > barRect.left) {
                HBRUSH accentBrush = CreateSolidBrush(accentColor);
                if (accentBrush != nullptr) {
                    FillRect(targetDc, &barRect, accentBrush);
                    DeleteObject(accentBrush);
                }
            }
        }

        // Search glyph inside left slot of input well
        const int glyphSlotW = Scaled(28);
        RECT glyphRect{inputBoxRect_.left + Scaled(4), inputBoxRect_.top,
                       inputBoxRect_.left + Scaled(4) + glyphSlotW, inputBoxRect_.bottom};
        SetBkMode(targetDc, TRANSPARENT);
        SetTextColor(targetDc, secondaryTextColor);
        const wchar_t searchGlyph = L'\uE721';
        if (glyphFont_ != nullptr && GlyphMapped(targetDc, searchGlyph)) {
            HGDIOBJ oldFont = SelectObject(targetDc, glyphFont_);
            DrawTextW(targetDc, &searchGlyph, 1, &glyphRect, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
            SelectObject(targetDc, oldFont);
        } else if (paletteFont_ != nullptr) {
            HGDIOBJ oldFont = SelectObject(targetDc, paletteFont_);
            DrawTextW(targetDc, L">", 1, &glyphRect, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
            SelectObject(targetDc, oldFont);
        }
    }

    // Divider between query well and result list
    if (dividerY_ > 0 && dividerY_ < height) {
        HPEN divPen = CreatePen(PS_SOLID, 1, dividerColor);
        if (divPen != nullptr) {
            HGDIOBJ oldPen = SelectObject(targetDc, divPen);
            MoveToEx(targetDc, Scaled(10), dividerY_, nullptr);
            LineTo(targetDc, width - Scaled(10), dividerY_);
            SelectObject(targetDc, oldPen);
            DeleteObject(divPen);
        }
    }

    // Subtle inline status footer (e.g., disabled command explanation — no modal popup)
    if (!inlineStatus_.empty() && statusTopY_ > 0 && statusTopY_ < height) {
        HPEN divPen = CreatePen(PS_SOLID, 1, dividerColor);
        if (divPen != nullptr) {
            HGDIOBJ oldPen = SelectObject(targetDc, divPen);
            MoveToEx(targetDc, Scaled(10), statusTopY_, nullptr);
            LineTo(targetDc, width - Scaled(10), statusTopY_);
            SelectObject(targetDc, oldPen);
            DeleteObject(divPen);
        }
        SetBkMode(targetDc, TRANSPARENT);
        const int statusLeft = Scaled(12);
        const int statusRight = width - Scaled(12);
        const int statusBottom = height - Scaled(4);
        int textLeft = statusLeft;
        const wchar_t infoGlyph = L'\uE946';
        if (glyphFont_ != nullptr && GlyphMapped(targetDc, infoGlyph)) {
            RECT iconRect{statusLeft, statusTopY_ + Scaled(2), statusLeft + Scaled(18), statusBottom};
            HGDIOBJ oldFont = SelectObject(targetDc, glyphFont_);
            SetTextColor(targetDc, statusGlyphColor);
            DrawTextW(targetDc, &infoGlyph, 1, &iconRect, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
            SelectObject(targetDc, oldFont);
            textLeft = iconRect.right + Scaled(6);
        }
        RECT textRect{textLeft, statusTopY_ + Scaled(2), statusRight, statusBottom};
        if (textRect.right > textRect.left) {
            HGDIOBJ oldFont = badgeFont_ != nullptr ? SelectObject(targetDc, badgeFont_) : nullptr;
            SetTextColor(targetDc, secondaryTextColor);
            DrawTextW(targetDc, inlineStatus_.c_str(), -1, &textRect,
                      DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
            if (oldFont != nullptr) SelectObject(targetDc, oldFont);
        }
    }

    if (targetDc == memDc) {
        BitBlt(dc, 0, 0, width, height, memDc, 0, 0, SRCCOPY);
        SelectObject(memDc, oldBitmap);
    }
    if (backBuffer != nullptr) DeleteObject(backBuffer);
    if (memDc != nullptr) DeleteDC(memDc);
}

LRESULT CALLBACK CommandPalette::ListSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                                  UINT_PTR, DWORD_PTR referenceData) {
    auto* self = reinterpret_cast<CommandPalette*>(referenceData);
    if (self != nullptr && self->edit_ != nullptr && IsWindow(self->edit_) != FALSE) {
        if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, ListSubclassProc, 1);
            return DefSubclassProc(hwnd, message, wParam, lParam);
        }
        if (message == WM_LBUTTONDOWN) {
            const LRESULT res = DefSubclassProc(hwnd, message, wParam, lParam);
            if (self->visible_ && GetFocus() != self->edit_) {
                SetFocus(self->edit_);
            }
            return res;
        }
        if (message == WM_CHAR && (wParam == L'\b' || wParam >= 0x20)) {
            SetFocus(self->edit_);
            return SendMessageW(self->edit_, message, wParam, lParam);
        }
        if (message == WM_KEYDOWN &&
            (wParam == VK_BACK || wParam == VK_DELETE || wParam == VK_LEFT ||
             wParam == VK_RIGHT || wParam == VK_HOME || wParam == VK_END)) {
            SetFocus(self->edit_);
            return SendMessageW(self->edit_, message, wParam, lParam);
        }
    }
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

bool CommandPalette::GlyphMapped(HDC dc, wchar_t glyph) const {
    if (dc == nullptr || glyphFont_ == nullptr || glyph == L'\0') return false;
    HFONT prevFont = static_cast<HFONT>(SelectObject(dc, glyphFont_));
    wchar_t face[64]{};
    GetTextFaceW(dc, static_cast<int>(std::size(face)), face);
    bool mapped = _wcsicmp(face, ffui::ResolveUiIconFontFamily()) == 0;
    if (mapped) {
        wchar_t codes[3] = {glyph, L'\uF8FF', L'\0'};
        WORD indices[2]{0xFFFF, 0xFFFF};
        const DWORD got = GetGlyphIndicesW(dc, codes, 2, indices, GGI_MARK_NONEXISTING_GLYPHS);
        mapped = (got == 2 && indices[0] != 0xFFFF && indices[0] != 0 && indices[0] != indices[1]);
    }
    SelectObject(dc, prevFont);
    return mapped;
}

int CommandPalette::Scaled(int dipValue) const {
    return static_cast<int>(ffui::UiScaleForWindow(owner_, static_cast<float>(dipValue)) + 0.5f);
}

void CommandPalette::RebuildFonts() {
    if (paletteFont_ != nullptr) { DeleteObject(paletteFont_); paletteFont_ = nullptr; }
    if (glyphFont_ != nullptr) { DeleteObject(glyphFont_); glyphFont_ = nullptr; }
    if (badgeFont_ != nullptr) { DeleteObject(badgeFont_); badgeFont_ = nullptr; }
    const wchar_t* uiFont = ffui::ResolveUiTextFontFamily();
    paletteFont_ = CreateFontW(-Scaled(static_cast<int>(ffui::UiMetrics::kFontSizeBody)), 0, 0, 0, FW_NORMAL,
                               FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, uiFont);
    glyphFont_ = CreateFontW(-Scaled(14), 0, 0, 0, FW_NORMAL,
                             FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                             ffui::ResolveUiIconFontFamily());
    badgeFont_ = CreateFontW(-Scaled(11), 0, 0, 0, FW_SEMIBOLD,
                             FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, uiFont);
    const HFONT font = paletteFont_ != nullptr ? paletteFont_
                                               : reinterpret_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    if (edit_ != nullptr) SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    if (list_ != nullptr) SendMessageW(list_, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
}

void CommandPalette::OnDpiChanged() {
    RebuildFonts();
    ApplyDensityMetrics();
    Reposition();
}

void CommandPalette::ApplyDensityMetrics() {
    if (list_ == nullptr) return;
    const UiDensity density = GetUiDensity(gUiDensityProfile);
    SendMessageW(list_, LB_SETITEMHEIGHT, 0,
                 static_cast<LPARAM>(Scaled(static_cast<int>(density.rowHeight))));
}

void CommandPalette::Show(CommandContext context) {
    context_ = context;
    inlineStatus_.clear();
    visible_ = true;
    ApplyWindowChrome();
    ApplyDensityMetrics();
    SetWindowTextW(edit_, L"");
    RefreshResults();
    // final-local-certification-closure FC-001: verified (not fire-and-forget)
    // focus acquisition. Best-effort: when the owner is not yet foreground-
    // active the OS may still refuse; callers must observe EditHasFocus() /
    // PaletteFocusReady before entering text rather than assuming success.
    EnsureEditFocus();
}

bool CommandPalette::EditHasFocus() const {
    if (edit_ == nullptr) return false;
    return PaletteEditOwnsFocus(edit_, GetFocus());
}

bool CommandPalette::EnsureEditFocus() {
    if (edit_ == nullptr || IsWindow(edit_) == FALSE) return false;
    if (EditHasFocus()) return true;
    // The edit is shown with SWP_NOACTIVATE by design, so focus rests solely
    // on this SetFocus. Verify, then re-assert visibility and try once more
    // to cover a first call that raced SetWindowPos.
    if (IsWindowEnabled(edit_) == FALSE) return false;
    if (frame_ != nullptr && IsWindow(frame_) != FALSE && IsWindowVisible(frame_) == FALSE) {
        ShowWindow(frame_, SW_SHOWNOACTIVATE);
    }
    SetFocus(edit_);
    if (EditHasFocus()) return true;
    ShowWindow(edit_, SW_SHOW);
    SetFocus(edit_);
    return EditHasFocus();
}

void CommandPalette::Hide() {
    if (!visible_) return;
    const HWND foreground = GetForegroundWindow();
    const bool ownsForeground = (foreground == frame_ || foreground == owner_);
    visible_ = false;
    inlineStatus_.clear();
    if (frame_ != nullptr && IsWindow(frame_) != FALSE) {
        ShowWindow(frame_, SW_HIDE);
    }
    if (edit_ != nullptr && IsWindow(edit_) != FALSE) {
        ShowWindow(edit_, SW_HIDE);
    }
    if (list_ != nullptr && IsWindow(list_) != FALSE) {
        ShowWindow(list_, SW_HIDE);
    }
    // Guard the focus return against a dead/null owner and avoid stealing focus
    // back if the user intentionally switched to another application.
    if (ownsForeground && owner_ != nullptr && IsWindow(owner_) != FALSE) {
        SetFocus(owner_);
    }
}

void CommandPalette::Reposition() {
    // The controls are created hidden and are shown only by Show(). WM_SIZE
    // reaches this method while the palette is closed; repositioning with
    // SWP_SHOWWINDOW in that state made the edit/list overlay appear on every
    // fresh startup and could steal focus from the file browser.
    if (owner_ == nullptr || frame_ == nullptr || !visible_) return;
    RECT client{};
    GetClientRect(owner_, &client);
    const int clientWidth = (std::max)(0, static_cast<int>(client.right - client.left));
    const int clientHeight = (std::max)(0, static_cast<int>(client.bottom - client.top));
    const int margin = Scaled(static_cast<int>(UiMetrics::kPaletteMargin));
    const int horizontalMargin = (std::min)(margin, clientWidth / 2);
    const int width = (std::min)(Scaled(static_cast<int>(UiMetrics::kPaletteWidth)),
                                 clientWidth - 2 * horizontalMargin);
    const int maximumHeight = (std::min)(Scaled(static_cast<int>(UiMetrics::kPaletteMaxHeight)),
        (std::max)(0, clientHeight - Scaled(static_cast<int>(UiMetrics::kPaletteVerticalClearance))));
    const int left = (clientWidth - width) / 2;
    // fit-native-command-palette-to-results 1.3: anchor against the maximum
    // envelope, not the result count, so typing never moves the query field.
    const int top = (std::min)(clientHeight, (std::max)(margin, (clientHeight - maximumHeight) / 4));

    const int padX = Scaled(10);
    const int padTop = Scaled(10);
    const int padBottom = Scaled(8);
    const int dividerGap = Scaled(9);
    const int statusHeight = inlineStatus_.empty() ? 0 : Scaled(28);
    const int inputBoxH = (std::min)(
        (std::max)(0, clientHeight - top - padTop),
        Scaled(static_cast<int>(GetUiDensity(gUiDensityProfile).controlHeight + UiMetrics::kPaletteQueryExtraHeight)));

    const int listBudget = (std::max)(0, (std::min)(
        maximumHeight - padTop - inputBoxH - dividerGap - statusHeight - padBottom,
        clientHeight - top - padTop - inputBoxH - dividerGap - statusHeight - padBottom));
    const LRESULT nativeRowHeight = SendMessageW(list_, LB_GETITEMHEIGHT, 0, 0);
    const int rowHeight = nativeRowHeight > 0 ? static_cast<int>(nativeRowHeight)
        : (std::max)(1, Scaled(static_cast<int>(GetUiDensity(gUiDensityProfile).rowHeight)));
    const size_t visibleRows = (std::min)((std::max)(size_t{1}, results_.size()),
                                          static_cast<size_t>(listBudget / rowHeight));
    const int listHeight = static_cast<int>(visibleRows) * rowHeight;
    const int frameHeight = (std::min)(
        (std::max)(0, clientHeight - top),
        padTop + inputBoxH + dividerGap + listHeight + statusHeight + padBottom);

    inputBoxRect_ = RECT{padX, padTop, (std::max)(padX, width - padX), padTop + inputBoxH};
    dividerY_ = padTop + inputBoxH + dividerGap / 2;
    const int listTop = padTop + inputBoxH + dividerGap;
    statusTopY_ = statusHeight > 0 ? (listTop + listHeight + Scaled(2)) : 0;

    // Position the owned popup frame in screen coordinates aligned to owner_ client area.
    POINT screenOrigin{left, top};
    ClientToScreen(owner_, &screenOrigin);
    SetWindowPos(frame_, HWND_TOP, screenOrigin.x, screenOrigin.y, width, frameHeight, kPaletteOverlayLayoutFlags);

    // Vertically center the single-line EDIT control inside the painted Fluent 2 input well.
    int textHeight = Scaled(18);
    if (edit_ != nullptr) {
        HDC editDc = GetDC(edit_);
        if (editDc != nullptr) {
            HGDIOBJ oldFont = paletteFont_ != nullptr ? SelectObject(editDc, paletteFont_) : nullptr;
            TEXTMETRICW tm{};
            if (GetTextMetricsW(editDc, &tm) != FALSE && tm.tmHeight > 0) {
                textHeight = tm.tmHeight + Scaled(2);
            }
            if (oldFont != nullptr) SelectObject(editDc, oldFont);
            ReleaseDC(edit_, editDc);
        }
    }
    const int editH = (std::min)((std::max)(1, inputBoxH - Scaled(8)), textHeight);
    const int editY = inputBoxRect_.top + (inputBoxH - editH) / 2;
    const int glyphSlotW = Scaled(32);
    const int editX = inputBoxRect_.left + glyphSlotW + Scaled(2);
    const int editW = (std::max)(0, static_cast<int>(inputBoxRect_.right) - editX - Scaled(8));
    if (edit_ != nullptr) {
        SetWindowPos(edit_, nullptr, editX, editY, editW, editH, SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOZORDER);
    }

    const int listInsetX = Scaled(6);
    const int listW = (std::max)(0, width - 2 * listInsetX);
    if (list_ != nullptr) {
        SetWindowPos(list_, nullptr, listInsetX, listTop, listW, listHeight, SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOZORDER);
    }
    if (frame_ != nullptr) {
        InvalidateRect(frame_, nullptr, TRUE);
    }
}

void CommandPalette::UpdateContext(CommandContext context) {
    context_ = context;
    if (!visible_) return;
    bool changed = false;
    for (auto& result : results_) {
        const bool enabled = CommandEnabled(*result.command, context_);
        changed = changed || result.enabled != enabled;
        result.enabled = enabled;
    }
    // original-vision-journey-recovery 4.7: repaint availability in place;
    // rebuilding the list would reset the query selection and scroll position.
    if (changed) InvalidateRect(list_, nullptr, FALSE);
}

void CommandPalette::RefreshResults() {
    inlineStatus_.clear();
    wchar_t query[512]{};
    GetWindowTextW(edit_, query, static_cast<int>(std::size(query)));
    results_ = SearchCommands(*registry_, *shortcuts_, context_, query);
    SendMessageW(list_, LB_RESETCONTENT, 0, 0);
    if (results_.empty()) {
        // ui-overhaul phase 6: a no-match query is a deliberate state, not a
        // blank list. The row is inert (not backed by a result) and reads as
        // explanatory text rather than a command.
        SendMessageW(list_, LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"No matching commands"));
        Reposition();
        return;
    }
    for (const auto& result : results_) {
        // ui-v3 commands: the list stores the bare display name; HandleDrawItem
        // composes category/shortcut/disabled presentation from results_ so
        // each column gets its own typography instead of one flat string.
        SendMessageW(list_, LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(result.command->displayName.c_str()));
    }
    SendMessageW(list_, LB_SETCURSEL, 0, 0);
    Reposition();
}

void CommandPalette::ExecuteSelected() {
    const LRESULT selected = SendMessageW(list_, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR || static_cast<size_t>(selected) >= results_.size()) return;
    const auto& result = results_[static_cast<size_t>(selected)];
    if (!result.enabled) {
        // Show a subtle inline status footer inside the overlay instead of a jarring modal MessageBoxW.
        const auto& reason = result.command->disabledReason;
        inlineStatus_ = reason.empty()
            ? L"Not available for the current selection."
            : reason;
        Reposition();
        if (frame_ != nullptr && IsWindow(frame_) != FALSE) {
            InvalidateRect(frame_, nullptr, TRUE);
        }
        return;
    }
    const std::wstring commandId = result.command->commandId;
    Hide();
    execute_(commandId);
}

bool CommandPalette::HandleMessage(const MSG& message) {
    if (!visible_) return false;
    if (message.message == WM_LBUTTONDOWN || message.message == WM_RBUTTONDOWN ||
        message.message == WM_NCLBUTTONDOWN) {
        const bool inPalette = message.hwnd == frame_ || message.hwnd == edit_ || message.hwnd == list_ ||
            (frame_ != nullptr && IsChild(frame_, message.hwnd) != FALSE);
        if (!inPalette) {
            Hide();
            // Consume client-area dismissal clicks without forwarding to background controls;
            // allow non-client clicks (e.g. titlebar drag) to proceed normally after hiding.
            return message.message != WM_NCLBUTTONDOWN;
        }
    }
    if (message.message != WM_KEYDOWN) return false;
    if (message.wParam == VK_ESCAPE) {
        Hide();
        return true;
    }
    if (message.wParam == VK_RETURN) {
        ExecuteSelected();
        return true;
    }
    if (message.wParam == VK_DOWN || message.wParam == VK_UP ||
        message.wParam == VK_NEXT || message.wParam == VK_PRIOR) {
        LRESULT selected = SendMessageW(list_, LB_GETCURSEL, 0, 0);
        if (selected == LB_ERR) selected = 0;
        const int delta = message.wParam == VK_DOWN ? 1
            : (message.wParam == VK_UP ? -1 : (message.wParam == VK_NEXT ? 6 : -6));
        const int maximum = static_cast<int>(results_.size()) - 1;
        if (maximum >= 0) {
            SendMessageW(list_, LB_SETCURSEL, std::clamp(static_cast<int>(selected) + delta, 0, maximum), 0);
        }
        if (!inlineStatus_.empty()) {
            inlineStatus_.clear();
            Reposition();
        }
        return true;
    }
    return false;
}

bool CommandPalette::HandleOwnerCommand(WPARAM wParam, LPARAM lParam) {
    if (!visible_) return false;
    const int id = LOWORD(wParam);
    const int notification = HIWORD(wParam);
    if (id == kPaletteEditId && reinterpret_cast<HWND>(lParam) == edit_) {
        if (notification == EN_CHANGE) {
            RefreshResults();
            return true;
        }
        if (notification == EN_SETFOCUS || notification == EN_KILLFOCUS) {
            if (frame_ != nullptr && IsWindow(frame_) != FALSE) {
                InvalidateRect(frame_, nullptr, FALSE);
            }
            return true;
        }
    }
    if (id == kPaletteListId && reinterpret_cast<HWND>(lParam) == list_) {
        if (notification == LBN_DBLCLK) {
            ExecuteSelected();
            return true;
        }
        if (notification == LBN_SELCHANGE && !inlineStatus_.empty()) {
            inlineStatus_.clear();
            Reposition();
            return true;
        }
    }
    return false;
}

void CommandPalette::SetDarkTheme(bool dark) {
    ApplyDensityMetrics();
    if (darkTheme_ != dark) {
        darkTheme_ = dark;
        ResetThemeBrushes();
    }
    ApplyWindowChrome();
    ApplyNativeExplorerTheme(edit_, darkTheme_, NativeExplorerTheme::Combo);
    ApplyNativeExplorerTheme(list_, darkTheme_);
    if (frame_ != nullptr && IsWindow(frame_) != FALSE) InvalidateRect(frame_, nullptr, TRUE);
    if (edit_ != nullptr && IsWindow(edit_) != FALSE) InvalidateRect(edit_, nullptr, TRUE);
    if (list_ != nullptr && IsWindow(list_) != FALSE) InvalidateRect(list_, nullptr, TRUE);
    if (visible_) Reposition();
}

bool CommandPalette::HandleDrawItem(LPARAM lParam) {
    const auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
    if (item == nullptr || item->hwndItem != list_ || item->itemID == static_cast<UINT>(-1)) return false;
    wchar_t text[1024]{};
    if (SendMessageW(list_, LB_GETTEXT, item->itemID, reinterpret_cast<LPARAM>(text)) == LB_ERR) return true;

    const bool selected = (item->itemState & ODS_SELECTED) != 0;
    const bool haveResult = item->itemID < results_.size();
    const bool enabled = !haveResult || results_[item->itemID].enabled;
    const wchar_t* category = haveResult ? results_[item->itemID].command->category.c_str() : L"";
    const std::wstring* shortcut = haveResult ? &results_[item->itemID].shortcutText : nullptr;
    const bool highContrast = ffui::UiSystemHighContrast();
    const ffui::UiTheme theme = ffui::GetUiTheme(darkTheme_);
    const D2D1_COLOR_F baseSurface = theme.contentLayerOpaque;
    const bool emphasized = selected && enabled && haveResult;

    HDC dc = item->hDC;
    SetBkMode(dc, TRANSPARENT);

    // Base row clear
    if (highContrast) {
        FillRect(dc, &item->rcItem, GetSysColorBrush(COLOR_WINDOW));
    } else {
        FillRect(dc, &item->rcItem, LazyThemeBrush(baseSurface, ctlListBrush_));
    }

    // Inset Fluent 2 rounded row selection pill
    const RECT rowRect{
        item->rcItem.left + Scaled(4),
        item->rcItem.top + Scaled(2),
        item->rcItem.right - Scaled(4),
        item->rcItem.bottom - Scaled(2)
    };
    const int rowRadius = Scaled(static_cast<int>(UiMetrics::kRadiusControl));

    if (selected && haveResult) {
        if (highContrast) {
            FillRect(dc, &rowRect, GetSysColorBrush(enabled ? COLOR_HIGHLIGHT : COLOR_WINDOW));
        } else if (enabled) {
            const COLORREF selFill = ffui::ToColorRef(CompositeOver(theme.selectionFill, baseSurface));
            UiGdiRoundedRect(dc, rowRect, selFill, rowRadius);
            // Windows 11 Fluent 2 3-DIP vertical accent indicator pill
            const int pillW = (std::max)(2, Scaled(3));
            const int pillPadY = Scaled(6);
            const RECT accentPill{
                rowRect.left + Scaled(2),
                rowRect.top + pillPadY,
                rowRect.left + Scaled(2) + pillW,
                (std::max)(rowRect.top + pillPadY + 2, rowRect.bottom - pillPadY)
            };
            UiGdiRoundedRect(dc, accentPill, ffui::ToColorRef(theme.accent), (std::max)(1, pillW / 2));
        } else {
            const COLORREF disabledSelFill = ffui::ToColorRef(CompositeOver(theme.hoverOverlay, baseSurface));
            UiGdiRoundedRect(dc, rowRect, disabledSelFill, rowRadius);
        }
    }

    // Render canonical Fluent/MDL2 command glyph in left gutter.
    const wchar_t* glyph = haveResult ? CommandDisplayGlyph(results_[item->itemID].command->commandId) : L"";
    if (glyph != nullptr && glyph[0] != L'\0') {
        const RECT glyphRect{rowRect.left + Scaled(10), rowRect.top,
                             rowRect.left + Scaled(32), rowRect.bottom};
        const COLORREF glyphColor = highContrast
            ? GetSysColor(!enabled ? COLOR_GRAYTEXT : selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT)
            : ffui::ToColorRef(!enabled ? theme.textDisabled : emphasized ? theme.accent : theme.textSecondary);
        if (glyphFont_ != nullptr && GlyphMapped(dc, glyph[0])) {
            HFONT prevFont = static_cast<HFONT>(SelectObject(dc, glyphFont_));
            SetTextColor(dc, glyphColor);
            RECT r = glyphRect;
            DrawTextW(dc, glyph, 1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
            SelectObject(dc, prevFont);
        } else {
            const int r = (std::max)(2, Scaled(2));
            const int cx = (glyphRect.left + glyphRect.right) / 2;
            const int cy = (glyphRect.top + glyphRect.bottom) / 2;
            HBRUSH dotBrush = CreateSolidBrush(glyphColor);
            HPEN dotPen = CreatePen(PS_SOLID, 1, glyphColor);
            if (dotBrush != nullptr && dotPen != nullptr) {
                HGDIOBJ oldB = SelectObject(dc, dotBrush);
                HGDIOBJ oldP = SelectObject(dc, dotPen);
                Ellipse(dc, cx - r, cy - r, cx + r, cy + r);
                SelectObject(dc, oldB);
                SelectObject(dc, oldP);
            }
            if (dotBrush != nullptr) DeleteObject(dotBrush);
            if (dotPen != nullptr) DeleteObject(dotPen);
        }
    }

    // Primary text color for command name.
    HGDIOBJ initialFont = paletteFont_ != nullptr ? SelectObject(dc, paletteFont_) : nullptr;
    const COLORREF primaryTextCol = highContrast
        ? GetSysColor(!enabled ? COLOR_GRAYTEXT : (selected && haveResult) ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT)
        : ffui::ToColorRef(!enabled ? theme.textDisabled : !haveResult ? theme.textSecondary : theme.text);
    SetTextColor(dc, primaryTextCol);

    const int leftEdge = rowRect.left + Scaled(36);
    const int rightEdge = rowRect.right - Scaled(10);
    int contentRight = rightEdge;
    bool hasShortcut = false;
    SIZE scSize{};
    const int pillPadX = Scaled(7);
    int pillW = 0;
    if (enabled && shortcut != nullptr && !shortcut->empty()) {
        HFONT prevFont = badgeFont_ != nullptr ? static_cast<HFONT>(SelectObject(dc, badgeFont_)) : nullptr;
        GetTextExtentPoint32W(dc, shortcut->c_str(), static_cast<int>(shortcut->size()), &scSize);
        if (prevFont != nullptr) SelectObject(dc, prevFont);
        pillW = (std::min)((std::max)(0, rightEdge - leftEdge), static_cast<int>(scSize.cx) + pillPadX * 2);
        if (pillW > 0) {
            hasShortcut = true;
            contentRight = (std::max)(leftEdge, rightEdge - pillW - Scaled(8));
        }
    }

    int catReserve = 0;
    if (enabled && category != nullptr && category[0] != L'\0') {
        HFONT prevFont = badgeFont_ != nullptr ? static_cast<HFONT>(SelectObject(dc, badgeFont_)) : nullptr;
        SIZE catSize{};
        GetTextExtentPoint32W(dc, category, static_cast<int>(wcslen(category)), &catSize);
        if (prevFont != nullptr) SelectObject(dc, prevFont);
        const int catW = (std::min)(static_cast<int>(catSize.cx), Scaled(96));
        const int needed = catW + Scaled(10);
        if (contentRight - leftEdge > needed + Scaled(90)) {
            catReserve = needed;
        }
    }

    RECT nameRect{leftEdge, rowRect.top,
                  enabled ? (std::max)(leftEdge, contentRight - catReserve)
                          : (std::max)(leftEdge, rightEdge - Scaled(96)),
                  rowRect.bottom};
    DrawTextW(dc, text, -1, &nameRect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    int nameWidth = 0;
    SIZE measured{};
    const int textLength = static_cast<int>(wcslen(text));
    if (GetTextExtentPoint32W(dc, text, textLength, &measured)) {
        nameWidth = (std::min)(static_cast<int>(measured.cx),
                               (std::max)(0, static_cast<int>(nameRect.right - nameRect.left)));
    }
    if (!enabled) {
        RECT unavailableRect{leftEdge + nameWidth + Scaled(8), rowRect.top,
                             rightEdge, rowRect.bottom};
        if (unavailableRect.left < unavailableRect.right) {
            SetTextColor(dc, highContrast ? GetSysColor(COLOR_GRAYTEXT) : ffui::ToColorRef(theme.textTertiary));
            DrawTextW(dc, L"(unavailable)", -1, &unavailableRect,
                      DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
    } else {
        if (catReserve > 0 && category != nullptr && category[0] != L'\0') {
            HFONT prevFont = badgeFont_ != nullptr ? static_cast<HFONT>(SelectObject(dc, badgeFont_)) : nullptr;
            RECT categoryRect{leftEdge + nameWidth + Scaled(10),
                              rowRect.top, contentRight, rowRect.bottom};
            if (categoryRect.left < categoryRect.right) {
                SetTextColor(dc, highContrast
                                     ? GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_GRAYTEXT)
                                     : ffui::ToColorRef(theme.textTertiary));
                DrawTextW(dc, category, -1, &categoryRect,
                          DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
            }
            if (prevFont != nullptr) SelectObject(dc, prevFont);
        }
        if (hasShortcut) {
            HFONT prevFont = badgeFont_ != nullptr ? static_cast<HFONT>(SelectObject(dc, badgeFont_)) : nullptr;
            const int pillH = Scaled(20);
            const int pillY = rowRect.top + ((rowRect.bottom - rowRect.top) - pillH) / 2;
            const int pillLeft = (std::max)(contentRight + Scaled(8), rightEdge - pillW);
            RECT pillRect{pillLeft, pillY, rightEdge, pillY + pillH};
            if (!highContrast) {
                const D2D1_COLOR_F pillBackdrop = emphasized ? CompositeOver(theme.selectionFill, baseSurface) : baseSurface;
                const COLORREF pillBgCol = ffui::ToColorRef(CompositeOver(theme.controlFill, pillBackdrop));
                const COLORREF pillStrokeCol = ffui::ToColorRef(CompositeOver(theme.cardStroke, pillBackdrop));
                UiGdiRoundedRect(dc, pillRect, pillBgCol, Scaled(static_cast<int>(UiMetrics::kRadiusControl)));
                DrawGdiRoundedOutline(dc, pillRect, pillStrokeCol, Scaled(static_cast<int>(UiMetrics::kRadiusControl)), 1);
            }
            SetTextColor(dc, highContrast
                                 ? GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT)
                                 : ffui::ToColorRef(theme.textSecondary));
            DrawTextW(dc, shortcut->c_str(), -1, &pillRect,
                      DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
            if (prevFont != nullptr) SelectObject(dc, prevFont);
        }
    }
    if ((item->itemState & ODS_FOCUS) != 0) {
        const COLORREF ringCol = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.focusStroke);
        DrawGdiRoundedOutline(dc, rowRect, ringCol, rowRadius, 1);
    }
    if (initialFont != nullptr) {
        SelectObject(dc, initialFont);
    }
    return true;
}

LRESULT CommandPalette::HandleCtlColor(UINT message, WPARAM wParam, LPARAM lParam) {
    const HDC dc = reinterpret_cast<HDC>(wParam);
    const HWND control = reinterpret_cast<HWND>(lParam);
    if (dc == nullptr || control == nullptr) return 0;
    const bool highContrast = ffui::UiSystemHighContrast();
    if (message == WM_CTLCOLOREDIT && control == edit_) {
        if (highContrast) {
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }
        const ffui::UiTheme theme = ffui::GetUiTheme(darkTheme_);
        const D2D1_COLOR_F inputBg = CompositeOver(theme.inputActiveBg, theme.contentLayerOpaque);
        SetBkColor(dc, ffui::ToColorRef(inputBg));
        SetTextColor(dc, ffui::ToColorRef(theme.text));
        return reinterpret_cast<LRESULT>(LazyThemeBrush(inputBg, ctlEditBrush_));
    }
    if (message == WM_CTLCOLORLISTBOX && control == list_) {
        if (highContrast) {
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }
        const ffui::UiTheme theme = ffui::GetUiTheme(darkTheme_);
        SetBkColor(dc, ffui::ToColorRef(theme.contentLayerOpaque));
        SetTextColor(dc, ffui::ToColorRef(theme.text));
        return reinterpret_cast<LRESULT>(LazyThemeBrush(theme.contentLayerOpaque, ctlListBrush_));
    }
    return 0;
}

} // namespace ffui
