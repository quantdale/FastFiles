#pragma once
#include <array>
#include <cstdint>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

namespace ffui {

enum class TextStyle : uint8_t {
    Caption = 0,
    Body,
    BodySemibold,
    Subtitle,
    Title,
    Icon10,
    Icon12,
    Icon14,
    Icon16,
    Icon20,
    Icon24,
    Icon40
};

inline constexpr size_t kTextStyleCount = static_cast<size_t>(TextStyle::Icon40) + 1;

// Task 5.1 & Fluent 2 Mica Alt renderer: Direct2D/DirectComposition window
// shell (design.md D1). Owns the D3D11/DXGI/D2D1/DirectComposition device
// chain and the premultiplied swap-chain-backed render target bound to a single
// HWND. Exposes BeginFrame/EndFrame, zero-allocation SolidBrush(), cached
// DirectWrite TextFormats, DPI/DIP geometry queries, Mica Alt state, and
// DXGI memory trimming on minimize.
class Renderer {
public:
    using TextStyle = ffui::TextStyle;

    bool Initialize(HWND hwnd);
    void Resize(UINT width, UINT height);
    void ApplyDpi();

    // Returns the device context to draw into, having already called
    // BeginDraw(). Caller must call EndFrame() when done.
    ID2D1DeviceContext* BeginFrame();
    void EndFrame();

    // Device-loss hardening: returns true exactly once if the render path was
    // recreated since the last call (EndDraw/Present failure, or a failed
    // ResizeBuffers) -- either the swap chain + target bitmap, or the full
    // D3D/D2D device chain after real device removal. WindowShell calls this
    // right after EndFrame() to fan out dirty marks so the next frame
    // repaints everything.
    bool ConsumeDeviceRecreated();

    // Zero per-frame COM allocation solid brush helper. Reuses a single
    // device-bound ID2D1SolidColorBrush (reset cleanly on device loss) and
    // updates its color in place.
    ID2D1SolidColorBrush* SolidBrush(D2D1_COLOR_F color);

    // Returns a lazily-created, cached device-independent DirectWrite text
    // format for the requested typography or icon style.
    IDWriteTextFormat* GetTextFormat(TextStyle style);

    // Hints DXGI to trim unused GPU memory (intended to be called on minimize).
    void TrimMemory();

    float DpiScale() const noexcept { return dpiScale_; }
    UINT PixelWidth() const noexcept { return width_; }
    UINT PixelHeight() const noexcept { return height_; }
    float DipWidth() const noexcept {
        return dpiScale_ > 0.0f ? static_cast<float>(width_) / dpiScale_ : static_cast<float>(width_);
    }
    float DipHeight() const noexcept {
        return dpiScale_ > 0.0f ? static_cast<float>(height_) / dpiScale_ : static_cast<float>(height_);
    }

    void SetMicaActive(bool active) noexcept { micaActive_ = active; }
    bool MicaActive() const noexcept { return micaActive_; }

    ID2D1Factory1* D2DFactory() const noexcept { return d2dFactory_.Get(); }
    IDWriteFactory* DWriteFactory() const noexcept { return dwriteFactory_.Get(); }

private:
    bool CreateDeviceChain();
    bool CreateTargetBitmap();
    bool RecreateSwapChainAndTarget();
    bool RecreateDeviceChain();
    void ConfigureTextRendering();

    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice_;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice_;
    Microsoft::WRL::ComPtr<ID2D1Factory1> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1Device> d2dDevice_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> d2dContext_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> sharedBrush_;
    std::array<Microsoft::WRL::ComPtr<IDWriteTextFormat>, kTextStyleCount> textFormats_{};

    Microsoft::WRL::ComPtr<IDXGIFactory2> dxgiFactory_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcompDevice_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> dcompTarget_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> dcompVisual_;

    HWND hwnd_ = nullptr;
    UINT width_ = 1;
    UINT height_ = 1;
    float dpiScale_ = 1.0f;
    bool micaActive_ = false;
    bool deviceRecreated_ = false;
};

} // namespace ffui
