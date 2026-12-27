#include "CategoryEngine.h"

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <sstream>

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

inline uint64_t HashWStringView(const wchar_t* data, size_t len) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(static_cast<uint16_t>(data[i]));
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring NormalizeExtension(std::wstring_view raw) {
    std::wstring lower;
    const bool needsDot = raw.empty() || raw.front() != L'.';
    lower.reserve(raw.size() + (needsDot ? 1u : 0u));
    if (needsDot) {
        lower.push_back(L'.');
    }
    for (wchar_t ch : raw) {
        lower.push_back(FastLowerWchar(ch));
    }
    return lower;
}

} // namespace

CategoryEngine::CategoryEngine() {
    LoadDefaults();
}

void CategoryEngine::LoadDefaults() {
    categories_.clear();

    auto addCategory = [this](const wchar_t* id, const wchar_t* name, std::initializer_list<const wchar_t*> exts) {
        CategoryDefinition def;
        def.id = id;
        def.displayName = name;
        def.extensions.reserve(exts.size());
        for (auto ext : exts) {
            def.extensions.push_back(NormalizeExtension(ext));
        }
        categories_.push_back(std::move(def));
    };

    addCategory(L"video", L"Video", {L"mp4", L"mkv", L"avi", L"mov", L"wmv", L"flv", L"webm", L"m4v", L"mpg", L"mpeg"});
    addCategory(L"audio", L"Audio", {L"mp3", L"wav", L"flac", L"aac", L"ogg", L"m4a", L"wma", L"opus", L"aiff"});
    addCategory(L"image", L"Image", {L"jpg", L"jpeg", L"png", L"bmp", L"gif", L"tiff", L"tif", L"webp", L"ico", L"svg", L"heic", L"avif"});
    addCategory(L"document", L"Document", {L"pdf", L"doc", L"docx", L"xls", L"xlsx", L"ppt", L"pptx", L"odt", L"ods", L"odp", L"rtf", L"txt", L"md"});
    addCategory(L"archive", L"Archive", {L"zip", L"rar", L"7z", L"tar", L"gz", L"bz2", L"xz", L"iso", L"cab", L"zst"});
    addCategory(L"executable", L"Executable", {L"exe", L"dll", L"msi", L"bat", L"cmd", L"ps1", L"com", L"scr"});
    addCategory(L"development", L"Development", {L"cpp", L"c", L"h", L"hpp", L"py", L"js", L"ts", L"tsx", L"jsx", L"java", L"cs", L"go", L"rs", L"rb", L"php", L"swift", L"kt", L"sql", L"json", L"xml", L"yaml", L"yml", L"toml"});
    addCategory(L"vm-image", L"VM Image", {L"vhd", L"vhdx", L"vmdk", L"qcow2", L"vdi", L"ova", L"ovf"});
    addCategory(L"game", L"Game", {L"rom", L"bin", L"cue", L"gba", L"nds", L"sfc", L"smc", L"n64", L"z64", L"v64", L"pak", L"wad"});

    RebuildExtensionIndex();
}

bool CategoryEngine::LoadFromSettings(const std::vector<std::pair<std::wstring, std::wstring>>& categories) {
    categories_.clear();

    for (const auto& [name, exts] : categories) {
        CategoryDefinition def;
        def.id = name;
        def.displayName = name;
        std::wistringstream iss(exts);
        std::wstring ext;
        while (std::getline(iss, ext, L';')) {
            if (!ext.empty()) {
                def.extensions.push_back(NormalizeExtension(ext));
            }
        }
        if (!def.extensions.empty()) {
            categories_.push_back(std::move(def));
        }
    }

    if (categories_.empty()) {
        LoadDefaults();
    } else {
        RebuildExtensionIndex();
    }
    return true;
}

void CategoryEngine::SetCategories(const std::vector<CategoryDefinition>& categories) {
    categories_ = categories;
    RebuildExtensionIndex();
}

void CategoryEngine::RebuildExtensionIndex() {
    extPool_.clear();
    extTable_.clear();
    extTableMask_ = 0;
    categoryIds_.clear();
    maxExtLen_ = 0;

    size_t totalExts = 0;
    size_t totalChars = 0;
    for (const auto& category : categories_) {
        totalExts += category.extensions.size();
        for (const auto& ext : category.extensions) {
            totalChars += ext.size() + 1u;
        }
    }

    categoryIds_.reserve(categories_.size());
    for (size_t i = 0; i < categories_.size(); ++i) {
        const auto& id = categories_[i].id;
        categoryIds_.push_back(FlatCategoryId{HashWStringView(id.data(), id.size()), i});
    }

    if (totalExts > 0) {
        // Keep load factor <= 33% so nearly every lookup hits on the very first probe.
        size_t cap = 32u;
        const size_t minCap = totalExts * 3u + 16u;
        while (cap < minCap) {
            cap <<= 1u;
        }
        extPool_.reserve(totalChars);
        extTable_.assign(cap, FlatExtSlot{});
        const uint32_t mask = static_cast<uint32_t>(cap - 1u);
        extTableMask_ = mask;

        for (size_t i = 0; i < categories_.size() && i < static_cast<size_t>(kEmptySlot); ++i) {
            for (const auto& ext : categories_[i].extensions) {
                const std::wstring key = NormalizeExtension(ext);
                if (key.empty() || key.size() > 0xFFFFu) {
                    continue;
                }
                if (key.size() > maxExtLen_) {
                    maxExtLen_ = key.size();
                }
                const uint64_t h = HashWStringView(key.data(), key.size());
                uint32_t slot = static_cast<uint32_t>(h) & mask;
                for (;;) {
                    FlatExtSlot& entry = extTable_[slot];
                    if (entry.categoryIndex == kEmptySlot) {
                        entry.hash = h;
                        entry.poolOffset = static_cast<uint32_t>(extPool_.size());
                        entry.extLen = static_cast<uint16_t>(key.size());
                        entry.categoryIndex = static_cast<uint16_t>(i);
                        extPool_.insert(extPool_.end(), key.begin(), key.end());
                        break;
                    }
                    if (entry.hash == h && entry.extLen == key.size() &&
                        std::wmemcmp(extPool_.data() + entry.poolOffset, key.data(), key.size()) == 0) {
                        // Later category definition wins (matching std::map::operator[] semantics).
                        entry.categoryIndex = static_cast<uint16_t>(i);
                        break;
                    }
                    slot = (slot + 1u) & mask;
                }
            }
        }
    }

    // User category IDs are unrestricted. Choose a distinct internal key
    // against the actual configuration rather than reserving a user name.
    uncategorizedFilterId_ = L".ff-uncategorized";
    while (IsConfiguredCategoryId(uncategorizedFilterId_)) {
        uncategorizedFilterId_ += L"_";
    }
}

std::vector<std::pair<std::wstring, std::wstring>> CategoryEngine::SaveToSettings() const {
    std::vector<std::pair<std::wstring, std::wstring>> result;
    result.reserve(categories_.size());
    for (const auto& cat : categories_) {
        std::wstring exts;
        for (size_t i = 0; i < cat.extensions.size(); ++i) {
            if (i > 0) exts += L";";
            exts += cat.extensions[i];
        }
        result.emplace_back(cat.id, std::move(exts));
    }
    return result;
}

bool CategoryEngine::IsConfiguredCategoryId(std::wstring_view categoryId) const noexcept {
    const uint64_t h = HashWStringView(categoryId.data(), categoryId.size());
    for (const FlatCategoryId& entry : categoryIds_) {
        if (entry.hash == h && categories_[entry.categoryIndex].id == categoryId) {
            return true;
        }
    }
    return false;
}

size_t CategoryEngine::LookupCategoryIndex(std::wstring_view fileName) const noexcept {
    if (extTable_.empty() || fileName.empty()) {
        return kNoCategory;
    }

    // Scan backwards from the end for the last '.', bounded by maxExtLen_.
    const wchar_t* const data = fileName.data();
    const size_t len = fileName.size();
    const size_t scanLimit = (len > maxExtLen_) ? (len - maxExtLen_) : 0u;
    size_t dot = len;
    while (dot > scanLimit) {
        --dot;
        if (data[dot] == L'.') {
            goto foundDot;
        }
    }
    return kNoCategory;

foundDot:
    if (dot + 1u >= len) {
        return kNoCategory;
    }
    const size_t extLen = len - dot;

    constexpr size_t kStackCap = 32;
    wchar_t stackBuf[kStackCap];
    const wchar_t* loweredPtr = stackBuf;
    std::wstring heapBuf;

    uint64_t h = 14695981039346656037ULL;
    if (extLen <= kStackCap) {
        const wchar_t* src = data + dot;
        for (size_t i = 0; i < extLen; ++i) {
            const wchar_t ch = FastLowerWchar(src[i]);
            stackBuf[i] = ch;
            h ^= static_cast<uint64_t>(static_cast<uint16_t>(ch));
            h *= 1099511628211ULL;
        }
    } else {
        try {
            heapBuf = NormalizeExtension(fileName.substr(dot));
            loweredPtr = heapBuf.data();
            h = HashWStringView(loweredPtr, heapBuf.size());
        } catch (...) {
            return kNoCategory;
        }
    }

    const FlatExtSlot* const table = extTable_.data();
    const wchar_t* const pool = extPool_.data();
    const uint32_t mask = extTableMask_;
    uint32_t slot = static_cast<uint32_t>(h) & mask;
    for (;;) {
        const FlatExtSlot& entry = table[slot];
        if (entry.categoryIndex == kEmptySlot) {
            return kNoCategory;
        }
        if (entry.hash == h && entry.extLen == extLen &&
            std::wmemcmp(pool + entry.poolOffset, loweredPtr, extLen) == 0) {
            return static_cast<size_t>(entry.categoryIndex);
        }
        slot = (slot + 1u) & mask;
    }
}

CategoryMatch CategoryEngine::Match(const std::wstring& fileName) const {
    CategoryMatch result;
    const size_t catIdx = LookupCategoryIndex(fileName);
    if (catIdx != kNoCategory && catIdx < categories_.size()) {
        result.matched = true;
        result.categoryId = categories_[catIdx].id;
        result.categoryName = categories_[catIdx].displayName;
    }
    return result;
}

bool CategoryEngine::Matches(const std::wstring& fileName, const std::wstring& categoryId) const {
    if (categoryId.empty()) return true;

    const size_t catIdx = LookupCategoryIndex(fileName);
    if (IsConfiguredCategoryId(categoryId)) {
        return catIdx != kNoCategory && categories_[catIdx].id == categoryId;
    }
    return catIdx == kNoCategory && (categoryId == L"other" || categoryId == uncategorizedFilterId_);
}

std::wstring CategoryEngine::UncategorizedFilterId() const {
    return uncategorizedFilterId_;
}

} // namespace ffui
