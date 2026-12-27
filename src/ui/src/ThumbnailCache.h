#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <d2d1_1.h>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>

namespace ffui {

// Posted to owner HWND when a background Windows Shell thumbnail finishes loading.
constexpr UINT WM_APP_THUMBNAIL_READY = WM_APP + 58;

// Asynchronous, bounded LRU cache of Windows Shell thumbnails via
// IShellItemImageFactory. Strictly cloud-placeholder safe (never triggers
// OneDrive recall-on-open / offline hydration).
class ThumbnailCache {
public:
    explicit ThumbnailCache(HWND owner);
    ~ThumbnailCache();

    ThumbnailCache(const ThumbnailCache&) = delete;
    ThumbnailCache& operator=(const ThumbnailCache&) = delete;

    // Requests an async thumbnail at `targetPx` square pixels (e.g. 96 or 128).
    // `attributes` may be 0 if unknown; the worker checks placeholder metadata
    // and enforces SIIGBF_INCACHEONLY so cloud placeholders are never hydrated.
    void Prefetch(const std::wstring& path, UINT targetPx, uint32_t attributes = 0);

    // Returns cached ID2D1Bitmap1 or converts a pending HBITMAP on the UI thread.
    // Returns false if not yet ready (caller falls back to IconCache).
    bool Get(ID2D1DeviceContext* context, const std::wstring& path, UINT targetPx,
             ID2D1Bitmap1** outBitmap);

    // Single-lock fast path combining Get() + Prefetch() on miss so callers avoid
    // rebuilding the cache key and acquiring mutex_ twice.
    bool GetOrPrefetch(ID2D1DeviceContext* context, const std::wstring& path, UINT targetPx,
                       uint32_t attributes, ID2D1Bitmap1** outBitmap);

    // Drops device-dependent D2D bitmaps (e.g. on device loss or DPI change).
    void Flush();

    // Releases queued, cached, and in-flight thumbnail state matching any path
    // in `targetPaths` (including descendants) before a file mutation.
    void ReleaseMatchingPaths(const std::vector<std::wstring>& targetPaths, uint32_t timeoutMs = 1000);

private:
    static constexpr size_t kMaxCachedThumbnails = 256;
    static constexpr size_t kMaxPendingQueue = 128;

    struct Request {
        std::wstring key;
        std::wstring path;
        UINT targetPx = 96;
        uint32_t attributes = 0;
    };

    struct CachedBitmapEntry {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
        std::list<std::wstring>::iterator lruIt;
    };

    static std::wstring MakeCacheKey(const std::wstring& path, UINT targetPx);
    static HBITMAP ResolveThumbnail(const std::wstring& path, UINT targetPx, uint32_t attributes);
    void WorkerMain();
    void WorkerLoop();
    HRESULT EnsureWicFactory();
    bool ConvertPendingBitmap(ID2D1DeviceContext* context,
                              const std::wstring& key,
                              HBITMAP hbitmap,
                              ID2D1Bitmap1** outBitmap);
    void EnqueueLocked(const std::wstring& key, const std::wstring& path, UINT targetPx, uint32_t attributes);

    HWND owner_ = nullptr;
    std::thread worker_;
    mutable std::mutex mutex_;
    std::condition_variable workAvailable_;
    std::condition_variable idleCv_;
    std::atomic<bool> stopping_{false};
    std::wstring inFlightPath_;
    bool inFlightCancelled_ = false;
    std::deque<Request> queue_;
    std::unordered_set<std::wstring> queuedSet_;
    std::unordered_set<std::wstring> failedSet_;
    std::unordered_map<std::wstring, HBITMAP> pendingBitmaps_;
    std::unordered_map<std::wstring, CachedBitmapEntry> bitmaps_;
    std::list<std::wstring> lruOrder_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory_;
};

}  // namespace ffui
