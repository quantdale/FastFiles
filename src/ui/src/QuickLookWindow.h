#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "Preview.h"

namespace ffui {

// Floating Space-bar Quick Look viewer supporting high-res WIC images (with
// zoom & pan), syntax-tinted scrollable code/text/ZIP previews with line
// numbers, Shell thumbnail previews, and sibling navigation (Left/Right).
class QuickLookWindow {
public:
    QuickLookWindow();
    ~QuickLookWindow();

    void SetOpenFileCallback(std::function<void(const std::wstring&)> cb) { openFileCb_ = std::move(cb); }
    void SetCopyPathCallback(std::function<void(const std::wstring&)> cb) { copyPathCb_ = std::move(cb); }

    bool Show(HWND owner, const std::vector<std::wstring>& siblingFiles, size_t initialIndex,
              bool darkTheme, uint64_t previewLimitBytes = 4 * 1024 * 1024);
    void Close();
    bool CloseIfMatchingPaths(const std::vector<std::wstring>& targetPaths);
    bool IsOpen() const { return hwnd_ != nullptr && IsWindowVisible(hwnd_); }
    HWND Hwnd() const { return hwnd_; }
    std::wstring CurrentFilePath() const { return currentIndex_ < files_.size() ? files_[currentIndex_] : L""; }
    void ApplyTheme(bool darkTheme);

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    void LoadCurrentFile();
    void StepFile(int delta);
    void ApplyWindowChrome();
    void EnsureD2DResources();
    void DiscardD2DResources();
    ID2D1SolidColorBrush* SolidBrush(D2D1_COLOR_F color);
    void Paint();
    void RebuildLines();
    void HitTestHeaderButton(float dipX, float dipY);

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    bool darkTheme_ = true;
    uint64_t previewLimitBytes_ = 4 * 1024 * 1024;
    std::vector<std::wstring> files_;
    size_t currentIndex_ = 0;

    std::unique_ptr<PreviewController> previewController_;
    std::shared_ptr<std::atomic<bool>> callbackAlive_;
    uint64_t currentRequestId_ = 0;
    PreviewResult preview_{};
    bool loading_ = false;
    uint64_t currentFileSize_ = 0;
    bool currentIsDir_ = false;
    std::vector<std::wstring> textLines_;

    // Image pan/zoom state
    float zoom_ = 1.0f;
    bool fitMode_ = true;
    float panX_ = 0.0f;
    float panY_ = 0.0f;
    bool panning_ = false;
    POINT lastMouse_{};

    // Text scroll & hover state (DIPs)
    float textScrollY_ = 0.0f;
    int hoveredBtn_ = -1;
    bool trackingMouseLeave_ = false;

    // D2D / DirectWrite resources
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> solidBrush_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> previewBitmap_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> titleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> captionFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> codeFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> glyphFormat_;

    // Header button rects (DIPs): 0=Prev, 1=Next, 2=Open, 3=Copy, 4=Close
    D2D1_RECT_F headerBtnRects_[5]{};

    std::function<void(const std::wstring&)> openFileCb_;
    std::function<void(const std::wstring&)> copyPathCb_;

    static constexpr UINT kMsgPreviewReady = WM_APP + 61;
};

} // namespace ffui
