#include "../TestSupport.h"
#include "Preview.h"
#include "ThumbnailCache.h"
#include "ffprotocol/WindowsPath.h"

#include <windows.h>
#include <winternl.h>
#include <cfapi.h>
#include <chrono>
#include <d2d1_1.h>
#include <d3d11.h>
#include <filesystem>
#include <fstream>
#include <objbase.h>
#include <shlobj.h>
#include <thread>
#include <vector>
#include <winioctl.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;
using namespace fftest;

namespace {

void WriteMinimalBmp(const std::filesystem::path& path) {
    const unsigned char bmp[58] = {
        'B', 'M',
        58, 0, 0, 0,
        0, 0, 0, 0,
        54, 0, 0, 0,
        40, 0, 0, 0,
        1, 0, 0, 0,
        1, 0, 0, 0,
        1, 0,
        24, 0,
        0, 0, 0, 0,
        4, 0, 0, 0,
        0, 0, 0, 0,
        0, 0, 0, 0,
        0, 0, 0, 0,
        0, 0, 0, 0,
        0x20, 0x90, 0xE0, 0x00,
    };
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bmp), sizeof(bmp));
}

bool CreateWarpD2DContext(ComPtr<ID2D1DeviceContext>& outContext) {
    ComPtr<ID3D11Device> d3dDevice;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &d3dDevice, nullptr, nullptr);
    if (FAILED(hr) || !d3dDevice) return false;
    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(d3dDevice.As(&dxgiDevice)) || !dxgiDevice) return false;
    ComPtr<ID2D1Factory1> d2dFactory;
    D2D1_FACTORY_OPTIONS opts{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, opts, d2dFactory.GetAddressOf())) || !d2dFactory) {
        return false;
    }
    ComPtr<ID2D1Device> d2dDevice;
    if (FAILED(d2dFactory->CreateDevice(dxgiDevice.Get(), &d2dDevice)) || !d2dDevice) return false;
    return SUCCEEDED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &outContext)) &&
           outContext != nullptr;
}

bool WaitForBitmap(ffui::ThumbnailCache& cache, ID2D1DeviceContext* context,
                   const std::wstring& path, UINT targetPx, ComPtr<ID2D1Bitmap1>& outBitmap) {
    for (int attempt = 0; attempt < 300; ++attempt) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (cache.Get(context, path, targetPx, outBitmap.ReleaseAndGetAddressOf()) && outBitmap != nullptr) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

void TestCloudClassificationAndCacheOnlyPath() {
    Check(ffui::IsCloudPlaceholderAttributes(FILE_ATTRIBUTE_OFFLINE),
          "ThumbnailCache cloud check recognizes FILE_ATTRIBUTE_OFFLINE");
    Check(ffui::IsCloudPlaceholderAttributes(FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS),
          "ThumbnailCache cloud check recognizes FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS");
    Check(ffui::IsCloudPlaceholderAttributes(FILE_ATTRIBUTE_RECALL_ON_OPEN),
          "ThumbnailCache cloud check recognizes FILE_ATTRIBUTE_RECALL_ON_OPEN");
    Check(!ffui::IsCloudPlaceholderAttributes(FILE_ATTRIBUTE_UNPINNED),
          "FILE_ATTRIBUTE_UNPINNED alone is not treated as dehydrated");
    Check(!ffui::IsDehydratedCloudPlaceholder(FILE_ATTRIBUTE_REPARSE_POINT, IO_REPARSE_TAG_CLOUD_6),
          "hydrated IN_SYNC cloud placeholder stays eligible");
    Check(!ffui::IsDehydratedCloudPlaceholder(FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_UNPINNED,
                                              IO_REPARSE_TAG_CLOUD_6),
          "hydrated IN_SYNC unpinned cloud placeholder stays eligible");
    Check(ffui::IsDehydratedCloudPlaceholder(FILE_ATTRIBUTE_REPARSE_POINT, IO_REPARSE_TAG_CLOUD),
          "partially-on-disk cloud placeholder classifies as dehydrated");
    const DWORD partialCloudAttrs =
        FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_UNPINNED;
    const CF_PLACEHOLDER_STATE state =
        CfGetPlaceholderStateFromAttributeTag(partialCloudAttrs, IO_REPARSE_TAG_CLOUD);
    if (state != CF_PLACEHOLDER_STATE_INVALID &&
        (state & CF_PLACEHOLDER_STATE_PLACEHOLDER) != 0 &&
        (state & (CF_PLACEHOLDER_STATE_PARTIAL | CF_PLACEHOLDER_STATE_PARTIALLY_ON_DISK)) != 0) {
        Check(ffui::IsDehydratedCloudPlaceholder(partialCloudAttrs, IO_REPARSE_TAG_CLOUD),
              "partial cloud reparse attribute+tag classifies as dehydrated");
    }
}

void TestThumbnailCacheCloudAndReleaseMatchingPaths() {
    ComPtr<ID2D1DeviceContext> d2dContext;
    Check(CreateWarpD2DContext(d2dContext), "WARP D2D1DeviceContext created for ThumbnailCache test");
    if (!d2dContext) return;

    HWND owner = CreateWindowExW(0, L"STATIC", L"thumb-cloud-test", 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, nullptr, nullptr, nullptr);
    Check(owner != nullptr, "message-only owner window created");
    if (!owner) return;

    wchar_t temp[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, temp) != 0, "temporary path available");
    const auto root = std::filesystem::path(temp) /
        (L"FastFiles-thumb-cloud-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    const auto fooDir = root / L"foo";
    const auto fooSubDir = fooDir / L"nested";
    const auto foobarDir = root / L"foobar";
    std::filesystem::create_directories(fooSubDir);
    std::filesystem::create_directories(foobarDir);

    const auto fooBmp = fooDir / L"sample.bmp";
    const auto nestedBmp = fooSubDir / L"child.bmp";
    const auto siblingBmp = foobarDir / L"sibling.bmp";
    const auto offlineBmp = root / L"offline-cloud.bmp";
    WriteMinimalBmp(fooBmp);
    WriteMinimalBmp(nestedBmp);
    WriteMinimalBmp(siblingBmp);
    WriteMinimalBmp(offlineBmp);
    Check(SetFileAttributesW(offlineBmp.c_str(), FILE_ATTRIBUTE_OFFLINE) != FALSE,
          "test file marked with FILE_ATTRIBUTE_OFFLINE");

    {
        ffui::ThumbnailCache cache(owner);

        // Prefetch with FILE_ATTRIBUTE_OFFLINE / RECALL_* must not hang, crash,
        // or omit SIIGBF_INCACHEONLY. Note: Shell may still return a cached icon
        // via SIIGBF_ICONONLY | SIIGBF_INCACHEONLY or nullptr if uncached; either
        // is valid and non-hydrating.
        cache.Prefetch(offlineBmp.wstring(), 96, FILE_ATTRIBUTE_OFFLINE);
        cache.Prefetch(fooBmp.wstring(), 96, 0);
        cache.Prefetch(nestedBmp.wstring(), 96, 0);
        cache.Prefetch(siblingBmp.wstring(), 96, 0);

        ComPtr<ID2D1Bitmap1> bmpFoo;
        ComPtr<ID2D1Bitmap1> bmpNested;
        ComPtr<ID2D1Bitmap1> bmpSibling;
        Check(WaitForBitmap(cache, d2dContext.Get(), fooBmp.wstring(), 96, bmpFoo),
              "foo sample thumbnail resolved and cached");
        Check(WaitForBitmap(cache, d2dContext.Get(), nestedBmp.wstring(), 96, bmpNested),
              "nested foo thumbnail resolved and cached");
        Check(WaitForBitmap(cache, d2dContext.Get(), siblingBmp.wstring(), 96, bmpSibling),
              "foobar sibling thumbnail resolved and cached");

        // ReleaseMatchingPaths on fooDir must evict fooBmp and nestedBmp,
        // while keeping siblingBmp ("foobar") intact.
        cache.ReleaseMatchingPaths({fooDir.wstring()}, 1000);

        ComPtr<ID2D1Bitmap1> afterBmp;
        Check(!cache.Get(d2dContext.Get(), fooBmp.wstring(), 96, afterBmp.ReleaseAndGetAddressOf()),
              "ReleaseMatchingPaths removes direct cached thumbnail for target path");
        Check(!cache.Get(d2dContext.Get(), nestedBmp.wstring(), 96, afterBmp.ReleaseAndGetAddressOf()),
              "ReleaseMatchingPaths removes descendant cached thumbnail under target directory");
        Check(cache.Get(d2dContext.Get(), siblingBmp.wstring(), 96, afterBmp.ReleaseAndGetAddressOf()) &&
                  afterBmp != nullptr,
              "ReleaseMatchingPaths preserves sibling prefix foobar");

        // Also exercise ReleaseMatchingPaths with queued + in-flight burst
        // followed by immediate filesystem deletion of the released subtree.
        const auto burstDir = fooDir / L"burst";
        std::filesystem::create_directories(burstDir);
        std::vector<std::filesystem::path> burstFiles;
        for (int i = 0; i < 32; ++i) {
            auto p = burstDir / (L"item-" + std::to_wstring(i) + L".bmp");
            WriteMinimalBmp(p);
            burstFiles.push_back(p);
        }
        const auto keepAfter = foobarDir / L"keep-after.bmp";
        WriteMinimalBmp(keepAfter);

        cache.Prefetch(keepAfter.wstring(), 96, 0);
        for (const auto& p : burstFiles) {
            cache.Prefetch(p.wstring(), 96, 0);
        }
        cache.ReleaseMatchingPaths({fooDir.wstring()}, 2000);

        std::filesystem::remove_all(fooDir, ec);
        Check(!ec && !std::filesystem::exists(fooDir),
              "released subtree deletes cleanly after ReleaseMatchingPaths");

        ComPtr<ID2D1Bitmap1> keepBmp;
        Check(WaitForBitmap(cache, d2dContext.Get(), keepAfter.wstring(), 96, keepBmp),
              "non-matching sibling queued alongside burst still resolves cleanly");
    }

    SetFileAttributesW(offlineBmp.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::filesystem::remove_all(root, ec);
    Check(!ec, "thumbnail cloud fixture cleanup failed");
    DestroyWindow(owner);
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    fftest::Check(appDataSandbox.IsActive(), "thumbnail cloud test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM init succeeds");
    TestCloudClassificationAndCacheOnlyPath();
    TestThumbnailCacheCloudAndReleaseMatchingPaths();
    CoUninitialize();
    return fftest::FailureCount();
}
