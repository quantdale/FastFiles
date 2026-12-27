#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "ffindexstore/Identity.h"

namespace ffindexstore {

template <typename Key, typename Value, typename Hash = std::hash<Key>>
class FlatHashMap {
public:
    static constexpr size_t kMaxProbeDistance = 64;

    FlatHashMap() = default;
    ~FlatHashMap() = default;
    FlatHashMap(const FlatHashMap&) = delete;
    FlatHashMap& operator=(const FlatHashMap&) = delete;
    FlatHashMap(FlatHashMap&&) noexcept = default;
    FlatHashMap& operator=(FlatHashMap&&) noexcept = default;

    size_t size() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0; }
    size_t bucket_count() const noexcept { return keys_.size(); }
    // performance-closure-and-multisurface-acceleration 8.1: the capacity
    // halves of MemoryUsageBytes, so a diagnostic can attribute the map's
    // allocated bytes per array instead of only as one opaque sum. These are
    // live capacity() measurements, not object-size estimates.
    size_t KeyCapacityBytes() const noexcept { return keys_.capacity() * sizeof(Key); }
    size_t ValueCapacityBytes() const noexcept { return values_.capacity() * sizeof(Value); }
    size_t StateCapacityBytes() const noexcept { return states_.capacity(); }
    size_t MemoryUsageBytes() const noexcept {
        return KeyCapacityBytes() + ValueCapacityBytes() + StateCapacityBytes();
    }

    void reserve(size_t n) {
        if (n > keys_.size()) {
            grow(pow2_ceil(n * 2));
        }
    }

    void clear() noexcept {
        keys_.clear();
        values_.clear();
        states_.clear();
        count_ = 0;
        tombstoneCount_ = 0;
    }

    const Value* find(const Key& key) const {
        const ProbeResult probe = find_slot(key);
        if (probe.exhausted || probe.index == keys_.size() || states_[probe.index] != 1) return nullptr;
        return &values_[probe.index];
    }

    Value* find(const Key& key) {
        return const_cast<Value*>(static_cast<const FlatHashMap*>(this)->find(key));
    }

    bool contains(const Key& key) const { return find(key) != nullptr; }

    Value& operator[](const Key& key) {
        const ProbeResult probe = FindInsertSlot(key);
        if (probe.index < keys_.size() && states_[probe.index] == 1) {
            return values_[probe.index];
        }
        size_t idx = probe.index;
        if (idx == keys_.size()) {
            idx = keys_.size();
            keys_.push_back(key);
            values_.push_back(Value{});
            states_.push_back(1);
        } else {
            if (states_[idx] == 2 && tombstoneCount_ > 0) --tombstoneCount_;
            keys_[idx] = key;
            values_[idx] = Value{};
            states_[idx] = 1;
        }
        ++count_;
        return values_[idx];
    }

    void insert(const Key& key, const Value& value) {
        const ProbeResult probe = FindInsertSlot(key);
        if (probe.index < keys_.size() && states_[probe.index] == 1) {
            values_[probe.index] = value;
            return;
        }
        size_t idx = probe.index;
        if (idx == keys_.size()) {
            idx = keys_.size();
            keys_.push_back(key);
            values_.push_back(value);
            states_.push_back(1);
        } else {
            if (states_[idx] == 2 && tombstoneCount_ > 0) --tombstoneCount_;
            keys_[idx] = key;
            values_[idx] = value;
            states_[idx] = 1;
        }
        ++count_;
    }

    void erase(const Key& key) {
        const ProbeResult probe = find_slot(key);
        if (probe.exhausted || probe.index == keys_.size() || states_[probe.index] != 1) return;
        states_[probe.index] = 2; // tombstone
        --count_;
        ++tombstoneCount_;
    }

    template <typename Fn>
    void ForEach(Fn&& fn) const {
        for (size_t index = 0; index < states_.size(); ++index) {
            if (states_[index] == 1) fn(keys_[index], values_[index]);
        }
    }

    template <typename Fn>
    void ForEachValue(Fn&& fn) const {
        for (size_t index = 0; index < states_.size(); ++index) {
            if (states_[index] == 1) fn(values_[index]);
        }
    }

    template <typename Fn>
    void ForEachMutable(Fn&& fn) {
        for (size_t index = 0; index < states_.size(); ++index) {
            if (states_[index] == 1) fn(keys_[index], values_[index]);
        }
    }

    template <typename Fn>
    void RemapValues(Fn&& fn) {
        for (size_t index = 0; index < states_.size(); ++index) {
            if (states_[index] == 1) values_[index] = fn(values_[index]);
        }
    }

    struct Iterator {
        const FlatHashMap* map = nullptr;
        size_t index = 0;

        std::pair<const Key&, const Value&> operator*() const {
            return {map->keys_[index], map->values_[index]};
        }
        Iterator& operator++() {
            do { ++index; } while (index < map->keys_.size() && map->states_[index] != 1);
            return *this;
        }
        bool operator!=(const Iterator& other) const { return index != other.index; }
    };

    Iterator begin() const {
        size_t i = 0;
        while (i < keys_.size() && states_[i] != 1) ++i;
        return Iterator{this, i};
    }
    Iterator end() const { return Iterator{this, keys_.size()}; }

private:
    struct ProbeResult {
        size_t index = 0;
        bool exhausted = false;
    };

    std::vector<Key> keys_;
    std::vector<Value> values_;
    std::vector<uint8_t> states_;
    size_t count_ = 0;
    size_t tombstoneCount_ = 0;
    Hash hasher_;

    static size_t pow2_ceil(size_t n) {
        if (n <= 1) return 1;
        --n;
        n |= n >> 1;
        n |= n >> 2;
        n |= n >> 4;
        n |= n >> 8;
        n |= n >> 16;
        n |= n >> 32;
        return n + 1;
    }

    // FF-P1-15: strong exception safety — build into local vectors and commit
    // via noexcept swap so std::bad_alloc never leaves mismatched parallel arrays.
    void grow(size_t new_buckets) {
        for (;;) {
            std::vector<Key> next_keys(new_buckets, Key{});
            std::vector<Value> next_values(new_buckets, Value{});
            std::vector<uint8_t> next_states(new_buckets, 0);
            size_t next_count = 0;
            const size_t mask = new_buckets - 1;
            bool placed = true;
            for (size_t i = 0; i < keys_.size(); ++i) {
                if (states_[i] != 1) continue;
                size_t idx = hasher_(keys_[i]) & mask;
                bool found = false;
                for (size_t distance = 0; distance < kMaxProbeDistance; ++distance) {
                    if (next_states[idx] == 0) {
                        next_keys[idx] = keys_[i];
                        next_values[idx] = values_[i];
                        next_states[idx] = 1;
                        ++next_count;
                        found = true;
                        break;
                    }
                    idx = (idx + 1) & mask;
                }
                if (!found) {
                    placed = false;
                    break;
                }
            }
            if (placed) {
                keys_.swap(next_keys);
                values_.swap(next_values);
                states_.swap(next_states);
                count_ = next_count;
                tombstoneCount_ = 0;
                return;
            }

            if (new_buckets > std::numeric_limits<size_t>::max() / 2) {
                throw std::length_error("FlatHashMap cannot find a bounded probe layout");
            }
            new_buckets *= 2;
        }
    }

    void EnsureInsertCapacity() {
        // address-engineering-audit-findings 3.1 + FF-P2-17: grow or rehash
        // before probing when live+tombstone occupancy reaches 75%.
        if (keys_.empty()) {
            grow(8);
        } else if (count_ + tombstoneCount_ >= keys_.size() * 3 / 4) {
            const size_t target = (count_ < keys_.size() / 2) ? keys_.size() : (keys_.size() * 2);
            grow(target);
        }
    }

    ProbeResult FindInsertSlot(const Key& key) {
        size_t rehashes = 0;
        for (;;) {
            EnsureInsertCapacity();
            const ProbeResult probe = find_slot_for_insert(key);
            if (!probe.exhausted) {
                return probe;
            }
            if (rehashes++ >= 8) {
                throw std::runtime_error("FlatHashMap probe distance exceeded 64 steps");
            }
            if (keys_.size() > std::numeric_limits<size_t>::max() / 2) {
                throw std::length_error("FlatHashMap probe table is too large");
            }
            grow(keys_.size() * 2);
        }
    }

    ProbeResult find_slot_for_insert(const Key& key) const {
        if (keys_.empty()) return ProbeResult{0, false};
        const size_t mask = keys_.size() - 1;
        size_t idx = hasher_(key) & mask;
        size_t firstTombstone = keys_.size();
        for (size_t distance = 0; distance < kMaxProbeDistance; ++distance) {
            if (states_[idx] == 0) {
                return ProbeResult{firstTombstone != keys_.size() ? firstTombstone : idx, false};
            }
            if (states_[idx] == 1 && keys_[idx] == key) {
                return ProbeResult{idx, false};
            }
            if (states_[idx] == 2 && firstTombstone == keys_.size()) {
                firstTombstone = idx;
            }
            idx = (idx + 1) & mask;
        }
        return ProbeResult{keys_.size(), true};
    }

    ProbeResult find_slot(const Key& key) const {
        if (keys_.empty()) return ProbeResult{0, false};
        size_t mask = keys_.size() - 1;
        size_t idx = hasher_(key) & mask;
        // address-engineering-audit-findings 3.2: never allow malformed or
        // adversarial hash distributions to turn a lookup into an infinite loop.
        for (size_t distance = 0; distance < kMaxProbeDistance; ++distance) {
            if (states_[idx] == 0) return ProbeResult{idx, false};
            if (states_[idx] == 1 && keys_[idx] == key) return ProbeResult{idx, false};
            idx = (idx + 1) & mask;
        }
        return ProbeResult{keys_.size(), true};
    }
};

// FlatChildrenMap provides EntryKey -> contiguous slice of uint32_t child
// indices. No per-key heap allocation for the vector header; all child
// indices live in one flat array.
class FlatChildrenMap {
public:
#ifdef FF_INDEXSTORE_TESTING
    // durable-cold-search-index-and-hybrid-residency 4.2: structural work
    // counter for bulk-eviction scaling, not a wall-clock assertion.
    static inline size_t testingRemovalComparisons = 0;
#endif
    using Value = std::vector<uint32_t>;
    static constexpr size_t kMaxProbeDistance = 64;

    size_t size() const noexcept { return keys_.size(); }
    bool empty() const noexcept { return keys_.empty(); }
    // performance-closure-and-multisurface-acceleration 8.1: element and
    // per-array capacity detail for the memory decomposition; the byte values
    // are capacity() measurements and sum to MemoryUsageBytes().
    size_t ElementCount() const noexcept { return count_; }
    // Length of the flat child-index array. This can exceed the number of live
    // links after removals: a vacated element is swapped to its slice tail and
    // a relocated slice leaves the old copy behind, so only the per-key counts
    // are authoritative for liveness.
    size_t ChildLinkCount() const noexcept { return values_.size(); }
    // Sum of the live per-key child counts (O(buckets); diagnostics and the
    // bulk-rebuild slack decision only).
    size_t LiveChildLinkCount() const noexcept {
        size_t result = 0;
        for (size_t index = 0; index < states_.size(); ++index) {
            if (states_[index] == 1) result += counts_[index];
        }
        return result;
    }
    size_t KeyCapacityBytes() const noexcept { return keys_.capacity() * sizeof(EntryKey); }
    size_t ChildCapacityBytes() const noexcept { return values_.capacity() * sizeof(uint32_t); }
    size_t StateCapacityBytes() const noexcept { return states_.capacity(); }
    size_t OffsetCapacityBytes() const noexcept { return offsets_.capacity() * sizeof(uint32_t); }
    size_t CountCapacityBytes() const noexcept { return counts_.capacity() * sizeof(uint32_t); }
    size_t MemoryUsageBytes() const noexcept {
        return KeyCapacityBytes() + ChildCapacityBytes() + StateCapacityBytes()
            + OffsetCapacityBytes() + CountCapacityBytes();
    }

    // performance-closure-and-multisurface-acceleration 8.3: releases the flat
    // child-index array's append slack left by a bulk rebuild. The probe-table
    // arrays stay at their designed <=70% load factor, so only the payload
    // array is shrunk. Slices are addressed by the offsets stored per key, so
    // shrinking the array (indices, not pointers) preserves them.
    void ShrinkToFit() { values_.shrink_to_fit(); }

    std::span<const uint32_t> find(const EntryKey& key) const {
        const ProbeResult probe = find_slot(key);
        if (probe.exhausted || probe.index == keys_.size() || states_[probe.index] != 1) return {};
        size_t off = offsets_[probe.index];
        size_t cnt = counts_[probe.index];
        return std::span<const uint32_t>(&values_[off], cnt);
    }

    bool contains(const EntryKey& key) const { return !find(key).empty(); }

    template <typename Fn>
    void RemapValues(Fn&& fn) {
        for (size_t index = 0; index < states_.size(); ++index) {
            if (states_[index] != 1) continue;
            const size_t offset = offsets_[index];
            for (size_t child = 0; child < counts_[index]; ++child) {
                values_[offset + child] = fn(values_[offset + child]);
            }
        }
    }

    // Insert a single child index for `key`. Appends to the existing
    // value's contiguous slice, or creates a new one.
    void insert(const EntryKey& key, uint32_t childIndex) {
        size_t idx = 0;
        size_t rehashes = 0;
        for (;;) {
            if (keys_.empty()) {
                grow(8);
            } else if (count_ + tombstoneCount_ + 1 > keys_.size() * 7 / 10) {
                const size_t target = (count_ < keys_.size() / 2) ? keys_.size() : (keys_.size() * 2);
                grow(target);
            }
            const ProbeResult probe = find_slot_for_insert(key);
            if (!probe.exhausted) {
                idx = probe.index;
                break;
            }
            if (rehashes++ >= 8) {
                throw std::runtime_error("FlatChildrenMap probe distance exceeded 64 steps");
            }
            if (keys_.size() > std::numeric_limits<size_t>::max() / 2) {
                throw std::length_error("FlatChildrenMap probe table is too large");
            }
            grow(keys_.size() * 2);
        }
        if (idx < keys_.size() && states_[idx] == 1) {
            const size_t off = offsets_[idx];
            const size_t cnt = counts_[idx];
            if (off + cnt != values_.size()) {
                // FF-P0-07: never pass self-range iterators to values_.insert()
                // (C++ [sequence.reqmts] UB on reallocation). Resize first and
                // copy by index, updating offsets_/counts_ only after allocation.
                const size_t newOff = values_.size();
                if (newOff + cnt + 1 > (std::numeric_limits<uint32_t>::max)()) {
                    throw std::length_error("FlatChildrenMap child-link array exceeded uint32_t offset range");
                }
                values_.resize(newOff + cnt + 1);
                if (cnt > 0) {
                    std::memcpy(&values_[newOff], &values_[off], cnt * sizeof(uint32_t));
                }
                values_[newOff + cnt] = childIndex;
                offsets_[idx] = static_cast<uint32_t>(newOff);
                ++counts_[idx];
                ++liveChildLinks_;
            } else {
                if (values_.size() >= (std::numeric_limits<uint32_t>::max)()) {
                    throw std::length_error("FlatChildrenMap child-link array exceeded uint32_t offset range");
                }
                values_.push_back(childIndex);
                ++counts_[idx];
                ++liveChildLinks_;
            }
            // FF-P0-07: bound dead-slot overhead to O(liveChildLinks_).
            // Compaction is a post-commit space optimization; swallow bad_alloc
            // so a committed insert never throws and breaks caller rollback.
            if (values_.size() > liveChildLinks_ * 2 + 1024) {
                try {
                    CompactValues();
                } catch (const std::bad_alloc&) {
                }
            }
            return;
        }
        if (values_.size() >= (std::numeric_limits<uint32_t>::max)()) {
            throw std::length_error("FlatChildrenMap child-link array exceeded uint32_t offset range");
        }
        values_.push_back(childIndex);
        if (states_[idx] == 2 && tombstoneCount_ > 0) --tombstoneCount_;
        keys_[idx] = key;
        states_[idx] = 1;
        offsets_[idx] = static_cast<uint32_t>(values_.size() - 1);
        counts_[idx] = 1;
        ++count_;
        ++liveChildLinks_;
    }

    // O(N) two-pass CSR bulk build: avoids O(D^2) interleaved slice relocations
    // and leaves zero dead slots or capacity slack in values_.
    template <typename EmitFn>
    void BuildBulk(size_t expectedParents, EmitFn&& forEachParentChild) {
        clear();
        if (expectedParents > 0) {
            grow(pow2_ceil((expectedParents * 10) / 7 + 8));
        }

        // Pass 1: register distinct parents and count children per parent.
        forEachParentChild([&](const EntryKey& key, uint32_t) {
            size_t idx = 0;
            size_t rehashes = 0;
            for (;;) {
                if (keys_.empty()) {
                    grow(8);
                } else if (count_ + tombstoneCount_ + 1 > keys_.size() * 7 / 10) {
                    grow(keys_.size() * 2);
                }
                const ProbeResult probe = find_slot_for_insert(key);
                if (!probe.exhausted) {
                    idx = probe.index;
                    break;
                }
                if (rehashes++ >= 8) {
                    throw std::runtime_error("FlatChildrenMap probe distance exceeded 64 steps");
                }
                if (keys_.size() > (std::numeric_limits<size_t>::max)() / 2) {
                    throw std::length_error("FlatChildrenMap probe table is too large");
                }
                grow(keys_.size() * 2);
            }
            if (states_[idx] == 1) {
                ++counts_[idx];
            } else {
                keys_[idx] = key;
                states_[idx] = 1;
                offsets_[idx] = 0;
                counts_[idx] = 1;
                ++count_;
            }
        });

        // Prefix sum offsets and allocate values_ once to exact size.
        size_t totalLinks = 0;
        for (size_t i = 0; i < states_.size(); ++i) {
            if (states_[i] != 1) continue;
            if (totalLinks > (std::numeric_limits<uint32_t>::max)() - counts_[i]) {
                throw std::length_error("FlatChildrenMap bulk child-link count exceeded uint32_t");
            }
            offsets_[i] = static_cast<uint32_t>(totalLinks);
            totalLinks += counts_[i];
            counts_[i] = 0; // reused as write cursor in pass 2
        }
        values_.resize(totalLinks);
        liveChildLinks_ = totalLinks;

        // Pass 2: scatter child indices directly into each parent's CSR slice.
        forEachParentChild([&](const EntryKey& key, uint32_t childIndex) {
            const ProbeResult probe = find_slot(key);
            if (!probe.exhausted && probe.index < keys_.size() && states_[probe.index] == 1) {
                const size_t slot = probe.index;
                values_[offsets_[slot] + counts_[slot]++] = childIndex;
            }
        });
    }

    // Remove `childIndex` from the slice stored at `key`.
    void remove(const EntryKey& key, uint32_t childIndex) {
        const ProbeResult probe = find_slot(key);
        if (probe.exhausted || probe.index == keys_.size() || states_[probe.index] != 1) return;
        const size_t idx = probe.index;
        size_t off = offsets_[idx];
        size_t cnt = counts_[idx];
        for (size_t i = 0; i < cnt; ++i) {
#ifdef FF_INDEXSTORE_TESTING
            ++testingRemovalComparisons;
#endif
            if (values_[off + i] == childIndex) {
                values_[off + i] = values_[off + cnt - 1];
                --counts_[idx];
                if (liveChildLinks_ > 0) --liveChildLinks_;
                if (counts_[idx] == 0) {
                    states_[idx] = 2; // tombstone
                    --count_;
                    ++tombstoneCount_;
                }
                return;
            }
        }
    }

    void clear() noexcept {
        keys_.clear();
        values_.clear();
        states_.clear();
        offsets_.clear();
        counts_.clear();
        count_ = 0;
        tombstoneCount_ = 0;
        liveChildLinks_ = 0;
    }

private:
    struct ProbeResult {
        size_t index = 0;
        bool exhausted = false;
    };

    std::vector<EntryKey> keys_;
    std::vector<uint32_t> values_; // contiguous storage for all child-index slices
    std::vector<uint8_t> states_;
    std::vector<uint32_t> offsets_; // per-key offset into values_
    std::vector<uint32_t> counts_;  // per-key count of values
    size_t count_ = 0;
    size_t tombstoneCount_ = 0;
    size_t liveChildLinks_ = 0;

    static size_t pow2_ceil(size_t n) {
        if (n <= 1) return 1;
        --n;
        n |= n >> 1;
        n |= n >> 2;
        n |= n >> 4;
        n |= n >> 8;
        n |= n >> 16;
        n |= n >> 32;
        return n + 1;
    }

    void CompactValues() {
        std::vector<uint32_t> next_values;
        next_values.reserve(liveChildLinks_);
        std::vector<uint32_t> next_offsets = offsets_;
        for (size_t i = 0; i < states_.size(); ++i) {
            if (states_[i] != 1) continue;
            const size_t cnt = counts_[i];
            const size_t off = offsets_[i];
            next_offsets[i] = static_cast<uint32_t>(next_values.size());
            if (cnt > 0) {
                next_values.insert(next_values.end(), values_.begin() + off, values_.begin() + off + cnt);
            }
        }
        values_.swap(next_values);
        offsets_.swap(next_offsets);
    }

    // FF-P1-15: strong exception safety — build into local vectors and commit
    // via noexcept swap so std::bad_alloc never leaves torn parallel arrays.
    void grow(size_t new_buckets) {
        for (;;) {
            std::vector<EntryKey> next_keys(new_buckets, EntryKey{});
            std::vector<uint32_t> next_values;
            next_values.reserve(liveChildLinks_);
            std::vector<uint8_t> next_states(new_buckets, 0);
            std::vector<uint32_t> next_offsets(new_buckets, 0);
            std::vector<uint32_t> next_counts(new_buckets, 0);
            size_t next_count = 0;
            const size_t mask = new_buckets - 1;
            bool placed = true;
            for (size_t i = 0; i < keys_.size(); ++i) {
                if (states_[i] != 1) {
                    continue;
                }
                const uint32_t cnt = counts_[i];
                const uint32_t off = offsets_[i];
                size_t idx = EntryKeyHash{}(keys_[i]) & mask;
                bool found = false;
                for (size_t distance = 0; distance < kMaxProbeDistance; ++distance) {
                    if (next_states[idx] == 0) {
                        next_keys[idx] = keys_[i];
                        next_states[idx] = 1;
                        next_offsets[idx] = static_cast<uint32_t>(next_values.size());
                        next_counts[idx] = cnt;
                        if (cnt > 0 && !values_.empty()) {
                            next_values.insert(next_values.end(), values_.begin() + off, values_.begin() + off + cnt);
                        }
                        ++next_count;
                        found = true;
                        break;
                    }
                    idx = (idx + 1) & mask;
                }
                if (!found) {
                    placed = false;
                    break;
                }
            }
            if (placed) {
                keys_.swap(next_keys);
                values_.swap(next_values);
                states_.swap(next_states);
                offsets_.swap(next_offsets);
                counts_.swap(next_counts);
                count_ = next_count;
                tombstoneCount_ = 0;
                return;
            }
            if (new_buckets > std::numeric_limits<size_t>::max() / 2) {
                throw std::length_error("FlatChildrenMap cannot find a bounded probe layout");
            }
            new_buckets *= 2;
        }
    }

    ProbeResult find_slot_for_insert(const EntryKey& key) const {
        if (keys_.empty()) return ProbeResult{0, false};
        const size_t mask = keys_.size() - 1;
        size_t idx = EntryKeyHash{}(key) & mask;
        size_t firstTombstone = keys_.size();
        for (size_t distance = 0; distance < kMaxProbeDistance; ++distance) {
            if (states_[idx] == 0) {
                return ProbeResult{firstTombstone != keys_.size() ? firstTombstone : idx, false};
            }
            if (states_[idx] == 1 && keys_[idx] == key) {
                return ProbeResult{idx, false};
            }
            if (states_[idx] == 2 && firstTombstone == keys_.size()) {
                firstTombstone = idx;
            }
            idx = (idx + 1) & mask;
        }
        return ProbeResult{keys_.size(), true};
    }

    ProbeResult find_slot(const EntryKey& key) const {
        if (keys_.empty()) return ProbeResult{0, false};
        size_t mask = keys_.size() - 1;
        size_t idx = EntryKeyHash{}(key) & mask;
        for (size_t distance = 0; distance < kMaxProbeDistance; ++distance) {
            if (states_[idx] == 0) return ProbeResult{idx, false};
            if (states_[idx] == 1 && keys_[idx] == key) return ProbeResult{idx, false};
            idx = (idx + 1) & mask;
        }
        return ProbeResult{keys_.size(), true};
    }
};

} // namespace ffindexstore

