#pragma once

#include <cstdint>
#include <d2d1_1.h>
#include <dwrite.h>
#include <functional>
#include <string>
#include <vector>
#include <wrl/client.h>

#include "ExplorerTypes.h"
#include "IconCache.h"
#include "Preview.h"
#include "Renderer.h"
#include "ThumbnailCache.h"
#include "UITheme.h"

namespace ffui {

// Windows 11 Fluent 2 right-side Details & Live Preview inspector pane.
//
// Owns zero D2D brushes (reuses Renderer::SolidBrush) and strictly obeys
// cloud-placeholder safety invariants (never opens or hydrates online-only
// files; ThumbnailCache is always queried with cloud attributes preserved).
// The only device-dependent resource cached is the decoded preview ID2D1Bitmap1,
// which is cleared via ClearPreviewBitmap() on device loss (and automatically
// invalidated if the active ID2D1DeviceContext pointer changes).
class ExplorerInspectorPane {
public:
    ExplorerInspectorPane() = default;
    ~ExplorerInspectorPane() = default;

    ExplorerInspectorPane(const ExplorerInspectorPane&) = delete;
    ExplorerInspectorPane& operator=(const ExplorerInspectorPane&) = delete;

    // Updates the inspected selection (0 = folder summary / empty state,
    // 1 = single item details/preview, >1 = multi-selection summary).
    void SetSelection(const std::vector<ExplorerFileItem>& items,
                      const std::wstring& folderSummaryTitle = {},
                      size_t folderItemCount = 0,
                      uint64_t folderSummaryTotalBytes = 0,
                      bool folderSummaryTotalBytesKnown = false,
                      const std::wstring& folderSummaryPath = {});

    // Updates live recursive folder size/count rollups returned asynchronously
    // by the index/engine for the inspected folder(s) or current folder summary.
    void UpdateFolderAggregate(const std::wstring& folderPath,
                               uint64_t totalBytes,
                               uint64_t itemCount,
                               uint64_t allocatedBytes,
                               bool allocatedKnown);

    // Feeds the latest async PreviewResult produced by PreviewController.
    void SetPreviewResult(const PreviewResult& result);

    // Releases the device-dependent preview bitmap (call on D2D device loss).
    void ClearPreviewBitmap();

    // Renders the pane into `ctx` within `bounds` (DIPs). No-op when
    // `mode == InspectorPaneMode::None` or `bounds` is empty.
    void Render(ID2D1DeviceContext* ctx,
                Renderer& renderer,
                const UiTheme& theme,
                const D2D1_RECT_F& bounds,
                InspectorPaneMode mode,
                IconCache* iconCache,
                ThumbnailCache* thumbnailCache);

    // Pointer & scroll interaction (DIP coordinates in window client space).
    // Returns true when visual state changed and a repaint is recommended.
    bool OnMouseMove(float xDip, float yDip, const D2D1_RECT_F& bounds);
    void OnMouseLeave();
    bool OnLButtonDown(float xDip, float yDip, const D2D1_RECT_F& bounds);
    bool OnLButtonUp(float xDip, float yDip);
    bool OnMouseWheel(float xDip, float yDip, float wheelDelta, const D2D1_RECT_F& bounds);

    bool IsDraggingScrollbar() const noexcept { return draggingScrollbar_; }
    bool WantsHandCursor() const noexcept;

    // Callbacks fired cleanly on button/link activation (never traps focus).
    std::function<void(InspectorPaneMode)> onSetMode;
    std::function<void()> onClose;
    std::function<void(const std::wstring&)> onOpenItem;
    std::function<void(const std::wstring&)> onCopyPath;
    std::function<void(const std::vector<std::wstring>&)> onProperties;
    std::function<void(const std::wstring&)> onOpenDiskMap;
    std::function<void(const std::wstring&)> onNavigateLocation;
    std::function<void(const std::wstring&)> onQuickLook;
    std::function<void(const std::vector<std::wstring>&)> onDeleteItems;
    std::function<void(const std::wstring&)> onCopyText;

private:
    enum class HitKind : uint8_t {
        None = 0,
        HeaderDetails,
        HeaderPreview,
        HeaderClose,
        ActionOpen,
        ActionCopyPath,
        ActionProperties,
        ActionDiskMap,
        ActionDelete,
        ActionQuickLook,
        ActionSwitchToDetails,
        PropertyCopy,
        LocationNavigate,
        LocationCopyBadge,
    };

    struct HeaderLayout {
        D2D1_RECT_F headerRect{};
        D2D1_RECT_F segmentTrack{};
        D2D1_RECT_F detailsTab{};
        D2D1_RECT_F previewTab{};
        D2D1_RECT_F closeButton{};
        D2D1_RECT_F viewportRect{};
    };

    struct ScrollbarLayout {
        bool visible = false;
        D2D1_RECT_F trackRect{};
        D2D1_RECT_F thumbRect{};
        float maxScroll = 0.0f;
    };

    struct BodyHitTarget {
        int id = 0;
        HitKind kind = HitKind::None;
        // Stored in content-space DIPs relative to (viewport.left, viewport.top).
        D2D1_RECT_F contentRect{};
        std::wstring payload;
    };

    struct ActionPillSpec {
        HitKind kind = HitKind::None;
        const wchar_t* glyph = nullptr;
        const wchar_t* label = nullptr;
        bool destructive = false;
        std::wstring payload;
    };

    HeaderLayout ComputeHeaderLayout(const D2D1_RECT_F& bounds) const noexcept;
    ScrollbarLayout ComputeScrollbarLayout(const D2D1_RECT_F& viewport,
                                           float scrollY,
                                           float contentHeight) const noexcept;

    float& ActiveScrollY() noexcept;
    float ActiveScrollY() const noexcept;
    float ActiveContentHeight() const noexcept;
    void ClampScroll(const D2D1_RECT_F& bounds) noexcept;

    void EnsureTextFormats(IDWriteFactory* dwriteFactory);
    void EnsurePreviewBitmap(ID2D1DeviceContext* ctx);
    void RebuildPreviewLines();

    void RenderHeader(ID2D1DeviceContext* ctx,
                      Renderer& renderer,
                      const UiTheme& theme,
                      const HeaderLayout& layout,
                      InspectorPaneMode mode,
                      bool highContrast);

    void RenderDetailsBody(ID2D1DeviceContext* ctx,
                           Renderer& renderer,
                           const UiTheme& theme,
                           const D2D1_RECT_F& viewport,
                           IconCache* iconCache,
                           ThumbnailCache* thumbnailCache,
                           bool highContrast);

    void RenderDetailsEmpty(ID2D1DeviceContext* ctx,
                            Renderer& renderer,
                            const UiTheme& theme,
                            const D2D1_RECT_F& viewport,
                            bool highContrast);

    void RenderDetailsMulti(ID2D1DeviceContext* ctx,
                            Renderer& renderer,
                            const UiTheme& theme,
                            const D2D1_RECT_F& viewport,
                            bool highContrast);

    void RenderDetailsSingle(ID2D1DeviceContext* ctx,
                             Renderer& renderer,
                             const UiTheme& theme,
                             const D2D1_RECT_F& viewport,
                             IconCache* iconCache,
                             ThumbnailCache* thumbnailCache,
                             bool highContrast);

    void RenderPreviewBody(ID2D1DeviceContext* ctx,
                           Renderer& renderer,
                           const UiTheme& theme,
                           const D2D1_RECT_F& viewport,
                           IconCache* iconCache,
                           ThumbnailCache* thumbnailCache,
                           bool highContrast);

    void RenderScrollbar(ID2D1DeviceContext* ctx,
                         Renderer& renderer,
                         const UiTheme& theme,
                         const ScrollbarLayout& sb,
                         bool highContrast);

    float DrawActionPills(ID2D1DeviceContext* ctx,
                          Renderer& renderer,
                          const UiTheme& theme,
                          const D2D1_RECT_F& viewport,
                          float startYContent,
                          float padX,
                          float availW,
                          const std::vector<ActionPillSpec>& pills,
                          bool highContrast,
                          int& nextHitId);

    float DrawPropertyRow(ID2D1DeviceContext* ctx,
                          Renderer& renderer,
                          const UiTheme& theme,
                          const D2D1_RECT_F& viewport,
                          float startYContent,
                          float padX,
                          float availW,
                          const wchar_t* label,
                          const std::wstring& value,
                          bool copyable,
                          bool isLink,
                          bool mutedValue,
                          bool highContrast,
                          int& nextHitId);

    float DrawAttributeBadgesRow(ID2D1DeviceContext* ctx,
                                 Renderer& renderer,
                                 const UiTheme& theme,
                                 const D2D1_RECT_F& viewport,
                                 float startYContent,
                                 float padX,
                                 float availW,
                                 const std::vector<std::pair<std::wstring, bool>>& badges,
                                 bool highContrast);

    void DrawHeroIconOrThumb(ID2D1DeviceContext* ctx,
                             Renderer& renderer,
                             const UiTheme& theme,
                             const D2D1_RECT_F& wellRect,
                             const ExplorerFileItem& item,
                             IconCache* iconCache,
                             ThumbnailCache* thumbnailCache,
                             bool allowPreviewImage,
                             bool highContrast);

    struct ResolvedHit {
        HitKind kind = HitKind::None;
        int bodyId = -1;
        std::wstring payload;
    };

    ResolvedHit HitTestPoint(float xDip, float yDip, const D2D1_RECT_F& bounds) const;
    void DispatchHit(const ResolvedHit& hit);

    // Selection & folder summary model
    std::vector<ExplorerFileItem> items_;
    std::wstring folderSummaryTitle_;
    std::wstring folderSummaryPath_;
    size_t folderSummaryItemCount_ = 0;
    uint64_t folderSummaryTotalBytes_ = 0;
    bool folderSummaryTotalBytesKnown_ = false;

    // Preview model & cached device bitmap
    PreviewResult previewResult_{};
    uint64_t previewGen_ = 0;
    uint64_t previewBitmapGen_ = 0;
    void* lastBitmapCtx_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> previewBitmap_;
    std::vector<std::wstring> previewTextLines_;

    // Device-independent DirectWrite formats owned by this pane
    Microsoft::WRL::ComPtr<IDWriteTextFormat> titleWrapFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> bodyWrapFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> captionWrapFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> codeFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> lineNumFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> centeredBodyFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> centeredCaptionFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> centeredSubtitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> glyph48Format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> glyph32Format_;

    // Scroll & layout state
    D2D1_RECT_F lastBounds_{};
    InspectorPaneMode lastMode_ = InspectorPaneMode::None;
    float detailsScrollY_ = 0.0f;
    float detailsContentHeight_ = 0.0f;
    float previewScrollY_ = 0.0f;
    float previewContentHeight_ = 0.0f;

    // Interactive hit-testing state
    std::vector<BodyHitTarget> bodyHits_;
    HitKind hoveredHeader_ = HitKind::None;
    int hoveredBodyId_ = -1;
    HitKind pressedHeader_ = HitKind::None;
    int pressedBodyId_ = -1;
    int copiedBodyId_ = -1;
    bool scrollbarHovered_ = false;
    bool draggingScrollbar_ = false;
    float dragStartY_ = 0.0f;
    float dragStartScrollY_ = 0.0f;
};

}  // namespace ffui
