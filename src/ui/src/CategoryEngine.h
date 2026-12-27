#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ffui {

struct CategoryDefinition {
    std::wstring id;
    std::wstring displayName;
    std::vector<std::wstring> extensions; // lowercase, with leading dots
};

struct CategoryMatch {
    std::wstring categoryId;
    std::wstring categoryName;
    bool matched = false;
};

class CategoryEngine {
public:
    CategoryEngine();

    void LoadDefaults();
    bool LoadFromSettings(const std::vector<std::pair<std::wstring, std::wstring>>& categories);
    std::vector<std::pair<std::wstring, std::wstring>> SaveToSettings() const;

    CategoryMatch Match(const std::wstring& fileName) const;
    // The canonical predicate shared by list and Treemap filtering. An empty
    // category ID means all categories; the reserved fallback ID "other"
    // matches files that have no configured category.
    bool Matches(const std::wstring& fileName, const std::wstring& categoryId) const;
    std::wstring UncategorizedFilterId() const;
    std::vector<CategoryDefinition> GetCategories() const { return categories_; }
    // Replaces the category set and rebuilds the extension lookup so Match()
    // never consults a stale index.
    void SetCategories(const std::vector<CategoryDefinition>& categories);

private:
    struct FlatExtSlot {
        uint64_t hash = 0;
        uint32_t poolOffset = 0;
        uint16_t extLen = 0;
        uint16_t categoryIndex = kEmptySlot;
    };

    struct FlatCategoryId {
        uint64_t hash = 0;
        size_t categoryIndex = 0;
    };

    static constexpr uint16_t kEmptySlot = 0xFFFFu;
    static constexpr size_t kNoCategory = static_cast<size_t>(-1);

    void RebuildExtensionIndex();
    [[nodiscard]] size_t LookupCategoryIndex(std::wstring_view fileName) const noexcept;
    [[nodiscard]] bool IsConfiguredCategoryId(std::wstring_view categoryId) const noexcept;

    std::vector<CategoryDefinition> categories_;
    std::vector<wchar_t> extPool_;
    std::vector<FlatExtSlot> extTable_;
    uint32_t extTableMask_ = 0;
    std::vector<FlatCategoryId> categoryIds_;
    std::wstring uncategorizedFilterId_;
    size_t maxExtLen_ = 0;
};

} // namespace ffui
