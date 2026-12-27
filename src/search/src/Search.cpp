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
    return left.size() == right.size() && CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
        right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool OrdinalStartsWith(std::wstring_view value, std::wstring_view prefix) {
    return value.size() >= prefix.size() && CompareStringOrdinal(value.data(), static_cast<int>(prefix.size()),
        prefix.data(), static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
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

bool ContainsPathSegmentSequence(std::wstring_view folder, std::wstring_view segment) noexcept {
    if (folder.size() < segment.size() + 1) return false;
    for (size_t pos = 0; pos + segment.size() + 1 <= folder.size(); ++pos) {
        if (folder[pos] != L'\\' && folder[pos] != L'/') continue;
        const size_t start = pos + 1;
        const size_t after = start + segment.size();
        if (after < folder.size() && folder[after] != L'\\' && folder[after] != L'/') continue;
        bool match = true;
        for (size_t i = 0; i < segment.size(); ++i) {
            wchar_t a = folder[start + i];
            wchar_t b = segment[i];
            if (a == L'/') a = L'\\';
            if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a + (L'a' - L'A'));
            if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b + (L'a' - L'A'));
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

int FolderNoisePenalty(std::wstring_view folder) noexcept {
    if (folder.empty()) return 0;
    if (ContainsPathSegmentSequence(folder, L"WinSxS") ||
        ContainsPathSegmentSequence(folder, L"node_modules") ||
        ContainsPathSegmentSequence(folder, L".git") ||
        ContainsPathSegmentSequence(folder, L"AppData\\Local\\Temp") ||
        ContainsPathSegmentSequence(folder, L"$Recycle.Bin")) {
        return kMaxFolderNoisePenalty;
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
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(), static_cast<int>(right.size()), TRUE) - CSTR_EQUAL;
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
    // Tier classification runs once per matched row; ASCII terms classify via
    // fold comparison instead of three ordinal Win32 scans per row.
    const auto needle = PrepareAsciiFoldNeedle(term);
    const auto equals = [&term, &needle](std::wstring_view value) {
        return needle.ascii ? AsciiFoldEquals(value, term) : OrdinalEqual(value, term);
    };
    const auto startsWith = [&term, &needle](std::wstring_view value) {
        return needle.ascii ? AsciiFoldStartsWith(value, term) : OrdinalStartsWith(value, term);
    };
    std::wstring_view stem = candidate.name;
    const size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring_view::npos) stem = stem.substr(0, dot);
    if (equals(stem) || equals(candidate.name)) return MatchTier::Exact;
    if (startsWith(candidate.name)) return MatchTier::Prefix;
    if (term.size() <= candidate.name.size()) {
        bool foundAny = false;
        if (needle.ascii) {
            const std::u16string_view folded(needle.folded);
            for (size_t pos = 1; pos + folded.size() <= candidate.name.size(); ++pos) {
                bool eq = true;
                for (size_t i = 0; i < folded.size(); ++i) {
                    wchar_t ch = candidate.name[pos + i];
                    if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
                    if (static_cast<char16_t>(ch) != folded[i]) {
                        eq = false;
                        break;
                    }
                }
                if (eq) {
                    if (IsWordBoundaryWide(candidate.name[pos - 1], candidate.name[pos])) {
                        return MatchTier::WordBoundary;
                    }
                    foundAny = true;
                }
            }
        } else {
            for (size_t pos = 1; pos + term.size() <= candidate.name.size(); ++pos) {
                if (CompareStringOrdinal(candidate.name.data() + pos, static_cast<int>(term.size()),
                                         term.data(), static_cast<int>(term.size()), TRUE) == CSTR_EQUAL) {
                    if (IsWordBoundaryWide(candidate.name[pos - 1], candidate.name[pos])) {
                        return MatchTier::WordBoundary;
                    }
                    foundAny = true;
                }
            }
        }
        if (foundAny) return MatchTier::Substring;
    }
    return MatchTier::PathOnly;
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
                                 request.query.requiresFolder) {}

bool SearchAccumulator::Add(Candidate candidate, const CandidateMaterializer& materialize) {
    return AddImpl(std::move(candidate), materialize, false);
}

bool SearchAccumulator::AddViewMatched(Candidate candidate, const CandidateMaterializer& materialize) {
    return AddImpl(std::move(candidate), materialize, true);
}

bool SearchAccumulator::AdmitView(const CandidateView& candidate) {
    // performance-closure-and-multisurface-acceleration 7.3: conservative
    // top-N admission. Only a STRICTLY worse primary key can be skipped: the
    // comparator's secondary keys include folder text the view does not carry
    // (the folder is materialized only for results), so ties admit. Reports
    // false either when the row cannot enter the bounded set (and then sets
    // the response's truncated flag, because matches exceeded maxResults even
    // though no heap pop ran) or when cancellation was observed (which does
    // not set truncated).
    if (response_.cancelled) return false;
    if (request_.maxResults == 0) return true;
    if (response_.results.size() < request_.maxResults) return true;
    if (request_.candidateFilter || request_.candidateFilterRequiresFolder
        || folderNeededForEvaluation_) {
        return true;
    }
    const SearchResult& worst = response_.results.front();
    const bool descending = request_.descending;
    const auto verdict = [this](const bool admit) {
        if (!admit) response_.truncated = true;
        return admit;
    };
    switch (request_.sortField) {
        case SortField::Relevance: {
            const int tierDiff = static_cast<int>(ClassifyMatchView(candidate.name, request_.query.primaryTerm))
                - static_cast<int>(worst.tier);
            if (tierDiff != 0) {
                return verdict(descending ? tierDiff >= 0 : tierDiff <= 0);
            }
            const int worstNoise = FolderNoisePenalty(worst.candidate.folder);
            if (!descending) {
                if (worstNoise > 0) return true;
                const int nameDiff = candidate.name.size() < worst.candidate.name.size() ? -1
                    : candidate.name.size() > worst.candidate.name.size() ? 1 : 0;
                return verdict(nameDiff <= 0);
            }
            if (worstNoise < kMaxFolderNoisePenalty) return true;
            const int nameDiff = candidate.name.size() < worst.candidate.name.size() ? -1
                : candidate.name.size() > worst.candidate.name.size() ? 1 : 0;
            return verdict(nameDiff >= 0);
        }
        case SortField::Filename: {
            const int primary = CompareOrdinal16(candidate.name, worst.candidate.name);
            return verdict(descending ? primary >= 0 : primary <= 0);
        }
        case SortField::Size: {
            const int primary = candidate.sizeBytes < worst.candidate.sizeBytes ? -1
                : candidate.sizeBytes > worst.candidate.sizeBytes ? 1 : 0;
            return verdict(descending ? primary >= 0 : primary <= 0);
        }
        case SortField::Modified: {
            const int primary = candidate.modifiedTime < worst.candidate.modifiedTime ? -1
                : candidate.modifiedTime > worst.candidate.modifiedTime ? 1 : 0;
            return verdict(descending ? primary >= 0 : primary <= 0);
        }
        case SortField::Created: {
            const int primary = candidate.createdTime < worst.candidate.createdTime ? -1
                : candidate.createdTime > worst.candidate.createdTime ? 1 : 0;
            return verdict(descending ? primary >= 0 : primary <= 0);
        }
        case SortField::AllocatedSize: {
            // indexed-search-allocated-size D6: an unknown allocated size sorts
            // after every known value in BOTH directions; mirrored here.
            const bool viewKnown = candidate.allocatedSizeKnown;
            const bool worstKnown = worst.candidate.allocatedSizeKnown;
            if (viewKnown != worstKnown) return verdict(viewKnown);
            if (!viewKnown) return true;
            const int primary = candidate.allocatedSizeBytes < worst.candidate.allocatedSizeBytes ? -1
                : candidate.allocatedSizeBytes > worst.candidate.allocatedSizeBytes ? 1 : 0;
            return verdict(descending ? primary >= 0 : primary <= 0);
        }
        case SortField::Path:
            return true;  // folder text is not available pre-materialization
    }
    return true;
}

bool SearchAccumulator::AddImpl(Candidate candidate, const CandidateMaterializer& materialize,
                                const bool queryPredicatesAlreadyEvaluated) {
    if (response_.cancelled) return false;
    const size_t chunkSize = (std::max)(size_t{1}, request_.chunkSize);
    if (response_.candidatesVisited % chunkSize == 0 && cancelled_ && cancelled_()) {
        response_.cancelled = true;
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

    const MatchTier tier = ClassifyMatch(candidate, request_.query.primaryTerm);
    response_.results.push_back({std::move(candidate), tier});
    if (diagnostics_ != nullptr) {
        ++diagnostics_->matchedRows;
    }
    if (request_.maxResults != 0) {
        // performance-closure-and-multisurface-acceleration 7.3 correctness
        // fix: the bounded heap's root must be the WORST result so the
        // pop_heap/pop_back pair discards the worst and the retained set is
        // the documented TOP-N ("capped result sets are the TOP-N by the
        // requested sort"). The previous swapped comparator made the root the
        // BEST result and discarded it, so capped searches retained the worst
        // N; ffsearch_admission_tests' differential proof caught it.
        const auto comparator = [field = request_.sortField, descending = request_.descending,
                                 scopePath = std::wstring_view(request_.scopePath)]
                                (const SearchResult& left, const SearchResult& right) {
            return ResultLess(left, right, field, descending, scopePath);
        };
        std::push_heap(response_.results.begin(), response_.results.end(), comparator);
        if (response_.results.size() > request_.maxResults) {
            std::pop_heap(response_.results.begin(), response_.results.end(), comparator);
            response_.results.pop_back();
            response_.truncated = true;
        }
    }
    return true;
}

SearchResponse SearchAccumulator::Finish() {
    if (response_.cancelled) {
        response_.results.clear();
        return std::move(response_);
    }
    SortResultsImpl(response_.results, request_.sortField, request_.descending, request_.scopePath);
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
        response.results.push_back({candidate, ClassifyMatch(candidate, request.query.primaryTerm)});
        if (request.maxResults != 0) {
            // memory-bounded-indexed-scale: bounded top-N selection by the
            // requested total order (heap root = current worst). Truncation
            // never depends on enumeration order, which differs between hot
            // projection rows and cold durable-store rows.
            const auto comparator = [field = request.sortField, descending = request.descending,
                                     scopePath = std::wstring_view(request.scopePath)]
                                    (const SearchResult& a, const SearchResult& b) {
                return ResultLess(a, b, field, descending, scopePath);
            };
            std::push_heap(response.results.begin(), response.results.end(), comparator);
            if (response.results.size() > request.maxResults) {
                std::pop_heap(response.results.begin(), response.results.end(), comparator);
                response.results.pop_back();
                response.truncated = true;
            }
        }
    }
    SortResultsImpl(response.results, request.sortField, request.descending, request.scopePath);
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
    bool stopped = false;
    auto visitLambda = [&](const CandidateView& candidate) {
        if (stopped) return false;
        if (response.candidatesVisited % chunkSize == 0 && cancelled && cancelled()) {
            response.cancelled = true;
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
        const MatchTier tier = ClassifyMatch(owned, request.query.primaryTerm);
        response.results.push_back({std::move(owned), tier});
        if (diagnostics != nullptr) {
            ++diagnostics->matchedRows;
            diagnostics->matchedRowHandlingMs +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - matchedRowStart).count();
        }
        if (request.maxResults != 0) {
            // memory-bounded-indexed-scale: bounded top-N by the total order
            // (see ExecuteSearchCore); enumeration continues so a cold/hot
            // source mix cannot change which rows survive the cap.
            const auto comparator = [field = request.sortField, descending = request.descending,
                                     scopePath = std::wstring_view(request.scopePath)]
                                    (const SearchResult& a, const SearchResult& b) {
                return ResultLess(a, b, field, descending, scopePath);
            };
            std::push_heap(response.results.begin(), response.results.end(), comparator);
            if (response.results.size() > request.maxResults) {
                std::pop_heap(response.results.begin(), response.results.end(), comparator);
                response.results.pop_back();
                response.truncated = true;
            }
        }
        return true;
    };
    const CandidateViewVisitor visit(visitLambda);
    enumerate(visit);
    if (response.cancelled) return response;
    SortResultsImpl(response.results, request.sortField, request.descending, request.scopePath);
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
