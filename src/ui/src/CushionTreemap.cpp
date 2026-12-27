#include "CushionTreemap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <emmintrin.h>
#include <limits>
#include <thread>

namespace ffui {
namespace {

inline uint32_t HashNodeIdx(uint32_t key) noexcept {
    uint32_t h = (key ^ (key >> 16)) * 0x45D9F3Bu;
    h ^= h >> 16;
    return h;
}

inline int FastFloorNonNeg(float v) noexcept {
    if (v <= 0.0f) return 0;
    return static_cast<int>(v);
}

inline int FastCeilNonNeg(float v) noexcept {
    if (v <= 0.0f) return 0;
    const int i = static_cast<int>(v);
    return (static_cast<float>(i) < v) ? (i + 1) : i;
}

inline float FastRsqrtScalar(float x) noexcept {
    const __m128 vx = _mm_set_ss(x);
    __m128 r = _mm_rsqrt_ss(vx);
    // Single Newton-Raphson refinement: r = r * (1.5 - 0.5 * x * r * r)
    const __m128 half = _mm_set_ss(0.5f);
    const __m128 onePointFive = _mm_set_ss(1.5f);
    const __m128 rr = _mm_mul_ss(r, r);
    const __m128 term = _mm_sub_ss(onePointFive, _mm_mul_ss(_mm_mul_ss(half, vx), rr));
    return _mm_cvtss_f32(_mm_mul_ss(r, term));
}

struct ExtColorLutEntry {
    D2D1_COLOR_F color{};
    uint8_t categoryIndex = 0xFFu;
};

inline D2D1_COLOR_F ColorFromHex(uint32_t rgb) noexcept {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f,
        static_cast<float>(rgb & 0xFFu) / 255.0f,
        1.0f);
}

inline uint32_t Fnv1aHash(std::wstring_view text) noexcept {
    uint32_t h = 2166136261u;
    for (wchar_t ch : text) {
        h ^= static_cast<uint32_t>(static_cast<uint16_t>(ch));
        h *= 16777619u;
    }
    return h;
}

inline void RgbToHsl(float r, float g, float b, float& outH, float& outS, float& outL) noexcept {
    const float maxC = (std::max)({r, g, b});
    const float minC = (std::min)({r, g, b});
    const float delta = maxC - minC;
    outL = 0.5f * (maxC + minC);

    if (delta < 1e-5f) {
        outH = 0.0f;
        outS = 0.0f;
        return;
    }

    outS = (outL > 0.5f) ? (delta / (2.0f - maxC - minC)) : (delta / (maxC + minC));
    float h = 0.0f;
    if (maxC == r) {
        h = (g - b) / delta + (g < b ? 6.0f : 0.0f);
    } else if (maxC == g) {
        h = (b - r) / delta + 2.0f;
    } else {
        h = (r - g) / delta + 4.0f;
    }
    outH = h * 60.0f;
}

inline float HueToRgbChannel(float p, float q, float t) noexcept {
    if (t < 0.0f) t += 1.0f;
    if (t > 1.0f) t -= 1.0f;
    if (t < 1.0f / 6.0f) return p + (q - p) * 6.0f * t;
    if (t < 0.5f) return q;
    if (t < 2.0f / 3.0f) return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
    return p;
}

inline D2D1_COLOR_F HslToRgb(float hDeg, float s, float l) noexcept {
    float h = std::fmod(hDeg, 360.0f);
    if (h < 0.0f) h += 360.0f;
    const float hNorm = h / 360.0f;
    const float sat = std::clamp(s, 0.0f, 1.0f);
    const float lig = std::clamp(l, 0.0f, 1.0f);

    if (sat < 1e-5f) {
        return D2D1::ColorF(lig, lig, lig, 1.0f);
    }
    const float q = (lig < 0.5f) ? (lig * (1.0f + sat)) : (lig + sat - lig * sat);
    const float p = 2.0f * lig - q;
    return D2D1::ColorF(
        HueToRgbChannel(p, q, hNorm + 1.0f / 3.0f),
        HueToRgbChannel(p, q, hNorm),
        HueToRgbChannel(p, q, hNorm - 1.0f / 3.0f),
        1.0f);
}

// Bruls, Huizing & van Wijk (2000) worst aspect ratio for a sorted row
// (maxArea = first item, minArea = last item) placed along side length s.
inline double WorstAspectRatio(double sumArea, double maxArea, double minArea, double sideLen) noexcept {
    if (sumArea <= 0.0 || minArea <= 0.0 || sideLen <= 0.0) {
        return (std::numeric_limits<double>::max)();
    }
    const double s2 = sideLen * sideLen;
    const double sum2 = sumArea * sumArea;
    const double r1 = (s2 * maxArea) / sum2;
    const double r2 = sum2 / (s2 * minArea);
    return r1 > r2 ? r1 : r2;
}

inline D2D1_RECT_F MakeRectF(double x1, double y1, double x2, double y2) noexcept {
    return D2D1::RectF(
        static_cast<float>(x1),
        static_cast<float>(y1),
        static_cast<float>(x2),
        static_cast<float>(y2));
}

} // namespace

void CushionSurface::AddRidge(double x1, double y1, double x2, double y2, double h) noexcept {
    const double w = x2 - x1;
    if (w > 1e-6) {
        const double fx = (4.0 * h) / w;
        ax -= fx;
        bx += fx * (x1 + x2);
    }
    const double hh = y2 - y1;
    if (hh > 1e-6) {
        const double fy = (4.0 * h) / hh;
        ay -= fy;
        by += fy * (y1 + y2);
    }
}

uint32_t CushionTreemap::PackBgraPremultiplied(float r, float g, float b, float a) noexcept {
    const float alpha = std::clamp(a, 0.0f, 1.0f);
    const uint32_t ab = static_cast<uint32_t>(std::clamp(alpha * 255.0f + 0.5f, 0.0f, 255.0f));
    const uint32_t rb = static_cast<uint32_t>(std::clamp(r * alpha * 255.0f + 0.5f, 0.0f, 255.0f));
    const uint32_t gb = static_cast<uint32_t>(std::clamp(g * alpha * 255.0f + 0.5f, 0.0f, 255.0f));
    const uint32_t bb = static_cast<uint32_t>(std::clamp(b * alpha * 255.0f + 0.5f, 0.0f, 255.0f));
    return (ab << 24) | (rb << 16) | (gb << 8) | bb;
}

D2D1_COLOR_F CushionTreemap::CategoryColor(uint8_t categoryIndex,
                                           bool darkTheme,
                                           bool colorblindSafe) noexcept {
    const uint8_t idx = categoryIndex < kStorageCategoryCount ? categoryIndex : kStorageCategoryOther;

    if (colorblindSafe) {
        // Okabe-Ito colorblind-safe palette (deuteranopia/protanopia/tritanopia safe).
        constexpr std::array<uint32_t, kStorageCategoryCount> kOkabeItoDark = {
            0x788492u, // 0: Other (neutral slate)
            0xD55E00u, // 1: Videos (vermillion)
            0x009E73u, // 2: Images (bluish green)
            0xE69F00u, // 3: Audio (orange)
            0x0072B2u, // 4: Documents (blue)
            0xCC79A7u, // 5: Code (reddish purple)
            0xD9CC3Bu, // 6: Archives (softened yellow for dark canvas)
            0x56B4E9u, // 7: Apps & Installers (sky blue)
            0x3D5A80u, // 8: VMs & Disk Images (steel navy)
            0xA65628u, // 9: Games (warm umber)
        };
        constexpr std::array<uint32_t, kStorageCategoryCount> kOkabeItoLight = {
            0x8795A3u, // 0: Other
            0xD55E00u, // 1: Videos
            0x009E73u, // 2: Images
            0xE69F00u, // 3: Audio
            0x0072B2u, // 4: Documents
            0xCC79A7u, // 5: Code
            0xE6D839u, // 6: Archives
            0x56B4E9u, // 7: Apps & Installers
            0x456990u, // 8: VMs & Disk Images
            0xB05E2Eu, // 9: Games
        };
        return ColorFromHex(darkTheme ? kOkabeItoDark[idx] : kOkabeItoLight[idx]);
    }

    // Curated calm Fluent 2 palette tuned for obsidian-slate dark and alabaster light canvases.
    constexpr std::array<uint32_t, kStorageCategoryCount> kFluentDark = {
        0x6E7B8Bu, // 0: Other (muted slate)
        0xD96B78u, // 1: Videos (coral-rose)
        0x3BB5A5u, // 2: Images (teal-mint)
        0xD99B43u, // 3: Audio (amber-ochre)
        0x4F8FE8u, // 4: Documents (Fluent blue)
        0x8B76E6u, // 5: Code (violet-indigo)
        0xD97E4Au, // 6: Archives (terracotta)
        0x52AD77u, // 7: Apps & Installers (sage-emerald)
        0x439EC4u, // 8: VMs & Disk Images (cyan-steel)
        0xC26DB8u, // 9: Games (orchid-magenta)
    };
    constexpr std::array<uint32_t, kStorageCategoryCount> kFluentLight = {
        0x8B98A8u, // 0: Other
        0xDE6876u, // 1: Videos
        0x2FA898u, // 2: Images
        0xDF9B35u, // 3: Audio
        0x4482E0u, // 4: Documents
        0x7E68DEu, // 5: Code
        0xDE7D45u, // 6: Archives
        0x48A66Eu, // 7: Apps & Installers
        0x3A95BDu, // 8: VMs & Disk Images
        0xBD65B3u, // 9: Games
    };
    return ColorFromHex(darkTheme ? kFluentDark[idx] : kFluentLight[idx]);
}

D2D1_COLOR_F CushionTreemap::ExtensionColor(std::wstring_view extLower,
                                            uint8_t categoryIndex,
                                            bool darkTheme,
                                            bool colorblindSafe,
                                            bool colorByExtension) noexcept {
    if (colorblindSafe) {
        return CategoryColor(categoryIndex, darkTheme, /*colorblindSafe=*/true);
    }

    if (colorByExtension && !extLower.empty()) {
        const uint32_t hash = Fnv1aHash(extLower);
        const float hue = std::fmod(static_cast<float>(hash & 0xFFFFu) * 137.507764f, 360.0f);
        const float sat = darkTheme ? (0.50f + static_cast<float>((hash >> 16) & 0xFu) * 0.008f)
                                    : (0.54f + static_cast<float>((hash >> 16) & 0xFu) * 0.008f);
        const float lig = darkTheme ? (0.50f + static_cast<float>((hash >> 20) & 0xFu) * 0.006f)
                                    : (0.53f + static_cast<float>((hash >> 20) & 0xFu) * 0.006f);
        return HslToRgb(hue, sat, lig);
    }

    const D2D1_COLOR_F base = CategoryColor(categoryIndex, darkTheme, /*colorblindSafe=*/false);
    if (extLower.empty()) {
        return base;
    }

    // Subtle deterministic per-extension tint within the category family so sibling
    // extensions (e.g. .mp4 vs .mkv) remain visually grouped yet distinguishable.
    const uint32_t hash = Fnv1aHash(extLower);
    float h = 0.0f;
    float s = 0.0f;
    float l = 0.0f;
    RgbToHsl(base.r, base.g, base.b, h, s, l);
    const float hueShift = (static_cast<float>(hash & 0x1Fu) / 31.0f - 0.5f) * 16.0f;
    const float ligShift = (static_cast<float>((hash >> 8) & 0x1Fu) / 31.0f - 0.5f) * 0.08f;
    return HslToRgb(h + hueShift, s, std::clamp(l + ligShift, 0.28f, 0.78f));
}

void CushionTreemap::BuildLayout(const StorageTree& tree, const TreemapLayoutOptions& options) {
    leafTiles_.clear();
    folderRegions_.clear();
    gridOffsets_.clear();
    gridTileIndices_.clear();
    layoutScratch_.clear();
    nodeRectDirect_.clear();
    nodeRectTable_.clear();
    nodeRectTableMask_ = 0;

    width_ = std::isfinite(options.width) ? (std::max)(0.0f, options.width) : 0.0f;
    height_ = std::isfinite(options.height) ? (std::max)(0.0f, options.height) : 0.0f;
    invCellW_ = width_ > 0.0f ? (static_cast<float>(kGridCols) / width_) : 0.0f;
    invCellH_ = height_ > 0.0f ? (static_cast<float>(kGridRows) / height_) : 0.0f;
    rootNodeIdx_ = options.rootNodeIdx;
    totalBytes_ = 0;

    if (width_ < 1.0f || height_ < 1.0f || tree.Empty() || rootNodeIdx_ >= tree.nodes.size()) {
        return;
    }

    const StorageNode& root = tree.nodes[rootNodeIdx_];
    totalBytes_ = tree.MetricBytes(rootNodeIdx_, options.useAllocatedBytes);
    if (totalBytes_ == 0) {
        return;
    }

    const D2D1_RECT_F fullRect = D2D1::RectF(0.0f, 0.0f, width_, height_);
    CushionSurface baseCushion{};

    if (!root.IsDir() || root.childCount == 0) {
        baseCushion.AddRidge(0.0, 0.0, static_cast<double>(width_), static_cast<double>(height_),
                             static_cast<double>(options.cushionHeight));
        TreemapLeafTile tile{};
        tile.nodeIdx = rootNodeIdx_;
        tile.parentNodeIdx = root.parentIdx;
        tile.rect = fullRect;
        tile.parentRect = fullRect;
        tile.cushion = baseCushion;
        tile.bytes = totalBytes_;
        tile.extId = root.extId;
        tile.categoryIndex = root.categoryIndex;
        tile.depth = 0;
        tile.isDir = root.IsDir();
        tile.isCloudPlaceholder = root.IsCloudPlaceholder();
        leafTiles_.push_back(tile);
    } else {
        const size_t subtreeNodes = static_cast<size_t>(root.fileCount) + static_cast<size_t>(root.folderCount) + 16u;
        const size_t pixelCap = static_cast<size_t>((static_cast<double>(width_) * static_cast<double>(height_)) / 12.0) + 1024u;
        const size_t estLeaves = (std::min)(subtreeNodes, (std::min)(pixelCap, static_cast<size_t>(262144u)));
        if (leafTiles_.capacity() < estLeaves) {
            leafTiles_.reserve(estLeaves);
        }
        const size_t estFolders = (std::min)(static_cast<size_t>(root.folderCount) + 64u, static_cast<size_t>(8192u));
        if (folderRegions_.capacity() < estFolders) {
            folderRegions_.reserve(estFolders);
        }
        if (layoutScratch_.capacity() < 4096u) {
            layoutScratch_.reserve(4096u);
        }
        LayoutDirectory(tree,
                        rootNodeIdx_,
                        0.0,
                        0.0,
                        static_cast<double>(width_),
                        static_cast<double>(height_),
                        baseCushion,
                        static_cast<double>(options.cushionHeight),
                        0u,
                        options,
                        fullRect);
    }

    BuildSpatialGrid();
    BuildNodeRectIndex();
}

void CushionTreemap::LayoutDirectory(const StorageTree& tree,
                                     uint32_t dirNodeIdx,
                                     double x,
                                     double y,
                                     double w,
                                     double h,
                                     const CushionSurface& parentCushion,
                                     double cushionHeight,
                                     uint32_t depth,
                                     const TreemapLayoutOptions& options,
                                     const D2D1_RECT_F& enclosingParentRect) {
    if (w <= 0.0 || h <= 0.0 || dirNodeIdx >= tree.nodes.size()) {
        return;
    }

    const StorageNode& dir = tree.nodes[dirNodeIdx];
    const D2D1_RECT_F dirRect = MakeRectF(x, y, x + w, y + h);

    // Accumulate parabolic cushion ridge for nested folders (depth >= 1).
    CushionSurface dirCushion = parentCushion;
    if (depth > 0) {
        dirCushion.AddRidge(x, y, x + w, y + h, cushionHeight);
    }

    double cx = x;
    double cy = y;
    double cw = w;
    double ch = h;

    D2D1_RECT_F headerRect{};
    const double headerH = static_cast<double>((std::max)(12.0f, options.folderHeaderHeight));
    const bool useHeader = options.showFolderHeaders &&
                           depth > 0 &&
                           depth <= 3 &&
                           w >= 64.0 &&
                           h >= headerH + 24.0;
    if (useHeader) {
        headerRect = MakeRectF(x, y, x + w, y + headerH);
        cx = x + 1.0;
        cy = y + headerH;
        cw = (std::max)(0.0, w - 2.0);
        ch = (std::max)(0.0, h - headerH - 1.0);
    }

    if (depth > 0 && (useHeader || (w >= 24.0 && h >= 18.0))) {
        TreemapFolderRegion region{};
        region.nodeIdx = dirNodeIdx;
        region.rect = dirRect;
        region.headerRect = headerRect;
        region.bytes = tree.MetricBytes(dirNodeIdx, options.useAllocatedBytes);
        region.depth = static_cast<uint8_t>((std::min)(depth, 255u));
        folderRegions_.push_back(region);
    }

    // Collect positive-weight children in double precision.
    const uint32_t start = dir.firstChildIdx;
    const uint32_t count = dir.childCount;
    if (count == 0 || start >= tree.nodes.size() || count > tree.nodes.size() - start) {
        TreemapLeafTile leaf{};
        leaf.nodeIdx = dirNodeIdx;
        leaf.parentNodeIdx = dir.parentIdx;
        leaf.rect = dirRect;
        leaf.parentRect = enclosingParentRect;
        leaf.cushion = dirCushion;
        leaf.bytes = tree.MetricBytes(dirNodeIdx, options.useAllocatedBytes);
        leaf.categoryIndex = kStorageCategoryOther;
        leaf.depth = static_cast<uint8_t>((std::min)(depth, 255u));
        leaf.isDir = true;
        leafTiles_.push_back(leaf);
        return;
    }

    const size_t baseOffset = layoutScratch_.size();
    struct ScratchGuard {
        std::vector<ChildWeight>& buf;
        size_t savedSize;
        ~ScratchGuard() { buf.resize(savedSize); }
    } scratchGuard{layoutScratch_, baseOffset};

    const bool useAlloc = options.useAllocatedBytes;
    const StorageNode* nodesData = tree.nodes.data();
    double totalWeight = 0.0;
    bool alreadySorted = true;
    double prevWeight = (std::numeric_limits<double>::max)();

    for (uint32_t c = start; c < start + count; ++c) {
        const StorageNode& cn = nodesData[c];
        const uint64_t b = useAlloc ? (cn.IsAllocatedKnown() ? cn.allocatedBytes : cn.logicalBytes)
                                    : cn.logicalBytes;
        if (b == 0) {
            continue;
        }
        const double wt = static_cast<double>(b);
        if (wt > prevWeight) {
            alreadySorted = false;
        }
        prevWeight = wt;
        totalWeight += wt;
        layoutScratch_.push_back(ChildWeight{c, b, wt});
    }

    const size_t n = layoutScratch_.size() - baseOffset;
    if (n == 0 || totalWeight <= 0.0 || cw <= 0.0 || ch <= 0.0) {
        const uint64_t ownBytes = tree.MetricBytes(dirNodeIdx, useAlloc);
        if (ownBytes > 0 && w > 0.0 && h > 0.0) {
            TreemapLeafTile leaf{};
            leaf.nodeIdx = dirNodeIdx;
            leaf.parentNodeIdx = dir.parentIdx;
            leaf.rect = dirRect;
            leaf.parentRect = enclosingParentRect;
            leaf.cushion = dirCushion;
            leaf.bytes = ownBytes;
            leaf.categoryIndex = kStorageCategoryOther;
            leaf.depth = static_cast<uint8_t>((std::min)(depth, 255u));
            leaf.isDir = true;
            leafTiles_.push_back(leaf);
        }
        return;
    }

    if (!alreadySorted) {
        std::sort(layoutScratch_.begin() + static_cast<std::ptrdiff_t>(baseOffset),
                  layoutScratch_.end(),
                  [](const ChildWeight& a, const ChildWeight& b) noexcept {
                      if (a.bytes != b.bytes) return a.bytes > b.bytes;
                      return a.nodeIdx < b.nodeIdx;
                  });
    }

    const double minDim = static_cast<double>((std::max)(1.0f, options.minTileDimPx));
    const double minArea = static_cast<double>((std::max)(1.0f, options.minTileAreaPx));
    const double nextCushionHeight = (depth == 0)
                                         ? cushionHeight
                                         : (cushionHeight * static_cast<double>(options.cushionScale));

    size_t idx = 0;
    double remainingWeight = totalWeight;

    auto emitAggregatedTail = [&](size_t fromIdx, double rx, double ry, double rw, double rh) {
        if (rw <= 0.0 || rh <= 0.0 || fromIdx >= n) {
            return;
        }
        uint64_t tailBytes = 0;
        for (size_t k = fromIdx; k < n; ++k) {
            tailBytes += layoutScratch_[baseOffset + k].bytes;
        }
        CushionSurface tailCushion = dirCushion;
        tailCushion.AddRidge(rx, ry, rx + rw, ry + rh, nextCushionHeight);

        TreemapLeafTile tail{};
        tail.nodeIdx = dirNodeIdx;
        tail.parentNodeIdx = dirNodeIdx;
        tail.rect = MakeRectF(rx, ry, rx + rw, ry + rh);
        tail.parentRect = dirRect;
        tail.cushion = tailCushion;
        tail.bytes = tailBytes;
        tail.extId = 0;
        tail.categoryIndex = kStorageCategoryOther;
        tail.depth = static_cast<uint8_t>((std::min)(depth + 1u, 255u));
        tail.aggregatedCount = static_cast<uint32_t>(n - fromIdx);
        tail.isDir = true;
        tail.isAggregated = true;
        leafTiles_.push_back(tail);
    };

    while (idx < n && cw > 0.0 && ch > 0.0 && remainingWeight > 0.0) {
        const double remArea = cw * ch;
        if (cw < minDim || ch < minDim || remArea < minArea) {
            emitAggregatedTail(idx, cx, cy, cw, ch);
            break;
        }

        const double areaPerByte = remArea / remainingWeight;
        const double firstWeight = layoutScratch_[baseOffset + idx].weight;
        const double largestRemainingArea = firstWeight * areaPerByte;
        if (largestRemainingArea < 1.5 && (n - idx) > 1) {
            emitAggregatedTail(idx, cx, cy, cw, ch);
            break;
        }

        const double shortSide = cw < ch ? cw : ch;
        double rowWeight = firstWeight;
        double rowArea = firstWeight * areaPerByte;
        const double maxItemArea = rowArea;
        double minItemArea = rowArea;
        double currentWorst = WorstAspectRatio(rowArea, maxItemArea, minItemArea, shortSide);

        size_t rowEnd = idx + 1;
        while (rowEnd < n) {
            const double nextWt = layoutScratch_[baseOffset + rowEnd].weight;
            const double nextItemArea = nextWt * areaPerByte;
            if (nextItemArea < 0.75) {
                break;
            }
            const double nextRowArea = rowArea + nextItemArea;
            const double nextWorst = WorstAspectRatio(nextRowArea, maxItemArea, nextItemArea, shortSide);
            if (nextWorst <= currentWorst) {
                rowWeight += nextWt;
                rowArea = nextRowArea;
                minItemArea = nextItemArea;
                currentWorst = nextWorst;
                ++rowEnd;
            } else {
                break;
            }
        }

        const bool horizontalSplit = (cw >= ch);
        if (horizontalSplit) {
            // Place a vertical strip on the left edge of the remaining rect.
            const double stripW = (rowEnd == n) ? cw : (std::min)(cw, rowArea / ch);
            double cursorY = cy;
            const double endY = cy + ch;

            for (size_t k = idx; k < rowEnd; ++k) {
                const ChildWeight item = layoutScratch_[baseOffset + k];
                const double itemH = (k + 1 == rowEnd)
                                         ? (endY - cursorY)
                                         : (rowWeight > 0.0 ? (item.weight / rowWeight) * ch : 0.0);
                const double ix1 = cx;
                const double iy1 = cursorY;
                const double ix2 = cx + stripW;
                const double iy2 = (k + 1 == rowEnd) ? endY : (cursorY + itemH);
                cursorY = iy2;

                const double iw = ix2 - ix1;
                const double ih = iy2 - iy1;
                if (iw <= 0.0 || ih <= 0.0) {
                    continue;
                }

                const uint32_t childIdx = item.nodeIdx;
                const StorageNode& childNode = nodesData[childIdx];
                const bool canRecurse = childNode.IsDir() &&
                                        childNode.childCount > 0 &&
                                        (depth + 1u < options.maxDepth) &&
                                        iw >= minDim &&
                                        ih >= minDim &&
                                        (iw * ih) >= minArea;
                if (canRecurse) {
                    LayoutDirectory(tree,
                                    childIdx,
                                    ix1,
                                    iy1,
                                    iw,
                                    ih,
                                    dirCushion,
                                    nextCushionHeight,
                                    depth + 1u,
                                    options,
                                    dirRect);
                } else {
                    CushionSurface tileCushion = dirCushion;
                    tileCushion.AddRidge(ix1, iy1, ix2, iy2, nextCushionHeight);

                    TreemapLeafTile tile{};
                    tile.nodeIdx = childIdx;
                    tile.parentNodeIdx = dirNodeIdx;
                    tile.rect = MakeRectF(ix1, iy1, ix2, iy2);
                    tile.parentRect = dirRect;
                    tile.cushion = tileCushion;
                    tile.bytes = item.bytes;
                    tile.extId = childNode.extId;
                    tile.categoryIndex = childNode.categoryIndex;
                    tile.depth = static_cast<uint8_t>((std::min)(depth + 1u, 255u));
                    tile.isDir = childNode.IsDir();
                    tile.isCloudPlaceholder = childNode.IsCloudPlaceholder();
                    leafTiles_.push_back(tile);
                }
            }

            cx += stripW;
            cw = (std::max)(0.0, cw - stripW);
        } else {
            // Place a horizontal strip on the top edge of the remaining rect.
            const double stripH = (rowEnd == n) ? ch : (std::min)(ch, rowArea / cw);
            double cursorX = cx;
            const double endX = cx + cw;

            for (size_t k = idx; k < rowEnd; ++k) {
                const ChildWeight item = layoutScratch_[baseOffset + k];
                const double itemW = (k + 1 == rowEnd)
                                         ? (endX - cursorX)
                                         : (rowWeight > 0.0 ? (item.weight / rowWeight) * cw : 0.0);
                const double ix1 = cursorX;
                const double iy1 = cy;
                const double ix2 = (k + 1 == rowEnd) ? endX : (cursorX + itemW);
                const double iy2 = cy + stripH;
                cursorX = ix2;

                const double iw = ix2 - ix1;
                const double ih = iy2 - iy1;
                if (iw <= 0.0 || ih <= 0.0) {
                    continue;
                }

                const uint32_t childIdx = item.nodeIdx;
                const StorageNode& childNode = nodesData[childIdx];
                const bool canRecurse = childNode.IsDir() &&
                                        childNode.childCount > 0 &&
                                        (depth + 1u < options.maxDepth) &&
                                        iw >= minDim &&
                                        ih >= minDim &&
                                        (iw * ih) >= minArea;
                if (canRecurse) {
                    LayoutDirectory(tree,
                                    childIdx,
                                    ix1,
                                    iy1,
                                    iw,
                                    ih,
                                    dirCushion,
                                    nextCushionHeight,
                                    depth + 1u,
                                    options,
                                    dirRect);
                } else {
                    CushionSurface tileCushion = dirCushion;
                    tileCushion.AddRidge(ix1, iy1, ix2, iy2, nextCushionHeight);

                    TreemapLeafTile tile{};
                    tile.nodeIdx = childIdx;
                    tile.parentNodeIdx = dirNodeIdx;
                    tile.rect = MakeRectF(ix1, iy1, ix2, iy2);
                    tile.parentRect = dirRect;
                    tile.cushion = tileCushion;
                    tile.bytes = item.bytes;
                    tile.extId = childNode.extId;
                    tile.categoryIndex = childNode.categoryIndex;
                    tile.depth = static_cast<uint8_t>((std::min)(depth + 1u, 255u));
                    tile.isDir = childNode.IsDir();
                    tile.isCloudPlaceholder = childNode.IsCloudPlaceholder();
                    leafTiles_.push_back(tile);
                }
            }

            cy += stripH;
            ch = (std::max)(0.0, ch - stripH);
        }

        remainingWeight = (std::max)(0.0, remainingWeight - rowWeight);
        idx = rowEnd;
    }
}

void CushionTreemap::BuildSpatialGrid() {
    constexpr uint32_t kCellCount = kGridCols * kGridRows;
    gridOffsets_.assign(static_cast<size_t>(kCellCount) + 1u, 0u);
    gridTileIndices_.clear();

    if (leafTiles_.empty() || width_ <= 0.0f || height_ <= 0.0f) {
        return;
    }

    const float invCellW = invCellW_;
    const float invCellH = invCellH_;
    const size_t tileCount = leafTiles_.size();
    gridCellBoundsScratch_.resize(tileCount);

    constexpr int kMaxCol = static_cast<int>(kGridCols - 1u);
    constexpr int kMaxRow = static_cast<int>(kGridRows - 1u);

    // Pass 1: compute packed cell bounds once per leaf tile and count occupancy.
    for (size_t ti = 0; ti < tileCount; ++ti) {
        const D2D1_RECT_F& r = leafTiles_[ti].rect;
        const int gx0 = FastFloorNonNeg(r.left * invCellW);
        const int gy0 = FastFloorNonNeg(r.top * invCellH);
        const float rRight = (r.right - 0.001f > r.left) ? (r.right - 0.001f) : r.left;
        const float rBottom = (r.bottom - 0.001f > r.top) ? (r.bottom - 0.001f) : r.top;
        const int gx1 = FastFloorNonNeg(rRight * invCellW);
        const int gy1 = FastFloorNonNeg(rBottom * invCellH);
        const uint32_t x0 = static_cast<uint32_t>(std::clamp(gx0, 0, kMaxCol));
        const uint32_t y0 = static_cast<uint32_t>(std::clamp(gy0, 0, kMaxRow));
        const uint32_t x1 = static_cast<uint32_t>(std::clamp(gx1, 0, kMaxCol));
        const uint32_t y1 = static_cast<uint32_t>(std::clamp(gy1, 0, kMaxRow));

        gridCellBoundsScratch_[ti] = TileCellBounds{
            static_cast<uint8_t>(x0),
            static_cast<uint8_t>(y0),
            static_cast<uint8_t>(x1),
            static_cast<uint8_t>(y1),
        };

        for (uint32_t gy = y0; gy <= y1; ++gy) {
            const uint32_t rowBase = gy * kGridCols;
            for (uint32_t gx = x0; gx <= x1; ++gx) {
                ++gridOffsets_[static_cast<size_t>(rowBase + gx) + 1u];
            }
        }
    }

    // Prefix sum into CSR offsets.
    for (uint32_t i = 0; i < kCellCount; ++i) {
        gridOffsets_[static_cast<size_t>(i) + 1u] += gridOffsets_[i];
    }

    gridTileIndices_.resize(gridOffsets_[kCellCount]);
    gridWriteCursorScratch_.assign(gridOffsets_.data(), gridOffsets_.data() + kCellCount);
    uint32_t* const writeCursor = gridWriteCursorScratch_.data();

    // Pass 2: scatter leaf tile indices into cells using cached bounds.
    for (uint32_t ti = 0; ti < static_cast<uint32_t>(tileCount); ++ti) {
        const TileCellBounds cb = gridCellBoundsScratch_[ti];
        for (uint32_t gy = cb.y0; gy <= cb.y1; ++gy) {
            const uint32_t rowBase = gy * kGridCols;
            for (uint32_t gx = cb.x0; gx <= cb.x1; ++gx) {
                const uint32_t cell = rowBase + gx;
                gridTileIndices_[writeCursor[cell]++] = ti;
            }
        }
    }
}

void CushionTreemap::BuildNodeRectIndex() {
    nodeRectDirect_.clear();
    nodeRectTable_.clear();
    nodeRectTableMask_ = 0;

    const size_t folderCount = folderRegions_.size();
    const size_t leafCount = leafTiles_.size();
    const size_t maxEntries = folderCount + leafCount;
    if (maxEntries == 0) {
        return;
    }

    uint32_t maxNodeIdx = 0;
    bool hasAny = false;
    for (size_t i = 0; i < folderCount; ++i) {
        const uint32_t nid = folderRegions_[i].nodeIdx;
        if (nid != UINT32_MAX) {
            hasAny = true;
            if (nid > maxNodeIdx) maxNodeIdx = nid;
        }
    }
    for (size_t i = 0; i < leafCount; ++i) {
        const TreemapLeafTile& tile = leafTiles_[i];
        if (!tile.isAggregated && tile.nodeIdx != UINT32_MAX) {
            hasAny = true;
            if (tile.nodeIdx > maxNodeIdx) maxNodeIdx = tile.nodeIdx;
        }
    }
    if (!hasAny) {
        return;
    }

    // Use a direct flat table when node indices are reasonably dense (half the RAM
    // of a hash table, zero probing, sequential fill); fall back to an open-addressed
    // hash table for sparse zoomed-in subtrees of giant trees.
    const size_t directLen = static_cast<size_t>(maxNodeIdx) + 1u;
    if (directLen <= maxEntries * 4u + 1024u && directLen <= 4'000'000u) {
        nodeRectDirect_.assign(directLen, UINT32_MAX);
        uint32_t* const direct = nodeRectDirect_.data();
        for (size_t i = 0; i < folderCount && i < 0x80000000u; ++i) {
            const uint32_t nid = folderRegions_[i].nodeIdx;
            if (nid < directLen && direct[nid] == UINT32_MAX) {
                direct[nid] = static_cast<uint32_t>(i) | 0x80000000u;
            }
        }
        for (size_t i = 0; i < leafCount && i < 0x80000000u; ++i) {
            const TreemapLeafTile& tile = leafTiles_[i];
            if (!tile.isAggregated && tile.nodeIdx < directLen && direct[tile.nodeIdx] == UINT32_MAX) {
                direct[tile.nodeIdx] = static_cast<uint32_t>(i);
            }
        }
        return;
    }

    // Sparse fallback: open-addressed power-of-two hash table with <= 66% load factor.
    const size_t minCap = (maxEntries * 3u) / 2u + 16u;
    size_t cap = 16u;
    while (cap < minCap) {
        cap <<= 1u;
    }

    nodeRectTable_.assign(cap, NodeRectSlot{});
    const uint32_t mask = static_cast<uint32_t>(cap - 1u);
    nodeRectTableMask_ = mask;

    auto insertIfAbsent = [&](uint32_t nodeIdx, uint32_t encodedIdx) noexcept {
        if (nodeIdx == UINT32_MAX) {
            return;
        }
        uint32_t slot = HashNodeIdx(nodeIdx) & mask;
        for (;;) {
            NodeRectSlot& entry = nodeRectTable_[slot];
            if (entry.nodeIdx == UINT32_MAX) {
                entry.nodeIdx = nodeIdx;
                entry.encodedIdx = encodedIdx;
                return;
            }
            if (entry.nodeIdx == nodeIdx) {
                return; // preserve first-match priority (folderRegions_ before leafTiles_)
            }
            slot = (slot + 1u) & mask;
        }
    };

    for (size_t i = 0; i < folderCount && i < 0x80000000u; ++i) {
        insertIfAbsent(folderRegions_[i].nodeIdx, static_cast<uint32_t>(i) | 0x80000000u);
    }
    for (size_t i = 0; i < leafCount && i < 0x80000000u; ++i) {
        const TreemapLeafTile& tile = leafTiles_[i];
        if (!tile.isAggregated) {
            insertIfAbsent(tile.nodeIdx, static_cast<uint32_t>(i));
        }
    }
}

void CushionTreemap::RenderToBgraBuffer(const StorageTree& tree,
                                        const TreemapLayoutOptions& options,
                                        std::vector<uint32_t>& outBgra,
                                        uint32_t& outWidth,
                                        uint32_t& outHeight) const {
    const int wInt = static_cast<int>(std::lround(width_));
    const int hInt = static_cast<int>(std::lround(height_));
    if (wInt <= 0 || hInt <= 0 || wInt > 16384 || hInt > 16384) {
        outBgra.clear();
        outWidth = 0;
        outHeight = 0;
        return;
    }

    outWidth = static_cast<uint32_t>(wInt);
    outHeight = static_cast<uint32_t>(hInt);
    const size_t pixelCount = static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight);

    const uint32_t canvasBg = options.darkTheme
                                  ? PackBgraPremultiplied(0x12 / 255.0f, 0x15 / 255.0f, 0x1A / 255.0f)
                                  : PackBgraPremultiplied(0xF6 / 255.0f, 0xF8 / 255.0f, 0xFB / 255.0f);

    if (leafTiles_.empty()) {
        outBgra.assign(pixelCount, canvasBg);
        return;
    }

    outBgra.resize(pixelCount);

    // Precompute category and per-extension color LUTs once per frame (eliminating
    // repeated FNV-1a + RGB<->HSL + fmod calls across 100k+ leaf tiles).
    std::array<D2D1_COLOR_F, kStorageCategoryCount> catColors{};
    for (uint8_t c = 0; c < kStorageCategoryCount; ++c) {
        catColors[c] = CategoryColor(c, options.darkTheme, options.colorblindSafe);
    }

    std::vector<ExtColorLutEntry> extLut;
    if (!options.colorblindSafe && tree.extensions.size() > 1u) {
        extLut.resize(tree.extensions.size());
        for (size_t id = 1u; id < tree.extensions.size(); ++id) {
            const std::wstring_view extLower = tree.extensions[id];
            if (extLower.empty()) {
                continue;
            }
            const uint8_t cat = StorageTree::ClassifyExtension(extLower);
            extLut[id].color = ExtensionColor(extLower, cat, options.darkTheme,
                                              /*colorblindSafe=*/false, options.colorByExtension);
            extLut[id].categoryIndex = cat;
        }
    }

    // Overhead top-left directional light vector (normalized).
    constexpr double kRawLx = -0.35;
    constexpr double kRawLy = -0.45;
    constexpr double kRawLz = 0.82;
    const double invLightLen = 1.0 / std::sqrt(kRawLx * kRawLx + kRawLy * kRawLy + kRawLz * kRawLz);
    const float lx = static_cast<float>(kRawLx * invLightLen);
    const float ly = static_cast<float>(kRawLy * invLightLen);
    const float lz = static_cast<float>(kRawLz * invLightLen);

    const float ia = std::clamp(options.ambientLight, 0.05f, 0.85f);
    const float is = std::clamp(options.diffuseLight, 0.10f, 1.00f);

    const bool spotlightExt = (options.highlightExtId != 0);
    const bool spotlightCat = (!spotlightExt && options.highlightCategory >= 0 &&
                               options.highlightCategory < static_cast<int8_t>(kStorageCategoryCount));
    const bool spotlightActive = spotlightExt || spotlightCat;

    const float dimBgR = options.darkTheme ? (0x12 / 255.0f) : (0xE8 / 255.0f);
    const float dimBgG = options.darkTheme ? (0x15 / 255.0f) : (0xED / 255.0f);
    const float dimBgB = options.darkTheme ? (0x1A / 255.0f) : (0xF3 / 255.0f);
    const D2D1_COLOR_F aggregatedColor = options.darkTheme ? ColorFromHex(0x4E5968u) : ColorFromHex(0x9BA7B6u);
    const uint32_t headerFill = options.darkTheme
                                    ? PackBgraPremultiplied(0x1F / 255.0f, 0x25 / 255.0f, 0x30 / 255.0f)
                                    : PackBgraPremultiplied(0xE8 / 255.0f, 0xED / 255.0f, 0xF5 / 255.0f);
    const uint32_t headerBorder = options.darkTheme
                                      ? PackBgraPremultiplied(0x2F / 255.0f, 0x38 / 255.0f, 0x48 / 255.0f)
                                      : PackBgraPremultiplied(0xCB / 255.0f, 0xD5 / 255.0f, 0xE1 / 255.0f);

    auto renderTileInStripe = [&](const TreemapLeafTile& tile,
                                  int stripeY0,
                                  int stripeY1,
                                  const __m128& vLx,
                                  const __m128& vZero,
                                  const __m128& vHalf,
                                  const __m128& vOnePointFive,
                                  const __m128& vMaxIntensity,
                                  const __m128& v255,
                                  const __m128i& vAlphaMask,
                                  uint32_t* const bgraData,
                                  size_t stride,
                                  size_t extLutSize) {
        const int x0 = (std::min)(FastFloorNonNeg(tile.rect.left), wInt);
        const int y0 = (std::min)(FastFloorNonNeg(tile.rect.top), hInt);
        const int x1 = (std::min)(FastCeilNonNeg(tile.rect.right), wInt);
        const int y1 = (std::min)(FastCeilNonNeg(tile.rect.bottom), hInt);
        if (x1 <= x0 || y1 <= y0) {
            return;
        }

        const int pyBegin = (std::max)(y0, stripeY0);
        const int pyEnd = (std::min)(y1, stripeY1);
        if (pyEnd <= pyBegin) {
            return;
        }

        D2D1_COLOR_F baseColor{};
        if (tile.isAggregated) {
            baseColor = aggregatedColor;
        } else {
            const uint8_t cat = tile.categoryIndex < kStorageCategoryCount
                                    ? tile.categoryIndex
                                    : kStorageCategoryOther;
            if (options.colorblindSafe || tile.isDir || tile.extId == 0 || tile.extId >= extLutSize) {
                baseColor = catColors[cat];
            } else {
                const ExtColorLutEntry& lutEntry = extLut[tile.extId];
                if (lutEntry.categoryIndex == cat ||
                    (options.colorByExtension && lutEntry.categoryIndex != 0xFFu)) {
                    baseColor = lutEntry.color;
                } else {
                    baseColor = ExtensionColor(tree.extensions[tile.extId], cat,
                                               options.darkTheme, false, options.colorByExtension);
                }
            }
        }

        if (spotlightActive) {
            bool matches = false;
            if (spotlightExt) {
                matches = (!tile.isDir && !tile.isAggregated && tile.extId == options.highlightExtId);
            } else if (spotlightCat) {
                matches = (!tile.isDir && !tile.isAggregated &&
                           tile.categoryIndex == static_cast<uint8_t>(options.highlightCategory));
            }
            if (matches) {
                baseColor.r = (std::min)(1.0f, baseColor.r * 1.12f);
                baseColor.g = (std::min)(1.0f, baseColor.g * 1.12f);
                baseColor.b = (std::min)(1.0f, baseColor.b * 1.12f);
            } else {
                const float luma = 0.299f * baseColor.r + 0.587f * baseColor.g + 0.114f * baseColor.b;
                const float desatR = baseColor.r * 0.55f + luma * 0.45f;
                const float desatG = baseColor.g * 0.55f + luma * 0.45f;
                const float desatB = baseColor.b * 0.55f + luma * 0.45f;
                baseColor.r = desatR * 0.25f + dimBgR * 0.12f;
                baseColor.g = desatG * 0.25f + dimBgG * 0.12f;
                baseColor.b = desatB * 0.25f + dimBgB * 0.12f;
            }
        }

        const float br = baseColor.r * 255.0f;
        const float bg = baseColor.g * 255.0f;
        const float bb = baseColor.b * 255.0f;

        // Evaluate ridge cancellation in double precision before converting
        // O(1) surface normals to float for SIMD shading.
        const double ax = tile.cushion.ax;
        const double bx = tile.cushion.bx;
        const double ay = tile.cushion.ay;
        const double by = tile.cushion.by;

        const float dnx = static_cast<float>(-2.0 * ax);
        const float nxStart = static_cast<float>(-(2.0 * ax * (static_cast<double>(x0) + 0.5) + bx));
        const bool drawEdgeHairline = (x1 - x0 >= 4) && (y1 - y0 >= 4);

        const __m128 vBr = _mm_set1_ps(br);
        const __m128 vBg = _mm_set1_ps(bg);
        const __m128 vBb = _mm_set1_ps(bb);
        const __m128 vDnx4 = _mm_set1_ps(dnx * 4.0f);
        const __m128 vNxStart4 = _mm_set_ps(
            nxStart + dnx * 3.0f,
            nxStart + dnx * 2.0f,
            nxStart + dnx,
            nxStart);

        for (int py = pyBegin; py < pyEnd; ++py) {
            const float ny = static_cast<float>(-(2.0 * ay * (static_cast<double>(py) + 0.5) + by));
            const float ny2Plus1 = ny * ny + 1.0f;
            const float nyLyPlusLz = ny * ly + lz;
            const bool bottomEdge = drawEdgeHairline && (py + 1 == y1);

            const float rowScale = bottomEdge ? 0.88f : 1.0f;
            const float iaRow = ia * rowScale;
            const float isRow = is * rowScale;
            const int xMainEnd = (drawEdgeHairline && !bottomEdge) ? (x1 - 1) : x1;

            uint32_t* const row = bgraData + static_cast<size_t>(py) * stride;
            int px = x0;

            if (xMainEnd - x0 >= 4) {
                const __m128 vNy2Plus1 = _mm_set1_ps(ny2Plus1);
                const __m128 vNyLyPlusLz = _mm_set1_ps(nyLyPlusLz);
                const __m128 vIaRow = _mm_set1_ps(iaRow);
                const __m128 vIsRow = _mm_set1_ps(isRow);
                __m128 vNx = vNxStart4;

                for (; px + 4 <= xMainEnd; px += 4) {
                    const __m128 vDot = _mm_add_ps(_mm_mul_ps(vNx, vLx), vNyLyPlusLz);
                    const __m128 vDotPos = _mm_max_ps(vDot, vZero);
                    const __m128 vLenSq = _mm_add_ps(_mm_mul_ps(vNx, vNx), vNy2Plus1);
                    __m128 vInvLen = _mm_rsqrt_ps(vLenSq);
                    vInvLen = _mm_mul_ps(
                        vInvLen,
                        _mm_sub_ps(vOnePointFive,
                                   _mm_mul_ps(_mm_mul_ps(vHalf, vLenSq), _mm_mul_ps(vInvLen, vInvLen))));

                    __m128 vInt = _mm_add_ps(vIaRow, _mm_mul_ps(vIsRow, _mm_mul_ps(vDotPos, vInvLen)));
                    vInt = _mm_min_ps(vInt, vMaxIntensity);

                    const __m128 vR = _mm_min_ps(_mm_add_ps(_mm_mul_ps(vBr, vInt), vHalf), v255);
                    const __m128 vG = _mm_min_ps(_mm_add_ps(_mm_mul_ps(vBg, vInt), vHalf), v255);
                    const __m128 vB = _mm_min_ps(_mm_add_ps(_mm_mul_ps(vBb, vInt), vHalf), v255);

                    const __m128i iR = _mm_cvttps_epi32(vR);
                    const __m128i iG = _mm_cvttps_epi32(vG);
                    const __m128i iB = _mm_cvttps_epi32(vB);
                    const __m128i packed = _mm_or_si128(
                        vAlphaMask,
                        _mm_or_si128(_mm_slli_epi32(iR, 16),
                                     _mm_or_si128(_mm_slli_epi32(iG, 8), iB)));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(row + px), packed);

                    vNx = _mm_add_ps(vNx, vDnx4);
                }
            }

            float nx = nxStart + dnx * static_cast<float>(px - x0);
            for (; px < xMainEnd; ++px) {
                const float dot = nx * lx + nyLyPlusLz;
                float intensity = iaRow;
                if (dot > 0.0f) {
                    intensity += isRow * (dot * FastRsqrtScalar(nx * nx + ny2Plus1));
                }
                if (intensity > 1.08f) {
                    intensity = 1.08f;
                }
                const uint32_t r = static_cast<uint32_t>((std::min)(br * intensity + 0.5f, 255.0f));
                const uint32_t g = static_cast<uint32_t>((std::min)(bg * intensity + 0.5f, 255.0f));
                const uint32_t b = static_cast<uint32_t>((std::min)(bb * intensity + 0.5f, 255.0f));
                row[px] = 0xFF000000u | (r << 16) | (g << 8) | b;
                nx += dnx;
            }

            if (xMainEnd < x1) {
                const float dot = nx * lx + nyLyPlusLz;
                float intensity = ia * 0.88f;
                if (dot > 0.0f) {
                    intensity += (is * 0.88f) * (dot * FastRsqrtScalar(nx * nx + ny2Plus1));
                }
                if (intensity > 1.08f) {
                    intensity = 1.08f;
                }
                const uint32_t r = static_cast<uint32_t>((std::min)(br * intensity + 0.5f, 255.0f));
                const uint32_t g = static_cast<uint32_t>((std::min)(bg * intensity + 0.5f, 255.0f));
                const uint32_t b = static_cast<uint32_t>((std::min)(bb * intensity + 0.5f, 255.0f));
                row[xMainEnd] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    };

    auto renderStripeBgAndHeaders = [&](int stripeY0, int stripeY1) {
        const size_t stride = static_cast<size_t>(outWidth);
        uint32_t* const bgraData = outBgra.data();
        const size_t fillBegin = static_cast<size_t>(stripeY0) * stride;
        const size_t fillCount = static_cast<size_t>(stripeY1 - stripeY0) * stride;
        std::fill_n(bgraData + fillBegin, fillCount, canvasBg);

        if (options.showFolderHeaders && !folderRegions_.empty()) {
            const float stripeTopF = static_cast<float>(stripeY0);
            const float stripeBotF = static_cast<float>(stripeY1);
            for (const TreemapFolderRegion& reg : folderRegions_) {
                if (reg.headerRect.right <= reg.headerRect.left ||
                    reg.headerRect.bottom <= reg.headerRect.top ||
                    reg.headerRect.bottom <= stripeTopF ||
                    reg.headerRect.top >= stripeBotF) {
                    continue;
                }
                const int x0 = (std::min)(FastFloorNonNeg(reg.headerRect.left), wInt);
                const int y0 = (std::min)(FastFloorNonNeg(reg.headerRect.top), hInt);
                const int x1 = (std::min)(FastCeilNonNeg(reg.headerRect.right), wInt);
                const int y1 = (std::min)(FastCeilNonNeg(reg.headerRect.bottom), hInt);
                const int pyBegin = (std::max)(y0, stripeY0);
                const int pyEnd = (std::min)(y1, stripeY1);
                for (int py = pyBegin; py < pyEnd; ++py) {
                    uint32_t* row = bgraData + static_cast<size_t>(py) * stride;
                    const uint32_t col = (py + 1 == y1) ? headerBorder : headerFill;
                    for (int px = x0; px < x1; ++px) {
                        row[px] = col;
                    }
                }
            }
        }
    };

    const uint32_t hwThreads = std::thread::hardware_concurrency();
    const int numStripes = (pixelCount >= 256u * 256u && leafTiles_.size() >= 256u && hwThreads > 1u)
                               ? static_cast<int>(std::clamp(hwThreads, 2u, 6u))
                               : 1;

    if (numStripes <= 1) {
        renderStripeBgAndHeaders(0, hInt);
        const __m128 vLx = _mm_set1_ps(lx);
        const __m128 vZero = _mm_setzero_ps();
        const __m128 vHalf = _mm_set1_ps(0.5f);
        const __m128 vOnePointFive = _mm_set1_ps(1.5f);
        const __m128 vMaxIntensity = _mm_set1_ps(1.08f);
        const __m128 v255 = _mm_set1_ps(255.0f);
        const __m128i vAlphaMask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        uint32_t* const bgraData = outBgra.data();
        const size_t stride = static_cast<size_t>(outWidth);
        const size_t extLutSize = extLut.size();
        for (const TreemapLeafTile& tile : leafTiles_) {
            renderTileInStripe(tile, 0, hInt, vLx, vZero, vHalf, vOnePointFive,
                               vMaxIntensity, v255, vAlphaMask, bgraData, stride, extLutSize);
        }
        return;
    }

    // Bucket tile indices into disjoint horizontal stripes in a single pass so
    // each worker reads only its own ~1/numStripes subset of leafTiles_ (eliminating
    // N-way memory bandwidth amplification across 100k+ tiles).
    constexpr int kMaxStripes = 6;
    std::array<std::vector<uint32_t>, kMaxStripes> stripeBuckets;
    const size_t estPerStripe = (leafTiles_.size() / static_cast<size_t>(numStripes)) + 256u;
    for (int s = 0; s < numStripes; ++s) {
        stripeBuckets[static_cast<size_t>(s)].reserve(estPerStripe);
    }

    const float invStripeH = static_cast<float>(numStripes) / static_cast<float>(hInt);
    const uint32_t tileCount = static_cast<uint32_t>(leafTiles_.size());
    for (uint32_t ti = 0; ti < tileCount; ++ti) {
        const D2D1_RECT_F& r = leafTiles_[ti].rect;
        const int y0 = (std::min)(FastFloorNonNeg(r.top), hInt);
        const int y1 = (std::min)(FastCeilNonNeg(r.bottom), hInt);
        if (y1 <= y0) {
            continue;
        }
        int s0 = static_cast<int>(static_cast<float>(y0) * invStripeH);
        int s1 = static_cast<int>(static_cast<float>(y1 - 1) * invStripeH);
        if (s0 < 0) s0 = 0;
        if (s0 >= numStripes) s0 = numStripes - 1;
        if (s1 < s0) s1 = s0;
        if (s1 >= numStripes) s1 = numStripes - 1;
        for (int s = s0; s <= s1; ++s) {
            stripeBuckets[static_cast<size_t>(s)].push_back(ti);
        }
    }

    auto renderBucketedStripe = [&](int s) {
        const int stripeY0 = (s * hInt) / numStripes;
        const int stripeY1 = ((s + 1) * hInt) / numStripes;
        renderStripeBgAndHeaders(stripeY0, stripeY1);

        const __m128 vLx = _mm_set1_ps(lx);
        const __m128 vZero = _mm_setzero_ps();
        const __m128 vHalf = _mm_set1_ps(0.5f);
        const __m128 vOnePointFive = _mm_set1_ps(1.5f);
        const __m128 vMaxIntensity = _mm_set1_ps(1.08f);
        const __m128 v255 = _mm_set1_ps(255.0f);
        const __m128i vAlphaMask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        uint32_t* const bgraData = outBgra.data();
        const size_t stride = static_cast<size_t>(outWidth);
        const size_t extLutSize = extLut.size();
        const TreemapLeafTile* const tilesData = leafTiles_.data();
        for (uint32_t ti : stripeBuckets[static_cast<size_t>(s)]) {
            renderTileInStripe(tilesData[ti], stripeY0, stripeY1, vLx, vZero, vHalf,
                               vOnePointFive, vMaxIntensity, v255, vAlphaMask,
                               bgraData, stride, extLutSize);
        }
    };

    struct StripeContext {
        decltype(renderBucketedStripe)* fn;
        int stripeCount;
        std::atomic<int> nextStripe{1};
    } stripeCtx{&renderBucketedStripe, numStripes};

    auto workCb = [](PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_WORK) {
        auto* sc = static_cast<StripeContext*>(ctx);
        for (;;) {
            const int s = sc->nextStripe.fetch_add(1, std::memory_order_relaxed);
            if (s >= sc->stripeCount) {
                break;
            }
            (*sc->fn)(s);
        }
    };

    PTP_WORK work = CreateThreadpoolWork(workCb, &stripeCtx, nullptr);
    if (work != nullptr) {
        for (int s = 1; s < numStripes; ++s) {
            SubmitThreadpoolWork(work);
        }
        renderBucketedStripe(0);
        for (;;) {
            const int s = stripeCtx.nextStripe.fetch_add(1, std::memory_order_relaxed);
            if (s >= numStripes) {
                break;
            }
            renderBucketedStripe(s);
        }
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
    } else {
        for (int s = 0; s < numStripes; ++s) {
            renderBucketedStripe(s);
        }
    }
}

TreemapHitResult CushionTreemap::HitTest(float x, float y) const noexcept {
    TreemapHitResult result{};
    if (leafTiles_.empty() || gridOffsets_.empty() ||
        x < 0.0f || y < 0.0f || x >= width_ || y >= height_) {
        return result;
    }

    const int gx = (std::min)(static_cast<int>(x * invCellW_), static_cast<int>(kGridCols - 1u));
    const int gy = (std::min)(static_cast<int>(y * invCellH_), static_cast<int>(kGridRows - 1u));

    const uint32_t cell = static_cast<uint32_t>(gy) * kGridCols + static_cast<uint32_t>(gx);
    const uint32_t begin = gridOffsets_[cell];
    const uint32_t end = gridOffsets_[static_cast<size_t>(cell) + 1u];

    for (uint32_t i = begin; i < end; ++i) {
        const uint32_t ti = gridTileIndices_[i];
        const TreemapLeafTile& tile = leafTiles_[ti];
        if (x >= tile.rect.left && x < tile.rect.right &&
            y >= tile.rect.top && y < tile.rect.bottom) {
            result.hit = true;
            result.tileIndex = ti;
            result.nodeIdx = tile.nodeIdx;
            result.parentNodeIdx = tile.parentNodeIdx;
            result.tileRect = tile.rect;
            result.parentRect = tile.parentRect;
            result.isAggregated = tile.isAggregated;
            result.aggregatedCount = tile.aggregatedCount;
            return result;
        }
    }

    return result;
}

bool CushionTreemap::TryGetNodeRect(uint32_t nodeIdx, D2D1_RECT_F& outRect) const noexcept {
    if (width_ <= 0.0f || height_ <= 0.0f) {
        return false;
    }
    if (nodeIdx == rootNodeIdx_) {
        outRect = D2D1::RectF(0.0f, 0.0f, width_, height_);
        return true;
    }
    if (nodeIdx == UINT32_MAX) {
        return false;
    }

    if (!nodeRectDirect_.empty()) {
        if (nodeIdx >= nodeRectDirect_.size()) {
            return false;
        }
        const uint32_t encoded = nodeRectDirect_[nodeIdx];
        if (encoded == UINT32_MAX) {
            return false;
        }
        if ((encoded & 0x80000000u) != 0u) {
            outRect = folderRegions_[encoded & 0x7FFFFFFFu].rect;
        } else {
            outRect = leafTiles_[encoded].rect;
        }
        return true;
    }

    if (nodeRectTable_.empty()) {
        return false;
    }

    uint32_t slot = HashNodeIdx(nodeIdx) & nodeRectTableMask_;
    for (;;) {
        const NodeRectSlot entry = nodeRectTable_[slot];
        if (entry.nodeIdx == nodeIdx) {
            if ((entry.encodedIdx & 0x80000000u) != 0u) {
                outRect = folderRegions_[entry.encodedIdx & 0x7FFFFFFFu].rect;
            } else {
                outRect = leafTiles_[entry.encodedIdx].rect;
            }
            return true;
        }
        if (entry.nodeIdx == UINT32_MAX) {
            return false;
        }
        slot = (slot + 1u) & nodeRectTableMask_;
    }
}

} // namespace ffui
