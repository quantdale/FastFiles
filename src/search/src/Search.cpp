#include "ffsearch/Search.h"
#include "ffsearch/Path.h"

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>
#include <windows.h>

namespace ffsearch {
namespace {

constexpr int kMaxFolderNoisePenalty = 1;

bool OrdinalEqual(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size()) return false;
    for (size_t i = 0; i < left.size(); ++i) {
        unsigned a = static_cast<unsigned>(left[i]);
        unsigned b = static_cast<unsigned>(right[i]);
        if (a > 0x7Fu || b > 0x7Fu) {
            return CompareStringOrdinal(left.data() + i, static_cast<int>(left.size() - i),
                                        right.data() + i, static_cast<int>(right.size() - i),
                                        TRUE) == CSTR_EQUAL;
        }
        if (a >= 'A' && a <= 'Z') a += 32u;
        if (b >= 'A' && b <= 'Z') b += 32u;
        if (a != b) return false;
    }
    return true;
}

bool OrdinalStartsWith(std::wstring_view value, std::wstring_view prefix) {
    if (value.size() < prefix.size()) return false;
    return OrdinalEqual(value.substr(0, prefix.size()), prefix);
}

bool IsDriveRootWithSlash(std::wstring_view path) noexcept {
    if (path.size() == 3 && iswalpha(path[0]) && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) {
        return true;
    }
    if (path.size() == 7 &&
        (path.starts_with(L"\\\\?\\") || path.starts_with(L"//?/")) &&
        iswalpha(path[4]) && path[5] == L':' && (path[6] == L'\\' || path[6] == L'/')) {
        return true;
    }
    return false;
}

std::wstring_view TrimScopeTrailingSlash(std::wstring_view path) noexcept {
    while (path.size() > 1 && (path.back() == L'\\' || path.back() == L'/') && !IsDriveRootWithSlash(path)) {
        path.remove_suffix(1);
    }
    return path;
}

bool IsInOrUnderScope(std::wstring_view folder, std::wstring_view scopePath) {
    if (scopePath.empty() || folder.empty()) return false;
    const std::wstring_view normFolder = TrimScopeTrailingSlash(folder);
    const std::wstring_view normScope = TrimScopeTrailingSlash(scopePath);
    if (normScope.empty()) return false;
    if (OrdinalEqual(normFolder, normScope)) return true;
    if (!OrdinalStartsWith(normFolder, normScope)) return false;
    return normScope.back() == L'\\' || normScope.back() == L'/' ||
           (normFolder.size() > normScope.size() &&
            (normFolder[normScope.size()] == L'\\' || normFolder[normScope.size()] == L'/'));
}

bool MatchesPathSegmentAt(std::wstring_view folder, size_t start,
                          std::wstring_view lowerSegment) noexcept {
    const size_t after = start + lowerSegment.size();
    if (after > folder.size()) return false;
    if (after < folder.size() && folder[after] != L'\\' && folder[after] != L'/') return false;
    for (size_t i = 0; i < lowerSegment.size(); ++i) {
        wchar_t a = folder[start + i];
        if (a == L'/') a = L'\\';
        else if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a + (L'a' - L'A'));
        if (a != lowerSegment[i]) return false;
    }
    return true;
}

int FolderNoisePenalty(std::wstring_view folder) noexcept {
    const size_t n = folder.size();
    if (n < 5) return 0; // shortest noisy segment is "\.git" (5 chars)
    const wchar_t* const data = folder.data();
    for (size_t pos = 0; pos + 4 < n; ++pos) {
        if (data[pos] != L'\\' && data[pos] != L'/') continue;
        const size_t start = pos + 1;
        wchar_t first = data[start];
        if (first >= L'A' && first <= L'Z') first = static_cast<wchar_t>(first + (L'a' - L'A'));
        switch (first) {
            case L'w':
                if (MatchesPathSegmentAt(folder, start, L"winsxs")) return kMaxFolderNoisePenalty;
                break;
            case L'n':
                if (MatchesPathSegmentAt(folder, start, L"node_modules")) return kMaxFolderNoisePenalty;
                break;
            case L'.':
                if (MatchesPathSegmentAt(folder, start, L".git")) return kMaxFolderNoisePenalty;
                break;
            case L'a':
                if (MatchesPathSegmentAt(folder, start, L"appdata\\local\\temp")) return kMaxFolderNoisePenalty;
                break;
            case L'$':
                if (MatchesPathSegmentAt(folder, start, L"$recycle.bin")) return kMaxFolderNoisePenalty;
                break;
            default:
                break;
        }
    }
    return 0;
}

constexpr bool IsWordSeparatorWide(wchar_t ch) noexcept {
    return ch == L' ' || ch == L'-' || ch == L'_' || ch == L'.' || ch == L'\\' || ch == L'/';
}

bool IsWordBoundaryWide(wchar_t prev, wchar_t curr) noexcept {
    if (IsWordSeparatorWide(prev)) return true;
    const bool prevLower = (prev >= L'a' && prev <= L'z') ||
                           (prev > 0x7f && iswlower(static_cast<wint_t>(prev)) != 0);
    const bool currUpper = (curr >= L'A' && curr <= L'Z') ||
                           (curr > 0x7f && iswupper(static_cast<wint_t>(curr)) != 0);
    return prevLower && currUpper;
}

bool InScope(const Candidate& candidate, SearchScope scope, const std::wstring& root, bool persistentOnly) {
    if (persistentOnly && !candidate.persistentIndexed) return false;
    if (scope == SearchScope::AllIndexedLocations) return true;
    const std::wstring_view normFolder = TrimScopeTrailingSlash(candidate.folder);
    const std::wstring_view normRoot = TrimScopeTrailingSlash(root);
    if (scope == SearchScope::CurrentFolder) return OrdinalEqual(normFolder, normRoot);
    if (scope == SearchScope::CurrentDrive) {
        return SameVolume(root, candidate.folder);
    }
    if (OrdinalEqual(normFolder, normRoot)) return true;
    if (!OrdinalStartsWith(normFolder, normRoot)) return false;
    return normRoot.empty() || normRoot.back() == L'\\' || normRoot.back() == L'/' ||
           (normFolder.size() > normRoot.size() &&
            (normFolder[normRoot.size()] == L'\\' || normFolder[normRoot.size()] == L'/'));
}

int CompareOrdinal(std::wstring_view left, std::wstring_view right) {
    const size_t minLen = (std::min)(left.size(), right.size());
    for (size_t i = 0; i < minLen; ++i) {
        unsigned a = static_cast<unsigned>(left[i]);
        unsigned b = static_cast<unsigned>(right[i]);
        if (a > 0x7Fu || b > 0x7Fu) {
            return CompareStringOrdinal(left.data() + i, static_cast<int>(left.size() - i),
                                        right.data() + i, static_cast<int>(right.size() - i),
                                        TRUE) - CSTR_EQUAL;
        }
        // Windows CompareStringOrdinal(..., TRUE) folds ASCII to UPPERCASE.
        if (a >= 'a' && a <= 'z') a -= 32u;
        if (b >= 'a' && b <= 'z') b -= 32u;
        if (a != b) return a < b ? -1 : 1;
    }
    return left.size() < right.size() ? -1 : left.size() > right.size() ? 1 : 0;
}

constexpr char16_t FoldAsciiUnit(char16_t ch) noexcept {
    return (ch >= u'A' && ch <= u'Z') ? static_cast<char16_t>(ch + (u'a' - u'A')) : ch;
}

template <typename CharT>
bool FoldedUnitsEqual(std::basic_string_view<CharT> value, std::u16string_view folded) noexcept {
    static_assert(sizeof(CharT) == 2);
    if (value.size() != folded.size()) return false;
    for (size_t i = 0; i < folded.size(); ++i) {
        if (FoldAsciiUnit(static_cast<char16_t>(value[i])) != folded[i]) return false;
    }
    return true;
}

template <typename CharT>
bool FoldedUnitsStartsWith(std::basic_string_view<CharT> value, std::u16string_view folded) noexcept {
    static_assert(sizeof(CharT) == 2);
    if (value.size() < folded.size()) return false;
    for (size_t i = 0; i < folded.size(); ++i) {
        if (FoldAsciiUnit(static_cast<char16_t>(value[i])) != folded[i]) return false;
    }
    return true;
}

template <typename CharT>
MatchTier ClassifyNamePrepared(std::basic_string_view<CharT> name, std::wstring_view rawTerm,
                               bool termAscii, std::u16string_view foldedTerm) noexcept {
    static_assert(sizeof(CharT) == 2);
    if (rawTerm.empty()) return MatchTier::Substring;
    std::basic_string_view<CharT> stem = name;
    const size_t dot = stem.find_last_of(static_cast<CharT>('.'));
    if (dot != std::basic_string_view<CharT>::npos) stem = stem.substr(0, dot);

    if (termAscii) {
        if (FoldedUnitsEqual(stem, foldedTerm) || FoldedUnitsEqual(name, foldedTerm)) {
            return MatchTier::Exact;
        }
        if (FoldedUnitsStartsWith(name, foldedTerm)) {
            return MatchTier::Prefix;
        }
        if (foldedTerm.size() <= name.size()) {
            bool foundAny = false;
            const char16_t first = foldedTerm[0];
            const size_t m = foldedTerm.size();
            for (size_t pos = 1; pos + m <= name.size(); ++pos) {
                if (FoldAsciiUnit(static_cast<char16_t>(name[pos])) != first) continue;
                bool eq = true;
                for (size_t i = 1; i < m; ++i) {
                    if (FoldAsciiUnit(static_cast<char16_t>(name[pos + i])) != foldedTerm[i]) {
                        eq = false;
                        break;
                    }
                }
                if (eq) {
                    if (IsWordBoundaryWide(static_cast<wchar_t>(name[pos - 1]),
                                           static_cast<wchar_t>(name[pos]))) {
                        return MatchTier::WordBoundary;
                    }
                    foundAny = true;
                }
            }
            if (foundAny) return MatchTier::Substring;
        }
        return MatchTier::PathOnly;
    }

    const auto equalsNonAscii = [&](std::basic_string_view<CharT> value) {
        return value.size() == rawTerm.size() &&
            CompareStringOrdinal(reinterpret_cast<const wchar_t*>(value.data()), static_cast<int>(value.size()),
                                 rawTerm.data(), static_cast<int>(rawTerm.size()), TRUE) == CSTR_EQUAL;
    };
    const auto startsWithNonAscii = [&](std::basic_string_view<CharT> value) {
        return value.size() >= rawTerm.size() &&
            CompareStringOrdinal(reinterpret_cast<const wchar_t*>(value.data()), static_cast<int>(rawTerm.size()),
                                 rawTerm.data(), static_cast<int>(rawTerm.size()), TRUE) == CSTR_EQUAL;
    };
    if (equalsNonAscii(stem) || equalsNonAscii(name)) return MatchTier::Exact;
    if (startsWithNonAscii(name)) return MatchTier::Prefix;
    if (rawTerm.size() <= name.size()) {
        bool foundAny = false;
        for (size_t pos = 1; pos + rawTerm.size() <= name.size(); ++pos) {
            if (CompareStringOrdinal(reinterpret_cast<const wchar_t*>(name.data() + pos),
                                     static_cast<int>(rawTerm.size()),
                                     rawTerm.data(), static_cast<int>(rawTerm.size()), TRUE) == CSTR_EQUAL) {
                if (IsWordBoundaryWide(static_cast<wchar_t>(name[pos - 1]),
                                       static_cast<wchar_t>(name[pos]))) {
                    return MatchTier::WordBoundary;
                }
                foundAny = true;
            }
        }
        if (foundAny) return MatchTier::Substring;
    }
    return MatchTier::PathOnly;
}

bool PrepareClassifyTerm(std::wstring_view term, std::u16string& outFolded) {
    outFolded.clear();
    if (term.empty()) return true;
    for (wchar_t ch : term) {
        if (ch > 0x7F) return false;
    }
    outFolded.resize(term.size());
    for (size_t i = 0; i < term.size(); ++i) {
        outFolded[i] = FoldAsciiUnit(static_cast<char16_t>(term[i]));
    }
    return true;
}

struct RankedResultItem {
    SearchResult result;
    int8_t folderNoisePenalty = 0;
    int8_t scopeRank = 0;
};

template <typename RankedT>
bool RankedResultLess(const RankedT& left, const RankedT& right,
                      const SortField field, const bool descending) {
    int primary = 0;
    switch (field) {
        case SortField::Relevance:
            primary = static_cast<int>(left.result.tier) - static_cast<int>(right.result.tier);
            if (primary == 0) {
                primary = static_cast<int>(left.folderNoisePenalty) - static_cast<int>(right.folderNoisePenalty);
            }
            if (primary == 0) {
                primary = left.result.candidate.name.size() < right.result.candidate.name.size() ? -1
                        : left.result.candidate.name.size() > right.result.candidate.name.size() ? 1 : 0;
            }
            if (primary == 0) {
                primary = static_cast<int>(left.scopeRank) - static_cast<int>(right.scopeRank);
            }
            if (primary == 0) {
                primary = left.result.candidate.folder.size() < right.result.candidate.folder.size() ? -1
                        : left.result.candidate.folder.size() > right.result.candidate.folder.size() ? 1 : 0;
            }
            break;
        case SortField::Filename:
            primary = CompareOrdinal(left.result.candidate.name, right.result.candidate.name);
            break;
        case SortField::Path:
            primary = CompareOrdinal(left.result.candidate.folder, right.result.candidate.folder);
            break;
        case SortField::Size:
            primary = left.result.candidate.sizeBytes < right.result.candidate.sizeBytes ? -1
                    : left.result.candidate.sizeBytes > right.result.candidate.sizeBytes ? 1 : 0;
            break;
        case SortField::Modified:
            primary = left.result.candidate.modifiedTime < right.result.candidate.modifiedTime ? -1
                    : left.result.candidate.modifiedTime > right.result.candidate.modifiedTime ? 1 : 0;
            break;
        case SortField::Created:
            primary = left.result.candidate.createdTime < right.result.candidate.createdTime ? -1
                    : left.result.candidate.createdTime > right.result.candidate.createdTime ? 1 : 0;
            break;
        case SortField::AllocatedSize: {
            const bool leftKnown = left.result.candidate.allocatedSizeKnown;
            const bool rightKnown = right.result.candidate.allocatedSizeKnown;
            if (leftKnown != rightKnown) return leftKnown;
            if (leftKnown) {
                primary = left.result.candidate.allocatedSizeBytes < right.result.candidate.allocatedSizeBytes ? -1
                         : left.result.candidate.allocatedSizeBytes > right.result.candidate.allocatedSizeBytes ? 1 : 0;
            }
            break;
        }
    }
    if (primary != 0) return descending ? primary > 0 : primary < 0;
    if (const int byName = CompareOrdinal(left.result.candidate.name, right.result.candidate.name); byName != 0) {
        return byName < 0;
    }
    if (const int byFolder = CompareOrdinal(left.result.candidate.folder, right.result.candidate.folder); byFolder != 0) {
        return byFolder < 0;
    }
    if (left.result.candidate.volumeId != right.result.candidate.volumeId) {
        return left.result.candidate.volumeId < right.result.candidate.volumeId;
    }
    return left.result.candidate.id < right.result.candidate.id;
}

template <typename RankedT>
RankedT MakeRankedResult(Candidate candidate, MatchTier tier, SortField field, std::wstring_view scopePath) {
    int8_t noise = 0;
    int8_t scopeRank = 0;
    if (field == SortField::Relevance) {
        noise = static_cast<int8_t>(FolderNoisePenalty(candidate.folder));
        if (!scopePath.empty()) {
            scopeRank = IsInOrUnderScope(candidate.folder, scopePath) ? int8_t{0} : int8_t{1};
        }
    }
    return RankedT{{std::move(candidate), tier}, noise, scopeRank};
}

struct EntryKey {
    int64_t volume;
    uint64_t id;
    bool operator==(const EntryKey&) const = default;
};
struct EntryKeyHash {
    size_t operator()(const EntryKey& key) const noexcept {
        return std::hash<int64_t>{}(key.volume) ^ (std::hash<uint64_t>{}(key.id) << 1);
    }
};
}

MatchTier ClassifyMatch(const Candidate& candidate, std::wstring_view term) {
    if (term.empty()) return MatchTier::Substring;
    char16_t stackFolded[64];
    bool ascii = true;
    for (wchar_t ch : term) {
        if (ch > 0x7F) {
            ascii = false;
            break;
        }
    }
    if (ascii && term.size() <= 64) {
        for (size_t i = 0; i < term.size(); ++i) {
            stackFolded[i] = FoldAsciiUnit(static_cast<char16_t>(term[i]));
        }
        return ClassifyNamePrepared(std::wstring_view(candidate.name), term, true,
                                    std::u16string_view(stackFolded, term.size()));
    }
    std::u16string heapFolded;
    if (ascii) {
        heapFolded.resize(term.size());
        for (size_t i = 0; i < term.size(); ++i) {
            heapFolded[i] = FoldAsciiUnit(static_cast<char16_t>(term[i]));
        }
    }
    return ClassifyNamePrepared(std::wstring_view(candidate.name), term, ascii, heapFolded);
}

// memory-bounded-indexed-scale: shared strict-weak total order over results
// (the former SortResults comparator). Truncation and final ordering both use
// this so capped result sets are the TOP-N by the requested sort -- never an
// enumeration-order-dependent prefix.
bool ResultLess(const SearchResult& left, const SearchResult& right,
                const SortField field, const bool descending,
                const std::wstring_view scopePath = {}) {
    int primary = 0;
    switch (field) {
        case SortField::Relevance:
            primary = static_cast<int>(left.tier) - static_cast<int>(right.tier);
            if (primary == 0) {
                primary = FolderNoisePenalty(left.candidate.folder) - FolderNoisePenalty(right.candidate.folder);
            }
            if (primary == 0) {
                primary = left.candidate.name.size() < right.candidate.name.size() ? -1
                        : left.candidate.name.size() > right.candidate.name.size() ? 1 : 0;
            }
            if (primary == 0 && !scopePath.empty()) {
                const int leftScopeRank = IsInOrUnderScope(left.candidate.folder, scopePath) ? 0 : 1;
                const int rightScopeRank = IsInOrUnderScope(right.candidate.folder, scopePath) ? 0 : 1;
                primary = leftScopeRank - rightScopeRank;
            }
            if (primary == 0) {
                primary = left.candidate.folder.size() < right.candidate.folder.size() ? -1
                        : left.candidate.folder.size() > right.candidate.folder.size() ? 1 : 0;
            }
            break;
        case SortField::Filename: primary = CompareOrdinal(left.candidate.name, right.candidate.name); break;
        case SortField::Path: primary = CompareOrdinal(left.candidate.folder, right.candidate.folder); break;
        case SortField::Size: primary = left.candidate.sizeBytes < right.candidate.sizeBytes ? -1 : left.candidate.sizeBytes > right.candidate.sizeBytes ? 1 : 0; break;
        case SortField::Modified: primary = left.candidate.modifiedTime < right.candidate.modifiedTime ? -1 : left.candidate.modifiedTime > right.candidate.modifiedTime ? 1 : 0; break;
        case SortField::Created: primary = left.candidate.createdTime < right.candidate.createdTime ? -1 : left.candidate.createdTime > right.candidate.createdTime ? 1 : 0; break;
        case SortField::AllocatedSize: {
            // indexed-search-allocated-size D6: known values sort numerically;
            // an UNKNOWN allocated size always sorts AFTER every known value in
            // BOTH directions (never behaves like zero or UINT64_MAX). When the
            // two rows differ only in knownness, the direction is decided here
            // and must not be flipped by `descending`.
            const bool leftKnown = left.candidate.allocatedSizeKnown;
            const bool rightKnown = right.candidate.allocatedSizeKnown;
            if (leftKnown != rightKnown) return leftKnown;
            if (leftKnown) {
                primary = left.candidate.allocatedSizeBytes < right.candidate.allocatedSizeBytes ? -1
                         : left.candidate.allocatedSizeBytes > right.candidate.allocatedSizeBytes ? 1 : 0;
            }
            // Both unknown: no primary ordering from allocated size; the
            // alphabetical tie-break below applies (deterministic unknowns).
            break;
        }
    }
    if (primary != 0) return descending ? primary > 0 : primary < 0;
    // memory-bounded-indexed-scale: the tie-break chain must be a TOTAL
    // order (name -> folder -> volume -> identity) so result ordering is
    // identical regardless of whether a row was enumerated hot from the
    // projection or streamed cold from the durable store. Duplicate
    // basenames across folders previously fell through to stable-sort
    // input order, which is enumeration-order dependent.
    if (const int byName = CompareOrdinal(left.candidate.name, right.candidate.name); byName != 0) {
        return byName < 0;
    }
    if (const int byFolder = CompareOrdinal(left.candidate.folder, right.candidate.folder); byFolder != 0) {
        return byFolder < 0;
    }
    if (left.candidate.volumeId != right.candidate.volumeId) {
        return left.candidate.volumeId < right.candidate.volumeId;
    }
    return left.candidate.id < right.candidate.id;
}

namespace {

void SortResultsImpl(std::vector<SearchResult>& results, SortField field, bool descending,
                     std::wstring_view scopePath) {
    if (results.size() <= 1) return;
    if (field == SortField::Relevance) {
        std::vector<RankedResultItem> ranked;
        ranked.reserve(results.size());
        for (auto& r : results) {
            const int8_t noise = static_cast<int8_t>(FolderNoisePenalty(r.candidate.folder));
            const int8_t scopeRank = (!scopePath.empty() && !IsInOrUnderScope(r.candidate.folder, scopePath))
                ? int8_t{1} : int8_t{0};
            ranked.push_back({std::move(r), noise, scopeRank});
        }
        std::sort(ranked.begin(), ranked.end(),
                  [descending](const RankedResultItem& left, const RankedResultItem& right) {
                      return RankedResultLess(left, right, SortField::Relevance, descending);
                  });
        results.clear();
        for (auto& item : ranked) {
            results.push_back(std::move(item.result));
        }
        return;
    }
    std::sort(results.begin(), results.end(),
              [field, descending, scopePath](const SearchResult& left, const SearchResult& right) {
                  return ResultLess(left, right, field, descending, scopePath);
              });
}

} // namespace

void SortResults(std::vector<SearchResult>& results, SortField field, bool descending) {
    SortResultsImpl(results, field, descending, {});
}

SearchAccumulator::SearchAccumulator(const SearchRequest& request,
                                     const std::function<bool()>& cancelled,
                                     SearchDiagnostics* diagnostics)
    : request_(request), cancelled_(cancelled), diagnostics_(diagnostics),
      folderNeededForEvaluation_(request.scope != SearchScope::AllIndexedLocations ||
                                 request.query.requiresFolder) {
    primaryTermAscii_ = PrepareClassifyTerm(request_.query.primaryTerm, primaryTermFolded_);
    if (request_.maxResults != 0) {
        rankedResults_.reserve(request_.maxResults + 1);
    }
}

bool SearchAccumulator::Add(Candidate candidate, const CandidateMaterializer& materialize) {
    return AddImpl(std::move(candidate), materialize, false);
}

bool SearchAccumulator::AddViewMatched(Candidate candidate, const CandidateMaterializer& materialize) {
    return AddImpl(std::move(candidate), materialize, true);
}

bool SearchAccumulator::CanPrePruneBeforeMatch() const noexcept {
    return !response_.cancelled && response_.truncated && diagnostics_ == nullptr &&
           request_.maxResults != 0 && rankedResults_.size() >= request_.maxResults &&
           !request_.candidateFilter && !request_.candidateFilterRequiresFolder &&
           !folderNeededForEvaluation_ && request_.sortField != SortField::Path;
}

bool SearchAccumulator::WouldAdmitView(const CandidateView& candidate) const noexcept {
    if (response_.cancelled) return false;
    if (request_.maxResults == 0) return true;
    if (rankedResults_.size() < request_.maxResults) return true;
    if (request_.candidateFilter || request_.candidateFilterRequiresFolder
        || folderNeededForEvaluation_) {
        return true;
    }
    const RankedResult& worstRanked = rankedResults_.front();
    const SearchResult& worst = worstRanked.result;
    const bool descending = request_.descending;
    switch (request_.sortField) {
        case SortField::Relevance: {
            const int worstNoise = worstRanked.folderNoisePenalty;
            if (request_.query.primaryTerm.empty()) {
                // Empty primary term always classifies as MatchTier::Substring.
                if (!descending) {
                    return worstNoise > 0 || candidate.name.size() <= worst.candidate.name.size();
                }
                return worstNoise < kMaxFolderNoisePenalty || candidate.name.size() >= worst.candidate.name.size();
            }
            if (!descending && primaryTermAscii_ && !primaryTermFolded_.empty()) {
                const size_t termLen = primaryTermFolded_.size();
                if (worst.tier == MatchTier::Exact) {
                    if (worstNoise == 0 && candidate.name.size() > worst.candidate.name.size()) {
                        return false;
                    }
                    if (candidate.name.size() < termLen ||
                        FoldAsciiUnit(candidate.name[0]) != primaryTermFolded_[0]) {
                        return false;
                    }
                } else if (worst.tier == MatchTier::Prefix) {
                    if (candidate.name.size() < termLen ||
                        FoldAsciiUnit(candidate.name[0]) != primaryTermFolded_[0]) {
                        return false;
                    }
                    if (worstNoise == 0 && candidate.name.size() > worst.candidate.name.size() &&
                        candidate.name[termLen] != u'.') {
                        return false;
                    }
                }
            }
            const MatchTier viewTier = ClassifyNamePrepared(
                candidate.name, request_.query.primaryTerm, primaryTermAscii_, primaryTermFolded_);
            const int tierDiff = static_cast<int>(viewTier) - static_cast<int>(worst.tier);
            if (tierDiff != 0) {
                return descending ? tierDiff >= 0 : tierDiff <= 0;
            }
            if (!descending) {
                if (worstNoise > 0) return true;
                return candidate.name.size() <= worst.candidate.name.size();
            }
            if (worstNoise < kMaxFolderNoisePenalty) return true;
            return candidate.name.size() >= worst.candidate.name.size();
        }
        case SortField::Filename: {
            const int primary = CompareOrdinal16(candidate.name, worst.candidate.name);
            return descending ? primary >= 0 : primary <= 0;
        }
        case SortField::Size: {
            const int primary = candidate.sizeBytes < worst.candidate.sizeBytes ? -1
                : candidate.sizeBytes > worst.candidate.sizeBytes ? 1 : 0;
            return descending ? primary >= 0 : primary <= 0;
        }
        case SortField::Modified: {
            const int primary = candidate.modifiedTime < worst.candidate.modifiedTime ? -1
                : candidate.modifiedTime > worst.candidate.modifiedTime ? 1 : 0;
            return descending ? primary >= 0 : primary <= 0;
        }
        case SortField::Created: {
            const int primary = candidate.createdTime < worst.candidate.createdTime ? -1
                : candidate.createdTime > worst.candidate.createdTime ? 1 : 0;
            return descending ? primary >= 0 : primary <= 0;
        }
        case SortField::AllocatedSize: {
            const bool viewKnown = candidate.allocatedSizeKnown;
            const bool worstKnown = worst.candidate.allocatedSizeKnown;
            if (viewKnown != worstKnown) return viewKnown;
            if (!viewKnown) return true;
            const int primary = candidate.allocatedSizeBytes < worst.candidate.allocatedSizeBytes ? -1
                : candidate.allocatedSizeBytes > worst.candidate.allocatedSizeBytes ? 1 : 0;
            return descending ? primary >= 0 : primary <= 0;
        }
        case SortField::Path:
            return true;
    }
    return true;
}

bool SearchAccumulator::AdmitView(const CandidateView& candidate) {
    if (response_.cancelled) return false;
    if (WouldAdmitView(candidate)) return true;
    response_.truncated = true;
    return false;
}

bool SearchAccumulator::AddImpl(Candidate candidate, const CandidateMaterializer& materialize,
                                const bool queryPredicatesAlreadyEvaluated) {
    if (response_.cancelled) return false;
    const size_t chunkSize = (std::max)(size_t{1}, request_.chunkSize);
    if (response_.candidatesVisited % chunkSize == 0 && cancelled_ && cancelled_()) {
        response_.cancelled = true;
        rankedResults_.clear();
        response_.results.clear();
        return false;
    }
    ++response_.candidatesVisited;
    if (!queryPredicatesAlreadyEvaluated && !request_.query.MatchesWithoutFolder(candidate)) return true;
    bool materialized = false;
    if ((folderNeededForEvaluation_ || request_.candidateFilterRequiresFolder) && materialize) {
        if (!materialize(candidate)) return true;
        materialized = true;
    }
    if (request_.candidateFilter && !request_.candidateFilter(candidate)) return true;
    if (!InScope(candidate, request_.scope, request_.scopePath, request_.persistentOnly)) return true;
    if (!queryPredicatesAlreadyEvaluated && !request_.query.Matches(candidate)) return true;
    if (!materialized && !folderNeededForEvaluation_ && materialize && !materialize(candidate)) return true;

    const MatchTier tier = ClassifyNamePrepared(
        std::wstring_view(candidate.name), request_.query.primaryTerm, primaryTermAscii_, primaryTermFolded_);
    rankedResults_.push_back(MakeRankedResult<RankedResult>(
        std::move(candidate), tier, request_.sortField, request_.scopePath));
    if (diagnostics_ != nullptr) {
        ++diagnostics_->matchedRows;
    }
    if (request_.maxResults != 0) {
        const auto comparator = [field = request_.sortField, descending = request_.descending]
                                (const RankedResult& left, const RankedResult& right) {
            return RankedResultLess(left, right, field, descending);
        };
        std::push_heap(rankedResults_.begin(), rankedResults_.end(), comparator);
        if (rankedResults_.size() > request_.maxResults) {
            std::pop_heap(rankedResults_.begin(), rankedResults_.end(), comparator);
            rankedResults_.pop_back();
            response_.truncated = true;
        }
    }
    return true;
}

SearchResponse SearchAccumulator::Finish() {
    if (response_.cancelled) {
        rankedResults_.clear();
        response_.results.clear();
        return std::move(response_);
    }
    std::sort(rankedResults_.begin(), rankedResults_.end(),
              [field = request_.sortField, descending = request_.descending]
              (const RankedResult& left, const RankedResult& right) {
                  return RankedResultLess(left, right, field, descending);
              });
    response_.results.clear();
    response_.results.reserve(rankedResults_.size());
    for (auto& item : rankedResults_) {
        response_.results.push_back(std::move(item.result));
    }
    rankedResults_.clear();
    return std::move(response_);
}

SearchResponse ExecuteSearchCore(std::vector<Candidate>* mutableCandidates,
                                 const std::vector<Candidate>& candidates, const SearchRequest& request,
                                 const CandidateMaterializer& materialize,
                                 const std::function<bool()>& cancelled) {
    SearchResponse response;
    const size_t chunkSize = (std::max)(size_t{1}, request.chunkSize);
    const bool folderNeededForEvaluation = request.scope != SearchScope::AllIndexedLocations ||
                                           request.query.requiresFolder;
    std::u16string primaryFolded;
    const bool primaryAscii = PrepareClassifyTerm(request.query.primaryTerm, primaryFolded);
    std::vector<RankedResultItem> ranked;
    if (request.maxResults != 0) ranked.reserve(request.maxResults + 1);
    const auto comparator = [field = request.sortField, descending = request.descending]
                            (const RankedResultItem& a, const RankedResultItem& b) {
        return RankedResultLess(a, b, field, descending);
    };

    for (size_t index = 0; index < candidates.size(); ++index) {
        if (index % chunkSize == 0 && cancelled && cancelled()) {
            response.cancelled = true;
            response.results.clear();
            return response;
        }
        ++response.candidatesVisited;
        Candidate* mutableCandidate = mutableCandidates == nullptr ? nullptr : &(*mutableCandidates)[index];
        const Candidate& candidate = mutableCandidate == nullptr ? candidates[index] : *mutableCandidate;
        if (!request.query.MatchesWithoutFolder(candidate)) continue;
        bool materialized = false;
        if ((folderNeededForEvaluation || request.candidateFilterRequiresFolder) && materialize &&
            (mutableCandidate == nullptr || !materialize(*mutableCandidate))) continue;
        materialized = folderNeededForEvaluation || request.candidateFilterRequiresFolder;
        if (request.candidateFilter && !request.candidateFilter(candidate)) continue;
        if (!InScope(candidate, request.scope, request.scopePath, request.persistentOnly)) continue;
        if (!request.query.Matches(candidate)) continue;
        if (!materialized && !folderNeededForEvaluation && materialize &&
            (mutableCandidate == nullptr || !materialize(*mutableCandidate))) continue;
        const MatchTier tier = ClassifyNamePrepared(
            std::wstring_view(candidate.name), request.query.primaryTerm, primaryAscii, primaryFolded);
        ranked.push_back(MakeRankedResult<RankedResultItem>(
            candidate, tier, request.sortField, request.scopePath));
        if (request.maxResults != 0) {
            std::push_heap(ranked.begin(), ranked.end(), comparator);
            if (ranked.size() > request.maxResults) {
                std::pop_heap(ranked.begin(), ranked.end(), comparator);
                ranked.pop_back();
                response.truncated = true;
            }
        }
    }
    std::sort(ranked.begin(), ranked.end(), comparator);
    response.results.reserve(ranked.size());
    for (auto& item : ranked) {
        response.results.push_back(std::move(item.result));
    }
    return response;
}

SearchResponse ExecuteSearch(const std::vector<Candidate>& candidates, const SearchRequest& request,
                             const std::function<bool()>& cancelled) {
    return ExecuteSearchCore(nullptr, candidates, request, {}, cancelled);
}

SearchResponse ExecuteSearchLazy(std::vector<Candidate>& candidates, const SearchRequest& request,
                                  const CandidateMaterializer& materialize,
                                  const std::function<bool()>& cancelled) {
    return ExecuteSearchCore(&candidates, candidates, request, materialize, cancelled);
}

SearchResponse ExecuteSearchViews(const CandidateViewEnumerator& enumerate,
                                  const SearchRequest& request,
                                  const CandidateViewMaterializer& materialize,
                                  const std::function<bool()>& cancelled,
                                  SearchDiagnostics* diagnostics) {
    SearchResponse response;
    if (!request.query.viewCompatible) return response;

    const size_t chunkSize = (std::max)(size_t{1}, request.chunkSize);
    const bool folderNeededForEvaluation = request.scope != SearchScope::AllIndexedLocations ||
                                           request.query.requiresFolder;
    std::u16string primaryFolded;
    const bool primaryAscii = PrepareClassifyTerm(request.query.primaryTerm, primaryFolded);
    std::vector<RankedResultItem> ranked;
    if (request.maxResults != 0) ranked.reserve(request.maxResults + 1);
    const auto comparator = [field = request.sortField, descending = request.descending]
                            (const RankedResultItem& a, const RankedResultItem& b) {
        return RankedResultLess(a, b, field, descending);
    };

    bool stopped = false;
    auto visitLambda = [&](const CandidateView& candidate) {
        if (stopped) return false;
        if (response.candidatesVisited % chunkSize == 0 && cancelled && cancelled()) {
            response.cancelled = true;
            ranked.clear();
            response.results.clear();
            stopped = true;
            return false;
        }
        ++response.candidatesVisited;
        if (diagnostics != nullptr && diagnostics->projectionOnly) return true;
        if (request.persistentOnly && !candidate.persistentIndexed) return true;

        std::optional<Candidate> ownedCandidate;
        if (diagnostics != nullptr) ++diagnostics->pathNeededDecisions;
        if (folderNeededForEvaluation) {
            if (!request.query.MatchesViewWithoutFolder(candidate,
                                                        diagnostics != nullptr ? &diagnostics->match : nullptr)) {
                return true;
            }
            if (diagnostics != nullptr) ++diagnostics->pathLookups;
            ownedCandidate = materialize(candidate);
            if (!ownedCandidate || (request.candidateFilter && !request.candidateFilter(*ownedCandidate)) ||
                !InScope(*ownedCandidate, request.scope, request.scopePath, request.persistentOnly) ||
                !request.query.Matches(*ownedCandidate)) {
                return true;
            }
        } else {
            if (!request.query.MatchesView(candidate,
                                           diagnostics != nullptr ? &diagnostics->match : nullptr)) return true;
            if (diagnostics != nullptr) ++diagnostics->pathLookups;
            ownedCandidate = materialize(candidate);
            if (!ownedCandidate || (request.candidateFilter && !request.candidateFilter(*ownedCandidate)) ||
                (request.persistentOnly && !ownedCandidate->persistentIndexed)) {
                return true;
            }
        }

        const auto matchedRowStart = diagnostics != nullptr ? std::chrono::steady_clock::now()
                                                             : std::chrono::steady_clock::time_point{};
        Candidate owned = std::move(*ownedCandidate);
        const MatchTier tier = ClassifyNamePrepared(
            std::wstring_view(owned.name), request.query.primaryTerm, primaryAscii, primaryFolded);
        ranked.push_back(MakeRankedResult<RankedResultItem>(
            std::move(owned), tier, request.sortField, request.scopePath));
        if (diagnostics != nullptr) {
            ++diagnostics->matchedRows;
            diagnostics->matchedRowHandlingMs +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - matchedRowStart).count();
        }
        if (request.maxResults != 0) {
            std::push_heap(ranked.begin(), ranked.end(), comparator);
            if (ranked.size() > request.maxResults) {
                std::pop_heap(ranked.begin(), ranked.end(), comparator);
                ranked.pop_back();
                response.truncated = true;
            }
        }
        return true;
    };
    const CandidateViewVisitor visit(visitLambda);
    enumerate(visit);
    if (response.cancelled) return response;
    std::sort(ranked.begin(), ranked.end(), comparator);
    response.results.reserve(ranked.size());
    for (auto& item : ranked) {
        response.results.push_back(std::move(item.result));
    }
    return response;
}

PathReconstruction ReconstructPath(const std::vector<Candidate>& entries, size_t entryIndex) {
    PathReconstruction result;
    if (entryIndex >= entries.size()) return result;
    std::unordered_map<EntryKey, const Candidate*, EntryKeyHash> byId;
    for (const auto& entry : entries) byId.emplace(EntryKey{entry.volumeId, entry.id}, &entry);
    const Candidate* current = &entries[entryIndex];
    std::unordered_set<EntryKey, EntryKeyHash> seen;
    while (current != nullptr) {
        if (!seen.insert(EntryKey{current->volumeId, current->id}).second) {
            result.unresolvedParentId = current->id;
            break;
        }
        result.segments.push_back(current->name);
        if (current->parentId == 0 || current->parentId == current->id) {
            result.complete = true;
            break;
        }
        const auto parent = byId.find({current->volumeId, current->parentId});
        if (parent == byId.end()) {
            result.unresolvedParentId = current->parentId;
            break;
        }
        current = parent->second;
    }
    std::reverse(result.segments.begin(), result.segments.end());
    return result;
}

} // namespace ffsearch
