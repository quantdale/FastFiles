#pragma once

#include "StorageTree.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d2d1.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace ffui {

// van Wijk & van de Wetering (1999) parabolic cushion surface accumulator.
// Stores scale-invariant quadratic ridge coefficients z'(x) = 2*ax*x + bx,
// z'(y) = 2*ay*y + by accumulated down the treemap recursion hierarchy.
struct CushionSurface {
    double ax = 0.0;
    double bx = 0.0;
    double ay = 0.0;
    double by = 0.0;

    void AddRidge(double x1, double y1, double x2, double y2, double h) noexcept;
};

struct TreemapLayoutOptions {
    float width = 0.0f;                   // viewport width in physical/DIP pixels
    float height = 0.0f;                  // viewport height in physical/DIP pixels
    uint32_t rootNodeIdx = 0;             // drill-down root node (0 = tree root)
    bool useAllocatedBytes = false;       // false = logical size, true = on-disk allocated size
    bool darkTheme = true;
    bool colorblindSafe = false;          // Okabe-Ito colorblind-safe palette
    bool colorByExtension = false;        // false = category palette + subtle ext tint; true = deterministic ext hue
    bool showFolderHeaders = false;       // optional 16-18 DIP header strip for top-level folders
    float folderHeaderHeight = 18.0f;
    uint32_t maxDepth = 16;               // maximum recursion depth
    float minTileDimPx = 2.0f;            // stop subdividing when width or height < 2 px
    float minTileAreaPx = 6.0f;           // stop subdividing when area < 6 px^2

    // Cushion shading parameters (van Wijk & van de Wetering 1999).
    float cushionHeight = 0.50f;          // h0
    float cushionScale = 0.78f;           // f (per-level decay factor)
    float ambientLight = 0.24f;           // Ia
    float diffuseLight = 0.76f;           // Is

    // Optional spotlight filters: dim non-matching tiles to ~25% brightness.
    uint16_t highlightExtId = 0;          // 0 = none
    int8_t highlightCategory = -1;        // -1 = none, 0..9 = spotlight category
    uint32_t selectedNodeIdx = UINT32_MAX;
};

struct TreemapLeafTile {
    uint32_t nodeIdx = UINT32_MAX;
    uint32_t parentNodeIdx = UINT32_MAX;
    D2D1_RECT_F rect{};
    D2D1_RECT_F parentRect{};
    CushionSurface cushion{};
    uint64_t bytes = 0;
    uint16_t extId = 0;
    uint8_t categoryIndex = 0;
    uint8_t depth = 0;
    uint32_t aggregatedCount = 0; // >0 when representing a collapsed sub-pixel sibling tail
    bool isDir = false;
    bool isAggregated = false;
    bool isCloudPlaceholder = false;
};

struct TreemapFolderRegion {
    uint32_t nodeIdx = UINT32_MAX;
    D2D1_RECT_F rect{};
    D2D1_RECT_F headerRect{}; // non-empty when showFolderHeaders reserved a top strip
    uint64_t bytes = 0;
    uint8_t depth = 0;
};

struct TreemapHitResult {
    bool hit = false;
    uint32_t tileIndex = UINT32_MAX;
    uint32_t nodeIdx = UINT32_MAX;
    uint32_t parentNodeIdx = UINT32_MAX;
    D2D1_RECT_F tileRect{};
    D2D1_RECT_F parentRect{};
    bool isAggregated = false;
    uint32_t aggregatedCount = 0;
};

// Nested pixel-space Bruls squarified treemap with van Wijk parabolic cushion
// rasterization to a premultiplied BGRA8 buffer and O(1) spatial-grid hit testing.
class CushionTreemap {
public:
    CushionTreemap() = default;

    // Computes the nested squarified layout directly in pixel/DIP coordinates
    // using double-precision byte arithmetic and builds the hit-test grid.
    void BuildLayout(const StorageTree& tree, const TreemapLayoutOptions& options);

    // Rasterizes all laid-out cushion tiles into a width * height premultiplied
    // BGRA8 pixel buffer (DXGI_FORMAT_B8G8R8A8_UNORM / D2D1_ALPHA_MODE_PREMULTIPLIED)
    // ready for one-shot ID2D1Bitmap1 upload.
    void RenderToBgraBuffer(const StorageTree& tree,
                            const TreemapLayoutOptions& options,
                            std::vector<uint32_t>& outBgra,
                            uint32_t& outWidth,
                            uint32_t& outHeight) const;

    // Fast O(1) average spatial-grid hit test returning exact leaf tile bounds
    // and enclosing parent folder bounds.
    [[nodiscard]] TreemapHitResult HitTest(float x, float y) const noexcept;

    // Retrieves the bounding rectangle for a given nodeIdx (leaf tile or folder region).
    [[nodiscard]] bool TryGetNodeRect(uint32_t nodeIdx, D2D1_RECT_F& outRect) const noexcept;

    [[nodiscard]] const std::vector<TreemapLeafTile>& LeafTiles() const noexcept { return leafTiles_; }
    [[nodiscard]] const std::vector<TreemapFolderRegion>& FolderRegions() const noexcept { return folderRegions_; }
    [[nodiscard]] float Width() const noexcept { return width_; }
    [[nodiscard]] float Height() const noexcept { return height_; }
    [[nodiscard]] uint32_t RootNodeIdx() const noexcept { return rootNodeIdx_; }
    [[nodiscard]] uint64_t TotalBytes() const noexcept { return totalBytes_; }

    // Curated Fluent 2 dark/light & Okabe-Ito colorblind-safe palette helpers
    // (shared between cushion rendering and File Types / Categories legends).
    [[nodiscard]] static D2D1_COLOR_F CategoryColor(uint8_t categoryIndex,
                                                    bool darkTheme,
                                                    bool colorblindSafe) noexcept;
    [[nodiscard]] static D2D1_COLOR_F ExtensionColor(std::wstring_view extLower,
                                                     uint8_t categoryIndex,
                                                     bool darkTheme,
                                                     bool colorblindSafe,
                                                     bool colorByExtension) noexcept;
    [[nodiscard]] static uint32_t PackBgraPremultiplied(float r, float g, float b, float a = 1.0f) noexcept;

private:
    static constexpr uint32_t kGridCols = 64;
    static constexpr uint32_t kGridRows = 64;

    struct ChildWeight {
        uint32_t nodeIdx;
        uint64_t bytes;
        double weight;
    };

    struct NodeRectSlot {
        uint32_t nodeIdx = UINT32_MAX;
        uint32_t encodedIdx = 0; // bit 31: 1 = folderRegions_, 0 = leafTiles_
    };

    struct TileCellBounds {
        uint8_t x0;
        uint8_t y0;
        uint8_t x1;
        uint8_t y1;
    };

    void LayoutDirectory(const StorageTree& tree,
                         uint32_t dirNodeIdx,
                         double x,
                         double y,
                         double w,
                         double h,
                         const CushionSurface& parentCushion,
                         double cushionHeight,
                         uint32_t depth,
                         const TreemapLayoutOptions& options,
                         const D2D1_RECT_F& enclosingParentRect);

    void BuildSpatialGrid();
    void BuildNodeRectIndex();

    float width_ = 0.0f;
    float height_ = 0.0f;
    float invCellW_ = 0.0f;
    float invCellH_ = 0.0f;
    uint32_t rootNodeIdx_ = 0;
    uint64_t totalBytes_ = 0;

    std::vector<TreemapLeafTile> leafTiles_;
    std::vector<TreemapFolderRegion> folderRegions_;
    std::vector<uint32_t> gridOffsets_;
    std::vector<uint32_t> gridTileIndices_;
    std::vector<ChildWeight> layoutScratch_;
    std::vector<TileCellBounds> gridCellBoundsScratch_;
    std::vector<uint32_t> gridWriteCursorScratch_;
    std::vector<uint32_t> nodeRectDirect_;
    std::vector<NodeRectSlot> nodeRectTable_;
    uint32_t nodeRectTableMask_ = 0;
};

} // namespace ffui
