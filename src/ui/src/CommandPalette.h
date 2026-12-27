#pragma once

#include <functional>
#include <string>
#include <vector>
#include <windows.h>

#include "CommandSystem.h"

namespace ffui {

class CommandPalette {
public:
    ~CommandPalette();
    bool Initialize(HWND owner, const CommandRegistry* registry, const ShortcutMap* shortcuts,
                    std::function<void(const std::wstring&)> execute);
    void Show(CommandContext context);
    void Hide();
    void UpdateContext(CommandContext context);
    bool Visible() const { return visible_; }
    // final-local-certification-closure FC-001: verified focus acquisition.
    // Show() calls EnsureEditFocus() best-effort; text entry (product or
    // harness) may proceed only when EditHasFocus() / the PaletteFocusReady
    // predicate holds. Returns false when the edit is missing or focus could
    // not be verified, never claiming readiness that was not observed.
    bool EnsureEditFocus();
    bool EditHasFocus() const;
    bool HandleMessage(const MSG& message);
    bool HandleOwnerCommand(WPARAM wParam, LPARAM lParam);
    void SetDarkTheme(bool dark);
    void OnDpiChanged();
    // WM_DRAWITEM from the owner window or palette frame for the owner-drawn list box.
    bool HandleDrawItem(LPARAM lParam);
    // WM_CTLCOLOREDIT / WM_CTLCOLORLISTBOX; returns the themed background brush
    // (never 0 on success), or 0 when the message targets a control the palette
    // does not own.
    LRESULT HandleCtlColor(UINT message, WPARAM wParam, LPARAM lParam);
    void Reposition();

private:
    void RefreshResults();
    void ExecuteSelected();
    void ApplyDensityMetrics();
    void ApplyWindowChrome();
    void ResetThemeBrushes();
    void RebuildFonts();
    void PaintFrame(HDC dc);
    bool GlyphMapped(HDC dc, wchar_t glyph) const;
    static LRESULT CALLBACK FrameWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleFrameMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK ListSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                             UINT_PTR subclassId, DWORD_PTR referenceData);
    int Scaled(int dipValue) const;

    HWND owner_ = nullptr;
    HWND frame_ = nullptr;
    HWND edit_ = nullptr;
    HWND list_ = nullptr;
    const CommandRegistry* registry_ = nullptr;
    const ShortcutMap* shortcuts_ = nullptr;
    std::function<void(const std::wstring&)> execute_;
    CommandContext context_;
    std::vector<PaletteResult> results_;
    std::wstring inlineStatus_;
    RECT inputBoxRect_{};
    int dividerY_ = 0;
    int statusTopY_ = 0;
    bool visible_ = false;
    bool darkTheme_ = false;
    // Themed chrome: Windows 11 Segoe UI Variable Text / Segoe UI fonts and
    // cached GDI brushes (invalidated on theme change/teardown).
    HFONT paletteFont_ = nullptr;
    HFONT glyphFont_ = nullptr;
    HFONT badgeFont_ = nullptr;
    HBRUSH ctlEditBrush_ = nullptr;
    HBRUSH ctlListBrush_ = nullptr;
};

} // namespace ffui
