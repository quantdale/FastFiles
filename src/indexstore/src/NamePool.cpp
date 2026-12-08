#include "ffindexstore/NamePool.h"

namespace ffindexstore {

namespace {

uint64_t HashName(std::u16string_view name) noexcept {
    // FNV-1a over the UTF-16 code units. Only used to probe candidates
    // for the equality check against arena bytes -- collisions are
    // handled correctly via linear probing.
    uint64_t hash = 1469598103934665603ULL;
    for (char16_t ch : name) {
        hash ^= static_cast<uint64_t>(ch);
        hash *= 1099511628211ULL;
    }
    return hash;
}

size_t NextPowerOfTwo(size_t value) noexcept {
    size_t power = 16;
    while (power < value && power <= (static_cast<size_t>(1) << 62)) {
        power <<= 1;
    }
    return power;
}

size_t RequiredBucketsFor(size_t elementCount) noexcept {
    if (elementCount == 0) return 0;
    // Keep load factor <= 0.70.
    const size_t minBuckets = (elementCount * 10) / 7 + 1;
    return NextPowerOfTwo(minBuckets);
}

} // namespace

void NamePool::Rehash(size_t newBucketCount) {
    if (newBucketCount == 0) {
        hashSlots_.clear();
        hashSlots_.shrink_to_fit();
        return;
    }
    const size_t bucketCount = NextPowerOfTwo(newBucketCount);
    std::vector<NameId> nextSlots(bucketCount, kEmptySlot);
    const size_t mask = bucketCount - 1;
    for (NameId id = 0; id < static_cast<NameId>(table_.size()); ++id) {
        const Slot& slot = table_[id];
        const std::u16string_view existing(arena_.data() + slot.offset, slot.length);
        size_t pos = static_cast<size_t>(HashName(existing)) & mask;
        while (nextSlots[pos] != kEmptySlot) {
            pos = (pos + 1) & mask;
        }
        nextSlots[pos] = id;
    }
    hashSlots_ = std::move(nextSlots);
}

void NamePool::Reserve(size_t expectedUniqueNames, size_t expectedTotalChars) {
    table_.reserve(expectedUniqueNames);
    arena_.reserve(expectedTotalChars);
    const size_t targetBuckets = RequiredBucketsFor(expectedUniqueNames);
    if (targetBuckets > hashSlots_.size()) {
        Rehash(targetBuckets);
    }
}

void NamePool::ShrinkToFit() {
    arena_.shrink_to_fit();
    table_.shrink_to_fit();
    const size_t minBuckets = RequiredBucketsFor(table_.size());
    if (minBuckets != hashSlots_.size()) {
        Rehash(minBuckets);
    } else {
        hashSlots_.shrink_to_fit();
    }
}

NameId NamePool::Intern(std::u16string_view name) {
    if (hashSlots_.empty() || (table_.size() + 1) * 10 >= hashSlots_.size() * 7) {
        const size_t nextSize = hashSlots_.empty() ? 16 : hashSlots_.size() * 2;
        Rehash(nextSize);
    }

    const size_t mask = hashSlots_.size() - 1;
    size_t pos = static_cast<size_t>(HashName(name)) & mask;
    while (true) {
        const NameId candidateId = hashSlots_[pos];
        if (candidateId == kEmptySlot) {
            break;
        }
        const Slot& slot = table_[candidateId];
        if (slot.length == name.size()
            && std::u16string_view(arena_.data() + slot.offset, slot.length) == name) {
            return candidateId;
        }
        pos = (pos + 1) & mask;
    }

    const auto newId = static_cast<NameId>(table_.size());
    Slot slot;
    slot.offset = static_cast<uint32_t>(arena_.size());
    slot.length = static_cast<uint32_t>(name.size());
    arena_.insert(arena_.end(), name.begin(), name.end());
    table_.push_back(slot);
    hashSlots_[pos] = newId;
    return newId;
}

std::u16string_view NamePool::Get(NameId id) const noexcept {
    if (id >= table_.size()) {
        return {};
    }
    const Slot& slot = table_[id];
    return std::u16string_view(arena_.data() + slot.offset, slot.length);
}

} // namespace ffindexstore
