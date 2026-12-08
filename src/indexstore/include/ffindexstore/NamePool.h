#pragma once
#include <cstdint>
#include <string_view>
#include <vector>

namespace ffindexstore {

using NameId = uint32_t;

// A process-wide, deduplicated interned-string pool (design.md D2): a
// contiguous UTF-16 arena plus an offset/length table, with insertion-time
// dedup so identical name strings anywhere in the tree share one entry
// regardless of how many directories contain a same-named child.
//
// The dedup lookup uses a flat open-addressed linear-probing table of NameIds
// (kEmptySlot = UINT32_MAX, load factor <= 0.7) and verifies equality against
// the arena bytes rather than storing per-name heap nodes or a second copy of
// each string.
class NamePool {
public:
    // task 2.5: pre-size the arena/table before a bulk rebuild to avoid
    // incremental reallocation. expectedUniqueNames and
    // expectedTotalChars are best-effort hints, not hard limits.
    void Reserve(size_t expectedUniqueNames, size_t expectedTotalChars);

    // Returns the id for `name`, inserting it if not already present.
    NameId Intern(std::u16string_view name);

    // performance-closure-and-multisurface-acceleration 8.3: releases the
    // growth slack left by incremental insertion/growth once a bulk rebuild
    // has finished. Content-identical: every interned name and its id survive;
    // only unused capacity is returned to the allocator. Like any other
    // mutation, this invalidates views returned by Get() while it runs, and
    // subsequent Intern() calls grow the storage again with the usual
    // amortized behavior.
    void ShrinkToFit();

    std::u16string_view Get(NameId id) const noexcept;

    size_t UniqueNameCount() const noexcept { return table_.size(); }
    size_t ArenaSizeChars() const noexcept { return arena_.size(); }
    // performance-closure-and-multisurface-acceleration 8.1: capacity/detail
    // accessors for the projection-memory decomposition. Every value is a
    // live container measurement and the byte values sum to
    // MemoryUsageBytes(). With the flat open-addressed table, there are no
    // per-element heap nodes or per-bucket vectors.
    size_t ArenaCapacityChars() const noexcept { return arena_.capacity(); }
    size_t ArenaCapacityBytes() const noexcept { return arena_.capacity() * sizeof(char16_t); }
    size_t TableSlotCount() const noexcept { return table_.size(); }
    size_t TableSlotCapacityBytes() const noexcept { return table_.capacity() * sizeof(Slot); }
    size_t HashBucketCount() const noexcept { return hashSlots_.size(); }
    size_t HashBucketElementCount() const noexcept { return table_.size(); }
    size_t HashBucketPayloadBytes() const noexcept { return 0; }
    // Total capacity held beyond the live content in the two large growth
    // holders (arena and offset table). Used to decide whether a shrink is
    // material.
    size_t GrowthSlackBytes() const noexcept {
        return (arena_.capacity() - arena_.size()) * sizeof(char16_t)
            + (table_.capacity() - table_.size()) * sizeof(Slot);
    }
    size_t HashBucketArrayBytes() const noexcept { return hashSlots_.capacity() * sizeof(NameId); }
    size_t HashNodeApproxBytes() const noexcept { return 0; }
    size_t MemoryUsageBytes() const noexcept {
        return ArenaCapacityBytes() + TableSlotCapacityBytes()
            + HashBucketArrayBytes() + HashNodeApproxBytes();
    }

private:
    static constexpr NameId kEmptySlot = 0xFFFFFFFFu;

    struct Slot {
        uint32_t offset = 0;
        uint32_t length = 0;
    };

    void Rehash(size_t newBucketCount);

    std::vector<char16_t> arena_;
    std::vector<Slot> table_;
    // Flat power-of-2 open-addressed hash table storing NameId (or kEmptySlot).
    // Disambiguated by comparing arena bytes -- zero per-name heap allocations.
    std::vector<NameId> hashSlots_;
};

} // namespace ffindexstore
