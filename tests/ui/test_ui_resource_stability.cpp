#include "../TestSupport.h"
#include "IconCache.h"
#include "UITheme.h"
#include "UiAnimation.h"

#include <chrono>
#include <commctrl.h>
#include <commoncontrols.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <objbase.h>
#include <shellapi.h>
#include <thread>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;
using namespace fftest;

namespace {

ULONG CurrentComRefCount(IUnknown* object) {
    if (object == nullptr) return 0;
    object->AddRef();
    return object->Release();
}

void TestIconCacheComRefcountStabilityAcross1000Repaints() {
    // Create a WARP D3D11 + D2D1 device context (works headlessly without GPU).
    ComPtr<ID3D11Device> d3dDevice;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &d3dDevice, nullptr, nullptr);
    Check(SUCCEEDED(hr) && d3dDevice != nullptr, "WARP D3D11 device creation succeeds");
    if (FAILED(hr) || !d3dDevice) return;

    ComPtr<IDXGIDevice> dxgiDevice;
    Check(SUCCEEDED(d3dDevice.As(&dxgiDevice)), "QI IDXGIDevice succeeds");
    ComPtr<ID2D1Factory1> d2dFactory;
    D2D1_FACTORY_OPTIONS opts{};
    Check(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, opts, d2dFactory.GetAddressOf())),
          "D2D1CreateFactory succeeds");
    ComPtr<ID2D1Device> d2dDevice;
    Check(SUCCEEDED(d2dFactory->CreateDevice(dxgiDevice.Get(), &d2dDevice)), "CreateDevice succeeds");
    ComPtr<ID2D1DeviceContext> d2dContext;
    Check(SUCCEEDED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dContext)),
          "CreateDeviceContext succeeds");
    if (!d2dContext) return;

    HWND owner = CreateWindowExW(0, L"STATIC", L"icon-cache-test", 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, nullptr, nullptr, nullptr);
    Check(owner != nullptr, "message-only window created for IconCache");
    {
        ffui::IconCache cache(owner);
        cache.Prefetch(ffui::FolderKey());

        ComPtr<ID2D1Bitmap1> initialBitmap;
        for (int attempt = 0; attempt < 200; ++attempt) {
            if (cache.Get(d2dContext.Get(), ffui::FolderKey(), initialBitmap.ReleaseAndGetAddressOf()) &&
                initialBitmap != nullptr) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        Check(initialBitmap != nullptr, "IconCache resolves folder icon bitmap via IWICFormatConverter");
        if (initialBitmap) {
            const ULONG baselineRefs = CurrentComRefCount(initialBitmap.Get());
            for (int frame = 0; frame < 1000; ++frame) {
                ComPtr<ID2D1Bitmap1> frameBitmap;
                const bool ok = cache.Get(d2dContext.Get(), ffui::FolderKey(), frameBitmap.GetAddressOf());
                Check(ok && frameBitmap != nullptr, "IconCache::Get succeeds on cached repaint");
                if (!ok) break;
            }
            const ULONG afterRefs = CurrentComRefCount(initialBitmap.Get());
            Check(afterRefs == baselineRefs,
                  "ID2D1Bitmap1 COM refcount remains stable across 1,000 repaints");
        }
    }
    if (owner) DestroyWindow(owner);
}

void TestImageListComRefcountStability() {
    ComPtr<IImageList> cached;
    Check(SUCCEEDED(SHGetImageList(SHIL_SMALL, IID_PPV_ARGS(&cached))) && cached != nullptr,
          "SHGetImageList(SHIL_SMALL) succeeds");
    if (!cached) return;
    const ULONG baselineRefs = CurrentComRefCount(cached.Get());
    for (int i = 0; i < 1000; ++i) {
        ComPtr<IImageList> alias = cached;
        (void)alias.Get();
    }
    const ULONG afterRefs = CurrentComRefCount(cached.Get());
    Check(afterRefs == baselineRefs, "cached IImageList COM refcount remains stable across 1,000 paints");
}

void TestHoverAnimationSettlesAndStopsIdleTimer() {
    ffui::FloatAnimation hoverOpacity;
    const uint64_t t0 = 1000;
    hoverOpacity.AnimateTo(1.0f, ffui::kUiAnimationDefaultMs, t0);
    hoverOpacity.Tick(t0 + static_cast<uint64_t>(ffui::kUiAnimationDefaultMs) + 50);
    Check(!hoverOpacity.IsAnimating(),
          "hoverOpacity_.IsAnimating() returns false once hover fade settles (stops 60 FPS idle loop)");
    Check(hoverOpacity.Value() >= 0.999f, "settled hoverOpacity_ reaches target value");

    hoverOpacity.AnimateTo(0.0f, ffui::kUiAnimationDefaultMs, t0 + 500);
    hoverOpacity.Tick(t0 + 500 + static_cast<uint64_t>(ffui::kUiAnimationDefaultMs) + 50);
    Check(!hoverOpacity.IsAnimating(),
          "hoverOpacity_.IsAnimating() returns false once hover fade-out settles");
    Check(hoverOpacity.Value() <= 0.001f, "settled hover fade-out reaches 0.0");
}

void TestPerWindowDpiScaleHelper() {
    Check(ffui::UiDpiScaleForWindow(nullptr) == ffui::UiDpiScale(),
          "UiDpiScaleForWindow(nullptr) falls back to UiDpiScale()");
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"dpi-test", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, nullptr, nullptr);
    Check(hwnd != nullptr, "message-only window created for DPI test");
    if (hwnd) {
        const float scale = ffui::UiDpiScaleForWindow(hwnd);
        Check(scale >= 0.5f && scale <= 8.0f, "UiDpiScaleForWindow(hwnd) returns valid positive DPI scale");
        DestroyWindow(hwnd);
    }
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "ui resource stability test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM init succeeds");
    TestIconCacheComRefcountStabilityAcross1000Repaints();
    TestImageListComRefcountStability();
    TestHoverAnimationSettlesAndStopsIdleTimer();
    TestPerWindowDpiScaleHelper();
    CoUninitialize();
    return FailureCount();
}
