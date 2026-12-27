#include "Renderer.h"
#include "UITheme.h"

#include <algorithm>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dcomp.lib")

using Microsoft::WRL::ComPtr;

namespace ffui {

struct Renderer::GpuChain {
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIFactory2> dxgiFactory;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<IDCompositionDevice> dcompDevice;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompVisual;
};

Renderer::Renderer() : gpu_(std::make_unique<GpuChain>()) {}

Renderer::~Renderer() = default;

bool Renderer::Initialize(HWND hwnd) {
    hwnd_ = hwnd;

    RECT clientRect{};
    GetClientRect(hwnd, &clientRect);
    const int rawWidth = clientRect.right - clientRect.left;
    const int rawHeight = clientRect.bottom - clientRect.top;
    // Minimized launches report a 0x0 client rect; clamping to >= 1x1 prevents
    // CreateSwapChainForComposition from failing at startup.
    width_ = static_cast<UINT>((std::max)(rawWidth, 1));
    height_ = static_cast<UINT>((std::max)(rawHeight, 1));

    return CreateDeviceChain();
}

// Builds the full D3D11/DXGI/D2D/DirectComposition chain from scratch. Used
// both by Initialize() and by device-loss recovery (RecreateDeviceChain), so
// a TDR or adapter change rebuilds everything the init path builds.
bool Renderer::CreateDeviceChain() {
    width_ = (std::max)(width_, 1u);
    height_ = (std::max)(height_, 1u);

    // Release device-bound resources and the previous chain first: the
    // DirectComposition target is bound to hwnd_, and a new target for the
    // same HWND requires the old one gone.
    sharedBrush_.Reset();
    d2dContext_.Reset();
    d2dDevice_.Reset();
    gpu_->dxgiDevice.Reset();
    gpu_->d3dDevice.Reset();
    gpu_->swapChain.Reset();
    gpu_->dcompVisual.Reset();
    gpu_->dcompTarget.Reset();
    gpu_->dcompDevice.Reset();
    gpu_->dxgiFactory.Reset();

    UINT deviceFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hrDevice = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, deviceFlags, nullptr, 0,
        D3D11_SDK_VERSION, &gpu_->d3dDevice, nullptr, nullptr);
    if (FAILED(hrDevice)) {
        hrDevice = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, deviceFlags, nullptr, 0,
            D3D11_SDK_VERSION, &gpu_->d3dDevice, nullptr, nullptr);
    }
    if (FAILED(hrDevice)) {
        return false;
    }
    if (FAILED(gpu_->d3dDevice.As(&gpu_->dxgiDevice))) {
        return false;
    }

    // The D2D factory is device-independent and survives device loss; only
    // the factory-created device/context below must be rebuilt.
    if (d2dFactory_ == nullptr) {
        D2D1_FACTORY_OPTIONS factoryOptions{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factoryOptions, d2dFactory_.GetAddressOf()))) {
            return false;
        }
    }
    if (FAILED(d2dFactory_->CreateDevice(gpu_->dxgiDevice.Get(), &d2dDevice_))) {
        return false;
    }
    if (FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dContext_))) {
        return false;
    }
    // DirectWrite factories are device-independent too; create once before
    // ApplyDpi() so text rendering params are configured immediately.
    if (dwriteFactory_ == nullptr) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                        reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf())))) {
            return false;
        }
    }
    ApplyDpi();

    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(gpu_->dxgiDevice->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&gpu_->dxgiFactory)))) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 swapChainDesc{};
    swapChainDesc.Width = width_;
    swapChainDesc.Height = height_;
    swapChainDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swapChainDesc.SampleDesc.Count = 1;
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.BufferCount = 2;
    swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    if (FAILED(gpu_->dxgiFactory->CreateSwapChainForComposition(gpu_->dxgiDevice.Get(), &swapChainDesc, nullptr, &gpu_->swapChain))) {
        return false;
    }

    if (FAILED(DCompositionCreateDevice(gpu_->dxgiDevice.Get(), IID_PPV_ARGS(&gpu_->dcompDevice)))) {
        return false;
    }
    // Keep the DirectComposition visual below native child HWNDs.  The shell
    // intentionally mixes the Direct2D workspace with Win32 chrome/surfaces.
    if (FAILED(gpu_->dcompDevice->CreateTargetForHwnd(hwnd_, FALSE, &gpu_->dcompTarget))) {
        return false;
    }
    if (FAILED(gpu_->dcompDevice->CreateVisual(&gpu_->dcompVisual))) {
        return false;
    }
    if (FAILED(gpu_->dcompVisual->SetContent(gpu_->swapChain.Get()))) {
        return false;
    }
    if (FAILED(gpu_->dcompTarget->SetRoot(gpu_->dcompVisual.Get()))) {
        return false;
    }
    gpu_->dcompDevice->Commit();

    return CreateTargetBitmap();
}

void Renderer::ConfigureTextRendering() {
    if (!d2dContext_) {
        return;
    }
    // Grayscale AA avoids ClearType RGB alpha fringes on premultiplied
    // DirectComposition swap chains composited over Mica Alt.
    d2dContext_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    if (!dwriteFactory_) {
        return;
    }
    ComPtr<IDWriteRenderingParams> monitorParams;
    HMONITOR monitor = (hwnd_ != nullptr && IsWindow(hwnd_))
        ? MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY)
        : nullptr;
    if (monitor == nullptr ||
        FAILED(dwriteFactory_->CreateMonitorRenderingParams(monitor, &monitorParams))) {
        dwriteFactory_->CreateRenderingParams(&monitorParams);
    }

    const float gamma = monitorParams ? monitorParams->GetGamma() : 1.8f;
    ComPtr<IDWriteRenderingParams> customParams;
    if (SUCCEEDED(dwriteFactory_->CreateCustomRenderingParams(
            gamma,
            1.0f,
            0.0f,
            DWRITE_PIXEL_GEOMETRY_FLAT,
            DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
            &customParams)) &&
        customParams) {
        d2dContext_->SetTextRenderingParams(customParams.Get());
    }
}

bool Renderer::CreateTargetBitmap() {
    ComPtr<IDXGISurface> surface;
    if (FAILED(gpu_->swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) {
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 bitmapProperties = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    ComPtr<ID2D1Bitmap1> targetBitmap;
    if (FAILED(d2dContext_->CreateBitmapFromDxgiSurface(surface.Get(), &bitmapProperties, &targetBitmap))) {
        return false;
    }
    d2dContext_->SetTarget(targetBitmap.Get());
    return true;
}

void Renderer::Resize(UINT width, UINT height) {
    if (width == 0 || height == 0 || gpu_->swapChain == nullptr) {
        return;
    }
    width_ = width;
    height_ = height;

    d2dContext_->SetTarget(nullptr);
    const HRESULT hrResize = gpu_->swapChain->ResizeBuffers(0, width_, height_, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hrResize)) {
        // The swap chain is broken (device removed/reset or render target
        // recreated); rebuild it from scratch in the new size rather than
        // presenting stale buffers. A failure here usually means the device
        // itself is gone -- fall back to the full recreation ladder.
        if (!RecreateSwapChainAndTarget()) {
            RecreateDeviceChain();
        }
        return;
    }
    ApplyDpi();
    CreateTargetBitmap();
}

bool Renderer::RecreateSwapChainAndTarget() {
    width_ = (std::max)(width_, 1u);
    height_ = (std::max)(height_, 1u);

    // Detach the (now stale) target bitmap before replacing the swap chain.
    d2dContext_->SetTarget(nullptr);

    DXGI_SWAP_CHAIN_DESC1 swapChainDesc{};
    swapChainDesc.Width = width_;
    swapChainDesc.Height = height_;
    swapChainDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swapChainDesc.SampleDesc.Count = 1;
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.BufferCount = 2;
    swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    ComPtr<IDXGISwapChain1> newSwapChain;
    if (FAILED(gpu_->dxgiFactory->CreateSwapChainForComposition(gpu_->dxgiDevice.Get(), &swapChainDesc, nullptr, &newSwapChain))) {
        return false;
    }
    gpu_->swapChain = newSwapChain;

    // The composition visual must point at the replacement swap chain; the
    // commit is required for the new content to take effect.
    if (FAILED(gpu_->dcompVisual->SetContent(gpu_->swapChain.Get()))) {
        return false;
    }
    gpu_->dcompDevice->Commit();

    if (!CreateTargetBitmap()) {
        return false;
    }

    deviceRecreated_ = true;
    return true;
}

void Renderer::ApplyDpi() {
    // The D2D device context defaults to 96 DPI. With per-monitor DPI awareness
    // enabled, set it to the DPI of the window the renderer is bound to so all
    // DIP-based drawing (columns, rows, fonts, treemap) scales correctly on
    // high-DPI displays. Querying the window rather than the system handles
    // per-monitor differences correctly when the window is moved across
    // monitors of different scales. At 100% scaling (96 DPI) this is a no-op.
    UINT dpi = 96;
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (user32) {
            using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
            auto getDpi = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(user32, "GetDpiForWindow"));
            if (getDpi) {
                const UINT windowDpi = getDpi(hwnd_);
                if (windowDpi != 0) {
                    dpi = windowDpi;
                }
            }
        }
    }
    dpiScale_ = static_cast<float>(dpi) / 96.0f;
    if (d2dContext_) {
        const float dpiFloat = static_cast<float>(dpi);
        d2dContext_->SetDpi(dpiFloat, dpiFloat);
        ConfigureTextRendering();
    }
}

ID2D1SolidColorBrush* Renderer::SolidBrush(D2D1_COLOR_F color) {
    if (!d2dContext_) {
        return nullptr;
    }
    if (!sharedBrush_) {
        if (FAILED(d2dContext_->CreateSolidColorBrush(color, &sharedBrush_))) {
            return nullptr;
        }
        return sharedBrush_.Get();
    }
    sharedBrush_->SetColor(color);
    return sharedBrush_.Get();
}

IDWriteTextFormat* Renderer::GetTextFormat(TextStyle style) {
    const size_t idx = static_cast<size_t>(style);
    if (idx >= textFormats_.size()) {
        return nullptr;
    }
    if (textFormats_[idx]) {
        return textFormats_[idx].Get();
    }
    if (!dwriteFactory_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf())))) {
            return nullptr;
        }
    }

    bool isIcon = false;
    float sizeDip = UiMetrics::kFontSizeBody;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_REGULAR;
    switch (style) {
        case TextStyle::Caption:
            sizeDip = UiMetrics::kFontSizeCaption;
            weight = DWRITE_FONT_WEIGHT_REGULAR;
            break;
        case TextStyle::Body:
            sizeDip = UiMetrics::kFontSizeBody;
            weight = DWRITE_FONT_WEIGHT_REGULAR;
            break;
        case TextStyle::BodySemibold:
            sizeDip = UiMetrics::kFontSizeBody;
            weight = DWRITE_FONT_WEIGHT_SEMI_BOLD;
            break;
        case TextStyle::Subtitle:
            sizeDip = UiMetrics::kFontSizeSubtitle;
            weight = DWRITE_FONT_WEIGHT_SEMI_BOLD;
            break;
        case TextStyle::Title:
            sizeDip = UiMetrics::kFontSizeTitle;
            weight = DWRITE_FONT_WEIGHT_SEMI_BOLD;
            break;
        case TextStyle::Icon10: isIcon = true; sizeDip = 10.0f; break;
        case TextStyle::Icon12: isIcon = true; sizeDip = 12.0f; break;
        case TextStyle::Icon14: isIcon = true; sizeDip = 14.0f; break;
        case TextStyle::Icon16: isIcon = true; sizeDip = 16.0f; break;
        case TextStyle::Icon20: isIcon = true; sizeDip = 20.0f; break;
        case TextStyle::Icon24: isIcon = true; sizeDip = 24.0f; break;
        case TextStyle::Icon40: isIcon = true; sizeDip = 40.0f; break;
    }

    const wchar_t* primaryFamily = isIcon
        ? ResolveUiIconFontFamily(dwriteFactory_.Get())
        : ResolveUiTextFontFamily(dwriteFactory_.Get());
    const wchar_t* fallbackFamily = isIcon ? L"Segoe MDL2 Assets" : L"Segoe UI";

    ComPtr<IDWriteTextFormat> format;
    HRESULT hr = dwriteFactory_->CreateTextFormat(
        primaryFamily, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        sizeDip, L"", &format);
    if (FAILED(hr)) {
        format.Reset();
        hr = dwriteFactory_->CreateTextFormat(
            fallbackFamily, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            sizeDip, L"", &format);
    }
    if (FAILED(hr) || !format) {
        return nullptr;
    }

    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (isIcon) {
        format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(format.Get(), &ellipsis)) && ellipsis) {
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            format->SetTrimming(&trimming, ellipsis.Get());
        }
    }

    textFormats_[idx] = std::move(format);
    return textFormats_[idx].Get();
}

void Renderer::TrimMemory() {
    if (!gpu_->dxgiDevice) {
        return;
    }
    ComPtr<IDXGIDevice3> dxgiDevice3;
    if (SUCCEEDED(gpu_->dxgiDevice.As(&dxgiDevice3)) && dxgiDevice3) {
        dxgiDevice3->Trim();
    }
}

ID2D1DeviceContext* Renderer::BeginFrame() {
    if (!d2dContext_) {
        if (!RecreateDeviceChain() || !d2dContext_) {
            return nullptr;
        }
    }
    d2dContext_->BeginDraw();
    return d2dContext_.Get();
}

void Renderer::EndFrame() {
    if (!d2dContext_ || !gpu_->swapChain) {
        return;
    }
    // Device-loss hardening: a failed EndDraw or a failed Present invalidates
    // the render path. D2DERR_RECREATE_TARGET (and DXGI device-removed
    // errors) mean the *D2D device* is lost -- a new swap chain against the
    // dead context would keep failing, so run the full recreation ladder
    // (d3dDevice -> dxgi -> d2d device/context -> swap chain -> target).
    // Other EndDraw failures are treated as target-level loss first, with the
    // full ladder as fallback. When EndDraw failed, skip Present -- there is
    // nothing ready to show, and Present on a stale/broken chain would only
    // produce a second spurious failure.
    const HRESULT hrEnd = d2dContext_->EndDraw();
    if (hrEnd == D2DERR_RECREATE_TARGET || hrEnd == DXGI_ERROR_DEVICE_REMOVED || hrEnd == DXGI_ERROR_DEVICE_RESET) {
        RecreateDeviceChain();
        return;
    }
    if (FAILED(hrEnd)) {
        if (!RecreateSwapChainAndTarget()) {
            RecreateDeviceChain();
        }
        return;
    }
    if (FAILED(gpu_->swapChain->Present(1, 0))) {
        if (!RecreateSwapChainAndTarget()) {
            RecreateDeviceChain();
        }
    }
}

// Full recovery from D2D/D3D device removal: rebuild every device-bound
// object exactly as Initialize() does. Device-independent resources (the D2D
// and DirectWrite factories) survive. On success, deviceRecreated_ fans out
// to consumers (WindowShell's ConsumeDeviceRecreated polling) so brushes and
// other device-dependent resources are recreated against the new context.
bool Renderer::RecreateDeviceChain() {
    if (!CreateDeviceChain()) {
        // Leave the broken state visible rather than pretending recovery
        // succeeded; the next frame will fail again and retry.
        return false;
    }
    deviceRecreated_ = true;
    return true;
}

bool Renderer::ConsumeDeviceRecreated() {
    const bool recreated = deviceRecreated_;
    deviceRecreated_ = false;
    return recreated;
}

} // namespace ffui
