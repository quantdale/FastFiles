#include "ffindexstore/Projection.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <limits>
#include <new>
#include <utility>
#include <windows.h>

#include "ffindexstore/Store.h"

namespace ffindexstore {

namespace {
constexpr uint32_t kFileAttributeDirectory = 0x00000010;
constexpr size_t kMaxProjectionPathDepth = 4096;

struct AsciiNameInfo {
    uint64_t charMask = 0;
    bool isAscii = true;
    bool isAsciiLower = true;
};

constexpr char16_t FoldAsciiChar(char16_t ch) noexcept {
    return (ch >= u'A' && ch <= u'Z') ? static_cast<char16_t>(ch + (u'a' - u'A')) : ch;
}

AsciiNameInfo InspectNameAscii(std::u16string_view name) noexcept {
    AsciiNameInfo info;
    uint64_t mask = 0;
    for (char16_t ch : name) {
        if (ch > 0x7f) {
            info.isAscii = false;
            info.isAsciiLower = false;
            mask |= (uint64_t{1} << 63);
            continue;
        }
        if (ch >= u'A' && ch <= u'Z') {
            info.isAsciiLower = false;
            ch = static_cast<char16_t>(ch + (u'a' - u'A'));
        }
        unsigned bit = 63u;
        if (ch >= u'a' && ch <= u'z') {
            bit = static_cast<unsigned>(ch - u'a');
        } else if (ch >= u'0' && ch <= u'9') {
            bit = 26u + static_cast<unsigned>(ch - u'0');
        } else if (ch == u'.') {
            bit = 36u;
        } else if (ch == u'-') {
            bit = 37u;
        } else if (ch == u'_') {
            bit = 38u;
        } else if (ch == u' ') {
            bit = 39u;
        } else {
            bit = 40u + ((static_cast<unsigned>(ch) * 31u) % 23u);
        }
        mask |= (uint64_t{1} << bit);
    }
    info.charMask = mask;
    return info;
}

bool IsAscii(std::u16string_view name) noexcept {
    for (const char16_t ch : name) {
        if (ch > 0x7f) return false;
    }
    return true;
}

// large-index-lifecycle-and-search-scalability review-remediation (P2-A):
// the canonical matcher equates two UTF-16 units case-insensitively through
// the HOST's ordinal table (CompareStringOrdinal(..., TRUE)), which the
// ASCII-folded trigram accelerator must never contradict. The accelerator is
// a conservative superset of canonical matches exactly when every name that
// could match an ASCII needle THROUGH a non-ASCII code unit is retained
// separately from the posting intersection. That exceptional set is derived
// from the actual host comparison function -- never from Unicode casefold
// tables or assumed equivalences: a unit is fold-exceptional iff the host
// equates it with any ASCII unit. Surrogate units (astral pairs and unpaired
// surrogates) are always treated as exceptional, because pair semantics
// cannot be probed unit-wise and false negatives are forbidden.
// Measured on the campaign host: NO BMP unit is fold-exceptional (U+017F
// LONG S is NOT equal to 's'/'S', U+212A KELVIN is not 'k'/'K', U+0131 is
// not 'i'/'I', and the exhaustive 65,280 x 128 scan found zero cross-ASCII
// fold classes), so ordinary corpora pay nothing for this guarantee and a
// host whose table ever changed is handled automatically at run time.
enum class FoldProbe : uint8_t { Unknown = 0, Ordinary = 1, Exceptional = 2 };
std::atomic<uint8_t> gFoldProbe[65536]; // FoldProbe per UTF-16 unit; idempotent lazy fill
#ifdef FF_INDEXSTORE_TESTING
// Review-remediation P2-A testing seam: force-mark units fold-exceptional to
// simulate a host ordinal table that equates them with ASCII. Never set in
// production code (see header seam).
std::atomic<uint8_t> gTestingForceFoldExceptional[65536];
std::atomic<uint64_t> gTestingFailAllocCountdown{0};

void MaybeInjectTestingBadAlloc() {
    uint64_t current = gTestingFailAllocCountdown.load(std::memory_order_relaxed);
    while (current > 0) {
        if (gTestingFailAllocCountdown.compare_exchange_weak(
                current, current - 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            if (current == 1) {
                throw std::bad_alloc();
            }
            return;
        }
    }
}
#else
inline void MaybeInjectTestingBadAlloc() noexcept {}
#endif

struct ScopedBoolRestore {
    bool& target;
    bool saved;
    ScopedBoolRestore(bool& targetRef, bool newValue) noexcept
        : target(targetRef), saved(targetRef) {
        target = newValue;
    }
    ~ScopedBoolRestore() noexcept { target = saved; }
    ScopedBoolRestore(const ScopedBoolRestore&) = delete;
    ScopedBoolRestore& operator=(const ScopedBoolRestore&) = delete;
};

bool UnitMayFoldToAscii(const char16_t unit) {
    const uint16_t raw = static_cast<uint16_t>(unit);
    if (raw <= 0x7f) return false;
    if (raw >= 0xd800 && raw <= 0xdfff) return true; // conservative: surrogates
#ifdef FF_INDEXSTORE_TESTING
    if (gTestingForceFoldExceptional[raw].load(std::memory_order_relaxed) != 0) return true;
#endif
    uint8_t state = gFoldProbe[raw].load(std::memory_order_acquire);
    if (state == static_cast<uint8_t>(FoldProbe::Unknown)) {
        bool exceptional = false;
        const wchar_t wide = static_cast<wchar_t>(unit);
        for (int ascii = 0; ascii < 0x80 && !exceptional; ++ascii) {
            const wchar_t other = static_cast<wchar_t>(ascii);
            const int verdict = CompareStringOrdinal(&wide, 1, &other, 1, TRUE);
            // A failed comparison is classified exceptional: fail closed, so
            // a transient API failure can only cost candidates, never a miss.
            exceptional = verdict == CSTR_EQUAL || verdict == 0;
        }
        state = static_cast<uint8_t>(exceptional ? FoldProbe::Exceptional : FoldProbe::Ordinary);
        gFoldProbe[raw].store(state, std::memory_order_release);
    }
    return state == static_cast<uint8_t>(FoldProbe::Exceptional);
}

bool NameNeedsExceptionalFallback(const std::u16string_view name) {
    for (const char16_t ch : name) {
        if (static_cast<uint16_t>(ch) > 0x7f && UnitMayFoldToAscii(ch)) return true;
    }
    return false;
}

constexpr size_t kStackTrigramCapacity = 256;

// Extracts sorted unique ASCII-folded trigrams from `name` into a stack buffer
// (zero heap allocations for names up to 258 code units), spilling to
// `heapFallback` only for unusually long names.
std::span<const uint64_t> ExtractUniqueTrigrams(std::u16string_view name,
                                                uint64_t* stackBuf,
                                                size_t stackCap,
                                                std::vector<uint64_t>& heapFallback) {
    if (name.size() < 3) return {};
    const size_t count = name.size() - 2;
    uint64_t* out = stackBuf;
    if (count > stackCap) {
        heapFallback.resize(count);
        out = heapFallback.data();
    }
    const char16_t* const data = name.data();
    char16_t c0 = FoldAsciiChar(data[0]);
    char16_t c1 = FoldAsciiChar(data[1]);
    for (size_t i = 0; i < count; ++i) {
        const char16_t c2 = FoldAsciiChar(data[i + 2]);
        out[i] = static_cast<uint64_t>(c0) |
                 (static_cast<uint64_t>(c1) << 16) |
                 (static_cast<uint64_t>(c2) << 32);
        c0 = c1;
        c1 = c2;
    }
    if (count <= 32) {
        // Insertion sort is faster than std::sort for typical 10-30 char filenames.
        for (size_t i = 1; i < count; ++i) {
            const uint64_t key = out[i];
            size_t j = i;
            while (j > 0 && out[j - 1] > key) {
                out[j] = out[j - 1];
                --j;
            }
            out[j] = key;
        }
    } else {
        std::sort(out, out + count);
    }
    size_t uniqueCount = 1;
    for (size_t i = 1; i < count; ++i) {
        if (out[i] != out[uniqueCount - 1]) {
            out[uniqueCount++] = out[i];
        }
    }
    return std::span<const uint64_t>(out, uniqueCount);
}

// Galloping / two-pointer sorted-span intersection. When `cap != 0`, aborts
// and returns false as soon as `out.size() > cap` (used ONLY on the final
// intersection pass after all trigrams have been intersected).
bool IntersectSortedSpans(std::span<const uint32_t> left,
                          std::span<const uint32_t> right,
                          std::vector<uint32_t>& out,
                          uint64_t charMask,
                          const std::vector<uint64_t>& nameCharMasks,
                          size_t cap) {
    out.clear();
    if (left.empty() || right.empty()) return true;
    const auto* a = left.data();
    const auto* aEnd = a + left.size();
    const auto* b = right.data();
    const auto* bEnd = b + right.size();
    if (left.size() > right.size()) {
        std::swap(a, b);
        std::swap(aEnd, bEnd);
    }
    const size_t smallLen = static_cast<size_t>(aEnd - a);
    const size_t largeLen = static_cast<size_t>(bEnd - b);
    const size_t reserveHint = cap != 0 ? (std::min)(smallLen, cap + 1) : smallLen;
    if (out.capacity() < reserveHint) {
        out.reserve(reserveHint);
    }

    const auto emit = [&](uint32_t slot) -> bool {
        if (charMask != 0 &&
            (slot >= nameCharMasks.size() || (nameCharMasks[slot] & charMask) != charMask)) {
            return true;
        }
        out.push_back(slot);
        return cap == 0 || out.size() <= cap;
    };

    if (smallLen * 8 < largeLen) {
        // Galloping (exponential search + lower_bound) when |small| << |large|.
        while (a < aEnd && b < bEnd) {
            const uint32_t target = *a++;
            if (*b < target) {
                size_t step = 1;
                const auto* hi = b + 1;
                while (hi < bEnd && *hi < target) {
                    b = hi;
                    step <<= 1;
                    hi = (static_cast<size_t>(bEnd - b) > step) ? (b + step) : bEnd;
                }
                b = std::lower_bound(b, hi, target);
                if (b == bEnd) break;
            }
            if (*b == target) {
                if (!emit(target)) return false;
                ++b;
            }
        }
        return true;
    }

    while (a < aEnd && b < bEnd) {
        const uint32_t av = *a;
        const uint32_t bv = *b;
        if (av < bv) {
            ++a;
        } else if (bv < av) {
            ++b;
        } else {
            if (!emit(av)) return false;
            ++a;
            ++b;
        }
    }
    return true;
}

void InsertSorted(std::vector<uint32_t>& values, uint32_t value) {
    const auto it = std::lower_bound(values.begin(), values.end(), value);
    if (it == values.end() || *it != value) values.insert(it, value);
}

void EraseSorted(std::vector<uint32_t>& values, uint32_t value) {
    const auto it = std::lower_bound(values.begin(), values.end(), value);
    if (it != values.end() && *it == value) values.erase(it);
}

// large-index-lifecycle-and-search-scalability 4.4: batches above this size
// drop the filename accelerator wholesale and rebuild it once instead of
// paying per-entry sorted-vector posting erases (quadratic in index size).
// Small batches keep the per-entry path so the accelerator stays hot without
// a full O(N) rebuild; both paths leave identical observable state.
constexpr size_t kPerEntryFilenameRemovalThreshold = 256;
} // namespace

bool Projection::SetMaximumMemoryBytes(const size_t maximumBytes) {
    maximumMemoryBytes_ = maximumBytes == 0 ? kDefaultMaximumMemoryBytes : maximumBytes;
    // An explicit limit change is synchronous and strict even during a bulk
    // scan; ingestion-path watermarks still defer per-record compaction but an
    // explicit caller expectation (e.g. tests or a settings change) must not be
    // silently ignored until the scan ends.
    ScopedBoolRestore restoreEnforcing(enforcingMemoryLimit_, true);
    return EnforceMemoryLimitTo(maximumMemoryBytes_);
}

bool Projection::EnforceMemoryLimitNow() {
    return EnforceMemoryLimit();
}

void Projection::SetBulkScanActive(const bool active) noexcept {
    if (active) {
        InvalidateFilenameIndex();
        enforcingMemoryLimit_ = false;
    } else {
        enforcingMemoryLimit_ = true;
        // large-index-lifecycle-and-search-scalability review-lane C
        // Finding 3: ending the scan must revive the accelerator, otherwise
        // it stays dead after every bulk scan (nothing else rebuilds it) and
        // every selective query silently falls back to the canonical scan.
        try {
            RebuildFilenameIndex();
        } catch (...) {
            InvalidateFilenameIndex();
        }
    }
    bulkScanActive_ = active;
}

#ifdef FF_INDEXSTORE_TESTING
void Projection::SetTestingFoldExceptionalUnit(const char16_t unit, const bool exceptional) {
    // large-index-lifecycle-and-search-scalability review-remediation (P2-A):
    // testing-only fold-exceptional override; process-wide and idempotent.
    gTestingForceFoldExceptional[static_cast<uint16_t>(unit)].store(
        exceptional ? 1 : 0, std::memory_order_release);
}

void Projection::SetTestingFailAllocAfter(const uint64_t countdown) noexcept {
    gTestingFailAllocCountdown.store(countdown, std::memory_order_release);
}
#endif

uint64_t Projection::ComputeAsciiFoldCharMask(const std::u16string_view folded) noexcept {
    uint64_t mask = 0;
    for (char16_t ch : folded) {
        if (ch >= u'A' && ch <= u'Z') {
            ch = static_cast<char16_t>(ch + (u'a' - u'A'));
        }
        unsigned bit = 63u;
        if (ch >= u'a' && ch <= u'z') {
            bit = static_cast<unsigned>(ch - u'a');
        } else if (ch >= u'0' && ch <= u'9') {
            bit = 26u + static_cast<unsigned>(ch - u'0');
        } else if (ch == u'.') {
            bit = 36u;
        } else if (ch == u'-') {
            bit = 37u;
        } else if (ch == u'_') {
            bit = 38u;
        } else if (ch == u' ') {
            bit = 39u;
        } else if (ch <= 0x7f) {
            bit = 40u + ((static_cast<unsigned>(ch) * 31u) % 23u);
        }
        mask |= (uint64_t{1} << bit);
    }
    return mask;
}

size_t Projection::EstimatedMemoryBytes() const noexcept {
    size_t result = entries_.capacity() * sizeof(ProjectionEntry)
        + freeList_.capacity() * sizeof(uint32_t)
        + idToIndex_.MemoryUsageBytes()
        + parentToChildren_.MemoryUsageBytes()
        + namePool_.MemoryUsageBytes()
        + filenameExceptionalEntries_.capacity() * sizeof(uint32_t)
        + nameCharMasks_.capacity() * sizeof(uint64_t)
        + lastAccessTimes_.capacity() * sizeof(uint64_t)
        + filenameTrigramCsr_.capacity() * sizeof(uint32_t)
        + filenameTrigramTable_.MemoryUsageBytes();
    for (const auto& [trigram, posting] : filenameTrigramDynamic_) {
        (void)trigram;
        result += sizeof(uint64_t) + sizeof(std::vector<uint32_t>)
            + posting.capacity() * sizeof(uint32_t);
    }
    result += filenameTrigramDynamic_.bucket_count() * sizeof(void*);
    return result;
}

// performance-closure-and-multisurface-acceleration 8.1: read-only
// decomposition of the projection's own allocations. Each field is a live
// capacity/size/bucket-count measurement; the `modeledCategoryBytes` sum
// deliberately reproduces EstimatedMemoryBytes() exactly (asserted by
// ffindexstore_projection_tests) so the diagnostic cannot drift from the
// estimator the memory policy uses. Standard-library node links, allocator
// headers, and heap rounding are not guessed here -- they remain the
// disclosed residual in the process/allocator reconciliation.
Projection::MemoryBreakdown Projection::GetMemoryBreakdown() const noexcept {
    MemoryBreakdown result;

    // Rows: dense array plus the freed-slot reuse list.
    result.entryCount = idToIndex_.size();
    result.rowCapacity = entries_.capacity();
    result.rowBytes = result.rowCapacity * sizeof(ProjectionEntry);
    result.rowLiveBytes = result.entryCount * sizeof(ProjectionEntry);
    result.rowSlackBytes = result.rowBytes - result.rowLiveBytes;
    result.freeListSlots = freeList_.capacity();
    result.freeListBytes = result.freeListSlots * sizeof(uint32_t);

    // Identifier map (EntryKey -> dense row index), a flat open-addressing
    // table: three parallel arrays whose capacities are the allocation.
    result.idMapElements = idToIndex_.size();
    result.idMapBuckets = idToIndex_.bucket_count();
    result.idMapKeyBytes = idToIndex_.KeyCapacityBytes();
    result.idMapValueBytes = idToIndex_.ValueCapacityBytes();
    result.idMapStateBytes = idToIndex_.StateCapacityBytes();
    result.idMapBytes = idToIndex_.MemoryUsageBytes();

    // Parent -> children index: one flat map with a contiguous child-index
    // array (no per-key heap vector).
    result.childMapElements = parentToChildren_.ElementCount();
    result.childMapBuckets = parentToChildren_.size();
    result.childMapChildLinks = parentToChildren_.LiveChildLinkCount();
    result.childMapKeyBytes = parentToChildren_.KeyCapacityBytes();
    result.childMapChildBytes = parentToChildren_.ChildCapacityBytes();
    result.childMapStateBytes = parentToChildren_.StateCapacityBytes();
    result.childMapOffsetBytes = parentToChildren_.OffsetCapacityBytes();
    result.childMapCountBytes = parentToChildren_.CountCapacityBytes();
    result.childMapBytes = parentToChildren_.MemoryUsageBytes();

    // Interned names: one UTF-16 arena (original case only) plus an
    // offset/length table and a hash-bucket index of its own. There is no
    // second, normalized copy of any name anywhere in the projection.
    result.uniqueNameCount = namePool_.UniqueNameCount();
    result.nameArenaChars = namePool_.ArenaSizeChars();
    result.nameArenaCapacityChars = namePool_.ArenaCapacityChars();
    result.nameArenaBytes = namePool_.ArenaCapacityBytes();
    result.nameArenaSlackBytes =
        result.nameArenaBytes - result.nameArenaChars * sizeof(char16_t);
    result.nameTableSlotCount = namePool_.TableSlotCount();
    result.nameTableBytes = namePool_.TableSlotCapacityBytes();
    result.nameHashBucketCount = namePool_.HashBucketCount();
    result.nameHashBucketBytes = namePool_.HashBucketArrayBytes();
    result.nameHashNodeCount = result.nameHashBucketCount == 0 ? 0 : namePool_.HashBucketElementCount();
    result.nameHashApproxNodeBytes = namePool_.HashNodeApproxBytes();
    result.nameHashPayloadBytes = namePool_.HashBucketPayloadBytes();
    result.nameBytes = namePool_.MemoryUsageBytes();

    // Secondary filename accelerator: compact CSR trigram table + copy-on-write
    // dynamic overlay for incremental mutations, plus the sorted fold-exceptional
    // entry list and dense charMask64 vector.
    result.filenameIndexValid = filenameIndexValid_;
    result.filenameIndexDistinctTrigrams = filenameTrigramCsrLiveKeys_ + filenameTrigramDynamic_.size();
    result.filenameIndexPostingSlots = filenameTrigramCsr_.capacity();
    result.filenameIndexPostingPayload = filenameTrigramCsrLivePostings_;
    for (const auto& [trigram, posting] : filenameTrigramDynamic_) {
        (void)trigram;
        result.filenameIndexPostingSlots += posting.capacity();
        result.filenameIndexPostingPayload += posting.size();
    }
    result.filenameIndexPostingBytes =
        result.filenameIndexPostingSlots * sizeof(uint32_t);
    result.filenameIndexPostingHeaderBytes =
        filenameTrigramDynamic_.size() * sizeof(std::vector<uint32_t>);
    result.filenameIndexBucketCount =
        filenameTrigramTable_.bucket_count() + filenameTrigramDynamic_.bucket_count();
    result.filenameIndexBucketBytes =
        filenameTrigramTable_.MemoryUsageBytes() + filenameTrigramDynamic_.bucket_count() * sizeof(void*);
    result.filenameIndexApproxNodeBytes =
        filenameTrigramDynamic_.size() * sizeof(uint64_t)
        + result.filenameIndexPostingHeaderBytes;
    result.filenameIndexExceptionalCount = filenameExceptionalEntries_.size();
    result.filenameIndexExceptionalSlots = filenameExceptionalEntries_.capacity();
    result.filenameIndexExceptionalBytes =
        result.filenameIndexExceptionalSlots * sizeof(uint32_t);
    result.filenameIndexCharMaskSlots = nameCharMasks_.capacity();
    result.filenameIndexCharMaskBytes =
        result.filenameIndexCharMaskSlots * sizeof(uint64_t);
    result.filenameIndexBytes = result.filenameIndexPostingBytes
        + result.filenameIndexApproxNodeBytes
        + result.filenameIndexBucketBytes
        + result.filenameIndexExceptionalBytes
        + result.filenameIndexCharMaskBytes;

    // LRU eviction metadata: one dense uint64 timestamp per entry slot.
    result.lruSlotCapacity = lastAccessTimes_.capacity();
    result.lruSlotCount = lastAccessTimes_.size();
    result.lruTrackedCount = 0;
    for (const uint64_t timestamp : lastAccessTimes_) {
        if (timestamp != 0) ++result.lruTrackedCount;
    }
    result.lruBytes = result.lruSlotCapacity * sizeof(uint64_t);

    // Cold-volume markers. EstimatedMemoryBytes() does not model this set, so
    // only its bucket array is added to the additive reported total; the
    // per-node link remains unmodeled residual rather than a fabricated size.
    result.evictedVolumeCount = evictedVolumes_.size();
    result.evictedVolumeBucketCount = evictedVolumes_.bucket_count();
    result.evictedVolumeBucketBytes = evictedVolumes_.bucket_count() * sizeof(void*);

    // Structurally absent categories: the matcher folds a name on demand (no
    // stored folded/normalized copy) and paths are rebuilt per call from
    // parent links (ProjectionEntry has no path field).
    result.normalizedNameStorageBytes = 0;
    result.storedPathBytes = 0;

    result.modeledCategoryBytes = result.rowBytes + result.freeListBytes
        + result.idMapBytes + result.childMapBytes + result.nameBytes
        + result.filenameIndexBytes + result.lruBytes;
    result.reportedTotalBytes = result.modeledCategoryBytes
        + result.evictedVolumeBucketBytes + result.nameHashPayloadBytes;
    return result;
}

bool Projection::IsMemoryPressureHigh() const noexcept {
    if (maximumMemoryBytes_ == 0) return false;
    return EstimatedMemoryBytes() >= maximumMemoryBytes_ - maximumMemoryBytes_ / 5;
}

bool Projection::NeedsReload(const VolumeRowId volumeRowId) const {
    return evictedVolumes_.contains(volumeRowId);
}

Projection::MemoryDiagnostics Projection::GetMemoryDiagnostics() const {
    MemoryDiagnostics diagnostics;
    diagnostics.configuredMaximumBytes = maximumMemoryBytes_;
    diagnostics.estimatedBytes = EstimatedMemoryBytes();
    diagnostics.lastEvictionBytesBefore = lastEvictionBytesBefore_;
    diagnostics.lastEvictionBytesAfter = lastEvictionBytesAfter_;
    diagnostics.subtreeEvictionCount = subtreeEvictionCount_;
    diagnostics.coldReloadCount = coldReloadCount_;
    diagnostics.coldReloadFailedCount = coldReloadFailedCount_;
    return diagnostics;
}

void Projection::TouchIndex(const uint32_t index) const noexcept {
    // Dense timestamps cannot allocate, so this cannot fail and needs no
    // failure path; a slot beyond the current vector is simply not tracked
    // (it is initialized when the slot is created).
    if (index >= lastAccessTimes_.size()) return;
    if (accessClock_ == std::numeric_limits<uint64_t>::max()) {
        accessClock_ = 1;
        std::fill(lastAccessTimes_.begin(), lastAccessTimes_.end(), 0);
    } else {
        ++accessClock_;
    }
    lastAccessTimes_[index] = accessClock_;
}

std::optional<EntryKey> Projection::LeastRecentlyUsedEntry() const {
    std::optional<EntryKey> oldest;
    std::optional<EntryKey> oldestDirectory;
    std::optional<EntryKey> rootFallback;
    uint64_t oldestTimestamp = std::numeric_limits<uint64_t>::max();
    uint64_t oldestDirectoryTimestamp = std::numeric_limits<uint64_t>::max();
    uint64_t rootTimestamp = std::numeric_limits<uint64_t>::max();
    idToIndex_.ForEach([&](const EntryKey& key, const uint32_t index) {
        const ProjectionEntry& entry = entries_[index];
        const uint64_t timestamp = index < lastAccessTimes_.size()
            ? lastAccessTimes_[index] : 0;
        if (entry.parentFrn == entry.frn) {
            if (!rootFallback || timestamp < rootTimestamp) {
                rootFallback = key;
                rootTimestamp = timestamp;
            }
            return;
        }
        if ((entry.attributes & kFileAttributeDirectory) != 0) {
            if (!oldestDirectory || timestamp < oldestDirectoryTimestamp) {
                oldestDirectory = key;
                oldestDirectoryTimestamp = timestamp;
            }
            return;
        }
        if (!oldest || timestamp < oldestTimestamp) {
            oldest = key;
            oldestTimestamp = timestamp;
        }
    });
    return oldestDirectory.has_value() ? oldestDirectory : (oldest.has_value() ? oldest : rootFallback);
}

void Projection::EvictSubtree(const EntryKey& rootKey) {
    const uint32_t* rootIndex = idToIndex_.find(rootKey);
    if (rootIndex == nullptr) return;

    std::vector<EntryKey> removalOrder;
    std::vector<EntryKey> pending;
    std::unordered_set<EntryKey, EntryKeyHash> visited;
    pending.push_back(rootKey);
    while (!pending.empty()) {
        const EntryKey current = pending.back();
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        const uint32_t* currentIndex = idToIndex_.find(current);
        if (currentIndex == nullptr) continue;
        removalOrder.push_back(current);
        const ProjectionEntry& entry = entries_[*currentIndex];
        if ((entry.attributes & kFileAttributeDirectory) == 0) continue;
        for (const uint32_t childIndex : parentToChildren_.find(current)) {
            if (childIndex >= entries_.size()) continue;
            const ProjectionEntry& child = entries_[childIndex];
            pending.push_back(EntryKey{child.volumeRowId, child.frn});
        }
    }

    // durable-cold-search-index-and-hybrid-residency final review: every
    // caller immediately compacts surviving identities. Large subtrees must
    // therefore skip doomed sibling slices as well as filename postings;
    // per-child unlinking is quadratic for a flat directory. The traversal
    // above finishes before any erasure, including cycle detection.
    if (removalOrder.size() > kPerEntryFilenameRemovalThreshold) {
        InvalidateFilenameIndex();
        denseIterationOrderValid_ = false;
        ++structuralMutationCounter_;
        for (const EntryKey& key : removalOrder) {
            idToIndex_.erase(key);
        }
    } else {
        // Without a following bulk erasure, unlink descendants first so
        // each parent's child-index slice remains valid during removal.
        for (auto it = removalOrder.rbegin(); it != removalOrder.rend(); ++it) {
            Remove(it->volumeRowId, it->frn);
        }
    }
    evictedVolumes_.insert(rootKey.volumeRowId);
    ++subtreeEvictionCount_;
}

void Projection::EvictVolumeWithoutIndexRebuild(const VolumeRowId volumeRowId) {
    // durable-cold-search-index-and-hybrid-residency final review: every
    // row of this volume is doomed. Erase its identities without searching
    // sibling slices (linear search per unlink was quadratic for flat
    // directories). CompactStorage rebuilds all surviving child links once.
    std::vector<EntryKey> keys;
    keys.reserve(idToIndex_.size());
    idToIndex_.ForEach([&](const EntryKey& key, const uint32_t) {
        if (key.volumeRowId == volumeRowId) keys.push_back(key);
    });
    if (keys.empty()) return;
    InvalidateFilenameIndex();
    denseIterationOrderValid_ = false;
    ++structuralMutationCounter_;
    for (const EntryKey& key : keys) {
        idToIndex_.erase(key);
    }
    evictedVolumes_.insert(volumeRowId);
    ++subtreeEvictionCount_;
    CompactStorage();
}

void Projection::EvictVolume(const VolumeRowId volumeRowId) {
    EvictVolumeWithoutIndexRebuild(volumeRowId);
    TryRebuildFilenameIndexAfterEviction();
}

void Projection::TryRebuildFilenameIndexAfterEviction() {
    if (bulkScanActive_) return;
    if (entries_.empty()) {
        filenameIndexValid_ = true;
        return;
    }
    const size_t lowWatermark = maximumMemoryBytes_ - maximumMemoryBytes_ / 5;
    if (enforcingMemoryLimit_ && EstimatedMemoryBytes() > lowWatermark) {
        return;
    }
    RebuildFilenameIndex();
    if (enforcingMemoryLimit_ && EstimatedMemoryBytes() > maximumMemoryBytes_) {
        InvalidateFilenameIndex();
    }
}

void Projection::MarkVolumeCold(const VolumeRowId volumeRowId) noexcept {
    InvalidateFilenameIndex();
    denseIterationOrderValid_ = false;
    ++structuralMutationCounter_;
    try {
        evictedVolumes_.insert(volumeRowId);
    } catch (...) {
    }
    try {
        RemoveVolume(volumeRowId, false);
        CompactStorage();
    } catch (...) {
        try {
            RemoveVolume(volumeRowId, false);
        } catch (...) {
        }
    }
}

void Projection::CompactStorage() {
    // Free derived/accelerator structures before building replacement buffers
    // so memory-pressure compaction avoids holding ~2x live containers
    // simultaneously.
    InvalidateFilenameIndex();
    std::vector<uint32_t>().swap(freeList_);
    parentToChildren_ = FlatChildrenMap{};

    const size_t liveCount = idToIndex_.size();
    std::vector<ProjectionEntry> compacted;
    compacted.reserve(liveCount);
    std::vector<uint64_t> compactedAccessTimes;
    compactedAccessTimes.reserve(liveCount);
    std::vector<uint64_t> compactedCharMasks;
    compactedCharMasks.reserve(liveCount);

    idToIndex_.ForEach([&](const EntryKey&, const uint32_t oldIndex) {
        compacted.push_back(entries_[oldIndex]);
        compactedAccessTimes.push_back(oldIndex < lastAccessTimes_.size()
            ? lastAccessTimes_[oldIndex] : 0);
        compactedCharMasks.push_back(oldIndex < nameCharMasks_.size()
            ? nameCharMasks_[oldIndex] : 0);
    });

    // Release old row storage and hash map before compacting names and
    // rebuilding lookup/children indices.
    std::vector<ProjectionEntry>().swap(entries_);
    std::vector<uint64_t>().swap(lastAccessTimes_);
    std::vector<uint64_t>().swap(nameCharMasks_);
    idToIndex_ = FlatHashMap<EntryKey, uint32_t, EntryKeyHash>{};

    entries_ = std::move(compacted);
    lastAccessTimes_ = std::move(compactedAccessTimes);
    nameCharMasks_ = std::move(compactedCharMasks);

    {
        NamePool compactedNames;
        for (ProjectionEntry& entry : entries_) {
            entry.nameId = compactedNames.Intern(namePool_.Get(entry.nameId));
        }
        namePool_ = std::move(compactedNames);
    }

    idToIndex_.reserve(entries_.size());
    for (uint32_t newIndex = 0; newIndex < static_cast<uint32_t>(entries_.size()); ++newIndex) {
        const ProjectionEntry& entry = entries_[newIndex];
        idToIndex_.insert(EntryKey{entry.volumeRowId, entry.frn}, newIndex);
    }
    denseIterationOrderValid_ = true;
    RebuildParentChildrenFromLive();
    ++structuralMutationCounter_;
}

bool Projection::EnforceMemoryLimit() {
    if (!enforcingMemoryLimit_) return false;
    // Leave headroom after a compaction so the next ingestion batches do not
    // immediately re-enter the full-index rebuild path.
    const size_t lowWatermark = maximumMemoryBytes_ - maximumMemoryBytes_ / 5;
    // large-index-lifecycle-and-search-scalability review-lane D P2-1:
    // bounded multi-pass enforcement. One pass can free a single small victim
    // (flat corpora fall back to one-file victims), which never converges
    // under sustained ingestion; loop while above the watermark and passes
    // keep making progress, with a hard pass bound to keep batch latency
    // predictable (each pass is one subtree eviction + one O(N) compaction).
    constexpr size_t kMaxEnforcementPasses = 8;
    bool evictedAny = false;
    for (size_t pass = 0; pass < kMaxEnforcementPasses; ++pass) {
        if (EstimatedMemoryBytes() <= lowWatermark) break;
        const size_t before = EstimatedMemoryBytes();
        if (!EnforceMemoryLimitOnceTo(lowWatermark)) break;
        evictedAny = true;
        if (EstimatedMemoryBytes() >= before) break; // no progress guard
    }
    // durable-cold-search-index-and-hybrid-residency: many tiny directories
    // can consume all eight passes while ingestion adds more rows than those
    // victims release. Repeating eight whole-projection compactions per batch
    // caused the measured 3.1M-row cliff (12-13 seconds enforcement versus
    // ~0.17 seconds durable write per 8,192 rows), and did NOT bound memory.
    // Fall back to cold residency for the LRU victim's entire volume. Every
    // iteration removes a whole volume, rather than one small subtree; the
    // durable store and existing cold search remain authoritative. This
    // sacrifices hot residency only after the fine-grained policy fails to
    // reach its watermark; no memory-budget increase or data loss is needed.
    while (EstimatedMemoryBytes() > lowWatermark) {
        const auto victim = LeastRecentlyUsedEntry();
        if (!victim.has_value()) break;
        const size_t before = EstimatedMemoryBytes();
        EvictVolumeWithoutIndexRebuild(victim->volumeRowId);
        evictedAny = true;
        lastEvictionBytesBefore_ = before;
        lastEvictionBytesAfter_ = EstimatedMemoryBytes();
        if (lastEvictionBytesAfter_ >= before) break;
    }
    if (evictedAny) {
        TryRebuildFilenameIndexAfterEviction();
    }
    return evictedAny;
}

bool Projection::EnforceMemoryLimitTo(const size_t targetBytes) {
    if (!enforcingMemoryLimit_) return false;
    constexpr size_t kMaxFineGrainedPasses = 8;
    bool evictedAny = false;
    for (size_t pass = 0; pass < kMaxFineGrainedPasses; ++pass) {
        if (EstimatedMemoryBytes() <= targetBytes) break;
        const size_t before = EstimatedMemoryBytes();
        if (!EnforceMemoryLimitOnceTo(targetBytes)) break;
        evictedAny = true;
        if (EstimatedMemoryBytes() >= before) break;
    }
    while (EstimatedMemoryBytes() > targetBytes) {
        const auto victim = LeastRecentlyUsedEntry();
        if (!victim.has_value()) break;
        const size_t before = EstimatedMemoryBytes();
        EvictVolumeWithoutIndexRebuild(victim->volumeRowId);
        evictedAny = true;
        lastEvictionBytesBefore_ = before;
        lastEvictionBytesAfter_ = EstimatedMemoryBytes();
        if (lastEvictionBytesAfter_ >= before) break;
    }
    if (evictedAny) {
        TryRebuildFilenameIndexAfterEviction();
    }
    return evictedAny;
}

bool Projection::EnforceMemoryLimitOnceTo(const size_t targetBytes) {
    if (!enforcingMemoryLimit_ || EstimatedMemoryBytes() <= targetBytes) return false;
    const auto victim = LeastRecentlyUsedEntry();
    if (!victim.has_value()) return false;
    const size_t bytesBefore = EstimatedMemoryBytes();
    EvictSubtree(*victim);
    CompactStorage();
    // memory-bounded-indexed-scale 3.1: record the policy's actual effect so
    // tests can distinguish "eviction ran" from "eviction changed nothing".
    lastEvictionBytesBefore_ = bytesBefore;
    lastEvictionBytesAfter_ = EstimatedMemoryBytes();
    return true;
}

bool Projection::ReloadEvictedVolume(Store& store, const VolumeRowId volumeRowId) {
    if (!NeedsReload(volumeRowId)) return true;
    ++coldReloadCount_;
    const auto metadata = store.GetVolumeMetadata(volumeRowId);
    if (!metadata.has_value()) {
        ++coldReloadFailedCount_;
        return false;
    }
    const bool rebuilt = RebuildVolumeFromStore(store, volumeRowId, metadata->entryCount);
    const bool reloaded = rebuilt && !NeedsReload(volumeRowId);
    if (!reloaded) ++coldReloadFailedCount_;
    return reloaded;
}

bool Projection::ReloadAllEvictedVolumes(Store& store) {
    std::vector<VolumeRowId> volumeIds;
    volumeIds.reserve(evictedVolumes_.size());
    for (const VolumeRowId volumeId : evictedVolumes_) {
        volumeIds.push_back(volumeId);
    }
    bool allReloaded = true;
    for (const VolumeRowId volumeId : volumeIds) {
        if (!ReloadEvictedVolume(store, volumeId)) {
            allReloaded = false;
        }
    }
    return allReloaded;
}

void Projection::Reserve(size_t expectedEntryCount) {
    MaybeInjectTestingBadAlloc();
    entries_.reserve(expectedEntryCount);
    lastAccessTimes_.reserve(expectedEntryCount);
    nameCharMasks_.reserve(expectedEntryCount);
    idToIndex_.reserve(expectedEntryCount);
    // Names recur constantly across a real tree (D2's rationale) -- a
    // quarter of the entry count is a reasonable rough estimate for the
    // unique-name-count hint; NamePool grows past this fine if wrong.
    namePool_.Reserve(expectedEntryCount / 4 + 16, expectedEntryCount * 12);
}

void Projection::CompactEntriesForIterationOrder() {
    if (!freeList_.empty() || entries_.empty()) return;
    if (entries_.size() == idToIndex_.size()) {
        // Already dense without tombstones; avoid duplicating entries_,
        // lastAccessTimes_, and nameCharMasks_ (+60-120 MiB peak RSS spike).
        denseIterationOrderValid_ = true;
        return;
    }

    std::vector<uint32_t> remap(entries_.size());
    std::vector<ProjectionEntry> reordered;
    reordered.reserve(entries_.size());
    // performance-closure-and-multisurface-acceleration 8.3: the dense LRU
    // timestamps and charMask64 masks live per entry slot, so both must be
    // permuted with the rows.
    std::vector<uint64_t> reorderedAccessTimes;
    reorderedAccessTimes.reserve(entries_.size());
    std::vector<uint64_t> reorderedCharMasks;
    reorderedCharMasks.reserve(entries_.size());
    idToIndex_.ForEach([&](const EntryKey&, const uint32_t oldIndex) {
        remap[oldIndex] = static_cast<uint32_t>(reordered.size());
        reordered.push_back(entries_[oldIndex]);
        reorderedAccessTimes.push_back(oldIndex < lastAccessTimes_.size()
            ? lastAccessTimes_[oldIndex] : 0);
        reorderedCharMasks.push_back(oldIndex < nameCharMasks_.size()
            ? nameCharMasks_[oldIndex] : 0);
    });
    if (reordered.size() != entries_.size()) return;

    idToIndex_.RemapValues([&](const uint32_t oldIndex) { return remap[oldIndex]; });
    parentToChildren_.RemapValues([&](const uint32_t oldIndex) { return remap[oldIndex]; });
    entries_ = std::move(reordered);
    lastAccessTimes_ = std::move(reorderedAccessTimes);
    nameCharMasks_ = std::move(reorderedCharMasks);
    denseIterationOrderValid_ = true;
    ++structuralMutationCounter_;
}

void Projection::RebuildParentChildrenFromLive() {
    const size_t expectedParents = idToIndex_.size() / 16 + 16;
    if (denseIterationOrderValid_) {
        parentToChildren_.BuildBulk(expectedParents, [&](auto&& emit) {
            const uint32_t count = static_cast<uint32_t>(entries_.size());
            for (uint32_t idx = 0; idx < count; ++idx) {
                const ProjectionEntry& e = entries_[idx];
                if (e.parentFrn != e.frn) {
                    emit(EntryKey{e.volumeRowId, e.parentFrn}, idx);
                }
            }
        });
    } else {
        parentToChildren_.BuildBulk(expectedParents, [&](auto&& emit) {
            idToIndex_.ForEachValue([&](const uint32_t idx) {
                const ProjectionEntry& e = entries_[idx];
                if (e.parentFrn != e.frn) {
                    emit(EntryKey{e.volumeRowId, e.parentFrn}, idx);
                }
            });
        });
    }
}

void Projection::InvalidateFilenameIndex() noexcept {
    filenameIndexValid_ = false;
    filenameTrigramTable_ = FlatHashMap<uint64_t, TrigramSpan, TrigramHash>{};
    std::vector<uint32_t>().swap(filenameTrigramCsr_);
    filenameTrigramCsrLivePostings_ = 0;
    filenameTrigramCsrLiveKeys_ = 0;
    filenameTrigramDynamic_.clear();
    filenameExceptionalEntries_.clear();
}

std::span<const uint32_t> Projection::FindTrigramPosting(const uint64_t trigram) const noexcept {
    const TrigramSpan* span = filenameTrigramTable_.find(trigram);
    if (span != nullptr && span->count != kTrigramMovedToDynamic) {
        return std::span<const uint32_t>(filenameTrigramCsr_.data() + span->offset, span->count);
    }
    const auto it = filenameTrigramDynamic_.find(trigram);
    if (it != filenameTrigramDynamic_.end()) {
        return std::span<const uint32_t>(it->second);
    }
    return {};
}

std::vector<uint32_t>* Projection::EnsureDynamicTrigramPosting(const uint64_t trigram,
                                                               const bool createIfMissing) {
    TrigramSpan* span = filenameTrigramTable_.find(trigram);
    if (span != nullptr && span->count != kTrigramMovedToDynamic) {
        auto& vec = filenameTrigramDynamic_[trigram];
        const uint32_t* begin = filenameTrigramCsr_.data() + span->offset;
        vec.assign(begin, begin + span->count);
        filenameTrigramCsrLivePostings_ -= span->count;
        --filenameTrigramCsrLiveKeys_;
        span->count = kTrigramMovedToDynamic;
        return &vec;
    }
    if (createIfMissing) {
        return &filenameTrigramDynamic_[trigram];
    }
    const auto it = filenameTrigramDynamic_.find(trigram);
    return it != filenameTrigramDynamic_.end() ? &it->second : nullptr;
}

void Projection::AddFilenameIndexEntry(const uint32_t index) {
    if (!filenameIndexValid_) return;
    try {
        const ProjectionEntry& entry = entries_[index];
        const std::u16string_view name = namePool_.Get(entry.nameId);
        if (!entry.nameIsAscii && NameNeedsExceptionalFallback(name)) {
            if (filenameIndexBuilding_) filenameExceptionalEntries_.push_back(index);
            else InsertSorted(filenameExceptionalEntries_, index);
        }
        uint64_t stackTrigrams[kStackTrigramCapacity];
        std::vector<uint64_t> heapTrigrams;
        const auto trigrams = ExtractUniqueTrigrams(name, stackTrigrams, kStackTrigramCapacity, heapTrigrams);
        for (const uint64_t trigram : trigrams) {
            auto* posting = EnsureDynamicTrigramPosting(trigram, true);
            if (filenameIndexBuilding_) posting->push_back(index);
            else InsertSorted(*posting, index);
        }
    } catch (...) {
        InvalidateFilenameIndex();
    }
}

void Projection::RemoveFilenameIndexEntry(const uint32_t index, const std::u16string_view name) {
    if (!filenameIndexValid_) return;
    try {
        // Must use the exact predicate AddFilenameIndexEntry used, or stale
        // exceptional entries would linger (or real ones get dropped).
        if (!IsAscii(name) && NameNeedsExceptionalFallback(name)) {
            EraseSorted(filenameExceptionalEntries_, index);
        }
        uint64_t stackTrigrams[kStackTrigramCapacity];
        std::vector<uint64_t> heapTrigrams;
        const auto trigrams = ExtractUniqueTrigrams(name, stackTrigrams, kStackTrigramCapacity, heapTrigrams);
        for (const uint64_t trigram : trigrams) {
            auto* posting = EnsureDynamicTrigramPosting(trigram, false);
            if (posting == nullptr) continue;
            EraseSorted(*posting, index);
            if (posting->empty()) filenameTrigramDynamic_.erase(trigram);
        }
    } catch (...) {
        InvalidateFilenameIndex();
    }
}

void Projection::RebuildFilenameIndex() {
    filenameTrigramTable_ = FlatHashMap<uint64_t, TrigramSpan, TrigramHash>{};
    std::vector<uint32_t>().swap(filenameTrigramCsr_);
    filenameTrigramCsrLivePostings_ = 0;
    filenameTrigramCsrLiveKeys_ = 0;
    filenameTrigramDynamic_.clear();
    filenameExceptionalEntries_.clear();
    filenameIndexValid_ = true;
    filenameIndexBuilding_ = true;
    try {
        // Collect ordered slots only when non-dense; when dense, slots 0..N-1
        // are already strictly increasing so CSR postings are naturally sorted
        // with zero std::sort calls.
        std::vector<uint32_t> sortedSlots;
        const bool isDense = denseIterationOrderValid_;
        if (!isDense) {
            sortedSlots.reserve(idToIndex_.size());
            idToIndex_.ForEachValue([&](const uint32_t idx) { sortedSlots.push_back(idx); });
            std::sort(sortedSlots.begin(), sortedSlots.end());
        }

        const size_t liveCount = isDense ? entries_.size() : sortedSlots.size();
        if (liveCount == 0) {
            filenameIndexBuilding_ = false;
            return;
        }

        uint64_t stackTrigrams[kStackTrigramCapacity];
        std::vector<uint64_t> heapTrigrams;
        // Rough estimate of distinct trigrams to avoid early rehashes without oversizing.
        filenameTrigramTable_.reserve((std::min)(liveCount, size_t{8192}));

        // Pass 1: count occurrences per trigram and record fold-exceptional slots.
        for (size_t i = 0; i < liveCount; ++i) {
            const uint32_t slotIdx = isDense ? static_cast<uint32_t>(i) : sortedSlots[i];
            const ProjectionEntry& entry = entries_[slotIdx];
            const std::u16string_view name = namePool_.Get(entry.nameId);
            if (!entry.nameIsAscii && NameNeedsExceptionalFallback(name)) {
                filenameExceptionalEntries_.push_back(slotIdx);
            }
            const auto trigrams = ExtractUniqueTrigrams(name, stackTrigrams, kStackTrigramCapacity, heapTrigrams);
            for (const uint64_t trigram : trigrams) {
                ++filenameTrigramTable_[trigram].count;
            }
        }

        // Prefix sum into one exact-size flat CSR posting buffer (zero slack).
        size_t totalPostings = 0;
        size_t distinctKeys = 0;
        filenameTrigramTable_.ForEachMutable([&](const uint64_t&, TrigramSpan& span) {
            if (totalPostings > (std::numeric_limits<uint32_t>::max)() - span.count) {
                throw std::length_error("Filename CSR posting count exceeded uint32_t");
            }
            span.offset = static_cast<uint32_t>(totalPostings);
            totalPostings += span.count;
            span.count = 0; // reset to serve as Pass 2 write cursor
            ++distinctKeys;
        });
        filenameTrigramCsr_.resize(totalPostings);

        // Pass 2: scatter slot indices in strictly ascending order -> sorted postings!
        for (size_t i = 0; i < liveCount; ++i) {
            const uint32_t slotIdx = isDense ? static_cast<uint32_t>(i) : sortedSlots[i];
            const std::u16string_view name = namePool_.Get(entries_[slotIdx].nameId);
            const auto trigrams = ExtractUniqueTrigrams(name, stackTrigrams, kStackTrigramCapacity, heapTrigrams);
            for (const uint64_t trigram : trigrams) {
                TrigramSpan* span = filenameTrigramTable_.find(trigram);
                filenameTrigramCsr_[span->offset + span->count++] = slotIdx;
            }
        }

        filenameTrigramCsrLivePostings_ = totalPostings;
        filenameTrigramCsrLiveKeys_ = distinctKeys;
    } catch (...) {
        InvalidateFilenameIndex();
    }
    filenameIndexBuilding_ = false;
}

void Projection::RemoveFromChildrenList(const EntryKey& parentKey, uint32_t index) {
    parentToChildren_.remove(parentKey, index);
}

void Projection::Upsert(VolumeRowId volumeRowId, const EntryRecord& record) {
    MaybeInjectTestingBadAlloc();
    const EntryKey key{volumeRowId, record.id};
    const uint32_t* pIndex = idToIndex_.find(key);
    if (pIndex != nullptr) {
        const uint32_t index = *pIndex;
        ProjectionEntry& entry = entries_[index];

        std::u16string oldName;
        if (filenameIndexValid_) {
            try {
                oldName = std::u16string(namePool_.Get(entry.nameId));
            } catch (...) {
                InvalidateFilenameIndex();
            }
        }
        const NameId nameId = namePool_.Intern(record.name);

        if (entry.parentFrn != record.parentId) {
            if (record.parentId != record.id) {
                parentToChildren_.insert(EntryKey{volumeRowId, record.parentId}, index);
            }
            RemoveFromChildrenList(EntryKey{volumeRowId, entry.parentFrn}, index);
        }

        const AsciiNameInfo nameInfo = InspectNameAscii(record.name);
        if (filenameIndexValid_) RemoveFilenameIndexEntry(index, oldName);
        entry.parentFrn = record.parentId;
        entry.nameId = nameId;
        entry.sizeBytes = record.sizeBytes;
        entry.allocatedSizeBytes = record.allocatedSizeBytes;
        entry.allocatedSizeKnown = record.allocatedSizeKnown;
        entry.creationTime = record.creationTime;
        entry.lastModifiedTime = record.lastModifiedTime;
        entry.lastAccessTime = record.lastAccessTime;
        entry.attributes = record.attributes;
        entry.nameAsciiLower = nameInfo.isAsciiLower;
        entry.nameIsAscii = nameInfo.isAscii;
        if (index >= nameCharMasks_.size()) {
            nameCharMasks_.resize(static_cast<size_t>(index) + 1, 0);
        }
        nameCharMasks_[index] = nameInfo.charMask;
        TouchIndex(index);
        AddFilenameIndexEntry(index);
        return;
    }

    const NameId nameId = namePool_.Intern(record.name);
    const AsciiNameInfo nameInfo = InspectNameAscii(record.name);
    ProjectionEntry entry;
    entry.volumeRowId = volumeRowId;
    entry.frn = record.id;
    entry.parentFrn = record.parentId;
    entry.nameId = nameId;
    entry.sizeBytes = record.sizeBytes;
    entry.allocatedSizeBytes = record.allocatedSizeBytes;
    entry.allocatedSizeKnown = record.allocatedSizeKnown;
    entry.creationTime = record.creationTime;
    entry.lastModifiedTime = record.lastModifiedTime;
    entry.lastAccessTime = record.lastAccessTime;
    entry.attributes = record.attributes;
    entry.nameAsciiLower = nameInfo.isAsciiLower;
    entry.nameIsAscii = nameInfo.isAscii;

    const bool reusedFreeSlot = !freeList_.empty();
    uint32_t index = 0;
    if (reusedFreeSlot) {
        index = freeList_.back();
    } else {
        index = static_cast<uint32_t>(entries_.size());
    }

    bool pushedEntry = false;
    bool poppedFreeSlot = false;
    bool insertedId = false;
    try {
        if (reusedFreeSlot) {
            freeList_.pop_back();
            poppedFreeSlot = true;
            entries_[index] = entry;
            ++structuralMutationCounter_;
        } else {
            entries_.push_back(entry);
            pushedEntry = true;
        }
        if (index >= lastAccessTimes_.size()) {
            lastAccessTimes_.resize(static_cast<size_t>(index) + 1, 0);
        }
        lastAccessTimes_[index] = 0;
        if (index >= nameCharMasks_.size()) {
            nameCharMasks_.resize(static_cast<size_t>(index) + 1, 0);
        }
        nameCharMasks_[index] = nameInfo.charMask;
        idToIndex_.insert(key, index);
        insertedId = true;
        if (record.parentId != record.id) {
            parentToChildren_.insert(EntryKey{volumeRowId, record.parentId}, index);
        }
    } catch (...) {
        if (insertedId) {
            idToIndex_.erase(key);
        }
        if (pushedEntry && !entries_.empty()) {
            entries_.pop_back();
            if (lastAccessTimes_.size() > entries_.size()) {
                lastAccessTimes_.resize(entries_.size());
            }
            if (nameCharMasks_.size() > entries_.size()) {
                nameCharMasks_.resize(entries_.size());
            }
        } else if (poppedFreeSlot) {
            if (index < lastAccessTimes_.size()) lastAccessTimes_[index] = 0;
            if (index < nameCharMasks_.size()) nameCharMasks_[index] = 0;
            // Re-pushing onto freeList_ never allocates because we just popped from it.
            freeList_.push_back(index);
        }
        throw;
    }

    denseIterationOrderValid_ = false;
    TouchIndex(index);
    AddFilenameIndexEntry(index);
}

void Projection::UpsertPartial(VolumeRowId volumeRowId, const EntryRecord& record,
                               const EntryFieldMask fields) {
    if (fields == kEntryFieldMaskAll) {
        Upsert(volumeRowId, record);
        return;
    }

    EntryRecord merged = record;
    const ProjectionEntry* existing = Find(volumeRowId, record.id);
    if (existing != nullptr) {
        merged.parentId = existing->parentFrn;
        merged.name = std::u16string(namePool_.Get(existing->nameId));
        merged.sizeBytes = existing->sizeBytes;
        merged.allocatedSizeBytes = existing->allocatedSizeBytes;
        merged.allocatedSizeKnown = existing->allocatedSizeKnown;
        merged.creationTime = existing->creationTime;
        merged.lastModifiedTime = existing->lastModifiedTime;
        merged.lastAccessTime = existing->lastAccessTime;
        merged.attributes = existing->attributes;
    }

    if (HasEntryField(fields, kEntryFieldParentId)) merged.parentId = record.parentId;
    if (HasEntryField(fields, kEntryFieldName)) merged.name = record.name;
    if (HasEntryField(fields, kEntryFieldSizeBytes)) merged.sizeBytes = record.sizeBytes;
    if (HasEntryField(fields, kEntryFieldAllocatedSizeBytes)) {
        // allocated-size-storage-accuracy D5: authoritative only when the
        // bit is present; absence preserves the previous value (and known
        // state) above -- a partial update never erases a known allocated
        // size with a fabricated zero.
        merged.allocatedSizeBytes = record.allocatedSizeBytes;
        merged.allocatedSizeKnown = record.allocatedSizeKnown;
    }
    if (HasEntryField(fields, kEntryFieldCreationTime)) merged.creationTime = record.creationTime;
    if (HasEntryField(fields, kEntryFieldLastModifiedTime)) merged.lastModifiedTime = record.lastModifiedTime;
    if (HasEntryField(fields, kEntryFieldLastAccessTime)) merged.lastAccessTime = record.lastAccessTime;
    if (HasEntryField(fields, kEntryFieldAttributes)) merged.attributes = record.attributes;

    if (!HasEntryField(fields, kEntryFieldParentId) && existing == nullptr) {
        merged.parentId = FileId{};
    }
    if (!HasEntryField(fields, kEntryFieldName) && existing == nullptr) {
        merged.name.clear();
    }
    if (!HasEntryField(fields, kEntryFieldSizeBytes) && existing == nullptr) {
        merged.sizeBytes = 0;
    }
    if (!HasEntryField(fields, kEntryFieldAllocatedSizeBytes) && existing == nullptr) {
        merged.allocatedSizeBytes = 0;
        merged.allocatedSizeKnown = false; // unknown, not zero -- zero is a valid size
    }
    if (!HasEntryField(fields, kEntryFieldCreationTime) && existing == nullptr) {
        merged.creationTime = 0;
    }
    if (!HasEntryField(fields, kEntryFieldLastModifiedTime) && existing == nullptr) {
        merged.lastModifiedTime = 0;
    }
    if (!HasEntryField(fields, kEntryFieldLastAccessTime) && existing == nullptr) {
        merged.lastAccessTime = 0;
    }
    if (!HasEntryField(fields, kEntryFieldAttributes) && existing == nullptr) {
        merged.attributes = 0;
    }

    Upsert(volumeRowId, merged);
}

void Projection::Remove(VolumeRowId volumeRowId, FileId frn) {
    const EntryKey key{volumeRowId, frn};
    const uint32_t* pIndex = idToIndex_.find(key);
    if (pIndex == nullptr) {
        return;
    }
#ifdef FF_INDEXSTORE_TESTING
    // large-index-lifecycle-and-search-scalability 4.2: isolation-matrix
    // modes skip exactly one kind of per-entry maintenance; production
    // builds compile both checks to constant false (see header seam).
    const bool skipFilenameMaintenance =
        removalMaintenanceMode_ == RemovalMaintenanceMode::SkipFilenameMaintenance ||
        removalMaintenanceMode_ == RemovalMaintenanceMode::SkipBoth;
    const bool skipChildUnlink =
        removalMaintenanceMode_ == RemovalMaintenanceMode::SkipChildUnlink ||
        removalMaintenanceMode_ == RemovalMaintenanceMode::SkipBoth;
#else
    constexpr bool skipFilenameMaintenance = false;
    constexpr bool skipChildUnlink = false;
#endif
    denseIterationOrderValid_ = false;
    ++structuralMutationCounter_;
    const uint32_t index = *pIndex;
    if (!skipFilenameMaintenance) {
        RemoveFilenameIndexEntry(index, namePool_.Get(entries_[index].nameId));
    }
    if (!skipChildUnlink) {
        RemoveFromChildrenList(EntryKey{volumeRowId, entries_[index].parentFrn}, index);
    }
    idToIndex_.erase(key);
    if (index < lastAccessTimes_.size()) lastAccessTimes_[index] = 0;
    if (index < nameCharMasks_.size()) nameCharMasks_[index] = 0;
    freeList_.push_back(index);
    // entries_[index] itself is left in place (tombstoned) -- nothing
    // reachable via idToIndex_/parentToChildren_ points at it anymore, and
    // it will be overwritten the next time freeList_ hands its index back
    // out in Upsert.
}

void Projection::RemoveVolume(VolumeRowId volumeRowId, bool keepFilenameIndexCurrent) {
    // Collect first, then remove: Remove() mutates idToIndex_, so it can't
    // run while iterating it.
    std::vector<FileId> frns;
    for (const auto& pair : idToIndex_) {
        if (pair.first.volumeRowId == volumeRowId) {
            frns.push_back(pair.first.frn);
        }
    }
    RemoveBatch(volumeRowId, frns, keepFilenameIndexCurrent);
}

void Projection::RemoveBatch(VolumeRowId volumeRowId, const std::vector<FileId>& frns,
                             bool keepFilenameIndexCurrent) {
    if (frns.empty()) return;
    // large-index-lifecycle-and-search-scalability 4.4: per-entry trigram
    // removal is an O(posting-length) sorted-vector erase, so removing a
    // large batch entry-by-entry is quadratic in the accelerator's posting
    // sizes (measured: 12,983 ms to remove 200k shared-name rows vs 44.8 ms
    // with the per-entry accelerator work skipped -- 99.7% of removal cost).
    // For large batches drop the accelerator wholesale (O(1)) and let the
    // caller either rebuild it once here (keepFilenameIndexCurrent, O(N)) or
    // rebuild it as part of an enclosing bulk operation. Child unlink, id-map
    // erase and free-list maintenance stay per entry: they are O(1) each
    // (measured residual below 0.7 us/row) and preserve exact removal semantics.
    const bool wasValid = filenameIndexValid_;
    const bool bulk = frns.size() > kPerEntryFilenameRemovalThreshold;
    if (bulk && wasValid) {
        InvalidateFilenameIndex();
    }
    for (const FileId& frn : frns) {
        Remove(volumeRowId, frn);
    }
    if (bulk && wasValid && keepFilenameIndexCurrent) {
        RebuildFilenameIndex();
    }
    // large-index-lifecycle-and-search-scalability review-lane C Finding 5:
    // keep=false must leave the accelerator invalidated regardless of batch
    // size (the small per-entry path kept it valid, contradicting the
    // contract).
    if (!keepFilenameIndexCurrent) {
        InvalidateFilenameIndex();
    }
}

const ProjectionEntry* Projection::Find(VolumeRowId volumeRowId, FileId frn) const {
    const EntryKey key{volumeRowId, frn};
    const uint32_t* pIndex = idToIndex_.find(key);
    if (pIndex != nullptr) TouchIndex(*pIndex);
    return pIndex ? &entries_[*pIndex] : nullptr;
}

const ProjectionEntry* Projection::FindNoTouch(VolumeRowId volumeRowId, FileId frn) const noexcept {
    const uint32_t* pIndex = idToIndex_.find(EntryKey{volumeRowId, frn});
    return pIndex ? &entries_[*pIndex] : nullptr;
}

ProjectionEntryCursor::ProjectionEntryCursor(const Projection& projection)
    : projection_(&projection), dense_(projection.denseIterationOrderValid_),
      iterator_(dense_ ? EntryMap::Iterator{} : projection.idToIndex_.begin()),
      entriesData_(projection.entries_.data()),
      mapBuckets_(projection.idToIndex_.bucket_count()),
      structuralMutationCounter_(projection.structuralMutationCounter_) {}

bool ProjectionEntryCursor::Stale() const noexcept {
    if (projection_ == nullptr) return false;
    // large-index-lifecycle-and-search-scalability review-lane C Finding 2:
    // entries_ reallocation/reorder, flat-table growth, or slot tombstoning
    // disturbs the layout under the iterator, which would silently skip rows
    // or expose tombstoned slots. In-place updates and appends within reserved
    // capacity leave these markers untouched.
    return projection_->entries_.data() != entriesData_ ||
           projection_->idToIndex_.bucket_count() != mapBuckets_ ||
           projection_->structuralMutationCounter_ != structuralMutationCounter_;
}

bool ProjectionEntryCursor::NextWithIndex(const ProjectionEntry*& entry, uint32_t& outSlotIndex) {
    entry = nullptr;
    outSlotIndex = 0;
    if (projection_ == nullptr) return false;
    if (Stale()) return false;
    if (dense_) {
        if (denseIndex_ >= projection_->entries_.size()) return false;
        const uint32_t index = static_cast<uint32_t>(denseIndex_++);
        currentSlotIndex_ = index;
        outSlotIndex = index;
        entry = &projection_->entries_[index];
        return true;
    }
    if (!(iterator_ != projection_->idToIndex_.end())) return false;
    const auto [key, index] = *iterator_;
    (void)key;
    ++iterator_;
    currentSlotIndex_ = index;
    outSlotIndex = index;
    entry = &projection_->entries_[index];
    return true;
}

bool ProjectionEntryCursor::Next(const ProjectionEntry*& entry) {
    uint32_t unusedSlot = 0;
    return NextWithIndex(entry, unusedSlot);
}

ProjectionEntryCursor Projection::BeginEntryCursor() const {
    return ProjectionEntryCursor(*this);
}

std::optional<std::vector<uint32_t>> Projection::FilenameCandidateIndices(
    const std::u16string_view foldedNeedle, const size_t maximumCandidates) const {
    if (!filenameIndexValid_ || foldedNeedle.empty() || !IsAscii(foldedNeedle)) {
        return std::nullopt;
    }
    const std::u16string single(foldedNeedle);
    return FilenameCandidateIndices(std::span<const std::u16string>(&single, 1), maximumCandidates);
}

std::optional<std::vector<uint32_t>> Projection::FilenameCandidateIndices(
    const std::span<const std::u16string> foldedNeedles, const size_t maximumCandidates) const {
    if (!filenameIndexValid_ || foldedNeedles.empty()) {
        return std::nullopt;
    }
    try {
        std::vector<uint64_t> trigrams;
        uint64_t shortCharMask = 0;
        bool hasShortNeedle = false;
        uint64_t stackTrigrams[kStackTrigramCapacity];
        std::vector<uint64_t> heapTrigrams;
        for (const auto& needle : foldedNeedles) {
            if (needle.empty() || !IsAscii(needle)) continue;
            if (needle.size() >= 3) {
                const auto termTrigrams = ExtractUniqueTrigrams(
                    needle, stackTrigrams, kStackTrigramCapacity, heapTrigrams);
                trigrams.insert(trigrams.end(), termTrigrams.begin(), termTrigrams.end());
            } else {
                shortCharMask |= ComputeAsciiFoldCharMask(needle);
                hasShortNeedle = true;
            }
        }
        if (trigrams.empty() && !hasShortNeedle) {
            return std::nullopt;
        }

        std::vector<uint32_t> result;
        if (!trigrams.empty()) {
            std::sort(trigrams.begin(), trigrams.end());
            trigrams.erase(std::unique(trigrams.begin(), trigrams.end()), trigrams.end());

            std::vector<std::span<const uint32_t>> postings;
            postings.reserve(trigrams.size());
            bool anyTrigramMissing = false;
            for (const uint64_t trigram : trigrams) {
                const auto posting = FindTrigramPosting(trigram);
                if (posting.empty()) {
                    // One missing needle trigram proves no row can match through
                    // its ASCII fold -- candidate set is the exceptional merge
                    // of an empty intersection.
                    anyTrigramMissing = true;
                    break;
                }
                postings.push_back(posting);
            }
            if (!anyTrigramMissing && !postings.empty()) {
                std::sort(postings.begin(), postings.end(), [](const auto left, const auto right) {
                    return left.size() < right.size();
                });
                // Phase 1 Track 1A: intersect postings across ALL trigrams
                // (smallest posting first, aborting immediately if empty) BEFORE
                // enforcing maximumCandidates. Only the FINAL pass applies
                // shortCharMask and early-aborts when result.size() > maximumCandidates.
                if (postings.size() == 1) {
                    const auto onlyPosting = postings.front();
                    if (!hasShortNeedle) {
                        if (maximumCandidates != 0 && onlyPosting.size() > maximumCandidates) {
                            return std::nullopt;
                        }
                        result.assign(onlyPosting.begin(), onlyPosting.end());
                    } else {
                        for (const uint32_t slot : onlyPosting) {
                            if (slot < nameCharMasks_.size() &&
                                (nameCharMasks_[slot] & shortCharMask) == shortCharMask) {
                                result.push_back(slot);
                                if (maximumCandidates != 0 && result.size() > maximumCandidates) {
                                    return std::nullopt;
                                }
                            }
                        }
                    }
                } else {
                    const bool isFinalFirst = (postings.size() == 2);
                    if (!IntersectSortedSpans(postings[0], postings[1], result,
                                              isFinalFirst && hasShortNeedle ? shortCharMask : 0,
                                              nameCharMasks_,
                                              isFinalFirst ? maximumCandidates : 0)) {
                        return std::nullopt;
                    }
                    std::vector<uint32_t> scratch;
                    for (size_t index = 2; index < postings.size() && !result.empty(); ++index) {
                        const bool isFinal = (index + 1 == postings.size());
                        if (!IntersectSortedSpans(std::span<const uint32_t>(result), postings[index],
                                                  scratch,
                                                  isFinal && hasShortNeedle ? shortCharMask : 0,
                                                  nameCharMasks_,
                                                  isFinal ? maximumCandidates : 0)) {
                            return std::nullopt;
                        }
                        result.swap(scratch);
                    }
                }
            }
            if (maximumCandidates != 0 && result.size() > maximumCandidates) {
                return std::nullopt;
            }
        } else {
            // Pure 1-2 char ASCII query: linear scan over the compact per-slot
            // charMask64 array (tombstoned slots have mask 0 and never match
            // any non-zero needle mask), bailing early if maximumCandidates is
            // exceeded. Slots are emitted in ascending order for set_union.
            for (uint32_t slot = 0; slot < static_cast<uint32_t>(nameCharMasks_.size()); ++slot) {
                if ((nameCharMasks_[slot] & shortCharMask) == shortCharMask) {
                    result.push_back(slot);
                    if (maximumCandidates != 0 && result.size() > maximumCandidates) {
                        return std::nullopt;
                    }
                }
            }
        }
        // large-index-lifecycle-and-search-scalability 6.3 + review-
        // remediation (P2-A): the candidate set is the posting intersection
        // MERGED with the fold-exceptional rows. For a name that contains no
        // exceptional unit, a canonical match keeps its aligned span entirely
        // ASCII (a non-ASCII unit there would have to fold to the aligned
        // ASCII needle unit -- which is exactly what makes it exceptional),
        // so the span's ASCII-folded trigrams / charMask64 bits are present
        // and the prefilter already retains the row.
        // Every remaining canonical match goes through a non-ASCII unit the
        // HOST ordinal table equates with ASCII (or a surrogate), i.e. an
        // exceptional name -- retained by this merge. The pre-6.3 code unioned
        // ALL non-ASCII rows, which added non-exceptional false positives and
        // at any Unicode population above the caller's cap forced every lookup
        // to nullopt (the accelerator was unusable at 200k+ rows).
        // CanonicalMatches(query) is therefore a subset of this candidate set
        // for every host ordinal table; false positives here are verified away
        // by the authoritative canonical matcher.
        if (!filenameExceptionalEntries_.empty()) {
            const size_t maximumSize = (std::numeric_limits<size_t>::max)();
            const size_t exceptionalCount = filenameExceptionalEntries_.size();
            const size_t combinedSize = exceptionalCount > maximumSize - result.size()
                ? maximumSize : result.size() + exceptionalCount;
            std::vector<uint32_t> merged;
            merged.reserve(maximumCandidates == 0 ? combinedSize
                : (std::min)(maximumCandidates == maximumSize ? maximumSize : maximumCandidates + 1,
                             combinedSize));
            std::set_union(result.begin(), result.end(), filenameExceptionalEntries_.begin(),
                           filenameExceptionalEntries_.end(), std::back_inserter(merged));
            if (maximumCandidates != 0 && merged.size() > maximumCandidates) {
                return std::nullopt;
            }
            return merged;
        }
        return result;
    } catch (...) {
        // The index is an accelerator only. A transient allocation failure in
        // candidate materialization must leave the canonical scan available.
        return std::nullopt;
    }
}

std::span<const uint32_t> Projection::ChildIndices(VolumeRowId volumeRowId, FileId parentFrn) const {
    const EntryKey key{volumeRowId, parentFrn};
    const uint32_t* index = idToIndex_.find(key);
    if (index != nullptr) TouchIndex(*index);
    return parentToChildren_.find(key);
}

std::optional<Projection::FolderAggregate> Projection::GetFolderAggregate(VolumeRowId volumeRowId, FileId parentFrn) const {
    FolderAggregate result = {0, 0};
    const ProjectionEntry* root = Find(volumeRowId, parentFrn);
    if (root == nullptr) {
        return std::nullopt;
    }

    std::vector<std::pair<FileId, size_t>> stack;
    stack.emplace_back(parentFrn, 0);
    std::unordered_set<EntryKey, EntryKeyHash> visited;
    visited.insert(EntryKey{volumeRowId, parentFrn});

    // allocated-size-storage-accuracy D7: checked, saturating addition --
    // a representationally impossible total must not wrap into a
    // plausible-looking number; on saturation the aggregate is marked
    // incomplete instead.
    const auto saturatingAdd = [](uint64_t& destination, uint64_t value, bool& overflowed) {
        if (std::numeric_limits<uint64_t>::max() - destination < value) {
            destination = std::numeric_limits<uint64_t>::max();
            overflowed = true;
            return;
        }
        destination += value;
    };

    bool overflowed = false;
    bool cycleOrDepthExceeded = false;
    while (!stack.empty()) {
        const auto [current, depth] = stack.back();
        stack.pop_back();

        auto children = ChildIndices(volumeRowId, current);
        for (uint32_t childIndex : children) {
            const auto& child = EntryAt(childIndex);
            if (!visited.insert(EntryKey{volumeRowId, child.frn}).second) {
                cycleOrDepthExceeded = true;
                continue;
            }
            ++result.itemCount;
            saturatingAdd(result.totalSizeBytes, child.sizeBytes, overflowed);
            ++result.allocatedBytesTotalCount;
            if (child.allocatedSizeKnown) {
                saturatingAdd(result.totalAllocatedSizeBytes, child.allocatedSizeBytes, overflowed);
                ++result.allocatedBytesKnownCount;
            }
            if ((child.attributes & kFileAttributeDirectory) != 0) {
                if (depth + 1 >= kMaxProjectionPathDepth) {
                    cycleOrDepthExceeded = true;
                } else {
                    stack.emplace_back(child.frn, depth + 1);
                }
            }
        }
    }

    // Complete only when every descendant's allocated size is known, no sum
    // saturated, and no parent-child cycle or depth cap truncated the walk.
    result.truncatedOrOverflowed = overflowed || cycleOrDepthExceeded;
    result.complete = !result.truncatedOrOverflowed
        && result.allocatedBytesKnownCount == result.allocatedBytesTotalCount;
    return result;
}

Projection::PathResult Projection::ReconstructPath(VolumeRowId volumeRowId, FileId frn) const {
    return ReconstructPathUntil(volumeRowId, frn, {});
}

Projection::PathResult Projection::ReconstructPathUntil(
    VolumeRowId volumeRowId, FileId frn, const std::function<bool()>& cancelled) const {
    PathResult result;
    constexpr size_t kStackDepth = 64;
    NameId stackParts[kStackDepth];
    FileId stackVisited[kStackDepth];
    size_t stackCount = 0;
    std::vector<NameId> heapParts;
    std::unordered_set<EntryKey, EntryKeyHash> heapVisited;
    bool spilled = false;
    size_t totalChars = 0;

    FileId current = frn;
    for (size_t depth = 0; depth < kMaxProjectionPathDepth; ++depth) {
        if (cancelled && cancelled()) break;
        if (!spilled) {
            bool seen = false;
            for (size_t i = 0; i < stackCount; ++i) {
                if (stackVisited[i] == current) {
                    seen = true;
                    break;
                }
            }
            if (seen) break;
        } else {
            if (!heapVisited.insert(EntryKey{volumeRowId, current}).second) {
                break;
            }
        }

        const ProjectionEntry* entry = Find(volumeRowId, current);
        if (entry == nullptr) {
            break; // dangling/unknown parent -- stop, incomplete
        }
        const auto nameView = namePool_.Get(entry->nameId);
        if (totalChars > 0) ++totalChars; // separator
        totalChars += nameView.size();

        if (!spilled) {
            if (stackCount < kStackDepth) {
                stackVisited[stackCount] = current;
                stackParts[stackCount] = entry->nameId;
                ++stackCount;
            } else {
                spilled = true;
                heapParts.assign(stackParts, stackParts + stackCount);
                heapVisited.reserve(kStackDepth * 2);
                for (size_t i = 0; i < stackCount; ++i) {
                    heapVisited.insert(EntryKey{volumeRowId, stackVisited[i]});
                }
                heapVisited.insert(EntryKey{volumeRowId, current});
                heapParts.push_back(entry->nameId);
            }
        } else {
            heapParts.push_back(entry->nameId);
        }

        if (entry->parentFrn == current) {
            // Self-referential parent: the volume root (NTFS record 5's
            // parent reference is itself) -- walk terminates successfully.
            result.reachedRoot = true;
            break;
        }
        current = entry->parentFrn;
    }

    result.path.reserve(totalChars);
    const NameId* partsData = spilled ? heapParts.data() : stackParts;
    const size_t partsCount = spilled ? heapParts.size() : stackCount;
    for (size_t idx = partsCount; idx > 0; --idx) {
        if (cancelled && cancelled()) {
            result.reachedRoot = false;
            break;
        }
        if (!result.path.empty()) {
            result.path.push_back(u'\\');
        }
        const auto name = namePool_.Get(partsData[idx - 1]);
        result.path.append(name.data(), name.size());
    }
    return result;
}

void Projection::AppendDuringBulkRebuild(VolumeRowId volumeRowId, const EntryRecord& record) {
    MaybeInjectTestingBadAlloc();
    const NameId nameId = namePool_.Intern(record.name);
    const AsciiNameInfo nameInfo = InspectNameAscii(record.name);
    ProjectionEntry entry;
    entry.volumeRowId = volumeRowId;
    entry.frn = record.id;
    entry.parentFrn = record.parentId;
    entry.sizeBytes = record.sizeBytes;
    entry.allocatedSizeBytes = record.allocatedSizeBytes;
    entry.creationTime = record.creationTime;
    entry.lastModifiedTime = record.lastModifiedTime;
    entry.lastAccessTime = record.lastAccessTime;
    entry.nameId = nameId;
    entry.attributes = record.attributes;
    entry.allocatedSizeKnown = record.allocatedSizeKnown;
    entry.nameAsciiLower = nameInfo.isAsciiLower;
    entry.nameIsAscii = nameInfo.isAscii;

    const EntryKey key{volumeRowId, record.id};
    const bool reusedFreeSlot = !freeList_.empty();
    const uint32_t index = reusedFreeSlot ? freeList_.back() : static_cast<uint32_t>(entries_.size());
    bool pushedEntry = false;
    bool poppedFreeSlot = false;
    try {
        if (reusedFreeSlot) {
            freeList_.pop_back();
            poppedFreeSlot = true;
            entries_[index] = entry;
            ++structuralMutationCounter_;
        } else {
            entries_.push_back(entry);
            pushedEntry = true;
        }
        if (index >= lastAccessTimes_.size()) {
            lastAccessTimes_.resize(static_cast<size_t>(index) + 1, 0);
        }
        lastAccessTimes_[index] = 0;
        if (index >= nameCharMasks_.size()) {
            nameCharMasks_.resize(static_cast<size_t>(index) + 1, 0);
        }
        nameCharMasks_[index] = nameInfo.charMask;
        idToIndex_.insert(key, index);
    } catch (...) {
        if (pushedEntry && !entries_.empty()) {
            entries_.pop_back();
            if (lastAccessTimes_.size() > entries_.size()) lastAccessTimes_.resize(entries_.size());
            if (nameCharMasks_.size() > entries_.size()) nameCharMasks_.resize(entries_.size());
        } else if (poppedFreeSlot) {
            if (index < lastAccessTimes_.size()) lastAccessTimes_[index] = 0;
            if (index < nameCharMasks_.size()) nameCharMasks_[index] = 0;
            freeList_.push_back(index);
        }
        throw;
    }
    TouchIndex(index);
}

bool Projection::RebuildVolumeFromStore(Store& store, VolumeRowId volumeRowId, uint64_t expectedEntryCount) {
    // RAII guard ensures enforcingMemoryLimit_ is always restored even if an
    // allocation failure throws out of Reserve, CompactStorage, or post-steps.
    ScopedBoolRestore restoreEnforcing(enforcingMemoryLimit_, false);

    // Mark the volume cold before mutating anything so any std::bad_alloc in
    // Reserve/stream/post-steps leaves it cleanly marked cold without needing
    // a new hash-node allocation in the catch block.
    evictedVolumes_.insert(volumeRowId);

    const auto cleanupToCold = [&]() noexcept {
        InvalidateFilenameIndex();
        try {
            RemoveVolume(volumeRowId, false);
            CompactStorage();
        } catch (...) {
            // Best-effort in-place cleanup if even compaction ran out of memory:
            // drop this volume's keys from idToIndex_ so no partial hot rows remain.
            denseIterationOrderValid_ = false;
            ++structuralMutationCounter_;
            try {
                RemoveVolume(volumeRowId, false);
            } catch (...) {
            }
        }
    };

    try {
        bool volumePresent = false;
        idToIndex_.ForEach([&](const EntryKey& key, const uint32_t) {
            if (key.volumeRowId == volumeRowId) volumePresent = true;
        });
        if (volumePresent) {
            RemoveVolume(volumeRowId, false);
            CompactStorage();
        }
        denseIterationOrderValid_ = false;
        InvalidateFilenameIndex();

        const size_t lowWatermark = maximumMemoryBytes_ - maximumMemoryBytes_ / 5;
        const size_t reserveCapRows = (lowWatermark / 2) / sizeof(ProjectionEntry);
        Reserve(EntryCount() + (std::min)(expectedEntryCount, reserveCapRows));

        bool streamed = false;
        bool fitViolation = false;
        constexpr size_t kFitCheckIntervalRows = 4096;
        size_t streamedRows = 0;
        // Defer parent->children construction to one O(N) CSR pass after
        // streaming (avoids O(D^2) interleaved slice relocations and dead slots).
        parentToChildren_.clear();
        streamed = store.ForEachEntryUntil(volumeRowId, [&](const EntryRecord& record) {
            AppendDuringBulkRebuild(volumeRowId, record);
            ++streamedRows;
            if (streamedRows % kFitCheckIntervalRows == 0 &&
                EstimatedMemoryBytes() + streamedRows * sizeof(uint32_t) > lowWatermark) {
                fitViolation = true;
                return false; // bounded early stop: abort at the watermark
            }
            return true;
        });
        if (streamed && !fitViolation) {
            CompactEntriesForIterationOrder();
            RebuildParentChildrenFromLive();
            if (EstimatedMemoryBytes() > lowWatermark) {
                fitViolation = true;
            }
        }
        if (!streamed || fitViolation) {
            cleanupToCold();
            enforcingMemoryLimit_ = restoreEnforcing.saved;
            try {
                EnforceMemoryLimit();
            } catch (...) {
            }
            return false;
        }
        if (!bulkScanActive_) {
            RebuildFilenameIndex();
        }
        ShrinkBulkRebuildCapacity();
        evictedVolumes_.erase(volumeRowId);
    } catch (...) {
        cleanupToCold();
        enforcingMemoryLimit_ = restoreEnforcing.saved;
        try {
            EnforceMemoryLimit();
        } catch (...) {
        }
        return false;
    }

    enforcingMemoryLimit_ = restoreEnforcing.saved;
    try {
        EnforceMemoryLimit();
    } catch (...) {
        MarkVolumeCold(volumeRowId);
        return false;
    }
    return !NeedsReload(volumeRowId);
}

bool Projection::CanReloadVolumeWithinBudget(const uint64_t expectedEntryCount) const noexcept {
    const size_t lowWatermark = LowWatermarkBytes();
    const size_t currentBytes = EstimatedMemoryBytes();
    if (currentBytes >= lowWatermark) {
        return false;
    }
    if (expectedEntryCount == 0) {
        return true;
    }
    constexpr size_t kMinBytesPerEntry =
        sizeof(ProjectionEntry) + sizeof(uint64_t) + sizeof(uint64_t) + sizeof(EntryKey) + sizeof(uint32_t) + 16;
    const size_t headroom = lowWatermark - currentBytes;
    return expectedEntryCount <= static_cast<uint64_t>(headroom / kMinBytesPerEntry);
}

void Projection::ShrinkBulkRebuildCapacity() {
    // Release slack only when it is material. A single-volume reload into a
    // projection that is already near its live size must not pay a
    // reallocation to return a few bytes, and repeated reloads must not
    // thrash the allocator.
    constexpr size_t kMaterialSlackBytes = 256 * 1024;
    size_t slackBytes = namePool_.GrowthSlackBytes();
    // Reclaimable child-array bytes are capacity minus the array's length
    // (shrink_to_fit reduces capacity to size); live links are a different
    // quantity and would overstate the slack when stale copies are present.
    slackBytes += parentToChildren_.ChildCapacityBytes()
        - parentToChildren_.ChildLinkCount() * sizeof(uint32_t);
    slackBytes += filenameExceptionalEntries_.capacity() * sizeof(uint32_t)
        - filenameExceptionalEntries_.size() * sizeof(uint32_t);
    slackBytes += (nameCharMasks_.capacity() - nameCharMasks_.size()) * sizeof(uint64_t);
    slackBytes += (filenameTrigramCsr_.capacity() - filenameTrigramCsr_.size()) * sizeof(uint32_t);
    for (const auto& [trigram, posting] : filenameTrigramDynamic_) {
        (void)trigram;
        slackBytes += (posting.capacity() - posting.size()) * sizeof(uint32_t);
    }
    if (slackBytes < kMaterialSlackBytes) return;

    namePool_.ShrinkToFit();
    parentToChildren_.ShrinkToFit();
    filenameExceptionalEntries_.shrink_to_fit();
    nameCharMasks_.shrink_to_fit();
    filenameTrigramCsr_.shrink_to_fit();
    for (auto& [trigram, posting] : filenameTrigramDynamic_) {
        (void)trigram;
        posting.shrink_to_fit();
    }
}

} // namespace ffindexstore
