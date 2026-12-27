#include "IconCache.h"

#include "UITheme.h"
#include "ShutdownDiagnostics.h"

#include <algorithm>
#include <cwctype>
#include <shellapi.h>

namespace ffui {
namespace {

inline wchar_t FastLowerWchar(wchar_t ch) noexcept {
    if (ch >= L'A' && ch <= L'Z') {
        return static_cast<wchar_t>(ch + (L'a' - L'A'));
    }
    if (static_cast<uint16_t>(ch) >= 128u) {
        return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
    }
    return ch;
}

template <size_t N>
std::wstring_view NormalizeToStackOrHeap(std::wstring_view raw, wchar_t (&stackBuf)[N], std::wstring& heapBuf) {
    if (raw.size() <= N) {
        for (size_t i = 0; i < raw.size(); ++i) {
            stackBuf[i] = FastLowerWchar(raw[i]);
        }
        return std::wstring_view(stackBuf, raw.size());
    }
    heapBuf.resize(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        heapBuf[i] = FastLowerWchar(raw[i]);
    }
    return heapBuf;
}

} // namespace

using Microsoft::WRL::ComPtr;

std::wstring IconCache::NormalizeCacheKey(std::wstring_view key) {
    std::wstring lowered;
    lowered.resize(key.size());
    for (size_t i = 0; i < key.size(); ++i) {
        lowered[i] = FastLowerWchar(key[i]);
    }
    return lowered;
}

IconCache::IconCache(HWND owner)
    : owner_(owner),
      dpiScale_(UiDpiScaleForWindow(owner)),
      iconSizeDip_(GetUiDensity(gUiDensityProfile).iconSize) {
    bitmaps_.reserve(64);
    pendingIcons_.reserve(32);
    queuedSet_.reserve(32);
    worker_ = std::thread(&IconCache::WorkerMain, this);
}

IconCache::~IconCache() {
    {
        // Publish under the worker's wait mutex: a notify sent outside it can
        // land before WorkerLoop registers its wait, and the join below would
        // then block until some unrelated prefetch wakes the worker.
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_.store(true, std::memory_order_release);
        // original-vision-journey-recovery 4.8: abandon work nobody can use.
        queue_.clear();
        queuedSet_.clear();
    }
    workAvailable_.notify_all();
    if (worker_.joinable()) {
        AppendShutdownPhase(L"icon-worker-join", L"begin");
        worker_.join();
        AppendShutdownPhase(L"icon-worker-join", L"end");
    }
    // Release any HICONs the worker resolved but the UI thread never converted.
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : pendingIcons_) {
        if (entry.second != nullptr) {
            DestroyIcon(entry.second);
            entry.second = nullptr;
        }
    }
    pendingIcons_.clear();
}

void IconCache::Prefetch(const std::wstring& rawKey) {
    wchar_t stackBuf[32];
    std::wstring heapBuf;
    const std::wstring_view keyView = NormalizeToStackOrHeap(rawKey, stackBuf, heapBuf);

    bool notifyWorker = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_.load(std::memory_order_relaxed)) {
            return;
        }
        if (bitmaps_.find(keyView) != bitmaps_.end() ||
            pendingIcons_.find(keyView) != pendingIcons_.end() ||
            queuedSet_.find(keyView) != queuedSet_.end()) {
            return;
        }
        std::wstring key(keyView);
        queue_.push_back(key);
        queuedSet_.insert(std::move(key));
        notifyWorker = true;
    }
    if (notifyWorker) {
        workAvailable_.notify_one();
    }
}

void IconCache::WorkerMain() {
    // Shell icon resolution can reach COM-based IExtractIcon handlers inside
    // SHGetFileInfoW; this raw std::thread has no apartment of its own, so
    // initialize COM here (the UI thread's OleInitialize does not carry over)
    // and uninitialize on the way out. If initialization fails the worker
    // still runs -- SHGFI_USEFILEATTRIBUTES resolution mostly works without
    // COM -- but COM-based icon handlers may then fall back to generic icons.
    const bool comInitialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    WorkerLoop();
    if (comInitialized) {
        CoUninitialize();
    }
}

void IconCache::WorkerLoop() {
    for (;;) {
        std::wstring key;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            workAvailable_.wait(lock, [this] { return stopping_.load(std::memory_order_acquire) || !queue_.empty(); });
            if (stopping_.load(std::memory_order_acquire)) {
                return;
            }
            key = std::move(queue_.front());
            queue_.pop_front();
            queuedSet_.erase(key);
        }

        HICON icon = ResolveIcon(key);
        if (icon == nullptr) {
            continue;
        }
        bool shouldNotify = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Keep the first unresolved icon for a key; drop later duplicates
            // so GDI handles stay bounded.
            if (stopping_.load(std::memory_order_acquire) || pendingIcons_.find(key) != pendingIcons_.end()) {
                DestroyIcon(icon);
                continue;
            }
            pendingIcons_.emplace(std::move(key), icon);
            shouldNotify = (owner_ != nullptr);
        }
        if (shouldNotify && !stopping_.load(std::memory_order_acquire)) {
            PostMessageW(owner_, WM_APP_ICON_READY, 0, 0);
        }
    }
}

HICON IconCache::ResolveIcon(const std::wstring& key) {
    SHFILEINFOW info{};
    info.hIcon = nullptr;

    if (key == FolderKey()) {
        HICON icon = nullptr;
        // Pseudo-path + FILE_ATTRIBUTE_DIRECTORY + SHGFI_USEFILEATTRIBUTES:
        // the shell returns the generic folder icon without touching the disk.
        if (SHGetFileInfoW(L"folder", FILE_ATTRIBUTE_DIRECTORY, &info, static_cast<UINT>(sizeof(info)),
                           SHGFI_ICON | SHGFI_USEFILEATTRIBUTES) != 0 &&
            info.hIcon != nullptr) {
            icon = info.hIcon;
        }
        if (icon == nullptr) {
            // Fallback: the stock folder icon, also disk-free.
            SHSTOCKICONINFO stock{};
            stock.cbSize = static_cast<DWORD>(sizeof(stock));
            if (SUCCEEDED(SHGetStockIconInfo(SIID_FOLDER, SHGSI_ICON, &stock)) && stock.hIcon != nullptr) {
                icon = stock.hIcon;
            }
        }
        return icon;
    }

    // File type key: a pseudo filename carries the extension so
    // SHGFI_USEFILEATTRIBUTES resolves the right type icon (still no I/O).
    std::wstring pseudoPath = L"file";
    if (!key.empty()) {
        if (key[0] == L'.') {
            pseudoPath += key;
        } else {
            pseudoPath += L".";
            pseudoPath += key;
        }
    }
    if (SHGetFileInfoW(pseudoPath.c_str(), FILE_ATTRIBUTE_NORMAL, &info, static_cast<UINT>(sizeof(info)),
                       SHGFI_ICON | SHGFI_USEFILEATTRIBUTES) != 0 &&
        info.hIcon != nullptr) {
        return info.hIcon;
    }
    return nullptr;
}

bool IconCache::Get(ID2D1DeviceContext* context, const std::wstring& rawKey, ID2D1Bitmap1** outBitmap) {
    if (outBitmap == nullptr) {
        return false;
    }
    *outBitmap = nullptr;
    if (context == nullptr) {
        return false;
    }

    wchar_t stackBuf[32];
    std::wstring heapBuf;
    const std::wstring_view keyView = NormalizeToStackOrHeap(rawKey, stackBuf, heapBuf);

    // Read DPI directly from the D2D context (zero GetModuleHandleW/GetProcAddress
    // or GetDpiForWindow calls inside the lock).
    float dpiX = 96.0f;
    float dpiY = 96.0f;
    context->GetDpi(&dpiX, &dpiY);
    const float targetDip = GetUiDensity(gUiDensityProfile).iconSize;

    HICON icon = nullptr;
    float effectiveScale = 1.0f;
    std::wstring keyForConvert;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const float scale = (dpiX > 0.0f) ? (dpiX / 96.0f) : dpiScale_;
        if (dpiScale_ != scale || iconSizeDip_ != targetDip) {
            bitmaps_.clear();
            lruOrder_.clear();
            dpiScale_ = scale;
            iconSizeDip_ = targetDip;
        }

        auto found = bitmaps_.find(keyView);
        if (found != bitmaps_.end()) {
            if (found->second.lruIt != lruOrder_.begin()) {
                lruOrder_.splice(lruOrder_.begin(), lruOrder_, found->second.lruIt);
            }
            found->second.bitmap.CopyTo(outBitmap);
            return true;
        }

        // Not cached yet: pop a worker-resolved icon if one is waiting.
        auto pending = pendingIcons_.find(keyView);
        if (pending == pendingIcons_.end()) {
            return false;
        }
        icon = pending->second;
        keyForConvert = pending->first;
        pendingIcons_.erase(pending);
        effectiveScale = dpiScale_;
    }

    return ConvertPendingIcon(context, keyForConvert, icon, effectiveScale, targetDip, outBitmap);
}

void IconCache::Flush() {
    const float newScale = UiDpiScaleForWindow(owner_);
    const float newDip = GetUiDensity(gUiDensityProfile).iconSize;
    std::lock_guard<std::mutex> lock(mutex_);
    bitmaps_.clear();
    lruOrder_.clear();
    dpiScale_ = newScale;
    iconSizeDip_ = newDip;
}

float IconCache::DpiScale() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dpiScale_;
}

HRESULT IconCache::EnsureWicFactory() {
    if (wicFactory_ != nullptr) {
        return S_OK;
    }
    return CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory_));
}

bool IconCache::ConvertPendingIcon(ID2D1DeviceContext* context,
                                   const std::wstring& key,
                                   HICON icon,
                                   float dpiScale,
                                   float iconSizeDip,
                                   ID2D1Bitmap1** outBitmap) {
    UINT targetPx = static_cast<UINT>(iconSizeDip * dpiScale + 0.5f);
    if (targetPx == 0) {
        targetPx = 1;
    }
    if (FAILED(EnsureWicFactory()) || wicFactory_ == nullptr) {
        DestroyIcon(icon);
        return false;
    }

    ComPtr<IWICBitmap> sourceBitmap;
    HRESULT hr = wicFactory_->CreateBitmapFromHICON(icon, sourceBitmap.GetAddressOf());
    if (FAILED(hr)) {
        DestroyIcon(icon);
        return false;
    }

    ComPtr<IWICBitmapSource> source = sourceBitmap;
    UINT sourceWidth = 0;
    UINT sourceHeight = 0;
    sourceBitmap->GetSize(&sourceWidth, &sourceHeight);
    if (sourceWidth != targetPx || sourceHeight != targetPx) {
        ComPtr<IWICBitmapScaler> scaler;
        hr = wicFactory_->CreateBitmapScaler(scaler.GetAddressOf());
        if (SUCCEEDED(hr)) {
            hr = scaler->Initialize(sourceBitmap.Get(), targetPx, targetPx, WICBitmapInterpolationModeHighQualityCubic);
        }
        if (SUCCEEDED(hr)) {
            source = scaler;
        }
        // On scaler failure the unscaled source bitmap is used as-is.
    }

    ComPtr<IWICFormatConverter> converter;
    hr = wicFactory_->CreateFormatConverter(converter.GetAddressOf());
    if (FAILED(hr) ||
        FAILED(converter->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        DestroyIcon(icon);
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 bitmapProperties = {};
    bitmapProperties.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bitmapProperties.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    bitmapProperties.dpiX = 96.0f;
    bitmapProperties.dpiY = 96.0f;

    ComPtr<ID2D1Bitmap1> bitmap;
    hr = context->CreateBitmapFromWicBitmap(converter.Get(), &bitmapProperties, bitmap.GetAddressOf());
    if (FAILED(hr) || !bitmap) {
        DestroyIcon(icon);
        return false;
    }
    // The D2D bitmap is a copy; the HICON is now ours to destroy.
    DestroyIcon(icon);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto existing = bitmaps_.find(key);
        if (existing != bitmaps_.end()) {
            existing->second.bitmap = bitmap;
            if (existing->second.lruIt != lruOrder_.begin()) {
                lruOrder_.splice(lruOrder_.begin(), lruOrder_, existing->second.lruIt);
            }
        } else {
            lruOrder_.push_front(key);
            bitmaps_.emplace(key, CachedBitmapEntry{bitmap, lruOrder_.begin()});
            while (bitmaps_.size() > kMaxCachedBitmaps && !lruOrder_.empty()) {
                const std::wstring victim = std::move(lruOrder_.back());
                lruOrder_.pop_back();
                bitmaps_.erase(victim);
            }
        }
    }

    if (outBitmap != nullptr) {
        bitmap.CopyTo(outBitmap);
    }
    return true;
}

}  // namespace ffui
