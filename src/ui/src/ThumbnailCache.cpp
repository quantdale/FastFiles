#include "ExtendedPath.h"
#include "ThumbnailCache.h"

#include "Preview.h"
#include "ShutdownDiagnostics.h"
#include "ffprotocol/WindowsPath.h"

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <shobjidl.h>

namespace ffui {

using Microsoft::WRL::ComPtr;

ThumbnailCache::ThumbnailCache(HWND owner) : owner_(owner) {
    bitmaps_.reserve(64);
    pendingBitmaps_.reserve(32);
    queuedSet_.reserve(32);
    worker_ = std::thread(&ThumbnailCache::WorkerMain, this);
}

ThumbnailCache::~ThumbnailCache() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_.store(true, std::memory_order_release);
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
    wchar_t prefix[24]{};
    const int prefixLen = swprintf_s(prefix, L"%u|", targetPx);
    std::wstring key;
    if (prefixLen > 0) {
        key.reserve(static_cast<size_t>(prefixLen) + path.size());
        key.append(prefix, static_cast<size_t>(prefixLen));
    } else {
        key.reserve(path.size() + 12u);
        key.append(std::to_wstring(targetPx));
        key.push_back(L'|');
    }
    key.append(path);
    return key;
}

void ThumbnailCache::EnqueueLocked(const std::wstring& key, const std::wstring& path,
                                   UINT targetPx, uint32_t attributes) {
    if (stopping_.load(std::memory_order_relaxed)) {
        return;
    }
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
}

void ThumbnailCache::Prefetch(const std::wstring& path, UINT targetPx, uint32_t attributes) {
    if (path.empty() || targetPx == 0) return;
    const std::wstring key = MakeCacheKey(path, targetPx);
    bool notifyWorker = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t beforeSize = queuedSet_.size();
        EnqueueLocked(key, path, targetPx, attributes);
        notifyWorker = (queuedSet_.size() > beforeSize);
    }
    if (notifyWorker) {
        workAvailable_.notify_one();
    }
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
            workAvailable_.wait(lock, [this] { return stopping_.load(std::memory_order_acquire) || !queue_.empty(); });
            if (stopping_.load(std::memory_order_acquire)) return;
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
        bool shouldNotify = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            inFlightPath_.clear();
            const bool cancelled = inFlightCancelled_;
            inFlightCancelled_ = false;
            guard.committed = true;
            idleCv_.notify_all();

            if (stopping_.load(std::memory_order_acquire) || cancelled) {
                if (bmp != nullptr) DeleteObject(bmp);
                if (stopping_.load(std::memory_order_acquire)) return;
                continue;
            }
            if (bmp == nullptr) {
                if (failedSet_.size() >= 1024) failedSet_.clear();
                failedSet_.insert(std::move(req.key));
                continue;
            }
            if (pendingBitmaps_.contains(req.key)) {
                DeleteObject(bmp);
                continue;
            }
            pendingBitmaps_.emplace(std::move(req.key), bmp);
            shouldNotify = (owner_ != nullptr);
        }
        if (shouldNotify && !stopping_.load(std::memory_order_acquire)) {
            PostMessageW(owner_, WM_APP_THUMBNAIL_READY, 0, 0);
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

    // Strictly enforce SIIGBF_INCACHEONLY for any cloud placeholder, reparse point,
    // or unpinned file so OneDrive/cloud placeholders are never hydrated. Skip the
    // redundant CreateFileW kernel open when effectiveAttrs has none of those bits.
    constexpr DWORD kCloudOrReparseMask =
        FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_UNPINNED | kCloudPlaceholderAttributes;
    const bool cacheOnly =
        (effectiveAttrs == INVALID_FILE_ATTRIBUTES) ||
        IsCloudPlaceholderAttributes(effectiveAttrs) ||
        ((effectiveAttrs & kCloudOrReparseMask) != 0);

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
    HBITMAP hbitmap = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = bitmaps_.find(key);
        if (found != bitmaps_.end()) {
            if (found->second.lruIt != lruOrder_.begin()) {
                lruOrder_.splice(lruOrder_.begin(), lruOrder_, found->second.lruIt);
            }
            found->second.bitmap.CopyTo(outBitmap);
            return true;
        }

        auto pending = pendingBitmaps_.find(key);
        if (pending == pendingBitmaps_.end()) {
            return false;
        }
        hbitmap = pending->second;
        pendingBitmaps_.erase(pending);
    }

    return ConvertPendingBitmap(context, key, hbitmap, outBitmap);
}

bool ThumbnailCache::GetOrPrefetch(ID2D1DeviceContext* context, const std::wstring& path, UINT targetPx,
                                   uint32_t attributes, ID2D1Bitmap1** outBitmap) {
    if (outBitmap == nullptr) return false;
    *outBitmap = nullptr;
    if (context == nullptr || path.empty() || targetPx == 0) return false;

    const std::wstring key = MakeCacheKey(path, targetPx);
    HBITMAP hbitmap = nullptr;
    bool notifyWorker = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = bitmaps_.find(key);
        if (found != bitmaps_.end()) {
            if (found->second.lruIt != lruOrder_.begin()) {
                lruOrder_.splice(lruOrder_.begin(), lruOrder_, found->second.lruIt);
            }
            found->second.bitmap.CopyTo(outBitmap);
            return true;
        }

        auto pending = pendingBitmaps_.find(key);
        if (pending != pendingBitmaps_.end()) {
            hbitmap = pending->second;
            pendingBitmaps_.erase(pending);
        } else {
            const size_t beforeSize = queuedSet_.size();
            EnqueueLocked(key, path, targetPx, attributes);
            notifyWorker = (queuedSet_.size() > beforeSize);
        }
    }

    if (notifyWorker) {
        workAvailable_.notify_one();
    }
    if (hbitmap == nullptr) {
        return false;
    }
    return ConvertPendingBitmap(context, key, hbitmap, outBitmap);
}

void ThumbnailCache::Flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    bitmaps_.clear();
    lruOrder_.clear();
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
            lruOrder_.erase(it->second.lruIt);
            it = bitmaps_.erase(it);
        } else {
            ++it;
        }
    }
    if (!inFlightPath_.empty() && matchesAny(inFlightPath_)) {
        inFlightCancelled_ = true;
        idleCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
            return stopping_.load(std::memory_order_acquire) || inFlightPath_.empty() || !matchesAny(inFlightPath_);
        });
    }
}

HRESULT ThumbnailCache::EnsureWicFactory() {
    if (wicFactory_ != nullptr) return S_OK;
    return CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory_));
}

bool ThumbnailCache::ConvertPendingBitmap(ID2D1DeviceContext* context,
                                          const std::wstring& key,
                                          HBITMAP hbitmap,
                                          ID2D1Bitmap1** outBitmap) {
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

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto existing = bitmaps_.find(key);
        if (existing != bitmaps_.end()) {
            existing->second.bitmap = d2dBitmap;
            if (existing->second.lruIt != lruOrder_.begin()) {
                lruOrder_.splice(lruOrder_.begin(), lruOrder_, existing->second.lruIt);
            }
        } else {
            lruOrder_.push_front(key);
            bitmaps_.emplace(key, CachedBitmapEntry{d2dBitmap, lruOrder_.begin()});
            while (bitmaps_.size() > kMaxCachedThumbnails && !lruOrder_.empty()) {
                const std::wstring victim = std::move(lruOrder_.back());
                lruOrder_.pop_back();
                bitmaps_.erase(victim);
            }
        }
    }

    if (outBitmap != nullptr) {
        d2dBitmap.CopyTo(outBitmap);
    }
    return true;
}

}  // namespace ffui
