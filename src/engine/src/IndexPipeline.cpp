#include "IndexPipeline.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cwctype>
#include <deque>
#include <limits>
#include <new>
#include <thread>
#include <utility>
#ifdef FF_INGESTION_PROFILE
#include <cstdio>
#endif

#include "ffprotocol/Diagnostics.h"
#include "ffsearch/Path.h"
#include "VolumeIdentity.h"

namespace ffengine {

namespace {

// $STANDARD_INFORMATION never sets this, but VolumeScanner.cpp/
// MftParser.cpp already merge the record header's own directory flag in
// on the service side (see MftParser.cpp), so this is just the plain
// Win32 attribute bit to test against here.
constexpr uint32_t kFileAttributeDirectory = 0x00000010;
// winioctl.h's USN_REASON_FILE_DELETE -- redeclared here rather than
// pulled in via windows.h so this file (like the rest of ffindexstore/
// IndexPipeline) stays free of a direct Win32 dependency.
constexpr uint32_t kUsnReasonFileDelete = 0x00000200;

// Projection/EntryRecord use std::u16string (portable, matches the wire
// protocol's own char16_t records) while SnapshotFormat.h -- consumed
// only from Windows engine code -- uses std::wstring. On Windows both are
// 16-bit UTF-16 code units; reinterpret-based range construction lets the
// string traits perform one bulk copy instead of a per-code-unit loop.
// This runs for every candidate row of every search chunk while holding the
// pipeline mutex, so the copy strategy is lock-hold-time sensitive.
std::wstring ToWString(std::u16string_view text) {
    return std::wstring(reinterpret_cast<const wchar_t*>(text.data()), text.size());
}

std::u16string ToU16String(std::wstring_view text) {
    return std::u16string(reinterpret_cast<const char16_t*>(text.data()), text.size());
}

std::wstring NormalizeVolumePrefix(std::wstring value) {
    if (value.size() < 2 || value[1] != L':') {
        return {};
    }
    value.resize(2);
    value[0] = static_cast<wchar_t>(towupper(value[0]));
    return value;
}

// Single-walk parent folder reconstruction: walks parentFrn -> root once
// using FindNoTouch and stack buffers (spilling to heap only above depth 64),
// omitting the synthetic volume root name and formatting directly with prefix.
bool ReconstructParentFolderNoRoot(const ffindexstore::Projection& projection,
                                   ffindexstore::VolumeRowId volumeId,
                                   ffindexstore::FileId parentFrn,
                                   std::wstring_view prefix,
                                   std::wstring& outFolder,
                                   const std::function<bool()>& cancelled = {}) {
    constexpr size_t kStackDepth = 64;
    constexpr size_t kMaxWalkDepth = 4096;
    ffindexstore::NameId stackParts[kStackDepth];
    ffindexstore::FileId stackVisited[kStackDepth];
    size_t stackCount = 0;
    std::vector<ffindexstore::NameId> heapParts;
    std::unordered_set<ffindexstore::EntryKey, ffindexstore::EntryKeyHash> heapVisited;
    bool spilled = false;
    bool reachedRoot = false;
    size_t totalChars = prefix.size();

    ffindexstore::FileId current = parentFrn;
    for (size_t depth = 0; depth < kMaxWalkDepth; ++depth) {
        if (cancelled && cancelled()) return false;
        if (!spilled) {
            bool seen = false;
            for (size_t i = 0; i < stackCount; ++i) {
                if (stackVisited[i] == current) {
                    seen = true;
                    break;
                }
            }
            if (seen) return false;
        } else {
            if (!heapVisited.insert(ffindexstore::EntryKey{volumeId, current}).second) {
                return false;
            }
        }

        const auto* cur = projection.FindNoTouch(volumeId, current);
        if (cur == nullptr) return false;
        if (cur->parentFrn == cur->frn) {
            reachedRoot = true;
            break;
        }
        const auto seg = projection.Names().Get(cur->nameId);
        totalChars += 1 + seg.size();
        if (!spilled) {
            if (stackCount < kStackDepth) {
                stackVisited[stackCount] = current;
                stackParts[stackCount] = cur->nameId;
                ++stackCount;
            } else {
                spilled = true;
                heapParts.assign(stackParts, stackParts + stackCount);
                heapVisited.reserve(kStackDepth * 2);
                for (size_t i = 0; i < stackCount; ++i) {
                    heapVisited.insert(ffindexstore::EntryKey{volumeId, stackVisited[i]});
                }
                heapVisited.insert(ffindexstore::EntryKey{volumeId, current});
                heapParts.push_back(cur->nameId);
            }
        } else {
            heapParts.push_back(cur->nameId);
        }
        current = cur->parentFrn;
    }

    if (!reachedRoot) return false;
    const ffindexstore::NameId* partsData = spilled ? heapParts.data() : stackParts;
    const size_t partsCount = spilled ? heapParts.size() : stackCount;

    outFolder.clear();
    if (partsCount == 0) {
        outFolder.reserve(prefix.size() + 1);
        outFolder.append(prefix);
        outFolder.push_back(L'\\');
        return true;
    }
    outFolder.reserve(totalChars);
    outFolder.append(prefix);
    for (size_t idx = partsCount; idx > 0; --idx) {
        const auto seg = projection.Names().Get(partsData[idx - 1]);
        outFolder.push_back(L'\\');
        outFolder.append(reinterpret_cast<const wchar_t*>(seg.data()), seg.size());
    }
    return true;
}

// nonblocking-indexed-read-plane 4.3: durable parent-chain materialization
// never touches the writer connection and never requires the pipeline mutex.
bool MaterializeCandidateFolderDurable(
    ffindexstore::StoreReadSession& readSession,
    const std::unordered_map<ffindexstore::VolumeRowId, std::wstring>& prefixes,
    ffsearch::Candidate& candidate, const std::function<bool()>& cancelled = {}) {
    const auto prefixIt = prefixes.find(static_cast<ffindexstore::VolumeRowId>(candidate.volumeId));
    if (prefixIt == prefixes.end()) return false;
    const ffindexstore::VolumeRowId volumeId = static_cast<ffindexstore::VolumeRowId>(candidate.volumeId);
    const auto entry = readSession.FindEntry(volumeId, ffindexstore::FileId{candidate.id, 0});
    if (!entry.has_value()) return false;
    if (entry->parentId == entry->id) {
        // The root candidate intentionally keeps the same empty folder that
        // the hot path uses; its user-facing root lives in name.
        return true;
    }
    constexpr size_t kMaxColdWalkDepth = 4096;
    std::vector<std::u16string> segmentsReversed;
    ffindexstore::FileId current = entry->parentId;
    bool reachedRoot = false;
    for (size_t depth = 0; depth < kMaxColdWalkDepth; ++depth) {
        if (cancelled && cancelled()) return false;
        const auto parent = readSession.FindEntry(volumeId, current);
        if (!parent.has_value()) break;
        if (parent->parentId == parent->id) {
            reachedRoot = true;
            break;
        }
        segmentsReversed.push_back(parent->name);
        current = parent->parentId;
    }
    if (!reachedRoot) return false;
    std::wstring folder = prefixIt->second;
    // durable-cold-search-index-and-hybrid-residency 4.1: C: is
    // drive-relative. Keep root-child folders absolute, as on the hot path.
    if (segmentsReversed.empty()) folder += L"\\";
    for (auto it = segmentsReversed.rbegin(); it != segmentsReversed.rend(); ++it) {
        folder += L"\\";
        folder += ToWString(*it);
    }
    candidate.folder = std::move(folder);
    return true;
}

ffsearch::Candidate MakeProjectionCandidate(const ffindexstore::Projection& projection,
                                            const ffindexstore::ProjectionEntry& entry,
                                            const std::wstring& prefix) {
    ffsearch::Candidate candidate;
    candidate.volumeId = static_cast<int64_t>(entry.volumeRowId);
    candidate.id = entry.frn.low;
    candidate.parentId = entry.parentFrn.low;
    candidate.sizeBytes = entry.sizeBytes;
    candidate.modifiedTime = entry.lastModifiedTime;
    candidate.createdTime = entry.creationTime;
    candidate.isDirectory = (entry.attributes & kFileAttributeDirectory) != 0;
    candidate.persistentIndexed = true;
    candidate.allocatedSizeBytes = entry.allocatedSizeBytes;
    candidate.allocatedSizeKnown = entry.allocatedSizeKnown;
    if (entry.parentFrn == entry.frn) {
        candidate.name = prefix + L"\\";
    } else {
        candidate.name = ToWString(projection.Names().Get(entry.nameId));
    }
    return candidate;
}

// indexed-search-zero-copy-hot-path: a lifetime-safe, owner-less snapshot of
// one projection row captured while the pipeline mutex is held. The name is
// NOT stored as a view into NamePool (arena reallocation during Intern or a
// whole-pool replacement in CompactStorage would dangle it); only a stable
// NameId plus the name bytes copied into the owning chunk's contiguous buffer
// travel with the row. A borrowed CandidateView built from those bytes is valid
// only until the chunk (and therefore the buffer) is destroyed, which is why
// matching runs within the same bounded block that owns the buffer.
struct LightweightHotRow {
    ffindexstore::VolumeRowId volumeRowId = 0;
    ffindexstore::FileId frn{};
    ffindexstore::FileId parentFrn{};
    uint64_t sizeBytes = 0;
    uint64_t modifiedTime = 0;
    uint64_t createdTime = 0;
    uint64_t allocatedSizeBytes = 0;
    bool isDirectory = false;
    bool allocatedSizeKnown = false;
    ffindexstore::NameId nameId = 0;
    size_t nameOffset = 0;
    size_t nameLength = 0;
    bool nameIsAscii = false;
};

// indexed-search-zero-copy-hot-path: builds an owned Candidate from a
// lifetime-bounded lightweight row. The name is copied once from the
// search-owned chunk name buffer (not re-fetched from the mutable NamePool),
// so the candidate survives the projection lock release that follows capture.
ffsearch::Candidate MakeProjectionCandidateFromLightweight(
    const LightweightHotRow& row, std::u16string_view name, const std::wstring& prefix) {
    ffsearch::Candidate candidate;
    candidate.volumeId = static_cast<int64_t>(row.volumeRowId);
    candidate.id = row.frn.low;
    candidate.parentId = row.parentFrn.low;
    candidate.sizeBytes = row.sizeBytes;
    candidate.modifiedTime = row.modifiedTime;
    candidate.createdTime = row.createdTime;
    candidate.isDirectory = row.isDirectory;
    candidate.persistentIndexed = true;
    candidate.allocatedSizeBytes = row.allocatedSizeBytes;
    candidate.allocatedSizeKnown = row.allocatedSizeKnown;
    if (row.parentFrn == row.frn) {
        candidate.name = prefix + L"\\";
    } else {
        candidate.name = ToWString(name);
    }
    return candidate;
}

ffsearch::Candidate MakeDurableCandidate(const ffindexstore::EntryRecord& record,
                                         ffindexstore::VolumeRowId volumeId,
                                         const std::wstring& prefix) {
    ffsearch::Candidate candidate;
    candidate.volumeId = static_cast<int64_t>(volumeId);
    candidate.id = record.id.low;
    candidate.parentId = record.parentId.low;
    candidate.sizeBytes = record.sizeBytes;
    candidate.modifiedTime = record.lastModifiedTime;
    candidate.createdTime = record.creationTime;
    candidate.isDirectory = (record.attributes & kFileAttributeDirectory) != 0;
    candidate.persistentIndexed = true;
    candidate.allocatedSizeBytes = record.allocatedSizeBytes;
    candidate.allocatedSizeKnown = record.allocatedSizeKnown;
    candidate.name = record.parentId == record.id ? prefix + L"\\" : ToWString(record.name);
    return candidate;
}

std::wstring CandidateCanonicalPath(const ffsearch::Candidate& candidate) {
    if (candidate.folder.empty()) return candidate.name;
    if (candidate.name.empty()) return candidate.folder;
    if (candidate.folder.back() == L'\\') return candidate.folder + candidate.name;
    return candidate.folder + L"\\" + candidate.name;
}

bool CandidateIncludedByRules(
    const std::unordered_map<ffindexstore::VolumeRowId, ffprotocol::VolumeSetting>& rules,
    const ffsearch::Candidate& candidate) {
    const auto it = rules.find(static_cast<ffindexstore::VolumeRowId>(candidate.volumeId));
    return it == rules.end() || ffprotocol::IsPathIncluded(it->second, CandidateCanonicalPath(candidate));
}

ffindexstore::EntryRecord ToEntryRecord(const ffprotocol::MftRecordV1& record) {
    ffindexstore::EntryRecord entry;
    entry.id = ffindexstore::FileId{record.fixed.fileReferenceNumber, 0};
    entry.parentId = ffindexstore::FileId{record.fixed.parentFileReferenceNumber, 0};
    entry.name = record.fileName;
    entry.sizeBytes = record.fixed.sizeBytes;
    entry.creationTime = record.fixed.creationTime;
    entry.lastModifiedTime = record.fixed.lastModifiedTime;
    entry.lastAccessTime = record.fixed.lastAccessTime;
    entry.attributes = record.fixed.fileAttributes;
    // allocated-size-storage-accuracy 5.3: a V1 record predates the field;
    // allocated size stays unknown (never fabricated).
    entry.allocatedSizeKnown = false;
    return entry;
}

ffindexstore::EntryRecord ToEntryRecord(const ffprotocol::MftRecordV2& record) {
    ffindexstore::EntryRecord entry;
    entry.id = ffindexstore::FileId{record.fixed.fileReferenceNumber, 0};
    entry.parentId = ffindexstore::FileId{record.fixed.parentFileReferenceNumber, 0};
    entry.name = record.fileName;
    entry.sizeBytes = record.fixed.sizeBytes;
    entry.allocatedSizeBytes = record.fixed.allocatedSizeBytes;
    // A parsed $FILE_NAME always yields both cached sizes, so a V2 scan
    // record's allocated size is authoritative by construction.
    entry.allocatedSizeKnown = true;
    entry.creationTime = record.fixed.creationTime;
    entry.lastModifiedTime = record.fixed.lastModifiedTime;
    entry.lastAccessTime = record.fixed.lastAccessTime;
    entry.attributes = record.fixed.fileAttributes;
    return entry;
}

ffindexstore::EntryRecord ToEntryRecord(const ffprotocol::UsnDeltaV2& record) {
    ffindexstore::EntryRecord entry;
    entry.id = ffindexstore::FileId{record.fixed.fileReferenceNumber, 0};
    entry.parentId = ffindexstore::FileId{record.fixed.parentFileReferenceNumber, 0};
    entry.name = record.fileName;
    entry.sizeBytes = record.fixed.sizeBytes;
    entry.creationTime = record.fixed.creationTime;
    entry.lastModifiedTime = record.fixed.lastModifiedTime;
    entry.lastAccessTime = record.fixed.lastAccessTime;
    entry.attributes = record.fixed.fileAttributes;
    return entry;
}

ffindexstore::EntryRecord ToEntryRecord(const ffprotocol::UsnDeltaV3& record) {
    ffindexstore::EntryRecord entry;
    entry.id = ffindexstore::FileId{record.fixed.fileReferenceNumber, 0};
    entry.parentId = ffindexstore::FileId{record.fixed.parentFileReferenceNumber, 0};
    entry.name = record.fileName;
    entry.sizeBytes = record.fixed.sizeBytes;
    // allocated-size-storage-accuracy 5.3: the presence bit is authoritative
    // -- the service sets it only after successful MFT re-enrichment, so an
    // absent bit here means genuinely unknown, never a value to derive.
    entry.allocatedSizeKnown = (record.fixed.fieldMask & ffprotocol::kUsnFieldAllocatedSizeBytes) != 0;
    entry.allocatedSizeBytes = entry.allocatedSizeKnown ? record.fixed.allocatedSizeBytes : 0;
    entry.creationTime = record.fixed.creationTime;
    entry.lastModifiedTime = record.fixed.lastModifiedTime;
    entry.lastAccessTime = record.fixed.lastAccessTime;
    entry.attributes = record.fixed.fileAttributes;
    return entry;
}

std::optional<ffindexstore::EntryFieldMask> ToEntryFieldMask(ffprotocol::UsnDeltaFieldMask fields) {
    if ((fields & ~ffprotocol::kUsnFieldMaskAll) != 0) return std::nullopt;
    ffindexstore::EntryFieldMask result = 0;
    if ((fields & ffprotocol::kUsnFieldParentId) != 0) result |= ffindexstore::kEntryFieldParentId;
    if ((fields & ffprotocol::kUsnFieldName) != 0) result |= ffindexstore::kEntryFieldName;
    if ((fields & ffprotocol::kUsnFieldSizeBytes) != 0) result |= ffindexstore::kEntryFieldSizeBytes;
    if ((fields & ffprotocol::kUsnFieldCreationTime) != 0) result |= ffindexstore::kEntryFieldCreationTime;
    if ((fields & ffprotocol::kUsnFieldLastModifiedTime) != 0) result |= ffindexstore::kEntryFieldLastModifiedTime;
    if ((fields & ffprotocol::kUsnFieldLastAccessTime) != 0) result |= ffindexstore::kEntryFieldLastAccessTime;
    if ((fields & ffprotocol::kUsnFieldAttributes) != 0) result |= ffindexstore::kEntryFieldAttributes;
    // allocated-size-storage-accuracy 5.3: one-to-one wire-bit to
    // store-bit mapping; absence leaves the durable/projection value
    // untouched (UpsertPartial's preserve semantics).
    if ((fields & ffprotocol::kUsnFieldAllocatedSizeBytes) != 0) result |= ffindexstore::kEntryFieldAllocatedSizeBytes;
    return result;
}

// task 1.6: the size-triggered forced-checkpoint threshold. ~4000 WAL
// frames at the default 4 KiB page size (~16 MB) -- past that, a passive
// checkpoint is escalated to a full RESTART checkpoint.
constexpr uint64_t kWalForceCheckpointThresholdBytes = 4000ULL * 4096;
// Win32 ERROR_NOT_ENOUGH_MEMORY, kept numeric so this engine translation unit
// does not acquire a direct windows.h dependency for one diagnostic field.
constexpr uint32_t kErrorNotEnoughMemory = 8;

void UpdatePeak(std::atomic<size_t>& peak, const size_t value) {
    size_t observed = peak.load(std::memory_order_relaxed);
    while (observed < value && !peak.compare_exchange_weak(
               observed, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

class CounterLease {
public:
    CounterLease(std::atomic<size_t>& active, std::atomic<size_t>& peak)
        : active_(&active), peak_(&peak) {
        const size_t current = active_->fetch_add(1, std::memory_order_relaxed) + 1;
        UpdatePeak(*peak_, current);
    }
    ~CounterLease() {
        if (active_ != nullptr) active_->fetch_sub(1, std::memory_order_relaxed);
    }
    CounterLease(const CounterLease&) = delete;
    CounterLease& operator=(const CounterLease&) = delete;

private:
    std::atomic<size_t>* active_;
    std::atomic<size_t>* peak_;
};

// large-index-lifecycle-and-search-scalability review-remediation 18.x:
// cold-stream prefilter eligibility. An ASCII-folded simple literal needle of
// >= 3 units can use the conservative SQL name prefilter
// (StoreReadSession::ForEachEntryWithAsciiNameUntil): LIKE folds exactly the
// ASCII case the superset proof needs and the query's own fold is already
// ASCII-lowercase. Non-ASCII needles return nullopt and keep the full stream
// because SQLite LIKE cannot fold non-ASCII case variants.
std::optional<std::string> ColdNamePrefilterNeedle(const ffsearch::Query& query) {
    const std::u16string* best = nullptr;
    for (const auto& term : query.foldedAsciiLiteralTerms) {
        if (term.size() >= 3 && (best == nullptr || term.size() > best->size())) {
            best = &term;
        }
    }
    if (best == nullptr && query.simpleLiteralName && query.simpleLiteralFolded.size() >= 3) {
        best = &query.simpleLiteralFolded;
    }
    if (best == nullptr) return std::nullopt;
    std::string needle;
    needle.reserve(best->size());
    for (const char16_t ch : *best) {
        if (ch > 0x7f) return std::nullopt;
        needle.push_back(static_cast<char>(ch));
    }
    return needle;
}

} // namespace

bool IndexPipeline::VolumeSettingsEqual(const ffprotocol::VolumeSetting& left,
                                        const ffprotocol::VolumeSetting& right) {
    if (left.key != right.key || left.enabled != right.enabled || left.rules.size() != right.rules.size()) {
        return false;
    }
    for (size_t index = 0; index < left.rules.size(); ++index) {
        if (left.rules[index].path != right.rules[index].path ||
            left.rules[index].include != right.rules[index].include) {
            return false;
        }
    }
    return true;
}

void IndexPipeline::AdvanceQueryVisibleEpochLocked(const ffindexstore::VolumeRowId volumeId,
                                                    const QueryMutationReason reason,
                                                    const bool dependencySetChanged) {
    const uint64_t nextEpoch = queryVisibleEpoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (volumeId != 0) {
        volumeDataEpochs_[volumeId] = nextEpoch;
        if (reason == QueryMutationReason::VolumeConfiguration ||
            reason == QueryMutationReason::VolumeVisibility ||
            reason == QueryMutationReason::Forget) {
            volumeConfigurationEpochs_[volumeId] = nextEpoch;
        }
    }
    if (dependencySetChanged || reason == QueryMutationReason::Forget) {
        dependencySetEpoch_.fetch_add(1, std::memory_order_acq_rel);
    }
    queryVisibleInvalidations_.fetch_add(1, std::memory_order_relaxed);
}

void IndexPipeline::RecordMetadataOnlyUpdateLocked() {
    metadataOnlyUpdates_.fetch_add(1, std::memory_order_relaxed);
    metadataOnlyInvalidationsAvoided_.fetch_add(1, std::memory_order_relaxed);
}

void IndexPipeline::AdvanceResidencyEpochsForStructuralChangeLocked() {
    // large-index-lifecycle-and-search-scalability review-lane D P1-1 / lane C
    // Finding 1: memory-pressure enforcement and cold reload are structural
    // projection events -- EvictSubtree can cold-mark ANY volume (the LRU
    // victim is a global pick) and CompactStorage/RebuildVolumeFromStore
    // repack every row slot, so an in-flight search's captured cursor,
    // candidate slots, and cold-set can all be wrong afterwards. Surface the
    // change through the SAME ProjectionResidency epoch mechanism
    // SetProjectionMemoryBudget / UnloadVolumeFromProjection use, so searches
    // restart with a fresh capture instead of silently serving incomplete
    // results as Completed. Ordinary per-volume mutations never route through
    // here (scoped searches stay insensitive to unrelated writes).
    for (const auto& [volumeId, epoch] : volumeDataEpochs_) {
        (void)epoch;
        AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::ProjectionResidency);
    }
    AdvanceQueryVisibleEpochLocked(0, QueryMutationReason::ProjectionResidency, true);
}

const std::vector<ffindexstore::VolumeMetadata>& IndexPipeline::GetCachedVolumesLocked() const {
    if (!cachedVolumesValid_) {
        cachedVolumes_ = store_.GetAllVolumesWithoutEntryCounts();
        cachedVolumesValid_ = true;
    }
    return cachedVolumes_;
}

void IndexPipeline::InvalidateCachedVolumesLocked() noexcept {
    cachedVolumesValid_ = false;
    cachedVolumes_.clear();
}

bool IndexPipeline::Open(const std::string& dbPathUtf8, bool* outIntegrityFailed) {
    shutdownRequested_.store(false, std::memory_order_release);
    lifecycleEpoch_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(mutex_);
    recordsSinceAnalyze_ = 0;
    projectionMemoryWarningIssued_ = false;
    if (!store_.Open(dbPathUtf8, outIntegrityFailed)) {
        return false;
    }
    volumeDataEpochs_.clear();
    volumeConfigurationEpochs_.clear();
    InvalidateCachedVolumesLocked();
    cachedVolumePrefixes_.clear();
    cachedVolumeRootFrns_.clear();
    AdvanceQueryVisibleEpochLocked(0, QueryMutationReason::Lifecycle, true);
    return true;
}

void IndexPipeline::BeginShutdown() noexcept {
    shutdownRequested_.store(true, std::memory_order_release);
    maintenanceAbortGeneration_.fetch_add(1, std::memory_order_acq_rel);
    lifecycleEpoch_.fetch_add(1, std::memory_order_acq_rel);
}

void IndexPipeline::NotifyUserActivity() noexcept {
    maintenanceAbortGeneration_.fetch_add(1, std::memory_order_acq_rel);
}

void IndexPipeline::TryEmergencyClose() {
    BeginShutdown();
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || !store_.IsOpen()) {
        return;
    }
    const bool truncateWal = activeDurableReaders_.load(std::memory_order_acquire) == 0;
    store_.Close(truncateWal);
}

void IndexPipeline::Close() {
    BeginShutdown();
    const auto drainDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (activeMaintenanceOps_.load(std::memory_order_acquire) > 0 &&
           std::chrono::steady_clock::now() < drainDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const bool truncateWal = activeDurableReaders_.load(std::memory_order_acquire) == 0;
    store_.Close(truncateWal);
    projection_ = ffindexstore::Projection{};
    reconciliationSeen_.clear();
    volumeRules_.clear();
    InvalidateCachedVolumesLocked();
    cachedVolumePrefixes_.clear();
    cachedVolumeRootFrns_.clear();
    volumeDataEpochs_.clear();
    volumeConfigurationEpochs_.clear();
    AdvanceQueryVisibleEpochLocked(0, QueryMutationReason::Lifecycle, true);
    recordsSinceAnalyze_ = 0;
    projectionMemoryWarningIssued_ = false;
}

void IndexPipeline::SetSearchTestHooks(SearchTestHooks hooks) {
    std::lock_guard<std::mutex> lock(mutex_);
    searchTestHooks_ = std::move(hooks);
}

void IndexPipeline::SetReadSessionFaultInjector(ffindexstore::ReadSessionFaultInjector injector) {
    std::lock_guard<std::mutex> lock(mutex_);
    readSessionFaultInjector_ = std::move(injector);
}

void IndexPipeline::SetVolumeReconciliationCallback(VolumeReconciliationCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    onVolumeReconciliationNeeded_ = std::move(callback);
}

#ifdef FF_INDEX_PIPELINE_TESTING
void IndexPipeline::SetSecondaryPruningFaultInjector(SecondaryPruningFaultInjector injector) {
    std::lock_guard<std::mutex> lock(mutex_);
    secondaryPruningFaultInjector_ = std::move(injector);
}

bool IndexPipeline::ShouldInjectSecondaryPruningFailureLocked(
    const SecondaryPruningBoundary boundary, const ffindexstore::VolumeRowId volumeId,
    const std::vector<ffindexstore::EntryChange>& changes) {
    return secondaryPruningFaultInjector_ &&
        secondaryPruningFaultInjector_(boundary, volumeId, changes);
}

void IndexPipeline::SetProjectionAllocFaultInjector(ProjectionAllocFaultInjector injector) {
    std::lock_guard<std::mutex> lock(mutex_);
    projectionAllocFaultInjector_ = std::move(injector);
}

bool IndexPipeline::ShouldInjectProjectionAllocFailureLocked(
    const ProjectionAllocBoundary boundary, const ffindexstore::VolumeRowId volumeId) {
    return projectionAllocFaultInjector_ &&
        projectionAllocFaultInjector_(boundary, volumeId);
}
#endif

IndexPipeline::ReadPlaneDiagnostics IndexPipeline::GetReadPlaneDiagnostics() const noexcept {
    ReadPlaneDiagnostics result;
    result.activeSearches = activeSearches_.load(std::memory_order_relaxed);
    result.peakSearches = peakSearches_.load(std::memory_order_relaxed);
    result.activeDurableReaders = activeDurableReaders_.load(std::memory_order_relaxed);
    result.peakDurableReaders = peakDurableReaders_.load(std::memory_order_relaxed);
    result.completedSearches = completedSearches_.load(std::memory_order_relaxed);
    result.cancelledSearches = cancelledSearches_.load(std::memory_order_relaxed);
    result.unavailableSearches = unavailableSearches_.load(std::memory_order_relaxed);
    result.readerFailures = readerFailures_.load(std::memory_order_relaxed);
    result.generationRestarts = generationRestarts_.load(std::memory_order_relaxed);
    result.queryVisibleEpoch = queryVisibleEpoch_.load(std::memory_order_acquire);
    result.dependencySetEpoch = dependencySetEpoch_.load(std::memory_order_acquire);
    result.queryVisibleInvalidations = queryVisibleInvalidations_.load(std::memory_order_relaxed);
    result.metadataOnlyUpdates = metadataOnlyUpdates_.load(std::memory_order_relaxed);
    result.metadataOnlyInvalidationsAvoided = metadataOnlyInvalidationsAvoided_.load(std::memory_order_relaxed);
    result.durableFallbacks = durableFallbacks_.load(std::memory_order_relaxed);
    result.successfulDurableFallbacks = successfulDurableFallbacks_.load(std::memory_order_relaxed);
    result.failedDurableFallbacks = failedDurableFallbacks_.load(std::memory_order_relaxed);
    result.durableFallbackRowsStreamed = durableFallbackRowsStreamed_.load(std::memory_order_relaxed);
    return result;
}

ffindexstore::Store::CheckpointDiagnostics IndexPipeline::GetCheckpointDiagnostics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return store_.GetCheckpointDiagnostics();
}

void IndexPipeline::SetBulkScanActive(const bool active) {
    std::lock_guard<std::mutex> lock(mutex_);
    projection_.SetBulkScanActive(active);
    RecordMetadataOnlyUpdateLocked();
}

void IndexPipeline::RunStoreMaintenance(
    bool userIdle, uint64_t vacuumIntervalHours, uint64_t vacuumSizeGrowthPercent,
    const ffindexstore::Store::MaintenanceAbortPredicate& shouldAbort) {
    struct MaintLease {
        std::atomic<size_t>& active;
        explicit MaintLease(std::atomic<size_t>& counter) noexcept : active(counter) {
            active.fetch_add(1, std::memory_order_acq_rel);
        }
        ~MaintLease() noexcept { active.fetch_sub(1, std::memory_order_acq_rel); }
    };

    const uint64_t startActivityGen = maintenanceAbortGeneration_.load(std::memory_order_acquire);
    std::unique_lock<std::mutex> lock(mutex_);
    if (!store_.IsOpen() || shutdownRequested_.load(std::memory_order_acquire)) {
        return;
    }
    store_.CheckpointPassive();
    store_.CheckpointIfWalExceeds(kWalForceCheckpointThresholdBytes);
    const std::string dbPath = store_.DatabasePathUtf8();
    const bool isInMemory = dbPath.empty() || dbPath == ":memory:" || dbPath.rfind("file::memory:", 0) == 0;
    const uint64_t nowEpochSeconds = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    const uint64_t maintEpoch = lifecycleEpoch_.load(std::memory_order_acquire);
    const auto abortPredicate = [this, maintEpoch, startActivityGen, &shouldAbort]() -> bool {
        return shutdownRequested_.load(std::memory_order_acquire) ||
               lifecycleEpoch_.load(std::memory_order_acquire) != maintEpoch ||
               maintenanceAbortGeneration_.load(std::memory_order_acquire) != startActivityGen ||
               (shouldAbort && shouldAbort());
    };
    if (isInMemory) {
        FlushPendingPlannerStatsLocked();
        if (userIdle && !abortPredicate()) {
            (void)store_.Optimize(abortPredicate);
            if (!abortPredicate()) {
                store_.VacuumIfDue(true, nowEpochSeconds, vacuumIntervalHours,
                                   vacuumSizeGrowthPercent, abortPredicate);
            }
        }
        RecordMetadataOnlyUpdateLocked();
        return;
    }

    const bool shouldAnalyze = recordsSinceAnalyze_ >= kAnalyzeRecordThreshold;
    uint64_t lastVacuumTime = store_.LastVacuumTimeSeconds();
    uint64_t lastVacuumSize = store_.LastVacuumSizeBytes();
    MaintLease maintLease(activeMaintenanceOps_);
    (void)maintLease;
    lock.unlock();

    bool analyzedOk = false;
    if (shouldAnalyze && !abortPredicate()) {
        analyzedOk = ffindexstore::Store::AnalyzeDatabaseFile(dbPath, abortPredicate);
    }
    bool vacuumedOk = false;
    if (userIdle && !abortPredicate()) {
        (void)ffindexstore::Store::OptimizeDatabaseFile(dbPath, abortPredicate);
        if (!abortPredicate()) {
            vacuumedOk = ffindexstore::Store::VacuumDatabaseFileIfDue(
                dbPath, nowEpochSeconds, vacuumIntervalHours, vacuumSizeGrowthPercent,
                lastVacuumTime, lastVacuumSize, abortPredicate);
        }
    }

    lock.lock();
    if (!store_.IsOpen() || lifecycleEpoch_.load(std::memory_order_acquire) != maintEpoch) {
        return;
    }
    if (analyzedOk) {
        recordsSinceAnalyze_ = 0;
    }
    if (vacuumedOk) {
        store_.NoteVacuumCompleted(lastVacuumTime, lastVacuumSize);
    }
    RecordMetadataOnlyUpdateLocked();
}

void IndexPipeline::NoteBulkInsertForPlannerStatsLocked(size_t recordCount) {
    if (recordCount == 0) {
        return;
    }
    // analyze-maintenance-scheduling: ingestion only ACCUMULATES the pending
    // statistics-refresh debt. Running ANALYZE here made sustained bulk
    // ingestion quadratic (a full-database ANALYZE on ~6 of every 7 batches
    // with 8,192-row wire batches -- the 5M ingestion collapse); the refresh
    // runs at maintenance cadence instead (RunStoreMaintenance), gated by the
    // same threshold. address-engineering-audit-findings 5.1: the counter is
    // retained when ANALYZE fails so a later maintenance pass retries it.
    const uint64_t count = static_cast<uint64_t>(recordCount);
    if (recordsSinceAnalyze_ > std::numeric_limits<uint64_t>::max() - count) {
        recordsSinceAnalyze_ = kAnalyzeRecordThreshold;
    } else {
        recordsSinceAnalyze_ += count;
    }
}

void IndexPipeline::FlushPendingPlannerStatsLocked() {
    if (recordsSinceAnalyze_ < kAnalyzeRecordThreshold) {
        return;
    }
    if (store_.Analyze()) {
        recordsSinceAnalyze_ = 0;
        RecordMetadataOnlyUpdateLocked();
    }
}

void IndexPipeline::MaybeReportProjectionMemoryPressureLocked() {
    const bool pressure = projection_.IsMemoryPressureHigh();
    if (pressure && !projectionMemoryWarningIssued_) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                      ffprotocol::DiagnosticCode::FFDIAG_PROJECTION_MEMORY_PRESSURE,
                                      {}, {}, L"projection-memory-pressure", kErrorNotEnoughMemory,
                                      projection_.EstimatedMemoryBytes()});
        projectionMemoryWarningIssued_ = true;
    } else if (!pressure) {
        projectionMemoryWarningIssued_ = false;
    }
}

void IndexPipeline::RebuildAll(const VolumeRebuiltCallback& onVolumeRebuilt) {
    std::vector<ffindexstore::VolumeRowId> volumeIds;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto volumes = store_.GetAllVolumes();
        if (!volumes.empty()) {
            // preserve-rebuild-search-generation-consistency 2.1: every
            // rebuild can repack slots belonging to ANY resident volume,
            // even when streaming or later pruning fails. Retire captures
            // before mutation; this is not a rebuild-success publication.
            AdvanceResidencyEpochsForStructuralChangeLocked();
        }
        for (const auto& meta : volumes) {
            bool rebuildSucceeded =
                projection_.RebuildVolumeFromStore(store_, meta.rowId, meta.entryCount);
            // zero-touch-autonomous-engineering (subtree gating): after the
            // projection is rebuilt from the durable store (parent chains
            // fully present), prune any excluded subtrees from store +
            // projection so the rebuilt index honors the configured rules.
            // This mirrors the ingestion prune and the reconciliation catch-
            // all, ensuring rules are honored on every equivalent ingestion
            // path (initial scan, USN deltas, reconciliation, rebuild).
            if (rebuildSucceeded && volumeRules_.find(meta.rowId) != volumeRules_.end()) {
                std::vector<ffindexstore::EntryChange> ruleExcluded;
                const bool ruleReadSucceeded = store_.ForEachEntry(meta.rowId, [&](const ffindexstore::EntryRecord& record) {
                    if (!IsEntryIncludedLocked(meta.rowId, record.id)) {
                        ruleExcluded.push_back({ffindexstore::EntryChangeKind::Remove, record});
                    }
                });
                if (!ruleReadSucceeded) {
                    // completion-integrity-hardening-and-release-certification 4.1.2:
                    // a failed second durable read cannot be treated as a
                    // complete rule-prune pass, even if it yielded a prefix.
                    rebuildSucceeded = false;
                } else if (!ruleExcluded.empty()) {
#ifdef FF_INDEX_PIPELINE_TESTING
                    const bool injectedFailure = ShouldInjectSecondaryPruningFailureLocked(
                        SecondaryPruningBoundary::RebuildRulePrune, meta.rowId, ruleExcluded);
#else
                    const bool injectedFailure = false;
#endif
                    bool secondaryApplied = false;
                    if (!injectedFailure) {
                        secondaryApplied = store_.ApplyBatch(meta.rowId, ruleExcluded);
                    }
                    if (secondaryApplied) {
                        std::vector<ffindexstore::FileId> excludedIds;
                        excludedIds.reserve(ruleExcluded.size());
                        for (const auto& removal : ruleExcluded) {
                            excludedIds.push_back(removal.record.id);
                        }
                        // large-index-lifecycle-and-search-scalability 4.4:
                        // one bulk accelerator update instead of per-entry
                        // sorted-vector posting erases on mass rule removal.
                        projection_.RemoveBatch(meta.rowId, excludedIds);
                    } else {
                        // The projection was rebuilt from the unchanged durable
                        // rows, so retaining them is consistent. Do not publish
                        // this volume as a successful rebuild; the next rebuild
                        // will re-evaluate the same derived rule obligation.
                        rebuildSucceeded = false;
                    }
                }
            }
            if (rebuildSucceeded) {
                volumeIds.push_back(meta.rowId);
            }
        }
        MaybeReportProjectionMemoryPressureLocked();
        for (const auto volumeId : volumeIds) {
            AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::Rebuild);
        }
    }
    // Invoked outside the lock: a rebuild-completion callback typically
    // publishes a snapshot, which may itself call back into
    // ExportDirectorySnapshot -- avoids a self-deadlock on mutex_.
    for (auto id : volumeIds) {
        if (onVolumeRebuilt) {
            onVolumeRebuilt(id);
        }
    }
}

ffindexstore::VolumeRowId IndexPipeline::ResolveVolume(const ffindexstore::VolumeKey& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool created = false;
    auto id = store_.GetOrCreateVolume(key, &created);
    if (id.has_value() && created) {
        InvalidateCachedVolumesLocked();
        AdvanceQueryVisibleEpochLocked(*id, QueryMutationReason::VolumeConfiguration, true);
    }
    return id.value_or(0);
}

std::optional<ffindexstore::VolumeMetadata> IndexPipeline::GetVolumeMetadata(ffindexstore::VolumeRowId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return store_.GetVolumeMetadata(id);
}

std::vector<ffindexstore::VolumeMetadata> IndexPipeline::GetAllVolumes() {
    std::lock_guard<std::mutex> lock(mutex_);
    return store_.GetAllVolumes();
}

void IndexPipeline::SetVolumeRules(ffindexstore::VolumeRowId volumeId, const ffprotocol::VolumeSetting& setting) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto previous = volumeRules_.find(volumeId);
    if (previous != volumeRules_.end() && VolumeSettingsEqual(previous->second, setting)) {
        return;
    }
    volumeRules_[volumeId] = setting;
    AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::VolumeConfiguration, true);
}

bool IndexPipeline::IsEntryIncludedLocked(ffindexstore::VolumeRowId volumeId, ffindexstore::FileId frn) {
    const auto ruleIt = volumeRules_.find(volumeId);
    if (ruleIt == volumeRules_.end()) {
        return true; // no rules configured for this volume -> include everything
    }
    const auto& setting = ruleIt->second;
    // No rules and enabled -> include everything (preserves pre-change behavior).
    if (setting.rules.empty()) {
        return setting.enabled;
    }
    // Reconstruct the canonical path from the FRN parent chain. The path comes
    // back as a backslash-joined name string WITHOUT the drive-letter prefix
    // (ExportDirectorySnapshot prepends rootPathPrefix separately); IsPathIncluded
    // matches against full canonical paths like "C:\Work", so prepend the
    // volume's key (e.g. "C:") + a separator.
    const auto pathResult = projection_.ReconstructPath(volumeId, frn);
    if (!pathResult.reachedRoot) {
        // Parent chain not yet resolvable (e.g. parent arrives in a later
        // batch). Defer: include for now and let the reconciliation pass
        // decide once the chain resolves -- never silently drop an undecided
        // record (design.md "decide-on-reconciliation fallback").
        return true;
    }
    std::wstring prefix = setting.key;
    if (!prefix.empty() && prefix.back() != L'\\') {
        prefix.push_back(L'\\');
    }
    std::wstring canonical = prefix + ToWString(pathResult.path);
    return ffprotocol::IsPathIncluded(setting, canonical);
}
bool IndexPipeline::ApplyMftBatch(ffindexstore::VolumeRowId volumeId, const std::vector<ffprotocol::MftRecordV1>& records) {
    std::vector<ffindexstore::EntryChange> changes;
    changes.reserve(records.size());
    for (const auto& record : records) {
        changes.push_back({ffindexstore::EntryChangeKind::Upsert, ToEntryRecord(record)});
    }
    return ApplyMftBatchChanges(volumeId, std::move(changes));
}

bool IndexPipeline::ApplyMftBatch(ffindexstore::VolumeRowId volumeId, const std::vector<ffprotocol::MftRecordV2>& records) {
    // allocated-size-storage-accuracy 5.3: identical to the V1 path; only
    // the record conversion differs (allocated size authoritative).
    std::vector<ffindexstore::EntryChange> changes;
    changes.reserve(records.size());
    for (const auto& record : records) {
        changes.push_back({ffindexstore::EntryChangeKind::Upsert, ToEntryRecord(record)});
    }
    return ApplyMftBatchChanges(volumeId, std::move(changes));
}

bool IndexPipeline::ApplyMftBatchChanges(ffindexstore::VolumeRowId volumeId,
                                         std::vector<ffindexstore::EntryChange>&& changes) {
    std::lock_guard<std::mutex> lock(mutex_);
    // design.md D4: commit to the durable store first; the projection is
    // only touched once that commit has actually succeeded.
#ifdef FF_INGESTION_PROFILE
    const auto profileStart = std::chrono::steady_clock::now();
#endif
    if (!store_.ApplyBatch(volumeId, changes)) {
        return false;
    }
#ifdef FF_INGESTION_PROFILE
    const auto profileStoreEnd = std::chrono::steady_clock::now();
#endif
    NoteBulkInsertForPlannerStatsLocked(changes.size());
    const bool hasRulesForVolume = volumeRules_.find(volumeId) != volumeRules_.end();
    try {
#ifdef FF_INDEX_PIPELINE_TESTING
        if (ShouldInjectProjectionAllocFailureLocked(ProjectionAllocBoundary::MftBatch, volumeId)) {
            throw std::bad_alloc{};
        }
#endif
        for (const auto& change : changes) {
            projection_.Upsert(volumeId, change.record);
        }
#ifdef FF_INGESTION_PROFILE
        const auto profileProjectionEnd = std::chrono::steady_clock::now();
#endif
        MaybeReportProjectionMemoryPressureLocked();

        // Optimization: fuse the two rule-evaluation passes and cache the
        // inclusion result per record so each entry's ReconstructPath walk
        // runs at most once. When no rules are configured for this volume the
        // gating is a no-op (preserves pre-change behavior without any walks).
        auto reconciling = reconciliationSeen_.find(volumeId);
        std::vector<ffindexstore::EntryChange> ruleExcluded;
        if (hasRulesForVolume) {
            ruleExcluded.reserve(changes.size() / 8 + 1);
            for (const auto& change : changes) {
                const bool included = IsEntryIncludedLocked(volumeId, change.record.id);
                if (reconciling != reconciliationSeen_.end() && !reconciling->second.incomplete && included) {
                    reconciling->second.seen.insert(change.record.id);
                }
                if (!included) {
                    ruleExcluded.push_back({ffindexstore::EntryChangeKind::Remove, change.record});
                }
            }
        } else if (reconciling != reconciliationSeen_.end() && !reconciling->second.incomplete) {
            for (const auto& change : changes) {
                reconciling->second.seen.insert(change.record.id);
            }
        }
        if (!ruleExcluded.empty()) {
#ifdef FF_INDEX_PIPELINE_TESTING
            const bool injectedFailure = ShouldInjectSecondaryPruningFailureLocked(
                SecondaryPruningBoundary::MftRulePrune, volumeId, ruleExcluded);
#else
            const bool injectedFailure = false;
#endif
            bool secondaryApplied = false;
            if (!injectedFailure) {
                secondaryApplied = store_.ApplyBatch(volumeId, ruleExcluded);
            }
            if (secondaryApplied) {
                std::vector<ffindexstore::FileId> excludedIds;
                excludedIds.reserve(ruleExcluded.size());
                for (const auto& removal : ruleExcluded) {
                    excludedIds.push_back(removal.record.id);
                }
                // large-index-lifecycle-and-search-scalability 4.4: one bulk
                // accelerator update instead of per-entry sorted-vector posting
                // erases on mass rule removal.
                projection_.RemoveBatch(volumeId, excludedIds);
            } else {
                if (!changes.empty()) {
                    AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::EntryMutation);
                }
                if (projection_.EnforceMemoryLimitNow()) {
                    AdvanceResidencyEpochsForStructuralChangeLocked();
                }
                MaybeReportProjectionMemoryPressureLocked();
                return false;
            }
        }
#ifdef FF_INGESTION_PROFILE
        const auto profileEnforcementStart = std::chrono::steady_clock::now();
#endif
        if (projection_.EnforceMemoryLimitNow()) {
            AdvanceResidencyEpochsForStructuralChangeLocked();
        }
        MaybeReportProjectionMemoryPressureLocked();
        if (!changes.empty()) {
            AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::EntryMutation);
        }
#ifdef FF_INGESTION_PROFILE
        const auto profileEnd = std::chrono::steady_clock::now();
        const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        const auto memory = projection_.GetMemoryDiagnostics();
        std::fprintf(stderr, "PROFILE rows=%zu store_ms=%.3f projection_ms=%.3f rules_ms=%.3f enforcement_ms=%.3f estimated=%zu evictions=%zu\n",
            changes.size(), ms(profileStart, profileStoreEnd), ms(profileStoreEnd, profileProjectionEnd),
            ms(profileProjectionEnd, profileEnforcementStart), ms(profileEnforcementStart, profileEnd),
            memory.estimatedBytes, static_cast<size_t>(memory.subtreeEvictionCount));
        std::fflush(stderr);
#endif
    } catch (const std::bad_alloc&) {
        // Durable SQLite already committed this batch. Degrade this volume
        // cleanly to cold residency, immediately mark any active reconciliation
        // pass incomplete and release its seen-set before any further work that
        // could allocate, then advance structural epochs so active searches
        // restart onto durable StoreReadSession.
        projection_.MarkVolumeCold(volumeId);
        auto it = reconciliationSeen_.find(volumeId);
        const bool reconciliationActive = (it != reconciliationSeen_.end());
        if (reconciliationActive) {
            it->second.incomplete = true;
            it->second.seen.clear();
        }
        AdvanceResidencyEpochsForStructuralChangeLocked();
        if (!changes.empty()) {
            AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::EntryMutation);
        }
        MaybeReportProjectionMemoryPressureLocked();
        if (reconciliationActive || hasRulesForVolume) {
            return false;
        }
    }
    return true;
}

bool IndexPipeline::ApplyUsnBatch(ffindexstore::VolumeRowId volumeId, const std::vector<ffprotocol::UsnDeltaV1>& records) {
    std::vector<ffprotocol::UsnDeltaV2> upgraded;
    upgraded.reserve(records.size());
    for (const auto& record : records) upgraded.push_back(ffprotocol::UpgradeUsnDeltaV1(record));
    return ApplyUsnBatch(volumeId, upgraded);
}

bool IndexPipeline::ApplyUsnBatch(ffindexstore::VolumeRowId volumeId, const std::vector<ffprotocol::UsnDeltaV2>& records) {
    constexpr uint32_t kUsnReasonRenameNewName = 0x00002000u;
    std::vector<ffindexstore::EntryChange> changes;
    changes.reserve(records.size());
    std::unordered_set<ffindexstore::FileId, FileIdHash> renamedDirectoryIds;
    for (const auto& record : records) {
        ffindexstore::EntryChange change;
        change.kind = (record.fixed.reason & kUsnReasonFileDelete) != 0 ? ffindexstore::EntryChangeKind::Remove
                                                                         : ffindexstore::EntryChangeKind::Upsert;
        change.record = ToEntryRecord(record);
        if (change.kind == ffindexstore::EntryChangeKind::Upsert) {
            const auto fields = ToEntryFieldMask(record.fixed.fieldMask);
            if (!fields) return false;
            change.fields = *fields;
            if ((record.fixed.reason & kUsnReasonRenameNewName) != 0 &&
                (change.record.attributes & kFileAttributeDirectory) != 0) {
                renamedDirectoryIds.insert(change.record.id);
            }
        }
        changes.push_back(std::move(change));
    }
    return ApplyUsnBatchChanges(volumeId, std::move(changes), renamedDirectoryIds);
}

bool IndexPipeline::ApplyUsnBatch(ffindexstore::VolumeRowId volumeId, const std::vector<ffprotocol::UsnDeltaV3>& records) {
    constexpr uint32_t kUsnReasonRenameNewName = 0x00002000u;
    // allocated-size-storage-accuracy 5.3: identical to the V2 path; only
    // the record conversion differs (allocated-size presence bit maps to
    // kEntryFieldAllocatedSizeBytes, so absence preserves stored values).
    std::vector<ffindexstore::EntryChange> changes;
    changes.reserve(records.size());
    std::unordered_set<ffindexstore::FileId, FileIdHash> renamedDirectoryIds;
    for (const auto& record : records) {
        ffindexstore::EntryChange change;
        change.kind = (record.fixed.reason & kUsnReasonFileDelete) != 0 ? ffindexstore::EntryChangeKind::Remove
                                                                         : ffindexstore::EntryChangeKind::Upsert;
        change.record = ToEntryRecord(record);
        if (change.kind == ffindexstore::EntryChangeKind::Upsert) {
            const auto fields = ToEntryFieldMask(record.fixed.fieldMask);
            if (!fields) return false;
            change.fields = *fields;
            if ((record.fixed.reason & kUsnReasonRenameNewName) != 0 &&
                (change.record.attributes & kFileAttributeDirectory) != 0) {
                renamedDirectoryIds.insert(change.record.id);
            }
        }
        changes.push_back(std::move(change));
    }
    return ApplyUsnBatchChanges(volumeId, std::move(changes), renamedDirectoryIds);
}

bool IndexPipeline::ApplyUsnBatchChanges(ffindexstore::VolumeRowId volumeId,
                                         std::vector<ffindexstore::EntryChange>&& changes,
                                         const std::unordered_set<ffindexstore::FileId, FileIdHash>& renamedDirectoryIds) {
    bool needsReconciliation = false;
    VolumeReconciliationCallback reconciliationCallback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool hasRulesForUsnVolume = volumeRules_.find(volumeId) != volumeRules_.end();
        std::unordered_set<ffindexstore::FileId, FileIdHash> previouslyUnindexedMovedDirs;
        if (hasRulesForUsnVolume && !renamedDirectoryIds.empty()) {
            for (const auto& dirId : renamedDirectoryIds) {
                if (projection_.Find(volumeId, dirId) == nullptr) {
                    previouslyUnindexedMovedDirs.insert(dirId);
                }
            }
        }

        if (!store_.ApplyBatch(volumeId, changes)) {
            return false;
        }
        size_t upsertCount = 0;
        for (const auto& change : changes) {
            if (change.kind == ffindexstore::EntryChangeKind::Upsert) {
                ++upsertCount;
            }
        }
        NoteBulkInsertForPlannerStatsLocked(upsertCount);

        try {
#ifdef FF_INDEX_PIPELINE_TESTING
            if (ShouldInjectProjectionAllocFailureLocked(ProjectionAllocBoundary::UsnBatch, volumeId)) {
                throw std::bad_alloc{};
            }
#endif
            for (const auto& change : changes) {
                if (change.kind == ffindexstore::EntryChangeKind::Upsert) {
                    projection_.UpsertPartial(volumeId, change.record, change.fields);
                } else {
                    projection_.Remove(volumeId, change.record.id);
                }
            }

            // Optimization: same fused single-walk evaluation as the MFT
            // path, but only Upsert USN records are gated (deletes are no-ops).
            // Skips all ReconstructPath walks when no rules exist for the volume.
            auto reconcilingUsn = reconciliationSeen_.find(volumeId);
            std::vector<ffindexstore::EntryChange> ruleExcluded;
            if (hasRulesForUsnVolume) {
                ruleExcluded.reserve(changes.size() / 8 + 1);
                std::unordered_set<ffindexstore::FileId, FileIdHash> excludedFrns;
                constexpr size_t kMaxSubtreePruneDepth = 4096;
                for (const auto& change : changes) {
                    if (change.kind == ffindexstore::EntryChangeKind::Upsert) {
                        if (IsEntryIncludedLocked(volumeId, change.record.id)) {
                            if (reconcilingUsn != reconciliationSeen_.end() && !reconcilingUsn->second.incomplete) {
                                reconcilingUsn->second.seen.insert(change.record.id);
                            }
                            if (previouslyUnindexedMovedDirs.contains(change.record.id)) {
                                needsReconciliation = true;
                            }
                        } else {
                            // Prune the excluded entry AND, if it is a directory with
                            // descendants, walk its subtree (cycle-safe) so no orphaned
                            // descendants remain in Store or Projection. If the volume is
                            // currently cold in the projection, schedule reconciliation so
                            // any descendants only present in Store are also cleaned up.
                            if (projection_.NeedsReload(volumeId) &&
                                ((change.record.attributes & kFileAttributeDirectory) != 0 ||
                                 renamedDirectoryIds.contains(change.record.id))) {
                                needsReconciliation = true;
                            }
                            std::vector<std::pair<ffindexstore::FileId, size_t>> stack;
                            if (excludedFrns.insert(change.record.id).second) {
                                ruleExcluded.push_back({ffindexstore::EntryChangeKind::Remove, change.record});
                                stack.emplace_back(change.record.id, 0);
                            }
                            while (!stack.empty()) {
                                const auto [currentFrn, depth] = stack.back();
                                stack.pop_back();
                                if (depth >= kMaxSubtreePruneDepth) continue;
                                for (const uint32_t childIdx : projection_.ChildIndices(volumeId, currentFrn)) {
                                    const auto& child = projection_.EntryAt(childIdx);
                                    if (child.frn == currentFrn) continue;
                                    if (!excludedFrns.insert(child.frn).second) continue;
                                    ffindexstore::EntryRecord childRec;
                                    childRec.id = child.frn;
                                    ruleExcluded.push_back({ffindexstore::EntryChangeKind::Remove, childRec});
                                    stack.emplace_back(child.frn, depth + 1);
                                }
                            }
                        }
                    }
                }
            } else if (reconcilingUsn != reconciliationSeen_.end() && !reconcilingUsn->second.incomplete) {
                for (const auto& change : changes) {
                    if (change.kind == ffindexstore::EntryChangeKind::Upsert) {
                        reconcilingUsn->second.seen.insert(change.record.id);
                    }
                }
            }
            if (!ruleExcluded.empty()) {
#ifdef FF_INDEX_PIPELINE_TESTING
                const bool injectedFailure = ShouldInjectSecondaryPruningFailureLocked(
                    SecondaryPruningBoundary::UsnRulePrune, volumeId, ruleExcluded);
#else
                const bool injectedFailure = false;
#endif
                bool secondaryApplied = false;
                if (!injectedFailure) {
                    secondaryApplied = store_.ApplyBatch(volumeId, ruleExcluded);
                }
                if (secondaryApplied) {
                    std::vector<ffindexstore::FileId> excludedIds;
                    excludedIds.reserve(ruleExcluded.size());
                    for (const auto& removal : ruleExcluded) {
                        excludedIds.push_back(removal.record.id);
                    }
                    projection_.RemoveBatch(volumeId, excludedIds);
                } else {
                    if (!changes.empty()) {
                        AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::EntryMutation);
                    }
                    if (projection_.EnforceMemoryLimitNow()) {
                        AdvanceResidencyEpochsForStructuralChangeLocked();
                    }
                    MaybeReportProjectionMemoryPressureLocked();
                    return false;
                }
            }
            if (projection_.EnforceMemoryLimitNow()) {
                AdvanceResidencyEpochsForStructuralChangeLocked();
            }
            MaybeReportProjectionMemoryPressureLocked();
            if (!changes.empty()) {
                AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::EntryMutation);
            }
        } catch (const std::bad_alloc&) {
            projection_.MarkVolumeCold(volumeId);
            auto it = reconciliationSeen_.find(volumeId);
            const bool reconciliationActive = (it != reconciliationSeen_.end());
            if (reconciliationActive) {
                it->second.incomplete = true;
                it->second.seen.clear();
            }
            AdvanceResidencyEpochsForStructuralChangeLocked();
            if (!changes.empty()) {
                AdvanceQueryVisibleEpochLocked(volumeId, QueryMutationReason::EntryMutation);
            }
            MaybeReportProjectionMemoryPressureLocked();
            if (reconciliationActive || hasRulesForUsnVolume) {
                return false;
            }
        }
        if (needsReconciliation) {
            reconciliationCallback = onVolumeReconciliationNeeded_;
        }
    }
    if (needsReconciliation && reconciliationCallback) {
        reconciliationCallback(volumeId);
    }
    return true;
}

bool IndexPipeline::SetVolumeAvailable(ffindexstore::VolumeRowId id, bool available, uint64_t nowTimestamp) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool visibilityChanged = false;
    const bool result = store_.SetVolumeAvailable(id, available, nowTimestamp, &visibilityChanged);
    if (result) {
        InvalidateCachedVolumesLocked();
        if (visibilityChanged) {
            cachedVolumePrefixes_.erase(id);
            AdvanceQueryVisibleEpochLocked(id, QueryMutationReason::VolumeVisibility, true);
        } else {
            RecordMetadataOnlyUpdateLocked();
        }
    }
    return result;
}

bool IndexPipeline::SetScanCursor(ffindexstore::VolumeRowId id, const std::vector<uint8_t>& cursor) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool result = store_.SetScanCursor(id, cursor);
    if (result) RecordMetadataOnlyUpdateLocked();
    return result;
}

bool IndexPipeline::MarkScanComplete(ffindexstore::VolumeRowId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool result = store_.MarkScanComplete(id);
    if (result) RecordMetadataOnlyUpdateLocked();
    return result;
}

bool IndexPipeline::SetJournalPosition(ffindexstore::VolumeRowId id, uint64_t journalId, uint64_t resumeUsn) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool result = store_.SetJournalPosition(id, journalId, resumeUsn);
    if (result) RecordMetadataOnlyUpdateLocked();
    return result;
}

bool IndexPipeline::SetLastReconciliationTime(ffindexstore::VolumeRowId id, uint64_t nowTimestamp) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool result = store_.SetLastReconciliationTime(id, nowTimestamp);
    if (result) RecordMetadataOnlyUpdateLocked();
    return result;
}

bool IndexPipeline::ForgetVolume(ffindexstore::VolumeRowId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!store_.ForgetVolume(id)) {
        return false;
    }
    reconciliationSeen_.erase(id);
    InvalidateCachedVolumesLocked();
    cachedVolumeRootFrns_.erase(id);
    // Same commit-before-apply ordering as ingestion (design.md D4): the
    // projection's copy of this volume's entries is only dropped once the
    // durable rows are actually gone, so no stale entries keep being
    // exported/published for a forgotten volume.
    projection_.RemoveVolume(id);
    AdvanceQueryVisibleEpochLocked(id, QueryMutationReason::Forget, true);
    return true;
}

void IndexPipeline::BeginReconciliationPass(ffindexstore::VolumeRowId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    reconciliationSeen_[id] = ReconciliationPassState{};
    RecordMetadataOnlyUpdateLocked();
}

bool IndexPipeline::IsReconciliationPassActive(ffindexstore::VolumeRowId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return reconciliationSeen_.find(id) != reconciliationSeen_.end();
}

void IndexPipeline::AbortReconciliationPass(ffindexstore::VolumeRowId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (reconciliationSeen_.erase(id) != 0) {
        RecordMetadataOnlyUpdateLocked();
    }
}

void IndexPipeline::FinishReconciliationPass(ffindexstore::VolumeRowId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = reconciliationSeen_.find(id);
    if (it == reconciliationSeen_.end()) {
        return;
    }
    if (it->second.incomplete) {
        // An in-pass allocation failure degraded the volume to cold residency
        // before the seen-set could record every observed row. Refuse to
        // finalize deletions against an incomplete seen-set and keep the pass
        // active so VolumeSessionManager routes through retryFinalization().
        RecordMetadataOnlyUpdateLocked();
        return;
    }
    const auto& seen = it->second.seen;

    const bool hasRulesForReconcile = volumeRules_.find(id) != volumeRules_.end();
    std::vector<ffindexstore::EntryChange> removals;
    bool enumerationSucceeded = false;
    const auto existingIds = store_.ListEntryIds(id, &enumerationSucceeded);
    if (!enumerationSucceeded) {
        // durable-cold-search-index-and-hybrid-residency 4.2: a failed read
        // is not successful exhaustion. Keep the obligation for the normal
        // manager retry path; no removals committed and no successful
        // reconciliation timestamp may be published.
        RecordMetadataOnlyUpdateLocked();
        return;
    }
    for (const auto& existingId : existingIds) {
        const bool notSeen = seen.find(existingId) == seen.end();
        const bool excluded = hasRulesForReconcile && !IsEntryIncludedLocked(id, existingId);
        if (notSeen || excluded) {
            ffindexstore::EntryRecord marker;
            marker.id = existingId;
            removals.push_back({ffindexstore::EntryChangeKind::Remove, marker});
        }
    }

    bool searchableMutation = false;
    bool secondaryApplied = true;
    size_t committedRemovals = 0;
    if (!removals.empty()) {
#ifdef FF_INDEX_PIPELINE_TESTING
        const bool injectedFailure = ShouldInjectSecondaryPruningFailureLocked(
            SecondaryPruningBoundary::ReconciliationRemoval, id, removals);
#else
        const bool injectedFailure = false;
#endif
        if (!injectedFailure) {
            // wal-lifecycle: the mass removal is applied in bounded chunks,
            // each its own committed transaction, with a checkpoint decision
            // between chunks -- a multi-million-row reconciliation can no
            // longer accumulate a single-transaction WAL the size of the
            // whole removal set (the 960 MB-class burst). Removals are
            // idempotent derived state: a crash or failure between chunks
            // leaves exactly the committed prefix applied and the pass's
            // obligation retained below, so the next pass re-derives the
            // rest. The projection mirrors the committed prefix in ONE bulk
            // pass afterwards (per-chunk projection passes would re-trigger
            // the filename-accelerator rebuild per chunk).
            constexpr size_t kReconciliationRemovalChunkRows = 5'000;
            std::vector<ffindexstore::FileId> committedIds;
            committedIds.reserve(removals.size());
            for (size_t begin = 0; begin < removals.size(); begin += kReconciliationRemovalChunkRows) {
                const size_t end = (std::min)(begin + kReconciliationRemovalChunkRows, removals.size());
                std::vector<ffindexstore::EntryChange> chunk(
                    removals.begin() + static_cast<std::ptrdiff_t>(begin),
                    removals.begin() + static_cast<std::ptrdiff_t>(end));
                if (!store_.ApplyBatch(id, chunk)) {
                    secondaryApplied = false;
                    break;
                }
                for (size_t index = begin; index < end; ++index) {
                    committedIds.push_back(removals[index].record.id);
                }
                store_.CheckpointIfWalExceeds(kWalForceCheckpointThresholdBytes);
            }
            committedRemovals = committedIds.size();
            if (!committedIds.empty()) {
                // large-index-lifecycle-and-search-scalability 4.4: reconciliation
                // mass removal is the same bulk case as rule pruning.
                projection_.RemoveBatch(id, committedIds);
                searchableMutation = true;
            }
        } else {
            secondaryApplied = false;
        }
    }

    if (secondaryApplied || removals.empty()) {
        reconciliationSeen_.erase(it);
    } else {
        // Durable removal did not fully apply: retain the current pass's
        // obligation so the next reconciliation or retry still owes the
        // remaining deletions (already-committed chunks are idempotently
        // re-derived and no-ops). A partially-applied pass DID mutate the
        // searchable set for its committed prefix and must advance the
        // epoch; a wholly-unapplied pass advances nothing.
        if (committedRemovals == 0) {
            searchableMutation = false;
        }
    }

    if (searchableMutation) {
        AdvanceQueryVisibleEpochLocked(id, QueryMutationReason::EntryMutation);
    } else {
        RecordMetadataOnlyUpdateLocked();
    }
}

ffprotocol::PooledSnapshotMap IndexPipeline::ExportDirectorySnapshotBoundedPooled(
    ffindexstore::VolumeRowId id, const std::wstring& rootPathPrefix, size_t maxDirectories) {
    if (maxDirectories == 0) {
        return {};
    }
    // Bounded publication keeps the shallowest directories first (BFS depth
    // ordering: root -> depth 1 -> depth 2 -> ..., lexicographical within the
    // same depth) so top-level folders (C:\, C:\Users, C:\Windows,
    // C:\Program Files) are always preserved instead of being evicted by deep
    // lexicographically earlier subtrees such as C:\ProgramData\...
    //
    // performance-closure-and-multisurface-acceleration 6.1: this is the
    // single export core. Entry names land in per-directory pools
    // (PooledSnapshotDirectoryBuilder) instead of per-entry owning
    // std::wstring allocations; the owning exports below are converting
    // wrappers so the traversal and the bounded-eviction semantics exist
    // exactly once.
    struct DepthPathKey {
        size_t depth = 0;
        std::wstring path;

        bool operator<(const DepthPathKey& other) const noexcept {
            if (depth != other.depth) return depth < other.depth;
            return path < other.path;
        }
        bool operator>=(const DepthPathKey& other) const noexcept {
            return !(*this < other);
        }
    };

    std::unique_lock<std::mutex> lock(mutex_);
    if (projection_.NeedsReload(id)) {
        const size_t lowWatermark = projection_.LowWatermarkBytes();
        const size_t currentBytes = projection_.EstimatedMemoryBytes();
        constexpr size_t kMinBytesPerEntry =
            sizeof(ffindexstore::ProjectionEntry) + sizeof(uint64_t) +
            sizeof(ffindexstore::EntryKey) + sizeof(uint32_t) + 16;
        const uint64_t maxExtraRows = currentBytes < lowWatermark
            ? static_cast<uint64_t>((lowWatermark - currentBytes) / kMinBytesPerEntry)
            : 0;
        bool reloaded = false;
        if (maxExtraRows > 0) {
            const uint64_t entryCount = store_.CountEntriesUpTo(id, maxExtraRows + 1);
            if (entryCount <= maxExtraRows && projection_.CanReloadVolumeWithinBudget(entryCount)) {
                reloaded = projection_.ReloadEvictedVolume(store_, id);
                AdvanceResidencyEpochsForStructuralChangeLocked();
            }
        }
        if (!reloaded) {
            // Serve the bounded directory snapshot directly from a WAL read
            // snapshot without mutating or thrashing Projection when the
            // evicted volume exceeds budget.
            auto reader = store_.OpenReadSession({readSessionFaultInjector_});
            if (!reader) {
                return {};
            }
            const uint64_t snapEpoch = lifecycleEpoch_.load(std::memory_order_acquire);
            CounterLease readerLease(activeDurableReaders_, peakDurableReaders_);
            (void)readerLease;
            lock.unlock();

            if (lifecycleEpoch_.load(std::memory_order_acquire) != snapEpoch) {
                return {};
            }
            struct DirNode {
                ffindexstore::FileId frn;
                ffindexstore::FileId parentFrn;
            };
            struct FileIdHash {
                size_t operator()(const ffindexstore::FileId& f) const noexcept {
                    return std::hash<uint64_t>{}(f.low) ^ (std::hash<uint64_t>{}(f.high) * 0x9e3779b97f4a7c15ULL);
                }
            };
            std::map<DepthPathKey, DirNode> frontier;
            std::unordered_set<ffindexstore::FileId, FileIdHash> visitedDirs;
            if (!reader->ForEachRootDirectory(id, [&](const ffindexstore::EntryRecord& root) {
                    const DepthPathKey rootKey{0, rootPathPrefix};
                    if (frontier.size() < maxDirectories || rootKey < std::prev(frontier.end())->first) {
                        frontier.emplace(rootKey, DirNode{root.id, root.parentId});
                        if (frontier.size() > maxDirectories) {
                            frontier.erase(std::prev(frontier.end()));
                        }
                    }
                    return true;
                })) {
                return {};
            }

            ffprotocol::PooledSnapshotMap coldResult;
            while (!frontier.empty() && coldResult.size() < maxDirectories) {
                if (lifecycleEpoch_.load(std::memory_order_acquire) != snapEpoch) {
                    return {};
                }
                auto first = frontier.begin();
                const size_t dirDepth = first->first.depth;
                std::wstring dirPath = first->first.path;
                const DirNode dir = first->second;
                frontier.erase(first);
                if (!visitedDirs.insert(dir.frn).second) {
                    continue;
                }

                ffprotocol::PooledSnapshotDirectoryBuilder builder;
                builder.SetStatus(ffprotocol::DirectoryEnumerationStatus::Success);
                builder.SetIdentity(id, dir.frn.low, dir.frn.high, dir.parentFrn.low, dir.parentFrn.high);
                const size_t remainingBudget = maxDirectories - coldResult.size();
                const size_t frontierCap = remainingBudget > 1 ? remainingBudget - 1 : 0;

                if (!reader->ForEachDirectChildUntil(id, dir.frn, [&](const ffindexstore::EntryRecord& child) {
                        if (child.id == dir.frn) {
                            return true;
                        }
                        const bool isDir = (child.attributes & kFileAttributeDirectory) != 0;
                        builder.AddEntry(
                            child.name,
                            isDir,
                            child.sizeBytes,
                            child.allocatedSizeBytes,
                            child.allocatedSizeKnown,
                            child.attributes,
                            child.creationTime,
                            child.lastModifiedTime,
                            id,
                            child.id.low,
                            child.id.high,
                            child.parentId.low,
                            child.parentId.high);
                        if (isDir && frontierCap > 0 && !(child.id == dir.frn) &&
                            visitedDirs.find(child.id) == visitedDirs.end() && !child.name.empty()) {
                            std::wstring childPath = dirPath;
                            childPath.push_back(L'\\');
                            childPath.append(reinterpret_cast<const wchar_t*>(child.name.data()), child.name.size());
                            DepthPathKey childKey{dirDepth + 1, std::move(childPath)};
                            if (frontier.size() < frontierCap || childKey < std::prev(frontier.end())->first) {
                                frontier.emplace(std::move(childKey), DirNode{child.id, child.parentId});
                                if (frontier.size() > frontierCap) {
                                    frontier.erase(std::prev(frontier.end()));
                                }
                            }
                        }
                        return true;
                    })) {
                    return {};
                }
                coldResult.emplace(std::move(dirPath), std::move(builder).Build());
            }
            return coldResult;
        }
    }
    std::map<DepthPathKey, ffprotocol::PooledSnapshotDirectory> bounded;
    // accelerate-startup-and-indexed-search-workloads D4: single parent-chain
    // walk per directory (reusing one segment scratch vector) plus early
    // bounded rejection BEFORE allocating or populating child entries for
    // directories that would be immediately evicted from the top-maxDirectories
    // BFS depth-first map.
    std::vector<std::u16string_view> segmentsReversed;
    segmentsReversed.reserve(32);
    struct FileIdHash {
        size_t operator()(const ffindexstore::FileId& f) const noexcept {
            return std::hash<uint64_t>{}(f.low) ^ (std::hash<uint64_t>{}(f.high) * 0x9e3779b97f4a7c15ULL);
        }
    };
    constexpr size_t kStackVisitedCap = 32;
    std::array<ffindexstore::FileId, kStackVisitedCap> stackVisited{};
    std::unordered_set<ffindexstore::FileId, FileIdHash> visitedFrns;
    const size_t maxWalkDepth = (std::min)(projection_.EntryCount() + 1, size_t{4096});
    projection_.ForEachEntry([&](const ffindexstore::EntryKey& key, const ffindexstore::ProjectionEntry& entry) {
        if (key.volumeRowId != id || (entry.attributes & kFileAttributeDirectory) == 0) {
            return;
        }
        std::wstring fullPath;
        size_t pathDepth = 0;
        if (entry.parentFrn == entry.frn) {
            fullPath = rootPathPrefix;
        } else {
            segmentsReversed.clear();
            const ffindexstore::ProjectionEntry* cur = &entry;
            size_t totalChars = rootPathPrefix.size();
            size_t stackCount = 0;
            bool usingHeapVisited = false;
            visitedFrns.clear();
            for (size_t depth = 0; depth < maxWalkDepth; ++depth) {
                if (cur->parentFrn == cur->frn) {
                    // Reached volume root: omit root's own name (equivalent to
                    // ReconstructPath + StripVolumeRootName in one walk).
                    break;
                }
                // Check full 128-bit FileId cycle BEFORE pushing segment.
                if (!usingHeapVisited) {
                    bool seen = false;
                    for (size_t i = 0; i < stackCount; ++i) {
                        if (stackVisited[i] == cur->frn) {
                            seen = true;
                            break;
                        }
                    }
                    if (seen) break;
                    if (stackCount < kStackVisitedCap) {
                        stackVisited[stackCount++] = cur->frn;
                    } else {
                        usingHeapVisited = true;
                        visitedFrns.reserve(kStackVisitedCap * 2);
                        for (size_t i = 0; i < stackCount; ++i) {
                            visitedFrns.insert(stackVisited[i]);
                        }
                        if (!visitedFrns.insert(cur->frn).second) break;
                    }
                } else {
                    if (!visitedFrns.insert(cur->frn).second) break;
                }
                const std::u16string_view seg = projection_.Names().Get(cur->nameId);
                segmentsReversed.push_back(seg);
                if (!seg.empty()) {
                    ++pathDepth;
                }
                totalChars += 1 + seg.size();
                const ffindexstore::ProjectionEntry* parent = projection_.Find(id, cur->parentFrn);
                if (parent == nullptr) {
                    break;
                }
                cur = parent;
            }
            // Fast depth-only reject before allocating fullPath or building
            // child entries when the bounded map already holds maxDirectories
            // shallower directories.
            if (bounded.size() >= maxDirectories && pathDepth > bounded.rbegin()->first.depth) {
                return;
            }
            fullPath.reserve(totalChars);
            fullPath.assign(rootPathPrefix);
            for (auto it = segmentsReversed.rbegin(); it != segmentsReversed.rend(); ++it) {
                if (!it->empty()) {
                    fullPath.push_back(L'\\');
                    for (const char16_t ch : *it) {
                        fullPath.push_back(static_cast<wchar_t>(ch));
                    }
                }
            }
        }
        DepthPathKey dirKey{pathDepth, std::move(fullPath)};
        // Early reject: if the bounded map is already full and this (depth,
        // path) key is >= the current deepest/largest key, inserting it would
        // either be a duplicate or immediately evicted. Skip building all
        // child entries for this directory.
        if (bounded.size() >= maxDirectories && dirKey >= bounded.rbegin()->first) {
            return;
        }
        ffprotocol::PooledSnapshotDirectoryBuilder builder;
        builder.SetStatus(ffprotocol::DirectoryEnumerationStatus::Success);
        builder.SetIdentity(entry.volumeRowId, entry.frn.low, entry.frn.high,
                            entry.parentFrn.low, entry.parentFrn.high);
        if (std::span<const uint32_t> children = projection_.ChildIndices(id, entry.frn); !children.empty()) {
            for (uint32_t childIndex : children) {
                const auto& child = projection_.EntryAt(childIndex);
                // allocated-size-storage-accuracy 5.3/D6: carry the
                // projection's explicit known state into the snapshot.
                builder.AddEntry(
                    projection_.Names().Get(child.nameId),
                    (child.attributes & kFileAttributeDirectory) != 0,
                    child.sizeBytes,
                    child.allocatedSizeBytes,
                    child.allocatedSizeKnown,
                    child.attributes,
                    child.creationTime,
                    child.lastModifiedTime,
                    child.volumeRowId,
                    child.frn.low,
                    child.frn.high,
                    child.parentFrn.low,
                    child.parentFrn.high);
            }
        }
        bounded.emplace(std::move(dirKey), std::move(builder).Build());
        if (bounded.size() > maxDirectories) {
            auto largest = std::prev(bounded.end());
            bounded.erase(largest);
        }
    });
    ffprotocol::PooledSnapshotMap result;
    while (!bounded.empty()) {
        auto node = bounded.extract(bounded.begin());
        result.emplace(std::move(node.key().path), std::move(node.mapped()));
    }
    return result;
}

namespace {

std::map<std::wstring, ffprotocol::SnapshotDirectory> ToOwningSnapshotMap(
    const ffprotocol::PooledSnapshotMap& pooled) {
    std::map<std::wstring, ffprotocol::SnapshotDirectory> result;
    for (const auto& [path, directory] : pooled) {
        ffprotocol::SnapshotDirectory owned;
        owned.status = directory.status;
        owned.volumeRowId = directory.volumeRowId;
        owned.directoryIdLow = directory.directoryIdLow;
        owned.directoryIdHigh = directory.directoryIdHigh;
        owned.parentIdLow = directory.parentIdLow;
        owned.parentIdHigh = directory.parentIdHigh;
        owned.entries.reserve(directory.entries.size());
        for (const auto& entry : directory.entries) {
            ffprotocol::SnapshotDirectoryEntry ownedEntry;
            ownedEntry.name = std::wstring(entry.name);
            ownedEntry.isDirectory = entry.isDirectory;
            ownedEntry.sizeBytes = entry.sizeBytes;
            ownedEntry.allocatedSizeBytes = entry.allocatedSizeBytes;
            ownedEntry.allocatedSizeKnown = entry.allocatedSizeKnown;
            ownedEntry.attributes = entry.attributes;
            ownedEntry.creationTime = entry.creationTime;
            ownedEntry.lastModifiedTime = entry.lastModifiedTime;
            ownedEntry.volumeRowId = entry.volumeRowId;
            ownedEntry.fileIdLow = entry.fileIdLow;
            ownedEntry.fileIdHigh = entry.fileIdHigh;
            ownedEntry.parentIdLow = entry.parentIdLow;
            ownedEntry.parentIdHigh = entry.parentIdHigh;
            owned.entries.push_back(std::move(ownedEntry));
        }
        result.emplace(path, std::move(owned));
    }
    return result;
}

}  // namespace

std::map<std::wstring, ffprotocol::SnapshotDirectory> IndexPipeline::ExportDirectorySnapshot(
    ffindexstore::VolumeRowId id, const std::wstring& rootPathPrefix) {
    return ToOwningSnapshotMap(ExportDirectorySnapshotBoundedPooled(
        id, rootPathPrefix, (std::numeric_limits<size_t>::max)()));
}

std::map<std::wstring, ffprotocol::SnapshotDirectory> IndexPipeline::ExportDirectorySnapshotBounded(
    ffindexstore::VolumeRowId id, const std::wstring& rootPathPrefix, size_t maxDirectories) {
    return ToOwningSnapshotMap(ExportDirectorySnapshotBoundedPooled(id, rootPathPrefix, maxDirectories));
}

std::optional<ffindexstore::FileId> IndexPipeline::FindVolumeRootFrnLocked(
    ffindexstore::VolumeRowId volumeId) const {
    if (const auto cachedIt = cachedVolumeRootFrns_.find(volumeId); cachedIt != cachedVolumeRootFrns_.end()) {
        const auto* entry = projection_.Find(volumeId, cachedIt->second);
        if (entry != nullptr && entry->parentFrn == entry->frn) {
            return cachedIt->second;
        }
        cachedVolumeRootFrns_.erase(cachedIt);
    }

    constexpr std::array<uint64_t, 2> kCommonNtfsRootFrns = {5ULL, 0x0005000000000005ULL};
    for (const uint64_t candidateLow : kCommonNtfsRootFrns) {
        const ffindexstore::FileId candidate{candidateLow, 0};
        const auto* entry = projection_.Find(volumeId, candidate);
        if (entry != nullptr && entry->parentFrn == entry->frn) {
            cachedVolumeRootFrns_[volumeId] = candidate;
            return candidate;
        }
    }

    std::optional<ffindexstore::FileId> found;
    projection_.ForEachEntryUntil(
        [&](const ffindexstore::EntryKey& key, const ffindexstore::ProjectionEntry& entry) {
            if (key.volumeRowId == volumeId && entry.parentFrn == entry.frn) {
                found = entry.frn;
            }
        },
        [&]() { return found.has_value(); });
    if (found.has_value()) {
        cachedVolumeRootFrns_[volumeId] = *found;
    }
    return found;
}

std::optional<IndexPipeline::SubtreeRootMatch> IndexPipeline::FindSubtreeRootLocked(
    ffindexstore::VolumeRowId volumeId, const std::wstring& volumePrefix,
    const std::wstring& scopePath) const {
    if (volumePrefix.size() < 2 || volumePrefix[1] != L':' || scopePath.empty()) {
        return std::nullopt;
    }

    std::wstring normalized = scopePath;
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    if (normalized.starts_with(L"\\\\?\\")) {
        normalized.erase(0, 4);
    }
    if (normalized.size() < 2 || normalized[1] != L':') {
        return std::nullopt;
    }
    const wchar_t targetDrive = static_cast<wchar_t>(towupper(volumePrefix[0]));
    if (static_cast<wchar_t>(towupper(normalized[0])) != targetDrive) {
        return std::nullopt;
    }
    while (normalized.size() > 3 && normalized.back() == L'\\') {
        normalized.pop_back();
    }

    const auto rootFrnOpt = FindVolumeRootFrnLocked(volumeId);
    if (!rootFrnOpt.has_value()) {
        return std::nullopt;
    }

    std::wstring canonicalPrefix;
    canonicalPrefix.push_back(targetDrive);
    canonicalPrefix.push_back(L':');

    size_t pos = 2;
    while (pos < normalized.size() && normalized[pos] == L'\\') {
        ++pos;
    }
    if (pos >= normalized.size()) {
        return SubtreeRootMatch{*rootFrnOpt, canonicalPrefix + L"\\", true};
    }

    ffindexstore::FileId currentFrn = *rootFrnOpt;
    std::wstring canonicalPath = canonicalPrefix;
    while (pos < normalized.size()) {
        const size_t sep = normalized.find(L'\\', pos);
        const size_t len = (sep == std::wstring::npos) ? (normalized.size() - pos) : (sep - pos);
        const std::wstring_view segment(normalized.data() + pos, len);
        if (!segment.empty()) {
            bool matchedChild = false;
            for (const uint32_t childSlot : projection_.ChildIndices(volumeId, currentFrn)) {
                const auto& child = projection_.EntryAt(childSlot);
                if (child.frn == currentFrn || (child.attributes & kFileAttributeDirectory) == 0) {
                    continue;
                }
                const std::u16string_view childName = projection_.Names().Get(child.nameId);
                if (childName.size() == segment.size() &&
                    ffsearch::CompareOrdinal16(childName, segment) == 0) {
                    currentFrn = child.frn;
                    canonicalPath.push_back(L'\\');
                    canonicalPath.append(reinterpret_cast<const wchar_t*>(childName.data()), childName.size());
                    matchedChild = true;
                    break;
                }
            }
            if (!matchedChild) {
                return std::nullopt;
            }
        }
        if (sep == std::wstring::npos) {
            break;
        }
        pos = sep + 1;
        while (pos < normalized.size() && normalized[pos] == L'\\') {
            ++pos;
        }
    }

    return SubtreeRootMatch{currentFrn, std::move(canonicalPath), false};
}

std::optional<ffprotocol::StorageSnapshotPayload> IndexPipeline::ExportStorageSnapshot(
    const std::wstring& scopePath) const {
    if (scopePath.empty()) {
        return std::nullopt;
    }

    std::wstring normalizedScope = scopePath;
    std::replace(normalizedScope.begin(), normalizedScope.end(), L'/', L'\\');
    if (normalizedScope.starts_with(L"\\\\?\\")) {
        normalizedScope.erase(0, 4);
    }
    if (normalizedScope.size() < 2 || normalizedScope[1] != L':' || !iswalpha(normalizedScope[0])) {
        return std::nullopt;
    }
    std::wstring targetPrefix;
    targetPrefix.push_back(static_cast<wchar_t>(towupper(normalizedScope[0])));
    targetPrefix.push_back(L':');

    // Pre-pass: resolve any uncached volume drive letters outside mutex_.
    {
        std::vector<std::pair<ffindexstore::VolumeRowId, ffindexstore::VolumeKey>> unresolvedVolumes;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!store_.IsOpen()) {
                return std::nullopt;
            }
            for (const auto& meta : store_.GetAllVolumesWithoutEntryCounts()) {
                const auto ruleIt = volumeRules_.find(meta.rowId);
                if (ruleIt != volumeRules_.end()) {
                    if (!ruleIt->second.enabled) continue;
                    if (!NormalizeVolumePrefix(ruleIt->second.key).empty()) continue;
                }
                if (cachedVolumePrefixes_.contains(meta.rowId)) continue;
                unresolvedVolumes.emplace_back(meta.rowId, meta.key);
            }
        }
        if (!unresolvedVolumes.empty()) {
            std::vector<std::pair<ffindexstore::VolumeRowId, std::wstring>> resolved;
            resolved.reserve(unresolvedVolumes.size());
            for (const auto& [rowId, key] : unresolvedVolumes) {
                const wchar_t driveLetter = ResolveDriveLetterForVolumeKey(key);
                if (driveLetter != L'\0') {
                    std::wstring resolvedPrefix;
                    resolvedPrefix.push_back(static_cast<wchar_t>(towupper(driveLetter)));
                    resolvedPrefix.push_back(L':');
                    resolved.emplace_back(rowId, std::move(resolvedPrefix));
                }
            }
            if (!resolved.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (store_.IsOpen()) {
                    for (auto& [rowId, resolvedPrefix] : resolved) {
                        cachedVolumePrefixes_.try_emplace(rowId, std::move(resolvedPrefix));
                    }
                }
            }
        }
    }

    constexpr uint32_t kAttrSparseFile = 0x00000200u;
    constexpr uint32_t kAttrCompressed = 0x00000800u;
    constexpr uint32_t kAttrOffline = 0x00001000u;
    constexpr uint32_t kAttrRecallOnOpen = 0x00040000u;
    constexpr uint32_t kAttrRecallOnDataAccess = 0x00400000u;
    constexpr uint32_t kAttrCloudMask = kAttrOffline | kAttrRecallOnOpen | kAttrRecallOnDataAccess;
    constexpr uint32_t kAttrSparseOrCompressedMask = kAttrSparseFile | kAttrCompressed;
    constexpr size_t kMaxExportDepth = 4096;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!store_.IsOpen()) {
        return std::nullopt;
    }

    ffindexstore::VolumeRowId targetVolumeId = 0;
    const ffprotocol::VolumeSetting* volumeSetting = nullptr;
    for (const auto& meta : store_.GetAllVolumesWithoutEntryCounts()) {
        std::wstring prefix;
        const auto ruleIt = volumeRules_.find(meta.rowId);
        if (ruleIt != volumeRules_.end()) {
            if (!ruleIt->second.enabled) continue;
            prefix = NormalizeVolumePrefix(ruleIt->second.key);
        }
        if (prefix.empty()) {
            const auto cachedIt = cachedVolumePrefixes_.find(meta.rowId);
            if (cachedIt != cachedVolumePrefixes_.end()) {
                prefix = cachedIt->second;
            }
        }
        if (prefix == targetPrefix) {
            targetVolumeId = meta.rowId;
            if (ruleIt != volumeRules_.end() && !ruleIt->second.rules.empty()) {
                volumeSetting = &ruleIt->second;
            }
            break;
        }
    }
    if (targetVolumeId == 0 || projection_.NeedsReload(targetVolumeId)) {
        return std::nullopt;
    }

    const auto rootMatch = FindSubtreeRootLocked(targetVolumeId, targetPrefix, scopePath);
    if (!rootMatch.has_value()) {
        return std::nullopt;
    }

    const auto* rootEntry = projection_.Find(targetVolumeId, rootMatch->frn);
    if (rootEntry == nullptr || (rootEntry->attributes & kFileAttributeDirectory) == 0) {
        return std::nullopt;
    }
    if (projection_.ChildIndices(targetVolumeId, rootMatch->frn).empty()) {
        return std::nullopt;
    }

    ffprotocol::StorageSnapshotPayload payload;
    payload.rootPath = rootMatch->canonicalPath;
    payload.isPartial = false;

    const std::wstring rootDisplayName = rootMatch->isVolumeRoot
        ? rootMatch->canonicalPath
        : ToWString(projection_.Names().Get(rootEntry->nameId));
    if (rootDisplayName.empty() ||
        rootDisplayName.size() > (std::numeric_limits<uint16_t>::max)()) {
        return std::nullopt;
    }

    const uint64_t initialBytes = ffprotocol::ComputeStorageSnapshotByteSize(
        payload.rootPath.size(), 1, rootDisplayName.size());
    if (initialBytes == UINT64_MAX || initialBytes > ffprotocol::kStorageSnapshotMaxBytes) {
        return std::nullopt;
    }
    uint64_t currentBytes = initialBytes;

    payload.nodes.reserve(4096);
    payload.namePool.reserve(65536);

    uint8_t rootFlags = ffprotocol::kStorageSnapFlagDir;
    if ((rootEntry->attributes & kAttrCloudMask) != 0) {
        rootFlags |= ffprotocol::kStorageSnapFlagCloudPlaceholder;
    }
    if ((rootEntry->attributes & kAttrSparseOrCompressedMask) != 0) {
        rootFlags |= ffprotocol::kStorageSnapFlagSparseOrCompressed;
    }
    payload.namePool.insert(payload.namePool.end(), rootDisplayName.begin(), rootDisplayName.end());
    ffprotocol::StorageSnapshotNodeWire rootWire{};
    rootWire.parentIdx = UINT32_MAX;
    rootWire.nameOffset = 0;
    rootWire.nameLen = static_cast<uint16_t>(rootDisplayName.size());
    rootWire.flags = rootFlags;
    rootWire.reserved = 0;
    rootWire.logicalBytes = 0;
    rootWire.allocatedBytes = 0;
    rootWire.modifiedTime = rootEntry->lastModifiedTime;
    payload.nodes.push_back(rootWire);

    struct BfsDir {
        ffindexstore::FileId frn{};
        uint32_t nodeIdx = 0;
        std::wstring dirPath;
        size_t depth = 0;
    };
    std::deque<BfsDir> queue;
    queue.push_back(BfsDir{
        rootMatch->frn,
        0,
        volumeSetting != nullptr ? rootMatch->canonicalPath : std::wstring{},
        0});
    std::unordered_set<ffindexstore::FileId, FileIdHash> visited;
    visited.reserve(4096);
    visited.insert(rootMatch->frn);

    bool capReached = false;
    while (!queue.empty() && !capReached) {
        BfsDir current = std::move(queue.front());
        queue.pop_front();

        for (const uint32_t childSlot : projection_.ChildIndices(targetVolumeId, current.frn)) {
            const auto& child = projection_.EntryAt(childSlot);
            if (child.frn == current.frn) {
                continue;
            }
            if (!visited.insert(child.frn).second) {
                continue;
            }
            const std::u16string_view rawName = projection_.Names().Get(child.nameId);
            if (rawName.empty() || rawName.size() > (std::numeric_limits<uint16_t>::max)()) {
                continue;
            }

            std::wstring childPath;
            if (volumeSetting != nullptr) {
                childPath.reserve(current.dirPath.size() + 1 + rawName.size());
                childPath.append(current.dirPath);
                if (!childPath.empty() && childPath.back() != L'\\') {
                    childPath.push_back(L'\\');
                }
                childPath.append(reinterpret_cast<const wchar_t*>(rawName.data()), rawName.size());
                if (!ffprotocol::IsPathIncluded(*volumeSetting, childPath)) {
                    continue;
                }
            }

            const uint64_t addBytes = sizeof(ffprotocol::StorageSnapshotNodeWire) +
                static_cast<uint64_t>(rawName.size()) * sizeof(wchar_t);
            const uint64_t nextPoolChars = static_cast<uint64_t>(payload.namePool.size()) +
                static_cast<uint64_t>(rawName.size());
            if (payload.nodes.size() >= ffprotocol::kStorageSnapshotMaxNodes ||
                addBytes > ffprotocol::kStorageSnapshotMaxBytes - currentBytes ||
                nextPoolChars > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())) {
                payload.isPartial = true;
                capReached = true;
                break;
            }

            const bool isDir = (child.attributes & kFileAttributeDirectory) != 0;
            uint8_t flags = 0;
            if (isDir) flags |= ffprotocol::kStorageSnapFlagDir;
            if ((child.attributes & kAttrCloudMask) != 0) {
                flags |= ffprotocol::kStorageSnapFlagCloudPlaceholder;
            }
            if (child.allocatedSizeKnown) {
                flags |= ffprotocol::kStorageSnapFlagAllocatedKnown;
            }
            if ((child.attributes & kAttrSparseOrCompressedMask) != 0) {
                flags |= ffprotocol::kStorageSnapFlagSparseOrCompressed;
            }

            const uint32_t nameOffset = static_cast<uint32_t>(payload.namePool.size());
            const auto* widePtr = reinterpret_cast<const wchar_t*>(rawName.data());
            payload.namePool.insert(payload.namePool.end(), widePtr, widePtr + rawName.size());

            ffprotocol::StorageSnapshotNodeWire node{};
            node.parentIdx = current.nodeIdx;
            node.nameOffset = nameOffset;
            node.nameLen = static_cast<uint16_t>(rawName.size());
            node.flags = flags;
            node.reserved = 0;
            node.logicalBytes = isDir ? 0 : child.sizeBytes;
            node.allocatedBytes = (!isDir && child.allocatedSizeKnown) ? child.allocatedSizeBytes : 0;
            node.modifiedTime = child.lastModifiedTime;

            const uint32_t childNodeIdx = static_cast<uint32_t>(payload.nodes.size());
            payload.nodes.push_back(node);
            currentBytes += addBytes;

            if (isDir) {
                if (current.depth + 1 < kMaxExportDepth) {
                    queue.push_back(BfsDir{child.frn, childNodeIdx, std::move(childPath), current.depth + 1});
                } else {
                    payload.isPartial = true;
                }
            }
        }
    }

    if (payload.nodes.size() <= 1) {
        return std::nullopt;
    }
    return payload;
}

std::optional<ffindexstore::Projection::FolderAggregate> IndexPipeline::GetFolderAggregate(ffindexstore::VolumeRowId volumeId, ffindexstore::FileId parentFrn) {
    const uint64_t aggregateLifecycleEpoch = lifecycleEpoch_.load(std::memory_order_acquire);
    std::unique_ptr<ffindexstore::StoreReadSession> reader;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lifecycleEpoch_.load(std::memory_order_acquire) != aggregateLifecycleEpoch || !store_.IsOpen()) {
            return std::nullopt;
        }
        if (!projection_.NeedsReload(volumeId)) {
            return projection_.GetFolderAggregate(volumeId, parentFrn);
        }
        // nonblocking-indexed-read-plane 3.3: a cold aggregate gets its own
        // WAL snapshot, so a recursive CTE cannot hold the writer pipeline
        // mutex while a broad evicted subtree is being summed.
        reader = store_.OpenReadSession({readSessionFaultInjector_});
    }
    if (!reader) {
        readerFailures_.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    CounterLease aggregateReaderLease(activeDurableReaders_, peakDurableReaders_);
    (void)aggregateReaderLease;
    if (lifecycleEpoch_.load(std::memory_order_acquire) != aggregateLifecycleEpoch) {
        return std::nullopt;
    }
    if (!reader->FindEntry(volumeId, parentFrn).has_value()) {
        if (reader->Failed()) readerFailures_.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    if (lifecycleEpoch_.load(std::memory_order_acquire) != aggregateLifecycleEpoch) {
        return std::nullopt;
    }
    const auto durable = reader->GetFolderAggregate(volumeId, parentFrn);
    if (reader->Failed() || lifecycleEpoch_.load(std::memory_order_acquire) != aggregateLifecycleEpoch) {
        if (reader->Failed()) readerFailures_.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    ffindexstore::Projection::FolderAggregate result;
    result.itemCount = durable.itemCount;
    result.totalSizeBytes = durable.totalSizeBytes;
    result.totalAllocatedSizeBytes = durable.totalAllocatedSizeBytes;
    result.allocatedBytesKnownCount = durable.allocatedBytesKnownCount;
    result.allocatedBytesTotalCount = durable.allocatedBytesTotalCount;
    result.complete = durable.complete;
    result.truncatedOrOverflowed = durable.truncatedOrOverflowed;
    return result;
}

void IndexPipeline::SetProjectionMemoryBudget(const size_t maximumBytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::unordered_map<ffindexstore::VolumeRowId, bool> before;
    for (const auto& metadata : store_.GetAllVolumesWithoutEntryCounts()) {
        before.emplace(metadata.rowId, projection_.NeedsReload(metadata.rowId));
    }
    const bool evictedOrCompacted = projection_.SetMaximumMemoryBytes(maximumBytes);
    bool residencyChanged = evictedOrCompacted;
    for (const auto& metadata : store_.GetAllVolumesWithoutEntryCounts()) {
        const bool after = projection_.NeedsReload(metadata.rowId);
        const auto beforeIt = before.find(metadata.rowId);
        if (beforeIt == before.end() || beforeIt->second != after) {
            residencyChanged = true;
        }
    }
    if (residencyChanged) {
        AdvanceResidencyEpochsForStructuralChangeLocked();
    } else {
        RecordMetadataOnlyUpdateLocked();
    }
}

ffindexstore::Projection::MemoryDiagnostics IndexPipeline::GetProjectionMemoryDiagnostics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return projection_.GetMemoryDiagnostics();
}

// performance-closure-and-multisurface-acceleration 8.1: read-only
// projection memory decomposition for the memory benchmark. The lock is the
// same one every other projection read takes; nothing here mutates state.
ffindexstore::Projection::MemoryBreakdown IndexPipeline::GetProjectionMemoryBreakdown() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return projection_.GetMemoryBreakdown();
}

bool IndexPipeline::IsVolumeEvicted(const ffindexstore::VolumeRowId volumeId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return projection_.NeedsReload(volumeId);
}

bool IndexPipeline::HasIndexedEntries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (projection_.EntryCount() > 0) {
        return true;
    }
    if (!store_.IsOpen()) {
        return false;
    }
    for (const auto& metadata : store_.GetAllVolumesWithoutEntryCounts()) {
        if (store_.CountEntriesUpTo(metadata.rowId, 1) > 0) {
            return true;
        }
    }
    return false;
}

void IndexPipeline::UnloadVolumeFromProjection(const ffindexstore::VolumeRowId volumeId) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool wasEvicted = projection_.NeedsReload(volumeId);
    projection_.EvictVolume(volumeId);
    if (!wasEvicted && projection_.NeedsReload(volumeId)) {
        AdvanceResidencyEpochsForStructuralChangeLocked();
    } else {
        RecordMetadataOnlyUpdateLocked();
    }
}

ffprotocol::IndexedSearchResponse IndexPipeline::SearchIndexedReadPlane(
    const ffprotocol::IndexedSearchRequest& request, SearchTimings* timings,
    const std::function<bool()>& cancelled) {
    using Clock = std::chrono::steady_clock;
    const auto totalStart = timings != nullptr ? Clock::now() : Clock::time_point{};
    if (timings != nullptr) timings->cancelled = false;
    const bool detailedDiagnostics = timings != nullptr && timings->detailedDiagnostics;
    const bool projectionOnly = timings != nullptr && timings->projectionOnly;
    const auto setTotal = [&] {
        if (timings != nullptr) {
            timings->totalMs = std::chrono::duration<double, std::milli>(Clock::now() - totalStart).count();
        }
    };
    ffprotocol::IndexedSearchResponse result;
    result.requestId = request.requestId;
    const uint64_t searchLifecycleEpoch = lifecycleEpoch_.load(std::memory_order_acquire);
    const auto isCancelled = [this, &cancelled, searchLifecycleEpoch] {
        return lifecycleEpoch_.load(std::memory_order_acquire) != searchLifecycleEpoch ||
               (cancelled && cancelled());
    };
    const auto finishCancelled = [&] {
        result.status = ffprotocol::IndexedSearchStatus::Cancelled;
        result.candidates.clear();
        cancelledSearches_.fetch_add(1, std::memory_order_relaxed);
        if (timings != nullptr) timings->cancelled = true;
        setTotal();
    };
    if (request.requestId == 0 || !ffprotocol::IsIndexedSearchScopeValid(request.scope) ||
        !ffprotocol::IsIndexedSearchSortValid(request.sortField) || request.query.empty() ||
        request.query.size() > ffprotocol::kMaxIndexedSearchQueryLengthChars ||
        request.scopePath.size() > ffprotocol::kMaxPathLengthChars || request.maxResults == 0) {
        result.status = ffprotocol::IndexedSearchStatus::InvalidRequest;
        setTotal();
        return result;
    }
    CounterLease activeSearchLease(activeSearches_, peakSearches_);
    (void)activeSearchLease;
    if (isCancelled()) {
        finishCancelled();
        return result;
    }

    const auto queryStart = timings != nullptr ? Clock::now() : Clock::time_point{};
    ffsearch::SearchRequest searchRequest;
    searchRequest.query = ffsearch::ParseQuery(request.query, ffsearch::FilterRegistry::WithDefaults());
    searchRequest.scope = static_cast<ffsearch::SearchScope>(request.scope);
    searchRequest.scopePath = request.scopePath;
    searchRequest.sortField = static_cast<ffsearch::SortField>(request.sortField);
    searchRequest.descending = request.descending;
    searchRequest.maxResults = (std::min)(static_cast<size_t>(request.maxResults),
                                          static_cast<size_t>(ffprotocol::kMaxIndexedSearchResultCount));
    searchRequest.persistentOnly = true;
    searchRequest.chunkSize = kHotCandidateChunkRows;
    if (timings != nullptr) {
        timings->queryParseMs =
            std::chrono::duration<double, std::milli>(Clock::now() - queryStart).count();
    }

    struct SearchContext {
        uint64_t queryVisibleEpoch = 0;
        uint64_t dependencySetEpoch = 0;
        bool allVolumes = false;
        bool ruleFilterActive = false;
        std::unordered_map<ffindexstore::VolumeRowId, std::wstring> prefixes;
        std::unordered_map<ffindexstore::VolumeRowId, ffprotocol::VolumeSetting> rules;
        std::vector<SearchDependency> dependencies;
        std::vector<ffindexstore::VolumeRowId> searchableVolumes;
        std::unordered_set<ffindexstore::VolumeRowId> coldVolumes;
        std::vector<ffindexstore::VolumeRowId> orderedCold;
        std::unique_ptr<ffindexstore::StoreReadSession> reader;
        ffindexstore::ProjectionEntryCursor cursor;
        std::optional<std::vector<uint32_t>> filenameCandidates;
        std::function<void(SearchPhase)> phaseHook;
        bool forceCanonicalColdScan = false;
    };
    ffsearch::SearchResponse search;
    ffsearch::SearchDiagnostics searchDiagnostics;
    size_t generationRestarts = 0;
    size_t projectionRowsExamined = 0;
    size_t projectionEntriesVisited = 0;
    size_t namePoolLookups = 0;
    size_t emptyNamesRejected = 0;
    size_t nameViewsConstructed = 0;
    size_t candidateObjectsMaterialized = 0;
    size_t candidateNameCopies = 0;
    size_t coldRowsExamined = 0;
    size_t coldVolumesSearched = 0;
    double storeStreamMs = 0.0;
    double lazyPathMaterializationMs = 0.0;
    double candidateNameMaterializationMs = 0.0;
    double lockWaitMs = 0.0;
    double maxLockHoldMs = 0.0;
    bool searchedColdVolumes = false;
    bool unavailable = false;
    bool completed = false;
    bool durableFallbackNeeded = false;
    bool durableFallbackUsed = false;
    bool durableFallbackSucceeded = false;
    size_t durableFallbackAttempts = 0;
    size_t durableFallbackRowsStreamed = 0;
    size_t relevantInvalidations = 0;
    // indexed-search-zero-copy-hot-path: bounded view-first capture counters.
    size_t hotLightweightRowsCaptured = 0;
    size_t hotRowsRejectedBeforeMaterialization = 0;
    size_t viewPathFallbackRows = 0;
    double lightweightCaptureMs = 0.0;
    double viewMatchingMs = 0.0;
    double survivorMaterializationMs = 0.0;
    bool viewPathUsed = false;
    // search-availability-under-index-churn D1/D2/D5: capture only the
    // searchable volumes relevant to this request, together with their
    // epochs, rules, residency, and one independent WAL snapshot.
    const auto captureContext = [&](SearchContext& context, const bool prepareProjection) {
        bool ready = false;
        const auto waitStart = timings != nullptr ? Clock::now() : Clock::time_point{};
        std::unique_lock<std::mutex> lock(mutex_);
        if (timings != nullptr) {
            lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
        }
        auto holdStart = timings != nullptr ? Clock::now() : Clock::time_point{};
        if (!store_.IsOpen()) {
            unavailable = true;
        } else {
            // Check whether any enabled volume still needs out-of-lock drive
            // letter resolution; in steady state this is empty so we take
            // mutex_ only once and issue zero SQLite queries.
            const auto& preMetadata = GetCachedVolumesLocked();
            std::vector<std::pair<ffindexstore::VolumeRowId, ffindexstore::VolumeKey>> unresolvedVolumes;
            for (const auto& entry : preMetadata) {
                const auto ruleIt = volumeRules_.find(entry.rowId);
                if (ruleIt != volumeRules_.end()) {
                    if (!ruleIt->second.enabled) continue;
                    if (!NormalizeVolumePrefix(ruleIt->second.key).empty()) continue;
                }
                if (cachedVolumePrefixes_.contains(entry.rowId)) continue;
                unresolvedVolumes.emplace_back(entry.rowId, entry.key);
            }
            if (!unresolvedVolumes.empty()) {
                if (timings != nullptr) {
                    const double preHoldMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                    maxLockHoldMs = (std::max)(maxLockHoldMs, preHoldMs);
                }
                lock.unlock();
                std::vector<std::pair<ffindexstore::VolumeRowId, std::wstring>> resolved;
                resolved.reserve(unresolvedVolumes.size());
                for (const auto& [rowId, key] : unresolvedVolumes) {
                    const wchar_t driveLetter = ResolveDriveLetterForVolumeKey(key);
                    if (driveLetter != L'\0') {
                        std::wstring resolvedPrefix;
                        resolvedPrefix.push_back(static_cast<wchar_t>(towupper(driveLetter)));
                        resolvedPrefix.push_back(L':');
                        resolved.emplace_back(rowId, std::move(resolvedPrefix));
                    }
                }
                const auto relockStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                lock.lock();
                if (timings != nullptr) {
                    lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - relockStart).count();
                    holdStart = Clock::now();
                }
                if (!store_.IsOpen()) {
                    unavailable = true;
                } else {
                    for (auto& [rowId, resolvedPrefix] : resolved) {
                        cachedVolumePrefixes_.try_emplace(rowId, std::move(resolvedPrefix));
                    }
                }
            }
        }
        if (!unavailable) {
            context.queryVisibleEpoch = queryVisibleEpoch_.load(std::memory_order_acquire);
            context.dependencySetEpoch = dependencySetEpoch_.load(std::memory_order_acquire);
            context.allVolumes = searchRequest.scope == ffsearch::SearchScope::AllIndexedLocations;
            context.phaseHook = searchTestHooks_.onPhase;
            context.forceCanonicalColdScan = searchTestHooks_.forceCanonicalColdScan;

            std::unordered_map<ffindexstore::VolumeRowId, std::wstring> configuredPrefixes;
            std::unordered_set<ffindexstore::VolumeRowId> disabledVolumes;
            configuredPrefixes.reserve(volumeRules_.size() + 4);
            disabledVolumes.reserve(volumeRules_.size());
            for (const auto& [volumeId, setting] : volumeRules_) {
                if (!setting.enabled) {
                    disabledVolumes.insert(volumeId);
                    continue;
                }
                if (const std::wstring prefix = NormalizeVolumePrefix(setting.key); !prefix.empty()) {
                    configuredPrefixes.emplace(volumeId, prefix);
                }
            }

            const auto metadataStart = timings != nullptr ? Clock::now() : Clock::time_point{};
            const auto& metadata = GetCachedVolumesLocked();
            if (timings != nullptr) {
                timings->sqliteMetadataMs +=
                    std::chrono::duration<double, std::milli>(Clock::now() - metadataStart).count();
            }

            context.prefixes.reserve(metadata.size());
            context.rules.reserve(metadata.size());
            context.searchableVolumes.reserve(metadata.size());
            for (const auto& metadataEntry : metadata) {
                if (disabledVolumes.contains(metadataEntry.rowId)) continue;
                std::wstring prefix;
                const auto configuredPrefix = configuredPrefixes.find(metadataEntry.rowId);
                if (configuredPrefix != configuredPrefixes.end()) {
                    prefix = configuredPrefix->second;
                } else {
                    const auto cachedIt = cachedVolumePrefixes_.find(metadataEntry.rowId);
                    if (cachedIt != cachedVolumePrefixes_.end()) {
                        prefix = cachedIt->second;
                    }
                }
                if (prefix.empty() || (!context.allVolumes &&
                                       !ffsearch::SameVolume(searchRequest.scopePath, prefix))) {
                    continue;
                }
                context.prefixes.emplace(metadataEntry.rowId, std::move(prefix));
                const auto ruleIt = volumeRules_.find(metadataEntry.rowId);
                if (ruleIt != volumeRules_.end()) {
                    context.rules.emplace(metadataEntry.rowId, ruleIt->second);
                    if (!ruleIt->second.rules.empty()) context.ruleFilterActive = true;
                }
                context.searchableVolumes.push_back(metadataEntry.rowId);
            }
            std::sort(context.searchableVolumes.begin(), context.searchableVolumes.end());
            if (context.searchableVolumes.empty()) {
                unavailable = true;
            } else {
                context.dependencies.reserve(context.searchableVolumes.size());
                for (const auto volumeId : context.searchableVolumes) {
                    const auto dataIt = volumeDataEpochs_.find(volumeId);
                    const auto configurationIt = volumeConfigurationEpochs_.find(volumeId);
                    context.dependencies.push_back({
                        volumeId,
                        dataIt == volumeDataEpochs_.end() ? 0 : dataIt->second,
                        configurationIt == volumeConfigurationEpochs_.end() ? 0 : configurationIt->second});
                    if (prepareProjection && projection_.NeedsReload(volumeId)) {
                        context.coldVolumes.insert(volumeId);
                    }
                }
                context.orderedCold.assign(context.coldVolumes.begin(), context.coldVolumes.end());
                std::sort(context.orderedCold.begin(), context.orderedCold.end());
                searchedColdVolumes = searchedColdVolumes || !context.orderedCold.empty();
                // NEVER open a SQLite read session on pure hot-projection searches;
                // only open eagerly for cold volumes or durable fallback.
                const bool needReaderNow = !prepareProjection || !context.coldVolumes.empty();
                if (needReaderNow) {
                    context.reader = store_.OpenReadSession(
                        {readSessionFaultInjector_, searchTestHooks_.candidatePlannerProbe});
                    if (!context.reader) {
                        readerFailures_.fetch_add(1, std::memory_order_relaxed);
                        unavailable = true;
                    }
                }
                if (!unavailable) {
                    if (prepareProjection) {
                        context.cursor = projection_.BeginEntryCursor();
                        const bool hasResidentVolumes =
                            context.coldVolumes.size() < context.searchableVolumes.size();
                        if (hasResidentVolumes && !searchRequest.query.foldedAsciiLiteralTerms.empty()) {
                            bool hasTrigramTerm = false;
                            for (const auto& t : searchRequest.query.foldedAsciiLiteralTerms) {
                                if (t.size() >= 3) {
                                    hasTrigramTerm = true;
                                    break;
                                }
                            }
                            const size_t candidateCap = hasTrigramTerm
                                ? (std::max)(kMaximumFilenameIndexCandidates, projection_.EntryCount() / 4)
                                : kMaximumFilenameIndexCandidates;
                            context.filenameCandidates = projection_.FilenameCandidateIndices(
                                searchRequest.query.foldedAsciiLiteralTerms, candidateCap);
                        }
                        if (timings != nullptr) {
                            timings->filenameIndexUsed = context.filenameCandidates.has_value();
                            timings->filenameIndexCandidateCount = context.filenameCandidates.has_value()
                                ? context.filenameCandidates->size() : 0;
                        }
                    }
                    ready = true;
                }
            }
        }
        if (timings != nullptr) {
            const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
            maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
        }
        lock.unlock();
        return ready;
    };

    const auto isContextCurrentLocked = [&](const SearchContext& context, const bool includeDataEpochs) {
        if (!store_.IsOpen()) return false;
        const uint64_t curDepEpoch = dependencySetEpoch_.load(std::memory_order_acquire);
        if (includeDataEpochs &&
            queryVisibleEpoch_.load(std::memory_order_acquire) == context.queryVisibleEpoch &&
            curDepEpoch == context.dependencySetEpoch) {
            return true;
        }
        if (context.allVolumes && curDepEpoch != context.dependencySetEpoch) return false;
        for (const auto& dependency : context.dependencies) {
            const auto dataIt = volumeDataEpochs_.find(dependency.volumeId);
            const auto configurationIt = volumeConfigurationEpochs_.find(dependency.volumeId);
            const uint64_t dataEpoch = dataIt == volumeDataEpochs_.end() ? 0 : dataIt->second;
            const uint64_t configurationEpoch =
                configurationIt == volumeConfigurationEpochs_.end() ? 0 : configurationIt->second;
            if (configurationEpoch != dependency.configurationEpoch ||
                (includeDataEpochs && dataEpoch != dependency.dataEpoch)) {
                return false;
            }
        }
        return true;
    };

    for (size_t restart = 0; restart <= kMaxGenerationRestarts; ++restart) {
        if (isCancelled()) {
            finishCancelled();
            return result;
        }

        SearchContext context;
        bool contextReady = false;
        contextReady = captureContext(context, true);
        if (unavailable || !contextReady) break;

        // Keep SearchAccumulator::AdmitView enabled even when default volume
        // exclusion rules ($Recycle.Bin, System Volume Information) are
        // configured: rules are already enforced on ingestion/rebuild, and we
        // still verify CandidateIncludedByRules inside `materialize` on every
        // AdmitView survivor before it can enter the top-N heap.
        searchRequest.candidateFilter = {};
        searchRequest.candidateFilterRequiresFolder = false;

        std::optional<CounterLease> durableReaderLease;
        if (context.reader != nullptr) {
            durableReaderLease.emplace(activeDurableReaders_, peakDurableReaders_);
        }

        if (context.phaseHook) context.phaseHook(SearchPhase::WorkStarted);

        bool stale = false;
        bool streamFailed = false;
        bool matchingHookCalled = false;
        bool coldHookCalled = false;
        const auto markStaleIfChanged = [&] {
            const auto waitStart = timings != nullptr ? Clock::now() : Clock::time_point{};
            std::unique_lock<std::mutex> lock(mutex_);
            if (timings != nullptr) {
                lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
            }
            const auto holdStart = timings != nullptr ? Clock::now() : Clock::time_point{};
            const bool changed = !isContextCurrentLocked(context, true);
            if (timings != nullptr) {
                const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
            }
            lock.unlock();
            if (changed) {
                stale = true;
                ++relevantInvalidations;
            }
        };

        // Per-attempt parent-folder cache (invalidated automatically on generation
        // restart because GenerationValidation rejects the entire attempt if any
        // searchable volume mutated).
        constexpr size_t kMaxParentFolderCacheEntries = 8192;
        std::unordered_map<ffindexstore::EntryKey, std::wstring, ffindexstore::EntryKeyHash> parentFolderCache;
        parentFolderCache.reserve(512);

        const auto ensureLazyReader = [&]() -> bool {
            if (context.reader != nullptr) return true;
            std::unique_lock<std::mutex> lock(mutex_);
            if (!store_.IsOpen()) return false;
            context.reader = store_.OpenReadSession(
                {readSessionFaultInjector_, searchTestHooks_.candidatePlannerProbe});
            lock.unlock();
            if (!context.reader) return false;
            durableReaderLease.emplace(activeDurableReaders_, peakDurableReaders_);
            return true;
        };

        const auto materialize = [&](ffsearch::Candidate& candidate) {
            if (isCancelled() || stale) return false;
            const auto volumeId = static_cast<ffindexstore::VolumeRowId>(candidate.volumeId);
            if (!context.coldVolumes.empty() && context.coldVolumes.contains(volumeId)) {
                const bool materialized = context.reader != nullptr && MaterializeCandidateFolderDurable(
                    *context.reader, context.prefixes, candidate, isCancelled);
                if (!materialized) {
                    if (context.reader == nullptr || context.reader->Failed()) {
                        streamFailed = true;
                    }
                    return false;
                }
                if (context.ruleFilterActive && !CandidateIncludedByRules(context.rules, candidate)) {
                    return false;
                }
                return true;
            }

            if (candidate.parentId == candidate.id) {
                if (context.ruleFilterActive && !CandidateIncludedByRules(context.rules, candidate)) {
                    return false;
                }
                return true;
            }

            const ffindexstore::EntryKey parentKey{volumeId, ffindexstore::FileId{candidate.parentId, 0}};
            if (const auto cachedIt = parentFolderCache.find(parentKey); cachedIt != parentFolderCache.end()) {
                candidate.folder = cachedIt->second;
                if (context.ruleFilterActive && !CandidateIncludedByRules(context.rules, candidate)) {
                    return false;
                }
                return true;
            }

            bool materialized = false;
            {
                const auto waitStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                std::unique_lock<std::mutex> lock(mutex_);
                if (timings != nullptr) {
                    lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
                }
                const auto holdStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                if (isContextCurrentLocked(context, true)) {
                    const auto prefixIt = context.prefixes.find(volumeId);
                    if (prefixIt != context.prefixes.end()) {
                        materialized = ReconstructParentFolderNoRoot(
                            projection_, volumeId, parentKey.frn, prefixIt->second, candidate.folder, isCancelled);
                    }
                } else {
                    stale = true;
                }
                if (timings != nullptr) {
                    const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                    maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
                }
                lock.unlock();
            }
            if (stale || isCancelled()) return false;
            if (materialized) {
                if (parentFolderCache.size() < kMaxParentFolderCacheEntries) {
                    parentFolderCache.emplace(parentKey, candidate.folder);
                }
            } else {
                // Rare hot-orphan fallback during partial rebuild: lazily open
                // a read session only when needed.
                if (!ensureLazyReader()) {
                    streamFailed = true;
                    return false;
                }
                materialized = MaterializeCandidateFolderDurable(
                    *context.reader, context.prefixes, candidate, isCancelled);
                if (!materialized) {
                    if (context.reader->Failed()) {
                        streamFailed = true;
                    }
                    return false;
                }
            }
            if (context.ruleFilterActive && !CandidateIncludedByRules(context.rules, candidate)) {
                return false;
            }
            return true;
        };

        const auto searchStart = timings != nullptr ? Clock::now() : Clock::time_point{};
        ffsearch::SearchAccumulator accumulator(searchRequest, isCancelled,
                                                 (detailedDiagnostics || projectionOnly)
                                                     ? &searchDiagnostics : nullptr);
        bool hotExhausted = false;
        size_t filenameIndex = 0;
        // Speed Track P2 (Speedup A): 1-cycle charMask64 prefilter for AND-only
        // ASCII literal queries when the trigram candidate list is unavailable
        // (e.g., 1-2 char queries matching >16k files) or during subtree walks.
        // Entries with bit 63 (non-ASCII) always pass through to the canonical
        // matcher so ordinal folding never suffers false negatives.
        uint64_t requiredCharMask = 0;
        if (!searchRequest.query.foldedAsciiLiteralTerms.empty() &&
            searchRequest.query.orBranches.empty()) {
            for (const auto& term : searchRequest.query.foldedAsciiLiteralTerms) {
                if (!term.empty()) {
                    requiredCharMask |= ffindexstore::Projection::ComputeAsciiFoldCharMask(term);
                }
            }
            requiredCharMask &= ~(uint64_t{1} << 63);
        }
        const uint64_t denseCharMask = !context.filenameCandidates.has_value() ? requiredCharMask : 0;

        // indexed-search-zero-copy-hot-path: for view-compatible queries, capture
        // a lightweight row (scalars + stable NameId + name bytes in a chunk-
        // owned buffer) under the mutex and evaluate the cheap name/metadata
        // view predicate outside it. Rejected rows never get an owned Candidate
        // or a per-row name copy. Non-view-compatible or projectionOnly runs use
        // the canonical owned-candidate path untouched (survivors still go
        // through the identical accumulator.Add, so result semantics are unchanged).
        const bool useViewHotPath = !projectionOnly && searchRequest.query.viewCompatible;
        const bool folderNeededForView =
            (searchRequest.scope != ffsearch::SearchScope::AllIndexedLocations) ||
            searchRequest.query.requiresFolder || searchRequest.candidateFilterRequiresFolder;

        // Speed Track P2 (Speedup B): O(Subtree) fast path for folder-scoped
        // searches (CurrentFolder / CurrentFolderAndSubfolders) when the target
        // volume is resident in Projection. Walks only scopePath's subtree via
        // ChildIndices carrying each directory's already-known folderPath so
        // zero ReconstructPath parent-chain walks occur. If scopePath is not
        // found in Projection, cleanly falls through to the general scan path.
        const bool isFolderScoped =
            searchRequest.scope == ffsearch::SearchScope::CurrentFolder ||
            searchRequest.scope == ffsearch::SearchScope::CurrentFolderAndSubfolders;
        if (!projectionOnly && isFolderScoped && !searchRequest.scopePath.empty() &&
            context.coldVolumes.empty() && context.searchableVolumes.size() == 1) {
            const ffindexstore::VolumeRowId targetVolumeId = context.searchableVolumes.front();
            const std::wstring& targetPrefix = context.prefixes.at(targetVolumeId);
            std::optional<SubtreeRootMatch> subtreeRoot;
            {
                const auto waitStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                std::unique_lock<std::mutex> lock(mutex_);
                if (timings != nullptr) {
                    lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
                }
                const auto holdStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                if (!isContextCurrentLocked(context, true)) {
                    stale = true;
                } else {
                    subtreeRoot = FindSubtreeRootLocked(targetVolumeId, targetPrefix, searchRequest.scopePath);
                }
                if (timings != nullptr) {
                    const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                    maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
                }
                lock.unlock();
            }

            const bool useSubtreeFastPath = !stale && subtreeRoot.has_value() &&
                !(searchRequest.scope == ffsearch::SearchScope::CurrentFolderAndSubfolders &&
                  subtreeRoot->isVolumeRoot && context.filenameCandidates.has_value());
            if (useSubtreeFastPath) {
                constexpr size_t kMaxSubtreeWalkDepth = 4096;
                const bool recurseSubfolders =
                    searchRequest.scope == ffsearch::SearchScope::CurrentFolderAndSubfolders;
                struct PendingSubtreeDir {
                    ffindexstore::FileId frn{};
                    std::wstring folderPath;
                    size_t depth = 0;
                };
                struct SubtreeHotRow {
                    LightweightHotRow base;
                    uint32_t folderIdx = 0;
                };
                std::deque<PendingSubtreeDir> pendingDirs;
                pendingDirs.push_back(PendingSubtreeDir{subtreeRoot->frn, std::move(subtreeRoot->canonicalPath), 0});
                std::unordered_set<ffindexstore::FileId, FileIdHash> visitedDirs;
                visitedDirs.insert(subtreeRoot->frn);
                size_t currentChildOffset = 0;

                std::vector<SubtreeHotRow> rows;
                rows.reserve(kHotCandidateChunkRows);
                std::u16string nameBuffer;
                nameBuffer.reserve(kHotCandidateChunkRows * 32);
                std::vector<std::wstring> chunkFolders;
                chunkFolders.reserve(64);

                while (!pendingDirs.empty() && !stale && !isCancelled()) {
                    rows.clear();
                    nameBuffer.clear();
                    chunkFolders.clear();
                    {
                        const auto waitStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                        std::unique_lock<std::mutex> lock(mutex_);
                        if (timings != nullptr) {
                            lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
                        }
                        const auto holdStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                        if (!isContextCurrentLocked(context, true)) {
                            stale = true;
                        } else {
                            const auto captureStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                            while (!pendingDirs.empty() && rows.size() < kHotCandidateChunkRows) {
                                const auto& currentDir = pendingDirs.front();
                                const auto children = projection_.ChildIndices(targetVolumeId, currentDir.frn);
                                uint32_t dirFolderIdx = UINT32_MAX;
                                while (currentChildOffset < children.size() && rows.size() < kHotCandidateChunkRows) {
                                    const uint32_t childSlot = children[currentChildOffset++];
                                    const auto& child = projection_.EntryAt(childSlot);
                                    if (child.frn == currentDir.frn) continue;

                                    const bool isDir = (child.attributes & kFileAttributeDirectory) != 0;
                                    if (recurseSubfolders && isDir && currentDir.depth + 1 < kMaxSubtreeWalkDepth &&
                                        visitedDirs.insert(child.frn).second) {
                                        const std::u16string_view dirName = projection_.Names().Get(child.nameId);
                                        if (!dirName.empty()) {
                                            std::wstring childDirPath;
                                            childDirPath.reserve(currentDir.folderPath.size() + 1 + dirName.size());
                                            childDirPath.append(currentDir.folderPath);
                                            if (!childDirPath.empty() && childDirPath.back() != L'\\') {
                                                childDirPath.push_back(L'\\');
                                            }
                                            childDirPath.append(
                                                reinterpret_cast<const wchar_t*>(dirName.data()), dirName.size());
                                            pendingDirs.push_back(PendingSubtreeDir{
                                                child.frn, std::move(childDirPath), currentDir.depth + 1});
                                        }
                                    }

                                    if (detailedDiagnostics) ++projectionEntriesVisited;
                                    ++projectionRowsExamined;
                                    if (requiredCharMask != 0) {
                                        const uint64_t slotMask = projection_.NameCharMaskAt(childSlot);
                                        if ((slotMask & (uint64_t{1} << 63)) == 0 &&
                                            (slotMask & requiredCharMask) != requiredCharMask) {
                                            ++hotRowsRejectedBeforeMaterialization;
                                            continue;
                                        }
                                    }

                                    ++namePoolLookups;
                                    const std::u16string_view name = projection_.Names().Get(child.nameId);
                                    if (name.empty()) {
                                        if (detailedDiagnostics) ++emptyNamesRejected;
                                        continue;
                                    }

                                    if (dirFolderIdx == UINT32_MAX) {
                                        dirFolderIdx = static_cast<uint32_t>(chunkFolders.size());
                                        chunkFolders.push_back(currentDir.folderPath);
                                    }
                                    SubtreeHotRow row;
                                    row.base.volumeRowId = child.volumeRowId;
                                    row.base.frn = child.frn;
                                    row.base.parentFrn = child.parentFrn;
                                    row.base.sizeBytes = child.sizeBytes;
                                    row.base.modifiedTime = child.lastModifiedTime;
                                    row.base.createdTime = child.creationTime;
                                    row.base.isDirectory = isDir;
                                    row.base.allocatedSizeBytes = child.allocatedSizeBytes;
                                    row.base.allocatedSizeKnown = child.allocatedSizeKnown;
                                    row.base.nameId = child.nameId;
                                    row.base.nameIsAscii = child.nameIsAscii;
                                    row.base.nameOffset = nameBuffer.size();
                                    row.base.nameLength = name.size();
                                    nameBuffer.append(name.data(), name.size());
                                    row.folderIdx = dirFolderIdx;
                                    ++nameViewsConstructed;
                                    rows.push_back(std::move(row));
                                }
                                if (currentChildOffset >= children.size()) {
                                    pendingDirs.pop_front();
                                    currentChildOffset = 0;
                                }
                            }
                            if (timings != nullptr) {
                                lightweightCaptureMs += std::chrono::duration<double, std::milli>(
                                    Clock::now() - captureStart).count();
                            }
                            hotLightweightRowsCaptured += rows.size();
                            if (useViewHotPath) viewPathUsed = true;
                        }
                        if (timings != nullptr) {
                            const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                            maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
                        }
                        lock.unlock();
                    }

                    if (!matchingHookCalled) {
                        if (context.phaseHook) context.phaseHook(SearchPhase::Matching);
                        matchingHookCalled = true;
                    }
                    if (stale || isCancelled() || accumulator.Cancelled()) break;

                    double chunkPureViewMs = 0.0;
                    for (const auto& row : rows) {
                        if (stale || isCancelled() || accumulator.Cancelled()) break;
                        const std::u16string_view name =
                            std::u16string_view(nameBuffer).substr(row.base.nameOffset, row.base.nameLength);
                        const std::wstring& folderPath = chunkFolders[row.folderIdx];
                        if (useViewHotPath) {
                            ffsearch::CandidateView view;
                            view.name = name;
                            view.folder = folderPath;
                            view.sizeBytes = row.base.sizeBytes;
                            view.modifiedTime = row.base.modifiedTime;
                            view.isDirectory = row.base.isDirectory;
                            view.createdTime = row.base.createdTime;
                            view.volumeId = static_cast<int64_t>(row.base.volumeRowId);
                            view.id = row.base.frn.low;
                            view.parentId = row.base.parentFrn.low;
                            view.persistentIndexed = true;
                            view.nameAsciiLower = false;
                            view.allocatedSizeBytes = row.base.allocatedSizeBytes;
                            view.allocatedSizeKnown = row.base.allocatedSizeKnown;
                            view.nameIsAscii = row.base.nameIsAscii;

                            const auto viewPredStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                            const bool viewAccepted = searchRequest.query.MatchesView(view, nullptr);
                            if (timings != nullptr) {
                                chunkPureViewMs += std::chrono::duration<double, std::milli>(
                                    Clock::now() - viewPredStart).count();
                            }
                            if (!viewAccepted) {
                                ++hotRowsRejectedBeforeMaterialization;
                                continue;
                            }
                            const auto survivorStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                            ffsearch::Candidate candidate =
                                MakeProjectionCandidateFromLightweight(row.base, name, targetPrefix);
                            candidate.folder = folderPath;
                            ++candidateNameCopies;
                            if (context.ruleFilterActive && !CandidateIncludedByRules(context.rules, candidate)) {
                                continue;
                            }
                            if (!accumulator.AddViewMatched(std::move(candidate), {})) break;
                            ++candidateObjectsMaterialized;
                            if (timings != nullptr) {
                                survivorMaterializationMs += std::chrono::duration<double, std::milli>(
                                    Clock::now() - survivorStart).count();
                            }
                        } else {
                            ++viewPathFallbackRows;
                            ffsearch::Candidate candidate =
                                MakeProjectionCandidateFromLightweight(row.base, name, targetPrefix);
                            candidate.folder = folderPath;
                            ++candidateNameCopies;
                            if (context.ruleFilterActive && !CandidateIncludedByRules(context.rules, candidate)) {
                                continue;
                            }
                            if (!accumulator.Add(std::move(candidate), {})) break;
                            ++candidateObjectsMaterialized;
                        }
                    }
                    viewMatchingMs += chunkPureViewMs;
                    if (stale || isCancelled() || accumulator.Cancelled() || streamFailed) break;
                }
                if (!stale && pendingDirs.empty()) {
                    hotExhausted = true;
                }
            }
        }

        const bool singleHotVolume = context.coldVolumes.empty() && context.prefixes.size() == 1;
        const ffindexstore::VolumeRowId singleHotVolumeId =
            singleHotVolume ? context.prefixes.begin()->first : 0;
        const std::wstring* singleHotPrefixPtr =
            singleHotVolume ? &context.prefixes.begin()->second : nullptr;

        // Reusable hot-chunk scratch buffers (allocated once outside the scan loop).
        std::vector<LightweightHotRow> hotRows;
        std::u16string hotNameBuffer;
        std::vector<ffsearch::Candidate> hotOwnedChunk;
        std::vector<ffsearch::Candidate> deferredOrphans;
        const bool useDirectHotViewScan = useViewHotPath && !projectionOnly && !context.phaseHook;
        if (useViewHotPath && !useDirectHotViewScan) {
            hotRows.reserve(kHotCandidateChunkRows);
            hotNameBuffer.reserve(kHotCandidateChunkRows * 32);
        } else if (!useViewHotPath) {
            hotOwnedChunk.reserve(kHotCandidateChunkRows);
        }

        while (!hotExhausted && !stale && !isCancelled()) {
            if (useDirectHotViewScan) {
                deferredOrphans.clear();
                {
                    const auto waitStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (timings != nullptr) {
                        lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
                    }
                    const auto holdStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                    if (!isContextCurrentLocked(context, true)) {
                        stale = true;
                    } else {
                        const auto& names = projection_.Names();
                        const bool fullViewEvaluation = !folderNeededForView;
                        constexpr size_t kDirectHotScanSliceRows = 4096;
                        size_t sliceExamined = 0;
                        std::u16string rootNameStorage;
                        viewPathUsed = true;
                        while (sliceExamined < kDirectHotScanSliceRows) {
                            const ffindexstore::ProjectionEntry* entry = nullptr;
                            uint32_t slotIdx = 0;
                            if (context.filenameCandidates.has_value()) {
                                if (filenameIndex >= context.filenameCandidates->size()) {
                                    hotExhausted = true;
                                    break;
                                }
                                slotIdx = (*context.filenameCandidates)[filenameIndex++];
                                entry = &projection_.EntryAt(slotIdx);
                            } else if (!context.cursor.NextWithIndex(entry, slotIdx)) {
                                if (context.cursor.Stale()) {
                                    stale = true;
                                    break;
                                }
                                hotExhausted = true;
                                break;
                            }
                            if (entry == nullptr) continue;
                            ++sliceExamined;
                            const bool isVolumeRoot = (entry->parentFrn == entry->frn);
                            if (denseCharMask != 0 && !isVolumeRoot) {
                                const uint64_t slotMask = projection_.NameCharMaskAt(slotIdx);
                                if ((slotMask & (uint64_t{1} << 63)) == 0 &&
                                    (slotMask & denseCharMask) != denseCharMask) {
                                    if (detailedDiagnostics &&
                                        (singleHotVolume
                                             ? entry->volumeRowId == singleHotVolumeId
                                             : (!context.coldVolumes.contains(entry->volumeRowId) &&
                                                context.prefixes.contains(entry->volumeRowId)))) {
                                        ++projectionEntriesVisited;
                                        ++projectionRowsExamined;
                                    }
                                    ++hotRowsRejectedBeforeMaterialization;
                                    continue;
                                }
                            }
                            if (singleHotVolume) {
                                if (entry->volumeRowId != singleHotVolumeId) continue;
                            } else {
                                if (!context.coldVolumes.empty() &&
                                    context.coldVolumes.contains(entry->volumeRowId)) continue;
                                if (!context.prefixes.contains(entry->volumeRowId)) continue;
                            }
                            if (detailedDiagnostics) ++projectionEntriesVisited;
                            ++projectionRowsExamined;

                            std::u16string_view name;
                            bool viewNameIsAscii = entry->nameIsAscii;
                            bool viewNameAsciiLower = entry->nameAsciiLower;
                            if (isVolumeRoot) {
                                const auto& prefix = singleHotVolume ? *singleHotPrefixPtr : context.prefixes.at(entry->volumeRowId);
                                rootNameStorage.clear();
                                rootNameStorage.reserve(prefix.size() + 1);
                                viewNameIsAscii = true;
                                viewNameAsciiLower = false;
                                for (const wchar_t ch : prefix) {
                                    const char16_t u16 = static_cast<char16_t>(ch);
                                    if (u16 > 0x7f) viewNameIsAscii = false;
                                    rootNameStorage.push_back(u16);
                                }
                                rootNameStorage.push_back(u'\\');
                                name = rootNameStorage;
                            } else {
                                ++namePoolLookups;
                                name = names.Get(entry->nameId);
                                if (name.empty()) {
                                    if (detailedDiagnostics) ++emptyNamesRejected;
                                    continue;
                                }
                            }
                            ++nameViewsConstructed;
                            ++hotLightweightRowsCaptured;

                            ffsearch::CandidateView view;
                            view.name = name;
                            view.sizeBytes = entry->sizeBytes;
                            view.modifiedTime = entry->lastModifiedTime;
                            view.isDirectory = (entry->attributes & kFileAttributeDirectory) != 0;
                            view.createdTime = entry->creationTime;
                            view.volumeId = static_cast<int64_t>(entry->volumeRowId);
                            view.id = entry->frn.low;
                            view.parentId = entry->parentFrn.low;
                            view.persistentIndexed = true;
                            view.nameAsciiLower = viewNameAsciiLower;
                            view.allocatedSizeBytes = entry->allocatedSizeBytes;
                            view.allocatedSizeKnown = entry->allocatedSizeKnown;
                            view.nameIsAscii = viewNameIsAscii;

                            const bool prePruned = fullViewEvaluation && !isVolumeRoot &&
                                                   accumulator.CanPrePruneBeforeMatch();
                            if (prePruned && !accumulator.WouldAdmitView(view)) {
                                ++hotRowsRejectedBeforeMaterialization;
                                continue;
                            }

                            const auto viewPredStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                            const bool viewAccepted = folderNeededForView
                                ? searchRequest.query.MatchesViewWithoutFolder(view, nullptr)
                                : searchRequest.query.MatchesView(view, nullptr);
                            if (timings != nullptr) {
                                viewMatchingMs += std::chrono::duration<double, std::milli>(
                                    Clock::now() - viewPredStart).count();
                            }
                            if (!viewAccepted) {
                                ++hotRowsRejectedBeforeMaterialization;
                                continue;
                            }
                            if (!prePruned && fullViewEvaluation && !isVolumeRoot && !accumulator.AdmitView(view)) {
                                ++hotRowsRejectedBeforeMaterialization;
                                continue;
                            }

                            const auto survivorStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                            const auto& prefix = singleHotVolume ? *singleHotPrefixPtr : context.prefixes.at(entry->volumeRowId);
                            ffsearch::Candidate candidate;
                            candidate.name.assign(reinterpret_cast<const wchar_t*>(name.data()), name.size());
                            candidate.folder = prefix;
                            candidate.sizeBytes = entry->sizeBytes;
                            candidate.modifiedTime = entry->lastModifiedTime;
                            candidate.isDirectory = view.isDirectory;
                            candidate.createdTime = entry->creationTime;
                            candidate.volumeId = static_cast<int64_t>(entry->volumeRowId);
                            candidate.id = entry->frn.low;
                            candidate.parentId = entry->parentFrn.low;
                            candidate.persistentIndexed = true;
                            candidate.allocatedSizeBytes = entry->allocatedSizeBytes;
                            candidate.allocatedSizeKnown = entry->allocatedSizeKnown;
                            ++candidateNameCopies;

                            bool folderResolved = isVolumeRoot;
                            if (!isVolumeRoot) {
                                const ffindexstore::EntryKey parentKey{entry->volumeRowId, entry->parentFrn};
                                if (const auto cachedIt = parentFolderCache.find(parentKey);
                                    cachedIt != parentFolderCache.end()) {
                                    candidate.folder = cachedIt->second;
                                    folderResolved = true;
                                } else if (ReconstructParentFolderNoRoot(
                                               projection_, entry->volumeRowId, entry->parentFrn,
                                               prefix, candidate.folder, isCancelled)) {
                                    if (parentFolderCache.size() < kMaxParentFolderCacheEntries) {
                                        parentFolderCache.emplace(parentKey, candidate.folder);
                                    }
                                    folderResolved = true;
                                }
                            }
                            if (isCancelled()) break;

                            if (!folderResolved) {
                                // Rare hot-orphan fallback: process outside mutex_ via lazy SQLite reader.
                                deferredOrphans.push_back(std::move(candidate));
                                continue;
                            }
                            if (context.ruleFilterActive && !CandidateIncludedByRules(context.rules, candidate)) {
                                continue;
                            }
                            const bool continueSearch = (fullViewEvaluation && !isVolumeRoot)
                                ? accumulator.AddViewMatched(std::move(candidate), {})
                                : accumulator.Add(std::move(candidate), {});
                            ++candidateObjectsMaterialized;
                            if (timings != nullptr) {
                                survivorMaterializationMs += std::chrono::duration<double, std::milli>(
                                    Clock::now() - survivorStart).count();
                            }
                            if (!continueSearch) break;
                        }
                    }
                    if (timings != nullptr) {
                        const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                        maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
                    }
                    lock.unlock();
                }
                if (!deferredOrphans.empty() && !stale && !isCancelled() && !accumulator.Cancelled()) {
                    const bool fullViewEvaluation = !folderNeededForView;
                    for (auto& candidate : deferredOrphans) {
                        if (stale || isCancelled() || accumulator.Cancelled() || streamFailed) break;
                        const bool isVolumeRoot = (candidate.parentId == candidate.id);
                        const bool continueSearch = (fullViewEvaluation && !isVolumeRoot)
                            ? accumulator.AddViewMatched(std::move(candidate), materialize)
                            : accumulator.Add(std::move(candidate), materialize);
                        ++candidateObjectsMaterialized;
                        if (!continueSearch) break;
                    }
                }
                if (stale || isCancelled() || accumulator.Cancelled() || streamFailed) break;
            } else if (useViewHotPath) {
                hotRows.clear();
                hotNameBuffer.clear();
                {
                    const auto waitStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (timings != nullptr) {
                        lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
                    }
                    const auto holdStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                    if (!isContextCurrentLocked(context, true)) {
                        stale = true;
                    } else {
                        const auto captureStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                        const auto& names = projection_.Names();
                        while (hotRows.size() < kHotCandidateChunkRows) {
                            const ffindexstore::ProjectionEntry* entry = nullptr;
                            uint32_t slotIdx = 0;
                            if (context.filenameCandidates.has_value()) {
                                if (filenameIndex >= context.filenameCandidates->size()) {
                                    hotExhausted = true;
                                    break;
                                }
                                slotIdx = (*context.filenameCandidates)[filenameIndex++];
                                entry = &projection_.EntryAt(slotIdx);
                            } else if (!context.cursor.NextWithIndex(entry, slotIdx)) {
                                if (context.cursor.Stale()) {
                                    stale = true;
                                    break;
                                }
                                hotExhausted = true;
                                break;
                            }
                            if (entry == nullptr) continue;
                            if (denseCharMask != 0 && entry->parentFrn != entry->frn) {
                                const uint64_t slotMask = projection_.NameCharMaskAt(slotIdx);
                                if ((slotMask & (uint64_t{1} << 63)) == 0 &&
                                    (slotMask & denseCharMask) != denseCharMask) {
                                    if (detailedDiagnostics &&
                                        (singleHotVolume
                                             ? entry->volumeRowId == singleHotVolumeId
                                             : (!context.coldVolumes.contains(entry->volumeRowId) &&
                                                context.prefixes.contains(entry->volumeRowId)))) {
                                        ++projectionEntriesVisited;
                                        ++projectionRowsExamined;
                                    }
                                    ++hotRowsRejectedBeforeMaterialization;
                                    continue;
                                }
                            }
                            if (singleHotVolume) {
                                if (entry->volumeRowId != singleHotVolumeId) continue;
                            } else {
                                if (!context.coldVolumes.empty() &&
                                    context.coldVolumes.contains(entry->volumeRowId)) continue;
                                if (!context.prefixes.contains(entry->volumeRowId)) continue;
                            }
                            if (detailedDiagnostics) ++projectionEntriesVisited;
                            ++projectionRowsExamined;
                            LightweightHotRow row;
                            row.volumeRowId = entry->volumeRowId;
                            row.frn = entry->frn;
                            row.parentFrn = entry->parentFrn;
                            row.sizeBytes = entry->sizeBytes;
                            row.modifiedTime = entry->lastModifiedTime;
                            row.createdTime = entry->creationTime;
                            row.isDirectory = (entry->attributes & kFileAttributeDirectory) != 0;
                            row.allocatedSizeBytes = entry->allocatedSizeBytes;
                            row.allocatedSizeKnown = entry->allocatedSizeKnown;
                            row.nameId = entry->nameId;
                            row.nameIsAscii = entry->nameIsAscii;
                            if (entry->parentFrn != entry->frn) {
                                ++namePoolLookups;
                                const std::u16string_view name = names.Get(entry->nameId);
                                if (name.empty()) {
                                    if (detailedDiagnostics) ++emptyNamesRejected;
                                    continue;
                                }
                                row.nameOffset = hotNameBuffer.size();
                                row.nameLength = name.size();
                                hotNameBuffer.append(name.data(), name.size());
                            } else {
                                row.nameOffset = hotNameBuffer.size();
                                row.nameLength = 0;
                            }
                            ++nameViewsConstructed;
                            hotRows.push_back(row);
                        }
                        if (timings != nullptr) {
                            lightweightCaptureMs += std::chrono::duration<double, std::milli>(
                                Clock::now() - captureStart).count();
                        }
                        hotLightweightRowsCaptured += hotRows.size();
                        viewPathUsed = true;
                    }
                    if (timings != nullptr) {
                        const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                        maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
                    }
                    lock.unlock();
                }
                if (!matchingHookCalled) {
                    if (context.phaseHook) context.phaseHook(SearchPhase::Matching);
                    matchingHookCalled = true;
                }
                if (!projectionOnly) {
                    double chunkPureViewMs = 0.0;
                    const char16_t* const bufData = hotNameBuffer.data();
                    const bool fullViewEvaluation = !folderNeededForView;
                    for (const auto& row : hotRows) {
                        if (stale || isCancelled() || accumulator.Cancelled()) break;
                        const bool isVolumeRoot = (row.parentFrn == row.frn);
                        std::u16string rootNameStorage;
                        std::u16string_view name;
                        bool viewNameIsAscii = row.nameIsAscii;
                        if (isVolumeRoot) {
                            const auto& prefix = singleHotVolume ? *singleHotPrefixPtr : context.prefixes.at(row.volumeRowId);
                            rootNameStorage.reserve(prefix.size() + 1);
                            viewNameIsAscii = true;
                            for (const wchar_t ch : prefix) {
                                const char16_t u16 = static_cast<char16_t>(ch);
                                if (u16 > 0x7f) viewNameIsAscii = false;
                                rootNameStorage.push_back(u16);
                            }
                            rootNameStorage.push_back(u'\\');
                            name = rootNameStorage;
                        } else {
                            name = std::u16string_view(bufData + row.nameOffset, row.nameLength);
                        }
                        ffsearch::CandidateView view;
                        view.name = name;
                        view.sizeBytes = row.sizeBytes;
                        view.modifiedTime = row.modifiedTime;
                        view.isDirectory = row.isDirectory;
                        view.createdTime = row.createdTime;
                        view.volumeId = static_cast<int64_t>(row.volumeRowId);
                        view.id = row.frn.low;
                        view.parentId = row.parentFrn.low;
                        view.persistentIndexed = true;
                        view.nameAsciiLower = false;
                        view.allocatedSizeBytes = row.allocatedSizeBytes;
                        view.allocatedSizeKnown = row.allocatedSizeKnown;
                        view.nameIsAscii = viewNameIsAscii;
                        const auto viewPredStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                        const bool viewAccepted = folderNeededForView
                            ? searchRequest.query.MatchesViewWithoutFolder(view, nullptr)
                            : searchRequest.query.MatchesView(view, nullptr);
                        if (timings != nullptr) {
                            chunkPureViewMs += std::chrono::duration<double, std::milli>(
                                Clock::now() - viewPredStart).count();
                        }
                        if (!viewAccepted) {
                            ++hotRowsRejectedBeforeMaterialization;
                            continue;
                        }
                        if (fullViewEvaluation && !isVolumeRoot && !accumulator.AdmitView(view)) {
                            ++hotRowsRejectedBeforeMaterialization;
                            continue;
                        }
                        const auto survivorStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                        const auto& prefix = singleHotVolume ? *singleHotPrefixPtr : context.prefixes.at(row.volumeRowId);
                        ffsearch::Candidate candidate =
                            MakeProjectionCandidateFromLightweight(row, name, prefix);
                        ++candidateNameCopies;
                        const bool continueSearch = (fullViewEvaluation && !isVolumeRoot)
                            ? accumulator.AddViewMatched(std::move(candidate), materialize)
                            : accumulator.Add(std::move(candidate), materialize);
                        if (!continueSearch) break;
                        ++candidateObjectsMaterialized;
                        if (timings != nullptr) {
                            survivorMaterializationMs += std::chrono::duration<double, std::milli>(
                                Clock::now() - survivorStart).count();
                        }
                        if (stale || isCancelled() || accumulator.Cancelled()) break;
                    }
                    viewMatchingMs += chunkPureViewMs;
                }
                if (stale || isCancelled() || accumulator.Cancelled() || streamFailed) break;
            } else {
                hotOwnedChunk.clear();
                {
                    const auto waitStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (timings != nullptr) {
                        lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
                    }
                    const auto holdStart = timings != nullptr ? Clock::now() : Clock::time_point{};
                    if (!isContextCurrentLocked(context, true)) {
                        stale = true;
                    } else {
                        while (hotOwnedChunk.size() < kHotCandidateChunkRows) {
                            const ffindexstore::ProjectionEntry* entry = nullptr;
                            uint32_t slotIdx = 0;
                            if (context.filenameCandidates.has_value()) {
                                if (filenameIndex >= context.filenameCandidates->size()) {
                                    hotExhausted = true;
                                    break;
                                }
                                slotIdx = (*context.filenameCandidates)[filenameIndex++];
                                entry = &projection_.EntryAt(slotIdx);
                            } else if (!context.cursor.NextWithIndex(entry, slotIdx)) {
                                if (context.cursor.Stale()) {
                                    stale = true;
                                    break;
                                }
                                hotExhausted = true;
                                break;
                            }
                            if (entry == nullptr) continue;
                            if (!projectionOnly && denseCharMask != 0 && entry->parentFrn != entry->frn) {
                                const uint64_t slotMask = projection_.NameCharMaskAt(slotIdx);
                                if ((slotMask & (uint64_t{1} << 63)) == 0 &&
                                    (slotMask & denseCharMask) != denseCharMask) {
                                    continue;
                                }
                            }
                            const std::wstring* prefixPtr = nullptr;
                            if (singleHotVolume) {
                                if (entry->volumeRowId != singleHotVolumeId) continue;
                                prefixPtr = singleHotPrefixPtr;
                            } else {
                                if (!context.coldVolumes.empty() &&
                                    context.coldVolumes.contains(entry->volumeRowId)) continue;
                                const auto prefixIt = context.prefixes.find(entry->volumeRowId);
                                if (prefixIt == context.prefixes.end()) continue;
                                prefixPtr = &prefixIt->second;
                            }
                            if (detailedDiagnostics) ++projectionEntriesVisited;
                            ++projectionRowsExamined;
                            if (entry->parentFrn != entry->frn) ++namePoolLookups;
                            ffsearch::Candidate candidate = MakeProjectionCandidate(
                                projection_, *entry, *prefixPtr);
                            if (candidate.name.empty()) {
                                if (detailedDiagnostics) ++emptyNamesRejected;
                                continue;
                            }
                            ++nameViewsConstructed;
                            ++candidateNameCopies;
                            hotOwnedChunk.push_back(std::move(candidate));
                        }
                        if (!projectionOnly && !searchRequest.query.viewCompatible) {
                            viewPathFallbackRows += hotOwnedChunk.size();
                        }
                    }
                    if (timings != nullptr) {
                        const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                        maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
                    }
                    lock.unlock();
                }
                if (!matchingHookCalled) {
                    if (context.phaseHook) context.phaseHook(SearchPhase::Matching);
                    matchingHookCalled = true;
                }
                if (projectionOnly) {
                    search.candidatesVisited += hotOwnedChunk.size();
                } else {
                    for (auto& candidate : hotOwnedChunk) {
                        if (!accumulator.Add(std::move(candidate), materialize)) break;
                        ++candidateObjectsMaterialized;
                        if (stale || isCancelled() || accumulator.Cancelled()) break;
                    }
                }
                if (stale || isCancelled() || accumulator.Cancelled() || streamFailed) break;
            }
        }

        if (!stale && !isCancelled() && !accumulator.Cancelled()) {
            for (const auto coldVolumeId : context.orderedCold) {
                if (!coldHookCalled) {
                    if (context.phaseHook) context.phaseHook(SearchPhase::ColdStreaming);
                    coldHookCalled = true;
                }
                if (isCancelled() || stale) break;
                const auto prefixIt = context.prefixes.find(coldVolumeId);
                if (prefixIt == context.prefixes.end() || context.reader == nullptr) continue;
                ++coldVolumesSearched;
                const auto streamStart = Clock::now();
                const auto coldNamePrefilter = ColdNamePrefilterNeedle(searchRequest.query);
                const auto coldVisitor = [&](const ffindexstore::EntryRecord& record) {
                        if (isCancelled() || stale || accumulator.Cancelled()) return false;
                        ++coldRowsExamined;
                        if (projectionOnly) {
                            if (record.parentId != record.id && record.name.empty()) return true;
                            ++search.candidatesVisited;
                            return true;
                        }
                        const bool isVolumeRoot = (record.parentId == record.id);
                        if (useViewHotPath && !isVolumeRoot) {
                            if (record.name.empty()) return true;
                            bool nameIsAscii = true;
                            for (const char16_t ch : record.name) {
                                if (ch > 0x7f) {
                                    nameIsAscii = false;
                                    break;
                                }
                            }
                            ffsearch::CandidateView view;
                            view.name = record.name;
                            view.sizeBytes = record.sizeBytes;
                            view.modifiedTime = record.lastModifiedTime;
                            view.isDirectory = (record.attributes & kFileAttributeDirectory) != 0;
                            view.createdTime = record.creationTime;
                            view.volumeId = static_cast<int64_t>(coldVolumeId);
                            view.id = record.id.low;
                            view.parentId = record.parentId.low;
                            view.persistentIndexed = true;
                            view.nameAsciiLower = false;
                            view.allocatedSizeBytes = record.allocatedSizeBytes;
                            view.allocatedSizeKnown = record.allocatedSizeKnown;
                            view.nameIsAscii = nameIsAscii;
                            const bool viewAccepted = folderNeededForView
                                ? searchRequest.query.MatchesViewWithoutFolder(view, nullptr)
                                : searchRequest.query.MatchesView(view, nullptr);
                            if (!viewAccepted) return true;
                            if (!folderNeededForView && !accumulator.AdmitView(view)) return true;
                            ffsearch::Candidate candidate = MakeDurableCandidate(record, coldVolumeId,
                                                                                   prefixIt->second);
                            if (candidate.name.empty()) return true;
                            ++candidateNameCopies;
                            const bool continueSearch = !folderNeededForView
                                ? accumulator.AddViewMatched(std::move(candidate), materialize)
                                : accumulator.Add(std::move(candidate), materialize);
                            if (!continueSearch || accumulator.Cancelled() || streamFailed) return false;
                            ++candidateObjectsMaterialized;
                            return !stale && !isCancelled();
                        }
                        ffsearch::Candidate candidate = MakeDurableCandidate(record, coldVolumeId,
                                                                               prefixIt->second);
                        if (candidate.name.empty()) return true;
                        ++candidateNameCopies;
                        const bool continueSearch = accumulator.Add(std::move(candidate), materialize);
                        if (!continueSearch || accumulator.Cancelled() || streamFailed) return false;
                        ++candidateObjectsMaterialized;
                        return !stale && !isCancelled();
                    };
                const bool streamed = !context.forceCanonicalColdScan && coldNamePrefilter.has_value()
                    ? context.reader->ForEachEntryWithAsciiNameUntil(coldVolumeId, *coldNamePrefilter,
                                                                     coldVisitor)
                    : context.reader->ForEachEntryUntil(coldVolumeId, coldVisitor);
                storeStreamMs += std::chrono::duration<double, std::milli>(Clock::now() - streamStart).count();
                if (!streamed && !isCancelled() && !stale && !accumulator.Cancelled()) {
                    streamFailed = true;
                    break;
                }
            }
        }

        if (isCancelled() || accumulator.Cancelled()) {
            finishCancelled();
            return result;
        }
        if (context.phaseHook) context.phaseHook(SearchPhase::GenerationValidation);
        markStaleIfChanged();
        if (stale) {
            ++generationRestarts;
            generationRestarts_.fetch_add(1, std::memory_order_relaxed);
            if (restart == kMaxGenerationRestarts) {
                durableFallbackNeeded = true;
                break;
            }
            continue;
        }
        if (streamFailed) {
            readerFailures_.fetch_add(1, std::memory_order_relaxed);
            unavailable = true;
            break;
        }
        if (projectionOnly) {
            search.cancelled = false;
        } else {
            search = accumulator.Finish();
        }
        completed = true;
        if (timings != nullptr) {
            timings->searchGeneration = context.queryVisibleEpoch;
            timings->queryVisibleEpoch = context.queryVisibleEpoch;
            timings->dependencySetEpoch = context.dependencySetEpoch;
            timings->relevantInvalidations = relevantInvalidations;
            timings->generationRestarts = generationRestarts;
            timings->projectionTraversalMs =
                std::chrono::duration<double, std::milli>(Clock::now() - searchStart).count();
        }
        break;
    }

    if (durableFallbackNeeded && !unavailable && !completed) {
        durableFallbackUsed = true;
        durableFallbacks_.fetch_add(1, std::memory_order_relaxed);
        const auto fallbackStart = Clock::now();
        const auto recordFallbackTimings = [&](const uint64_t capturedQueryEpoch = 0,
                                               const uint64_t capturedDependencyEpoch = 0) {
            if (timings == nullptr) return;
            timings->searchGeneration = capturedQueryEpoch != 0
                ? capturedQueryEpoch : queryVisibleEpoch_.load(std::memory_order_acquire);
            timings->queryVisibleEpoch = timings->searchGeneration;
            timings->dependencySetEpoch = capturedDependencyEpoch != 0
                ? capturedDependencyEpoch : dependencySetEpoch_.load(std::memory_order_acquire);
            timings->relevantInvalidations = relevantInvalidations;
            timings->generationRestarts = generationRestarts;
            timings->durableFallbackUsed = durableFallbackUsed;
            timings->durableFallbackAttempts = durableFallbackAttempts;
            timings->durableFallbackRowsStreamed = durableFallbackRowsStreamed;
            timings->durableFallbackSucceeded = durableFallbackSucceeded;
        };
        for (size_t attempt = 0; attempt <= kMaxDurableFallbackConfigurationRetries; ++attempt) {
            if (isCancelled()) {
                recordFallbackTimings();
                finishCancelled();
                return result;
            }
            SearchContext context;
            if (!captureContext(context, false)) break;
            // Keep AdmitView enabled and verify volume rules in materializeDurable
            // on survivors before they enter the top-N heap.
            searchRequest.candidateFilter = {};
            searchRequest.candidateFilterRequiresFolder = false;
            ++durableFallbackAttempts;
            if (context.phaseHook) context.phaseHook(SearchPhase::DurableFallback);
            CounterLease durableReaderLease(activeDurableReaders_, peakDurableReaders_);
            (void)durableReaderLease;
            bool streamFailed = false;
            size_t attemptRowsStreamed = 0;
            const auto materializeDurable = [&](ffsearch::Candidate& candidate) {
                if (isCancelled()) return false;
                const bool materialized = context.reader != nullptr && MaterializeCandidateFolderDurable(
                    *context.reader, context.prefixes, candidate, isCancelled);
                if (!materialized) {
                    if (context.reader == nullptr || context.reader->Failed()) {
                        streamFailed = true;
                    }
                    return false;
                }
                if (context.ruleFilterActive && !CandidateIncludedByRules(context.rules, candidate)) {
                    return false;
                }
                return true;
            };
            const auto searchStart = Clock::now();
            ffsearch::SearchAccumulator accumulator(searchRequest, isCancelled,
                                                     (detailedDiagnostics || projectionOnly)
                                                         ? &searchDiagnostics : nullptr);
            for (const auto volumeId : context.searchableVolumes) {
                if (isCancelled() || accumulator.Cancelled()) break;
                const auto prefixIt = context.prefixes.find(volumeId);
                if (prefixIt == context.prefixes.end() || context.reader == nullptr) {
                    streamFailed = true;
                    break;
                }
                ++coldVolumesSearched;
                const auto streamStart = Clock::now();
                const auto durableNamePrefilter = ColdNamePrefilterNeedle(searchRequest.query);
                const auto durableVisitor = [&](const ffindexstore::EntryRecord& record) {
                        if (isCancelled() || accumulator.Cancelled()) return false;
                        ++attemptRowsStreamed;
                        ++coldRowsExamined;
                        if (projectionOnly) {
                            if (record.parentId != record.id && record.name.empty()) return true;
                            ++search.candidatesVisited;
                            return true;
                        }
                        const bool isVolumeRoot = (record.parentId == record.id);
                        const bool durableUseView = searchRequest.query.viewCompatible;
                        const bool durableFolderNeeded =
                            (searchRequest.scope != ffsearch::SearchScope::AllIndexedLocations) ||
                            searchRequest.query.requiresFolder || searchRequest.candidateFilterRequiresFolder;
                        if (durableUseView && !isVolumeRoot) {
                            if (record.name.empty()) return true;
                            bool nameIsAscii = true;
                            for (const char16_t ch : record.name) {
                                if (ch > 0x7f) {
                                    nameIsAscii = false;
                                    break;
                                }
                            }
                            ffsearch::CandidateView view;
                            view.name = record.name;
                            view.sizeBytes = record.sizeBytes;
                            view.modifiedTime = record.lastModifiedTime;
                            view.isDirectory = (record.attributes & kFileAttributeDirectory) != 0;
                            view.createdTime = record.creationTime;
                            view.volumeId = static_cast<int64_t>(volumeId);
                            view.id = record.id.low;
                            view.parentId = record.parentId.low;
                            view.persistentIndexed = true;
                            view.nameAsciiLower = false;
                            view.allocatedSizeBytes = record.allocatedSizeBytes;
                            view.allocatedSizeKnown = record.allocatedSizeKnown;
                            view.nameIsAscii = nameIsAscii;
                            const bool viewAccepted = durableFolderNeeded
                                ? searchRequest.query.MatchesViewWithoutFolder(view, nullptr)
                                : searchRequest.query.MatchesView(view, nullptr);
                            if (!viewAccepted) return true;
                            if (!durableFolderNeeded && !accumulator.AdmitView(view)) return true;
                            ffsearch::Candidate candidate = MakeDurableCandidate(record, volumeId,
                                                                                   prefixIt->second);
                            if (candidate.name.empty()) return true;
                            ++candidateNameCopies;
                            const bool continueSearch = !durableFolderNeeded
                                ? accumulator.AddViewMatched(std::move(candidate), materializeDurable)
                                : accumulator.Add(std::move(candidate), materializeDurable);
                            if (!continueSearch || accumulator.Cancelled() || streamFailed) return false;
                            ++candidateObjectsMaterialized;
                            return !isCancelled() && !accumulator.Cancelled() && !streamFailed;
                        }
                        ffsearch::Candidate candidate = MakeDurableCandidate(record, volumeId,
                                                                               prefixIt->second);
                        if (candidate.name.empty()) return true;
                        ++candidateNameCopies;
                        if (!accumulator.Add(std::move(candidate), materializeDurable)) return false;
                        ++candidateObjectsMaterialized;
                        return !isCancelled() && !accumulator.Cancelled() && !streamFailed;
                    };
                const bool streamed = !context.forceCanonicalColdScan && durableNamePrefilter.has_value()
                    ? context.reader->ForEachEntryWithAsciiNameUntil(volumeId, *durableNamePrefilter,
                                                                     durableVisitor)
                    : context.reader->ForEachEntryUntil(volumeId, durableVisitor);
                storeStreamMs += std::chrono::duration<double, std::milli>(Clock::now() - streamStart).count();
                if (!streamed && !isCancelled() && !accumulator.Cancelled() && !streamFailed) {
                    streamFailed = true;
                }
                if (streamFailed) break;
            }
            durableFallbackRowsStreamed += attemptRowsStreamed;
            durableFallbackRowsStreamed_.fetch_add(attemptRowsStreamed, std::memory_order_relaxed);
            if (timings != nullptr) {
                timings->durableFallbackRowsStreamed += attemptRowsStreamed;
            }
            if (isCancelled() || accumulator.Cancelled()) {
                recordFallbackTimings(context.queryVisibleEpoch, context.dependencySetEpoch);
                finishCancelled();
                return result;
            }
            if (streamFailed || context.reader == nullptr || context.reader->Failed()) {
                readerFailures_.fetch_add(1, std::memory_order_relaxed);
                unavailable = true;
                break;
            }

            bool configurationCurrent = false;
            {
                const auto waitStart = Clock::now();
                std::unique_lock<std::mutex> lock(mutex_);
                lockWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
                const auto holdStart = Clock::now();
                configurationCurrent = isContextCurrentLocked(context, false);
                const double holdMs = std::chrono::duration<double, std::milli>(Clock::now() - holdStart).count();
                maxLockHoldMs = (std::max)(maxLockHoldMs, holdMs);
                lock.unlock();
            }
            if (!configurationCurrent) {
                ++relevantInvalidations;
                continue;
            }
            if (projectionOnly) {
                search.cancelled = false;
            } else {
                search = accumulator.Finish();
            }
            completed = true;
            durableFallbackSucceeded = true;
            successfulDurableFallbacks_.fetch_add(1, std::memory_order_relaxed);
            recordFallbackTimings(context.queryVisibleEpoch, context.dependencySetEpoch);
            if (timings != nullptr) {
                timings->projectionTraversalMs =
                    std::chrono::duration<double, std::milli>(Clock::now() - searchStart).count();
            }
            break;
        }
        if (!durableFallbackSucceeded && !isCancelled()) {
            failedDurableFallbacks_.fetch_add(1, std::memory_order_relaxed);
            unavailable = true;
        }
        if (timings != nullptr) {
            recordFallbackTimings();
            timings->projectionTraversalMs =
                std::chrono::duration<double, std::milli>(Clock::now() - fallbackStart).count();
        }
    }

    if (unavailable || !completed) {
        unavailableSearches_.fetch_add(1, std::memory_order_relaxed);
        result.status = ffprotocol::IndexedSearchStatus::Unavailable;
        setTotal();
        return result;
    }
    if (isCancelled() || search.cancelled) {
        finishCancelled();
        return result;
    }
    if (timings != nullptr) {
        timings->relevantInvalidations = relevantInvalidations;
        timings->durableFallbackUsed = durableFallbackUsed;
        timings->durableFallbackAttempts = durableFallbackAttempts;
        timings->durableFallbackRowsStreamed = durableFallbackRowsStreamed;
        timings->durableFallbackSucceeded = durableFallbackSucceeded;
        timings->stateLockWaitMs = lockWaitMs;
        timings->maxStateLockHoldMs = maxLockHoldMs;
        timings->candidateMaterializationMs = candidateNameMaterializationMs + lazyPathMaterializationMs;
        timings->lightweightCandidateMaterializationMs = candidateNameMaterializationMs;
        timings->lazyPathMaterializationMs = lazyPathMaterializationMs;
        timings->candidateCount = projectionRowsExamined + coldRowsExamined;
        timings->projectionEntriesVisited = projectionEntriesVisited;
        timings->projectionRowsExamined = projectionRowsExamined;
        timings->namePoolLookups = namePoolLookups;
        timings->nameViewsConstructed = nameViewsConstructed;
        // large-index-lifecycle-and-search-scalability 12.x: the detailed-
        // diagnostics empty-name counter was tracked but never merged into the
        // timings like its sibling counters.
        timings->emptyNamesRejected = emptyNamesRejected;
        timings->hotRowsExamined = projectionRowsExamined;
        timings->coldRowsExamined = coldRowsExamined;
        timings->coldVolumesSearched = coldVolumesSearched;
        timings->coldSearchUsed = searchedColdVolumes;
        timings->storeStreamMs = storeStreamMs;
        timings->candidateObjectsMaterialized = candidateObjectsMaterialized;
        timings->candidateNameCopies = candidateNameCopies;
        // indexed-search-zero-copy-hot-path: view-first capture attribution.
        timings->hotLightweightRowsCaptured = hotLightweightRowsCaptured;
        timings->hotRowsRejectedBeforeMaterialization = hotRowsRejectedBeforeMaterialization;
        timings->viewPathFallbackRows = viewPathFallbackRows;
        timings->lightweightCaptureMs = lightweightCaptureMs;
        timings->viewMatchingMs = viewMatchingMs;
        timings->survivorMaterializationMs = survivorMaterializationMs;
        timings->viewPathUsed = viewPathUsed;
        timings->candidatesVisited = search.candidatesVisited;
        timings->queryPredicateEvaluations = searchDiagnostics.match.predicateEvaluations;
        timings->queryTermEvaluations = searchDiagnostics.match.termEvaluations;
        timings->caseInsensitiveComparisons = searchDiagnostics.match.caseInsensitiveComparisons;
        timings->caseFoldOperations = searchDiagnostics.match.caseFoldOperations;
        timings->substringSearches = searchDiagnostics.match.substringSearches;
        timings->globMatches = searchDiagnostics.match.globMatches;
        timings->prefixChecks = searchDiagnostics.match.prefixChecks;
        timings->extensionPredicates = searchDiagnostics.match.extensionPredicates;
        timings->metadataPredicates = searchDiagnostics.match.metadataPredicates;
        timings->earlyRejects = searchDiagnostics.match.earlyRejects;
        timings->predicateMatches = searchDiagnostics.match.predicateMatches;
        timings->pathNeededDecisions = searchDiagnostics.pathNeededDecisions;
        timings->pathLookups = searchDiagnostics.pathLookups;
        timings->matchedRows = searchDiagnostics.matchedRows;
        timings->predicateDispatchMs = searchDiagnostics.match.predicateDispatchMs;
        timings->substringMatchingMs = searchDiagnostics.match.substringMatchingMs;
        timings->globMatchingMs = searchDiagnostics.match.globMatchingMs;
        timings->resultCount = search.results.size();
        timings->searchResultObjectsMaterialized = search.results.size();
        timings->truncated = search.truncated;
    }
    result.status = ffprotocol::IndexedSearchStatus::Completed;
    result.truncated = search.truncated;
    result.candidates.reserve(search.results.size());
    const auto responseStart = timings != nullptr ? Clock::now() : Clock::time_point{};
    for (const auto& matched : search.results) {
        if (isCancelled()) {
            finishCancelled();
            return result;
        }
        const auto& candidate = matched.candidate;
        result.candidates.push_back({candidate.name, candidate.folder, candidate.sizeBytes,
                                     candidate.modifiedTime, candidate.isDirectory,
                                     candidate.createdTime, candidate.volumeId, candidate.id,
                                     candidate.parentId, candidate.persistentIndexed,
                                     candidate.allocatedSizeBytes, candidate.allocatedSizeKnown});
    }
    if (isCancelled()) {
        finishCancelled();
        return result;
    }
    completedSearches_.fetch_add(1, std::memory_order_relaxed);
    if (timings != nullptr) {
        timings->responseMaterializationMs =
            std::chrono::duration<double, std::milli>(Clock::now() - responseStart).count();
        setTotal();
    }
    return result;
}

ffprotocol::IndexedSearchResponse IndexPipeline::SearchIndexed(
    const ffprotocol::IndexedSearchRequest& request, SearchTimings* timings,
    const SearchCancellation& cancelled) {
    NotifyUserActivity();
    return SearchIndexedReadPlane(request, timings, cancelled);
}

} // namespace ffengine
