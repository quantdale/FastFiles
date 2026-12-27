#include "CushionTreemap.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace ffui {
namespace {

struct ChildWeight {
    uint32_t nodeIdx;
    uint64_t bytes;
    double weight;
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

    width_ = std::isfinite(options.width) ? (std::max)(0.0f, options.width) : 0.0f;
    height_ = std::isfinite(options.height) ? (std::max)(0.0f, options.height) : 0.0f;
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
        leafTiles_.reserve(4096);
        folderRegions_.reserve(512);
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

    std::vector<ChildWeight> items;
    items.reserve(count);
    double totalWeight = 0.0;
    bool alreadySorted = true;
    double prevWeight = (std::numeric_limits<double>::max)();

    for (uint32_t c = start; c < start + count; ++c) {
        const uint64_t b = tree.MetricBytes(c, options.useAllocatedBytes);
        if (b == 0) {
            continue;
        }
        const double wt = static_cast<double>(b);
        if (wt > prevWeight) {
            alreadySorted = false;
        }
        prevWeight = wt;
        totalWeight += wt;
        items.push_back(ChildWeight{c, b, wt});
    }

    if (items.empty() || totalWeight <= 0.0 || cw <= 0.0 || ch <= 0.0) {
        const uint64_t ownBytes = tree.MetricBytes(dirNodeIdx, options.useAllocatedBytes);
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
        std::sort(items.begin(), items.end(), [](const ChildWeight& a, const ChildWeight& b) noexcept {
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
    const size_t n = items.size();
    double remainingWeight = totalWeight;

    auto emitAggregatedTail = [&](size_t fromIdx, double rx, double ry, double rw, double rh) {
        if (rw <= 0.0 || rh <= 0.0 || fromIdx >= n) {
            return;
        }
        uint64_t tailBytes = 0;
        for (size_t k = fromIdx; k < n; ++k) {
            tailBytes += items[k].bytes;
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
        const double largestRemainingArea = items[idx].weight * areaPerByte;
        if (largestRemainingArea < 1.5 && (n - idx) > 1) {
            emitAggregatedTail(idx, cx, cy, cw, ch);
            break;
        }

        const double shortSide = cw < ch ? cw : ch;
        double rowWeight = items[idx].weight;
        double rowArea = items[idx].weight * areaPerByte;
        const double maxItemArea = rowArea;
        double minItemArea = rowArea;
        double currentWorst = WorstAspectRatio(rowArea, maxItemArea, minItemArea, shortSide);

        size_t rowEnd = idx + 1;
        while (rowEnd < n) {
            const double nextItemArea = items[rowEnd].weight * areaPerByte;
            if (nextItemArea < 0.75) {
                break;
            }
            const double nextRowArea = rowArea + nextItemArea;
            const double nextWorst = WorstAspectRatio(nextRowArea, maxItemArea, nextItemArea, shortSide);
            if (nextWorst <= currentWorst) {
                rowWeight += items[rowEnd].weight;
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
                const double itemH = (k + 1 == rowEnd)
                                         ? (endY - cursorY)
                                         : (rowWeight > 0.0 ? (items[k].weight / rowWeight) * ch : 0.0);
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

                const uint32_t childIdx = items[k].nodeIdx;
                const StorageNode& childNode = tree.nodes[childIdx];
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
                    tile.bytes = items[k].bytes;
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
                const double itemW = (k + 1 == rowEnd)
                                         ? (endX - cursorX)
                                         : (rowWeight > 0.0 ? (items[k].weight / rowWeight) * cw : 0.0);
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

                const uint32_t childIdx = items[k].nodeIdx;
                const StorageNode& childNode = tree.nodes[childIdx];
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
                    tile.bytes = items[k].bytes;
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

    const float invCellW = static_cast<float>(kGridCols) / width_;
    const float invCellH = static_cast<float>(kGridRows) / height_;

    auto cellRange = [invCellW, invCellH](const D2D1_RECT_F& r,
                                          uint32_t& x0, uint32_t& y0,
                                          uint32_t& x1, uint32_t& y1) noexcept {
        const int gx0 = static_cast<int>(std::floor(r.left * invCellW));
        const int gy0 = static_cast<int>(std::floor(r.top * invCellH));
        const int gx1 = static_cast<int>(std::floor((std::max)(r.left, r.right - 0.001f) * invCellW));
        const int gy1 = static_cast<int>(std::floor((std::max)(r.top, r.bottom - 0.001f) * invCellH));
        x0 = static_cast<uint32_t>(std::clamp(gx0, 0, static_cast<int>(kGridCols - 1u)));
        y0 = static_cast<uint32_t>(std::clamp(gy0, 0, static_cast<int>(kGridRows - 1u)));
        x1 = static_cast<uint32_t>(std::clamp(gx1, 0, static_cast<int>(kGridCols - 1u)));
        y1 = static_cast<uint32_t>(std::clamp(gy1, 0, static_cast<int>(kGridRows - 1u)));
    };

    // Pass 1: count tiles per grid cell.
    for (const TreemapLeafTile& tile : leafTiles_) {
        uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        cellRange(tile.rect, x0, y0, x1, y1);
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
    std::vector<uint32_t> writeCursor(gridOffsets_.begin(), gridOffsets_.begin() + kCellCount);

    // Pass 2: scatter leaf tile indices into cells.
    const uint32_t tileCount = static_cast<uint32_t>(leafTiles_.size());
    for (uint32_t ti = 0; ti < tileCount; ++ti) {
        uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        cellRange(leafTiles_[ti].rect, x0, y0, x1, y1);
        for (uint32_t gy = y0; gy <= y1; ++gy) {
            const uint32_t rowBase = gy * kGridCols;
            for (uint32_t gx = x0; gx <= x1; ++gx) {
                const uint32_t cell = rowBase + gx;
                gridTileIndices_[writeCursor[cell]++] = ti;
            }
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
    outBgra.assign(pixelCount, canvasBg);

    // Optional folder header strip fills (behind DirectWrite header labels).
    if (options.showFolderHeaders && !folderRegions_.empty()) {
        const uint32_t headerFill = options.darkTheme
                                        ? PackBgraPremultiplied(0x1F / 255.0f, 0x25 / 255.0f, 0x30 / 255.0f)
                                        : PackBgraPremultiplied(0xE8 / 255.0f, 0xED / 255.0f, 0xF5 / 255.0f);
        const uint32_t headerBorder = options.darkTheme
                                          ? PackBgraPremultiplied(0x2F / 255.0f, 0x38 / 255.0f, 0x48 / 255.0f)
                                          : PackBgraPremultiplied(0xCB / 255.0f, 0xD5 / 255.0f, 0xE1 / 255.0f);
        for (const TreemapFolderRegion& reg : folderRegions_) {
            if (reg.headerRect.right <= reg.headerRect.left || reg.headerRect.bottom <= reg.headerRect.top) {
                continue;
            }
            const int x0 = std::clamp(static_cast<int>(std::floor(reg.headerRect.left)), 0, wInt);
            const int y0 = std::clamp(static_cast<int>(std::floor(reg.headerRect.top)), 0, hInt);
            const int x1 = std::clamp(static_cast<int>(std::ceil(reg.headerRect.right)), 0, wInt);
            const int y1 = std::clamp(static_cast<int>(std::ceil(reg.headerRect.bottom)), 0, hInt);
            for (int py = y0; py < y1; ++py) {
                uint32_t* row = outBgra.data() + static_cast<size_t>(py) * static_cast<size_t>(outWidth);
                const uint32_t col = (py + 1 == y1) ? headerBorder : headerFill;
                for (int px = x0; px < x1; ++px) {
                    row[px] = col;
                }
            }
        }
    }

    // Overhead top-left directional light vector (normalized).
    constexpr double kRawLx = -0.35;
    constexpr double kRawLy = -0.45;
    constexpr double kRawLz = 0.82;
    const double invLightLen = 1.0 / std::sqrt(kRawLx * kRawLx + kRawLy * kRawLy + kRawLz * kRawLz);
    const double lx = kRawLx * invLightLen;
    const double ly = kRawLy * invLightLen;
    const double lz = kRawLz * invLightLen;

    const double ia = static_cast<double>(std::clamp(options.ambientLight, 0.05f, 0.85f));
    const double is = static_cast<double>(std::clamp(options.diffuseLight, 0.10f, 1.00f));

    const bool spotlightExt = (options.highlightExtId != 0);
    const bool spotlightCat = (!spotlightExt && options.highlightCategory >= 0 &&
                               options.highlightCategory < static_cast<int8_t>(kStorageCategoryCount));
    const bool spotlightActive = spotlightExt || spotlightCat;

    const float dimBgR = options.darkTheme ? (0x12 / 255.0f) : (0xE8 / 255.0f);
    const float dimBgG = options.darkTheme ? (0x15 / 255.0f) : (0xED / 255.0f);
    const float dimBgB = options.darkTheme ? (0x1A / 255.0f) : (0xF3 / 255.0f);

    for (const TreemapLeafTile& tile : leafTiles_) {
        const int x0 = std::clamp(static_cast<int>(std::floor(tile.rect.left)), 0, wInt);
        const int y0 = std::clamp(static_cast<int>(std::floor(tile.rect.top)), 0, hInt);
        const int x1 = std::clamp(static_cast<int>(std::ceil(tile.rect.right)), 0, wInt);
        const int y1 = std::clamp(static_cast<int>(std::ceil(tile.rect.bottom)), 0, hInt);
        if (x1 <= x0 || y1 <= y0) {
            continue;
        }

        const std::wstring_view extLower = tile.isDir ? std::wstring_view{} : tree.ExtensionOf(tile.extId);
        D2D1_COLOR_F baseColor = ExtensionColor(extLower,
                                                tile.categoryIndex,
                                                options.darkTheme,
                                                options.colorblindSafe,
                                                options.colorByExtension);

        if (tile.isAggregated) {
            // Subtle neutral slate tone for collapsed sub-pixel tails.
            baseColor = options.darkTheme ? ColorFromHex(0x4E5968u) : ColorFromHex(0x9BA7B6u);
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
                // Dim non-matching tiles to ~25% brightness while softly desaturating.
                const float luma = 0.299f * baseColor.r + 0.587f * baseColor.g + 0.114f * baseColor.b;
                const float desatR = baseColor.r * 0.55f + luma * 0.45f;
                const float desatG = baseColor.g * 0.55f + luma * 0.45f;
                const float desatB = baseColor.b * 0.55f + luma * 0.45f;
                baseColor.r = desatR * 0.25f + dimBgR * 0.12f;
                baseColor.g = desatG * 0.25f + dimBgG * 0.12f;
                baseColor.b = desatB * 0.25f + dimBgB * 0.12f;
            }
        }

        const double br = static_cast<double>(baseColor.r) * 255.0;
        const double bg = static_cast<double>(baseColor.g) * 255.0;
        const double bb = static_cast<double>(baseColor.b) * 255.0;

        const double ax = tile.cushion.ax;
        const double bx = tile.cushion.bx;
        const double ay = tile.cushion.ay;
        const double by = tile.cushion.by;

        const double dnx = -2.0 * ax;
        const double nxStart = -(2.0 * ax * (static_cast<double>(x0) + 0.5) + bx);
        const bool drawEdgeHairline = (x1 - x0 >= 4) && (y1 - y0 >= 4);

        for (int py = y0; py < y1; ++py) {
            const double ny = -(2.0 * ay * (static_cast<double>(py) + 0.5) + by);
            const double ny2Plus1 = ny * ny + 1.0;
            const double nyLyPlusLz = ny * ly + lz;
            const bool bottomEdge = drawEdgeHairline && (py + 1 == y1);

            uint32_t* row = outBgra.data() + static_cast<size_t>(py) * static_cast<size_t>(outWidth);
            double nx = nxStart;

            for (int px = x0; px < x1; ++px) {
                const double dot = nx * lx + nyLyPlusLz;
                double intensity = ia;
                if (dot > 0.0) {
                    const double invLen = 1.0 / std::sqrt(nx * nx + ny2Plus1);
                    intensity += is * (dot * invLen);
                }
                if (bottomEdge || (drawEdgeHairline && px + 1 == x1)) {
                    intensity *= 0.88;
                }
                if (intensity > 1.08) {
                    intensity = 1.08;
                }

                const uint32_t r = static_cast<uint32_t>(std::clamp(br * intensity + 0.5, 0.0, 255.0));
                const uint32_t g = static_cast<uint32_t>(std::clamp(bg * intensity + 0.5, 0.0, 255.0));
                const uint32_t b = static_cast<uint32_t>(std::clamp(bb * intensity + 0.5, 0.0, 255.0));
                row[px] = 0xFF000000u | (r << 16) | (g << 8) | b;

                nx += dnx;
            }
        }
    }
}

TreemapHitResult CushionTreemap::HitTest(float x, float y) const noexcept {
    TreemapHitResult result{};
    if (leafTiles_.empty() || gridOffsets_.empty() ||
        x < 0.0f || y < 0.0f || x >= width_ || y >= height_) {
        return result;
    }

    const int gx = std::clamp(
        static_cast<int>(std::floor((x / width_) * static_cast<float>(kGridCols))),
        0, static_cast<int>(kGridCols - 1u));
    const int gy = std::clamp(
        static_cast<int>(std::floor((y / height_) * static_cast<float>(kGridRows))),
        0, static_cast<int>(kGridRows - 1u));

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
    for (const TreemapFolderRegion& reg : folderRegions_) {
        if (reg.nodeIdx == nodeIdx) {
            outRect = reg.rect;
            return true;
        }
    }
    for (const TreemapLeafTile& tile : leafTiles_) {
        if (!tile.isAggregated && tile.nodeIdx == nodeIdx) {
            outRect = tile.rect;
            return true;
        }
    }
    return false;
}

} // namespace ffui
