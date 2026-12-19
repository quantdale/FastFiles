#include "ExtendedPath.h"
#include "ThumbnailCache.h"

#include "Preview.h"
#include "ShutdownDiagnostics.h"
#include "ffprotocol/WindowsPath.h"

#include <algorithm>
#include <chrono>
#include <shobjidl.h>

namespace ffui {

using Microsoft::WRL::ComPtr;

ThumbnailCache::ThumbnailCache(HWND owner) : owner_(owner) {
    worker_ = std::thread(&ThumbnailCache::WorkerMain, this);
}

ThumbnailCache::~ThumbnailCache() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_.store(true);
        queue_.clear();
        queuedSet_.clear();
    }
    workAvailable_.notify_all();
    idleCv_.notify_all();
    if (worker_.joinable()) {
        AppendShutdownPhase(L"thumbnail-worker-join", L"begin");
        worker_.join();
        AppendShutdownPhase(L"thumbnail-worker-join", L"end");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : pendingBitmaps_) {
        if (entry.second != nullptr) {
            DeleteObject(entry.second);
            entry.second = nullptr;
        }
    }
    pendingBitmaps_.clear();
}

std::wstring ThumbnailCache::MakeCacheKey(const std::wstring& path, UINT targetPx) {
    return std::to_wstring(targetPx) + L"|" + path;
}

void ThumbnailCache::Prefetch(const std::wstring& path, UINT targetPx, uint32_t attributes) {
    if (path.empty() || targetPx == 0) return;
    const std::wstring key = MakeCacheKey(path, targetPx);
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_.load()) return;
    if (bitmaps_.contains(key) || pendingBitmaps_.contains(key) ||
        queuedSet_.contains(key) || failedSet_.contains(key)) {
        return;
    }
    if (queue_.size() >= kMaxPendingQueue) {
        queuedSet_.erase(queue_.front().key);
        queue_.pop_front();
    }
    queue_.push_back({key, path, targetPx, attributes});
    queuedSet_.insert(key);
    workAvailable_.notify_one();
}

void ThumbnailCache::WorkerMain() {
    const bool comInitialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    WorkerLoop();
    if (comInitialized) {
        CoUninitialize();
    }
}

void ThumbnailCache::WorkerLoop() {
    for (;;) {
        Request req;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            workAvailable_.wait(lock, [this] { return stopping_.load() || !queue_.empty(); });
            if (stopping_.load()) return;
            // LIFO-biased: newest visible items resolve first when scrolling quickly.
            req = std::move(queue_.back());
            queue_.pop_back();
            queuedSet_.erase(req.key);
            inFlightPath_ = req.path;
            inFlightCancelled_ = false;
        }

        struct InFlightGuard {
            ThumbnailCache* self;
            bool committed = false;
            ~InFlightGuard() {
                if (!committed) {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    self->inFlightPath_.clear();
                    self->inFlightCancelled_ = false;
                    self->idleCv_.notify_all();
                }
            }
        } guard{this};

        HBITMAP bmp = ResolveThumbnail(req.path, req.targetPx, req.attributes);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            inFlightPath_.clear();
            const bool cancelled = inFlightCancelled_;
            inFlightCancelled_ = false;
            guard.committed = true;
            idleCv_.notify_all();

            if (stopping_.load() || cancelled) {
                if (bmp != nullptr) DeleteObject(bmp);
                if (stopping_.load()) return;
                continue;
            }
            if (bmp == nullptr) {
                if (failedSet_.size() >= 1024) failedSet_.clear();
                failedSet_.insert(req.key);
                continue;
            }
            if (pendingBitmaps_.contains(req.key)) {
                DeleteObject(bmp);
                continue;
            }
            pendingBitmaps_.emplace(req.key, bmp);
            if (owner_ != nullptr) {
                PostMessageW(owner_, WM_APP_THUMBNAIL_READY, 0, 0);
            }
        }
    }
}

HBITMAP ThumbnailCache::ResolveThumbnail(const std::wstring& path, UINT targetPx, uint32_t attributes) {
    if (path.empty() || targetPx == 0) return nullptr;
    const std::wstring extPath = ExtendedLengthPath(path);
    DWORD effectiveAttrs = attributes;
    if (effectiveAttrs == 0) {
        const DWORD diskAttrs = GetFileAttributesW(extPath.c_str());
        if (diskAttrs == INVALID_FILE_ATTRIBUTES) {
            return nullptr;
        }
        effectiveAttrs = diskAttrs;
    }
    const bool dehydrated =
        IsCloudPlaceholderAttributes(effectiveAttrs) || IsDehydratedCloudPlaceholderPath(path);
    const bool cacheOnly =
        dehydrated ||
        (effectiveAttrs != INVALID_FILE_ATTRIBUTES &&
         (effectiveAttrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_UNPINNED |
                            kCloudPlaceholderAttributes)) != 0);

    ComPtr<IShellItem> item;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))) || !item) {
        if (extPath == path ||
            FAILED(SHCreateItemFromParsingName(extPath.c_str(), nullptr, IID_PPV_ARGS(&item))) || !item) {
            return nullptr;
        }
    }
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(item.As(&factory)) || !factory) {
        return nullptr;
    }
    SIZE size{static_cast<LONG>(targetPx), static_cast<LONG>(targetPx)};
    HBITMAP hbitmap = nullptr;
    const SIIGBF thumbFlags = cacheOnly
        ? (SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_INCACHEONLY)
        : (SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK);
    const SIIGBF iconFlags = cacheOnly
        ? (SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_INCACHEONLY)
        : (SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK);
    // Prefer real cached/extracted thumbnails without hydrating online-only files.
    HRESULT hr = factory->GetImage(size, thumbFlags, &hbitmap);
    if (FAILED(hr) || hbitmap == nullptr) {
        hr = factory->GetImage(size, iconFlags, &hbitmap);
    }
    if (FAILED(hr)) return nullptr;
    return hbitmap;
}

bool ThumbnailCache::Get(ID2D1DeviceContext* context, const std::wstring& path, UINT targetPx,
                         ID2D1Bitmap1** outBitmap) {
    if (outBitmap == nullptr) return false;
    *outBitmap = nullptr;
    if (context == nullptr || path.empty() || targetPx == 0) return false;

    const std::wstring key = MakeCacheKey(path, targetPx);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = bitmaps_.find(key);
        if (found != bitmaps_.end()) {
            lru_.Touch(key);
            found->second.CopyTo(outBitmap);
            return true;
        }
    }

    HBITMAP hbitmap = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto pending = pendingBitmaps_.find(key);
        if (pending == pendingBitmaps_.end()) {
            return false;
        }
        hbitmap = pending->second;
        pendingBitmaps_.erase(pending);
    }

    if (!ConvertPendingBitmap(context, key, hbitmap)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto converted = bitmaps_.find(key);
    if (converted != bitmaps_.end()) {
        converted->second.CopyTo(outBitmap);
        return true;
    }
    return false;
}

void ThumbnailCache::Flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    bitmaps_.clear();
    lru_.Clear();
    failedSet_.clear();
}

void ThumbnailCache::ReleaseMatchingPaths(const std::vector<std::wstring>& targetPaths, uint32_t timeoutMs) {
    if (targetPaths.empty()) {
        return;
    }
    const auto matchesAny = [&targetPaths](const std::wstring& candidate) {
        if (candidate.empty()) {
            return false;
        }
        return std::any_of(targetPaths.begin(), targetPaths.end(), [&candidate](const std::wstring& target) {
            return ffprotocol::IsSameOrDescendantWindowsPath(candidate, target);
        });
    };
    const auto pathFromKey = [](const std::wstring& key) -> std::wstring {
        const size_t sep = key.find(L'|');
        return sep == std::wstring::npos ? std::wstring{} : key.substr(sep + 1);
    };

    std::unique_lock<std::mutex> lock(mutex_);
    for (auto it = queue_.begin(); it != queue_.end();) {
        if (matchesAny(it->path)) {
            queuedSet_.erase(it->key);
            it = queue_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = failedSet_.begin(); it != failedSet_.end();) {
        if (matchesAny(pathFromKey(*it))) {
            it = failedSet_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = pendingBitmaps_.begin(); it != pendingBitmaps_.end();) {
        if (matchesAny(pathFromKey(it->first))) {
            if (it->second != nullptr) {
                DeleteObject(it->second);
            }
            it = pendingBitmaps_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = bitmaps_.begin(); it != bitmaps_.end();) {
        if (matchesAny(pathFromKey(it->first))) {
            it = bitmaps_.erase(it);
        } else {
            ++it;
        }
    }
    if (!inFlightPath_.empty() && matchesAny(inFlightPath_)) {
        inFlightCancelled_ = true;
        idleCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
            return stopping_.load() || inFlightPath_.empty() || !matchesAny(inFlightPath_);
        });
    }
}

HRESULT ThumbnailCache::EnsureWicFactory() {
    if (wicFactory_ != nullptr) return S_OK;
    return CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory_));
}

bool ThumbnailCache::ConvertPendingBitmap(ID2D1DeviceContext* context, const std::wstring& key, HBITMAP hbitmap) {
    if (FAILED(EnsureWicFactory()) || wicFactory_ == nullptr) {
        DeleteObject(hbitmap);
        return false;
    }
    ComPtr<IWICBitmap> wicBitmap;
    HRESULT hr = wicFactory_->CreateBitmapFromHBITMAP(hbitmap, nullptr, WICBitmapUsePremultipliedAlpha,
                                                      wicBitmap.GetAddressOf());
    DeleteObject(hbitmap);
    if (FAILED(hr) || !wicBitmap) {
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    hr = wicFactory_->CreateFormatConverter(converter.GetAddressOf());
    if (FAILED(hr) ||
        FAILED(converter->Initialize(wicBitmap.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 props{};
    props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    props.dpiX = 96.0f;
    props.dpiY = 96.0f;

    ComPtr<ID2D1Bitmap1> d2dBitmap;
    hr = context->CreateBitmapFromWicBitmap(converter.Get(), &props, d2dBitmap.GetAddressOf());
    if (FAILED(hr) || !d2dBitmap) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    bitmaps_[key] = d2dBitmap;
    lru_.Touch(key);
    for (const auto& victim : lru_.TrimTo(kMaxCachedThumbnails)) {
        bitmaps_.erase(victim);
    }
    return true;
}

}  // namespace ffui
