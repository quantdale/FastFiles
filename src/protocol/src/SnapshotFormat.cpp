#include "ffprotocol/SnapshotFormat.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

namespace ffprotocol {

namespace {

#pragma pack(push, 1)
struct WireDirectoryHeader {
    uint32_t status;
    uint64_t volumeRowId;
    uint64_t directoryIdLow;
    uint64_t directoryIdHigh;
    uint64_t parentIdLow;
    uint64_t parentIdHigh;
    uint32_t entryCount;
};

// allocated-size-storage-accuracy D6: per-entry fixed wire layout:
// 1 (isDirectory) + 8 (sizeBytes) + 8 (allocatedSizeBytes) +
// 1 (allocatedSizeKnown) + 4 (attributes) + 8*7 (timestamps, ids) +
// 4 (nameLengthChars) -- followed immediately by nameLengthChars UTF-16LE
// wchar_t code units.
struct WireEntryHeader {
    uint8_t isDirectory;
    uint64_t sizeBytes;
    uint64_t allocatedSizeBytes;
    uint8_t allocatedSizeKnown;
    uint32_t attributes;
    uint64_t creationTime;
    uint64_t lastModifiedTime;
    uint64_t volumeRowId;
    uint64_t fileIdLow;
    uint64_t fileIdHigh;
    uint64_t parentIdLow;
    uint64_t parentIdHigh;
    uint32_t nameLengthChars;
};
#pragma pack(pop)

static_assert(sizeof(WireDirectoryHeader) == sizeof(uint32_t) + 5 * sizeof(uint64_t) + sizeof(uint32_t),
              "WireDirectoryHeader must stay packed to exact snapshot v3 layout");
static_assert(sizeof(WireEntryHeader) == 1 + 2 * sizeof(uint64_t) + 1 + sizeof(uint32_t) + 7 * sizeof(uint64_t) + sizeof(uint32_t),
              "WireEntryHeader must stay packed to exact snapshot v3 layout");

bool AddBytes(size_t current, size_t additional, size_t& result) noexcept {
    if (additional > std::numeric_limits<size_t>::max() - current) {
        return false;
    }
    result = current + additional;
    return true;
}

bool AddWideStringBytes(size_t current, std::wstring_view text, size_t& result) noexcept {
    if (text.size() > std::numeric_limits<uint32_t>::max()
        || text.size() > std::numeric_limits<size_t>::max() / sizeof(wchar_t)) {
        return false;
    }
    const size_t byteCount = text.size() * sizeof(wchar_t);
    if (!AddBytes(current, sizeof(uint32_t), result)) {
        return false;
    }
    return AddBytes(result, byteCount, result);
}

template <typename DirectoryMap>
size_t SerializedSnapshotSizeImpl(const DirectoryMap& directories) noexcept {
    if (directories.size() > std::numeric_limits<uint32_t>::max()) {
        return 0;
    }

    size_t total = sizeof(uint32_t);
    for (const auto& [path, directory] : directories) {
        if (directory.entries.size() > std::numeric_limits<uint32_t>::max()
            || !AddWideStringBytes(total, path, total)
            || !AddBytes(total, sizeof(WireDirectoryHeader), total)) {
            return 0;
        }
        for (const auto& entry : directory.entries) {
            if (entry.name.size() > std::numeric_limits<uint32_t>::max()
                || entry.name.size() > std::numeric_limits<size_t>::max() / sizeof(wchar_t)) {
                return 0;
            }
            const size_t nameBytes = entry.name.size() * sizeof(wchar_t);
            if (!AddBytes(total, sizeof(WireEntryHeader), total)
                || !AddBytes(total, nameBytes, total)) {
                return 0;
            }
        }
    }
    return total;
}

template <typename DirectoryMap>
bool SerializeSnapshotToImpl(const DirectoryMap& directories, uint8_t* destination,
                             size_t capacity) noexcept {
    if (destination == nullptr) {
        return false;
    }
    if (directories.size() > std::numeric_limits<uint32_t>::max()) {
        return false;
    }

    uint8_t* cursor = destination;
    size_t remaining = capacity;
    if (remaining < sizeof(uint32_t)) {
        return false;
    }
    const uint32_t dirCount = static_cast<uint32_t>(directories.size());
    std::memcpy(cursor, &dirCount, sizeof(dirCount));
    cursor += sizeof(dirCount);
    remaining -= sizeof(dirCount);

    for (const auto& [path, directory] : directories) {
        if (path.size() > std::numeric_limits<uint32_t>::max()
            || path.size() > std::numeric_limits<size_t>::max() / sizeof(wchar_t)
            || directory.entries.size() > std::numeric_limits<uint32_t>::max()) {
            return false;
        }
        const uint32_t pathChars = static_cast<uint32_t>(path.size());
        const size_t pathBytes = path.size() * sizeof(wchar_t);
        if (sizeof(uint32_t) + sizeof(WireDirectoryHeader) > remaining
            || pathBytes > remaining - (sizeof(uint32_t) + sizeof(WireDirectoryHeader))) {
            return false;
        }
        std::memcpy(cursor, &pathChars, sizeof(pathChars));
        cursor += sizeof(pathChars);
        if (pathBytes != 0) {
            std::memcpy(cursor, path.data(), pathBytes);
            cursor += pathBytes;
        }

        WireDirectoryHeader dirHeader{};
        dirHeader.status = static_cast<uint32_t>(directory.status);
        dirHeader.volumeRowId = static_cast<uint64_t>(directory.volumeRowId);
        dirHeader.directoryIdLow = directory.directoryIdLow;
        dirHeader.directoryIdHigh = directory.directoryIdHigh;
        dirHeader.parentIdLow = directory.parentIdLow;
        dirHeader.parentIdHigh = directory.parentIdHigh;
        dirHeader.entryCount = static_cast<uint32_t>(directory.entries.size());
        std::memcpy(cursor, &dirHeader, sizeof(dirHeader));
        cursor += sizeof(dirHeader);
        remaining -= sizeof(pathChars) + pathBytes + sizeof(dirHeader);

        for (const auto& entry : directory.entries) {
            if (entry.name.size() > std::numeric_limits<uint32_t>::max()
                || entry.name.size() > std::numeric_limits<size_t>::max() / sizeof(wchar_t)) {
                return false;
            }
            const size_t nameBytes = entry.name.size() * sizeof(wchar_t);
            if (sizeof(WireEntryHeader) > remaining || nameBytes > remaining - sizeof(WireEntryHeader)) {
                return false;
            }
            WireEntryHeader wire{};
            wire.isDirectory = entry.isDirectory ? 1 : 0;
            wire.sizeBytes = entry.sizeBytes;
            wire.allocatedSizeBytes = entry.allocatedSizeBytes;
            wire.allocatedSizeKnown = entry.allocatedSizeKnown ? 1 : 0;
            wire.attributes = entry.attributes;
            wire.creationTime = entry.creationTime;
            wire.lastModifiedTime = entry.lastModifiedTime;
            wire.volumeRowId = static_cast<uint64_t>(entry.volumeRowId);
            wire.fileIdLow = entry.fileIdLow;
            wire.fileIdHigh = entry.fileIdHigh;
            wire.parentIdLow = entry.parentIdLow;
            wire.parentIdHigh = entry.parentIdHigh;
            wire.nameLengthChars = static_cast<uint32_t>(entry.name.size());
            std::memcpy(cursor, &wire, sizeof(wire));
            cursor += sizeof(wire);
            if (nameBytes != 0) {
                std::memcpy(cursor, entry.name.data(), nameBytes);
                cursor += nameBytes;
            }
            remaining -= sizeof(wire) + nameBytes;
        }
    }
    return true;
}

void AssignWideStringFromBytes(std::wstring& out, const uint8_t* ptr, size_t lengthChars) {
    if (lengthChars == 0) {
        out.clear();
        return;
    }
    if ((reinterpret_cast<uintptr_t>(ptr) % alignof(wchar_t)) == 0) {
        out.assign(reinterpret_cast<const wchar_t*>(ptr), lengthChars);
    } else {
        out.resize(lengthChars);
        std::memcpy(out.data(), ptr, lengthChars * sizeof(wchar_t));
    }
}

} // namespace

template <typename DirectoryMap>
std::vector<uint8_t> SerializeSnapshotImpl(const DirectoryMap& directories) {
    const size_t size = SerializedSnapshotSizeImpl(directories);
    if (size == 0) {
        return {};
    }
    std::vector<uint8_t> buffer(size);
    if (!SerializeSnapshotToImpl(directories, buffer.data(), buffer.size())) {
        return {};
    }
    return buffer;
}

std::vector<uint8_t> SerializeSnapshot(const std::map<std::wstring, SnapshotDirectory>& directories) {
    return SerializeSnapshotImpl(directories);
}

std::vector<uint8_t> SerializeSnapshot(const CaseInsensitiveSnapshotMap& directories) {
    return SerializeSnapshotImpl(directories);
}

size_t SerializedSnapshotSize(const std::map<std::wstring, SnapshotDirectory>& directories) noexcept {
    return SerializedSnapshotSizeImpl(directories);
}

size_t SerializedSnapshotSize(const CaseInsensitiveSnapshotMap& directories) noexcept {
    return SerializedSnapshotSizeImpl(directories);
}

bool SerializeSnapshotTo(const std::map<std::wstring, SnapshotDirectory>& directories,
                         uint8_t* destination, size_t capacity) noexcept {
    return SerializeSnapshotToImpl(directories, destination, capacity);
}

bool SerializeSnapshotTo(const CaseInsensitiveSnapshotMap& directories,
                         uint8_t* destination, size_t capacity) noexcept {
    return SerializeSnapshotToImpl(directories, destination, capacity);
}

std::optional<std::map<std::wstring, SnapshotDirectory>> ParseSnapshot(const uint8_t* data, size_t size) {
    if (data == nullptr && size != 0) {
        return std::nullopt;
    }
    const uint8_t* cursor = data;
    size_t remaining = size;

    if (remaining < sizeof(uint32_t)) {
        return std::nullopt;
    }
    uint32_t directoryCount = 0;
    std::memcpy(&directoryCount, cursor, sizeof(directoryCount));
    cursor += sizeof(directoryCount);
    remaining -= sizeof(directoryCount);

    constexpr size_t kMinBytesPerDirectory = sizeof(uint32_t) + sizeof(WireDirectoryHeader);
    if (static_cast<uint64_t>(directoryCount) * kMinBytesPerDirectory > remaining) {
        return std::nullopt;
    }

    std::map<std::wstring, SnapshotDirectory> result;
    for (uint32_t i = 0; i < directoryCount; ++i) {
        if (remaining < sizeof(uint32_t)) {
            return std::nullopt;
        }
        uint32_t pathLengthChars = 0;
        std::memcpy(&pathLengthChars, cursor, sizeof(pathLengthChars));
        cursor += sizeof(pathLengthChars);
        remaining -= sizeof(pathLengthChars);

        if (static_cast<size_t>(pathLengthChars) > remaining / sizeof(wchar_t)) {
            return std::nullopt;
        }
        const size_t pathBytes = static_cast<size_t>(pathLengthChars) * sizeof(wchar_t);
        std::wstring path;
        AssignWideStringFromBytes(path, cursor, pathLengthChars);
        cursor += pathBytes;
        remaining -= pathBytes;

        if (remaining < sizeof(WireDirectoryHeader)) {
            return std::nullopt;
        }
        WireDirectoryHeader dirHeader{};
        std::memcpy(&dirHeader, cursor, sizeof(dirHeader));
        cursor += sizeof(dirHeader);
        remaining -= sizeof(dirHeader);

        if (dirHeader.status > static_cast<uint32_t>(DirectoryEnumerationStatus::IoError)) {
            return std::nullopt;
        }

        // Every entry contributes at least sizeof(WireEntryHeader) bytes
        // (fixed fields + 4-byte name length prefix) -- reject an implausible
        // declared count before reserve() ever sees an attacker-controlled
        // value up to UINT32_MAX (same discipline as Records.h).
        if (static_cast<uint64_t>(dirHeader.entryCount) * sizeof(WireEntryHeader) > remaining) {
            return std::nullopt;
        }

        SnapshotDirectory directory;
        directory.status = static_cast<DirectoryEnumerationStatus>(dirHeader.status);
        directory.volumeRowId = static_cast<int64_t>(dirHeader.volumeRowId);
        directory.directoryIdLow = dirHeader.directoryIdLow;
        directory.directoryIdHigh = dirHeader.directoryIdHigh;
        directory.parentIdLow = dirHeader.parentIdLow;
        directory.parentIdHigh = dirHeader.parentIdHigh;
        try {
            directory.entries.reserve(dirHeader.entryCount);
        } catch (...) {
            return std::nullopt;
        }

        for (uint32_t e = 0; e < dirHeader.entryCount; ++e) {
            if (remaining < sizeof(WireEntryHeader)) {
                return std::nullopt;
            }
            WireEntryHeader wire{};
            std::memcpy(&wire, cursor, sizeof(wire));
            cursor += sizeof(wire);
            remaining -= sizeof(wire);

            if (wire.isDirectory > 1 || wire.allocatedSizeKnown > 1) {
                return std::nullopt;
            }
            if (wire.allocatedSizeKnown == 0 && wire.allocatedSizeBytes != 0) {
                return std::nullopt;
            }
            if (static_cast<size_t>(wire.nameLengthChars) > remaining / sizeof(wchar_t)) {
                return std::nullopt;
            }
            const size_t nameBytes = static_cast<size_t>(wire.nameLengthChars) * sizeof(wchar_t);

            SnapshotDirectoryEntry& entry = directory.entries.emplace_back();
            entry.isDirectory = wire.isDirectory != 0;
            entry.sizeBytes = wire.sizeBytes;
            entry.allocatedSizeBytes = wire.allocatedSizeBytes;
            entry.allocatedSizeKnown = wire.allocatedSizeKnown != 0;
            entry.attributes = wire.attributes;
            entry.creationTime = wire.creationTime;
            entry.lastModifiedTime = wire.lastModifiedTime;
            entry.volumeRowId = static_cast<int64_t>(wire.volumeRowId);
            entry.fileIdLow = wire.fileIdLow;
            entry.fileIdHigh = wire.fileIdHigh;
            entry.parentIdLow = wire.parentIdLow;
            entry.parentIdHigh = wire.parentIdHigh;
            AssignWideStringFromBytes(entry.name, cursor, wire.nameLengthChars);
            cursor += nameBytes;
            remaining -= nameBytes;
        }

        // Serialized snapshots come from sorted maps, so emplace_hint(end())
        // inserts in O(1) amortized while still strictly rejecting duplicate
        // directory keys in any order via the size check.
        const size_t sizeBefore = result.size();
        result.emplace_hint(result.end(), std::move(path), std::move(directory));
        if (result.size() == sizeBefore) {
            return std::nullopt; // reject duplicate directory keys
        }
    }

    if (remaining != 0) {
        return std::nullopt; // trailing garbage after the declared content
    }
    return result;
}

// ---------------------------------------------------------------------------
// performance-closure-and-multisurface-acceleration 6.1: pooled-name model.
// The pooled overloads delegate to the SAME layout implementation as the
// owning overloads (entry.name is a std::wstring_view into the owning
// directory pool), so byte-identity is structural, not replicated.
// ---------------------------------------------------------------------------
void PooledSnapshotDirectory::RemapEntryNames(const PooledSnapshotDirectory& other) {
    // review-B finding F3: never read past the source's entry count.
    if (other.entries.size() < entries.size()) return;
    for (size_t index = 0; index < entries.size(); ++index) {
        const std::wstring_view oldName = other.entries[index].name;
        const size_t offsetChars = (other.nameChars.empty() || oldName.data() == nullptr)
            ? 0
            : static_cast<size_t>(oldName.data() - other.nameChars.data());
        entries[index].name = nameChars.empty()
            ? std::wstring_view{}
            : std::wstring_view(nameChars.data() + offsetChars, oldName.size());
    }
}

PooledSnapshotDirectory::PooledSnapshotDirectory(const PooledSnapshotDirectory& other)
    : status(other.status),
      nameChars(other.nameChars),
      entries(other.entries),
      volumeRowId(other.volumeRowId),
      directoryIdLow(other.directoryIdLow),
      directoryIdHigh(other.directoryIdHigh),
      parentIdLow(other.parentIdLow),
      parentIdHigh(other.parentIdHigh) {
    // The copied views still point into other.nameChars; rebuild them
    // against this copy's own buffer using the source offsets.
    RemapEntryNames(other);
}

PooledSnapshotDirectory& PooledSnapshotDirectory::operator=(const PooledSnapshotDirectory& other) {
    if (this == &other) return *this;
    // review-B finding F4: copy-and-swap. A direct member-wise copy can free
    // this object's nameChars while entries still hold views into it, and a
    // later allocation failure would leave those views dangling. The local
    // copy is fully constructed (or throws) before *this is touched.
    PooledSnapshotDirectory copy(other);
    *this = std::move(copy);
    return *this;
}

PooledSnapshotDirectory PooledSnapshotDirectoryBuilder::Build() && {
    PooledSnapshotDirectory directory;
    directory.status = status_;
    directory.volumeRowId = volumeRowId_;
    directory.directoryIdLow = directoryIdLow_;
    directory.directoryIdHigh = directoryIdHigh_;
    directory.parentIdLow = parentIdLow_;
    directory.parentIdHigh = parentIdHigh_;
    directory.nameChars = std::move(nameChars_);
    directory.entries.reserve(pending_.size());
    for (const PendingEntry& pending : pending_) {
        PooledSnapshotEntry entry;
        // Views are created only here, after all name text is final, so
        // buffer growth during construction can never dangle a view.
        entry.name = std::wstring_view(
            directory.nameChars.data() + pending.nameOffsetChars, pending.nameLengthChars);
        entry.isDirectory = pending.isDirectory;
        entry.sizeBytes = pending.sizeBytes;
        entry.allocatedSizeBytes = pending.allocatedSizeBytes;
        entry.allocatedSizeKnown = pending.allocatedSizeKnown;
        entry.attributes = pending.attributes;
        entry.creationTime = pending.creationTime;
        entry.lastModifiedTime = pending.lastModifiedTime;
        entry.volumeRowId = pending.volumeRowId;
        entry.fileIdLow = pending.fileIdLow;
        entry.fileIdHigh = pending.fileIdHigh;
        entry.parentIdLow = pending.parentIdLow;
        entry.parentIdHigh = pending.parentIdHigh;
        directory.entries.push_back(entry);
    }
    return directory;
}

std::vector<uint8_t> SerializeSnapshot(const PooledSnapshotMap& directories) {
    return SerializeSnapshotImpl(directories);
}

std::vector<uint8_t> SerializeSnapshot(const PooledCaseInsensitiveSnapshotMap& directories) {
    return SerializeSnapshotImpl(directories);
}

size_t SerializedSnapshotSize(const PooledSnapshotMap& directories) noexcept {
    return SerializedSnapshotSizeImpl(directories);
}

size_t SerializedSnapshotSize(const PooledCaseInsensitiveSnapshotMap& directories) noexcept {
    return SerializedSnapshotSizeImpl(directories);
}

bool SerializeSnapshotTo(const PooledSnapshotMap& directories,
                         uint8_t* destination, size_t capacity) noexcept {
    return SerializeSnapshotToImpl(directories, destination, capacity);
}

bool SerializeSnapshotTo(const PooledCaseInsensitiveSnapshotMap& directories,
                         uint8_t* destination, size_t capacity) noexcept {
    return SerializeSnapshotToImpl(directories, destination, capacity);
}

} // namespace ffprotocol
