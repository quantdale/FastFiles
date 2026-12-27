#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ffindexsvc {

// index-storage-and-scanning tasks.md 4.1/4.2: parses raw on-disk NTFS
// MFT record bytes, forwarding only allowlisted metadata from
// $STANDARD_INFORMATION, $FILE_NAME, and the fixed attribute header size
// fields of the unnamed $DATA (0x80) attribute on base file records
// (MFT extension records are rejected via BaseFileRecordSegment).
// SECURITY INVARIANT: $DATA file content bytes are NEVER read, copied,
// inspected, or forwarded -- ParseMftAttributes reads only the fixed
// attribute header size metadata, and ParseMftDataRuns decodes only the
// non-resident $DATA cluster extent mapping pairs of MFT record #0 ($MFT)
// so VolumeScanner can stream MFT records sequentially. This file is
// deliberately free of any Win32/DeviceIoControl dependency so the
// byte-parsing logic itself (fixup application, attribute-record walking,
// data-run decoding, bounds validation) is independently testable
// off-Windows; VolumeScanner.h/.cpp is the Windows-only layer that
// retrieves raw record bytes and calls into this parser.
//
// Every raw byte here is untrusted input (design.md D4: "a plugged-in
// USB/VHD reaches the parser with no admin action") -- every declared
// length is validated against the buffer's actual size before use, and a
// malformed record is reported to the caller for skip-and-continue
// handling (tasks.md 4.3 / "Malformed MFT ... Records Are Isolated, Not
// Fatal") rather than trusted or causing undefined behavior.

enum class FixupResult {
    Ok,
    NotAFileRecord,  // missing "FILE" signature
    NotInUse,        // record's FILE_RECORD_SEGMENT_IN_USE flag is clear (free/deleted record)
    Malformed,       // internally inconsistent lengths, or a fixup mismatch (torn/corrupt sector)
};

// Applies the NTFS Update Sequence Array fixup in place (restoring each
// 512-byte stride's true last two bytes, independent of bytesPerSector) and validates the record's signature and
// in-use flag. Must be called, and must return Ok, before
// ParseMftAttributes is called on the same buffer.
FixupResult ApplyFixupAndValidate(uint8_t* record, size_t recordSize, uint32_t bytesPerSector);

struct ParsedMftRecord {
    // Not filled in by ParseMftAttributes -- the caller (VolumeScanner)
    // already knows the FileReferenceNumber it requested this record for.
    uint64_t fileReferenceNumber = 0;

    uint64_t parentFileReferenceNumber = 0;
    uint64_t creationTime = 0;
    uint64_t lastModifiedTime = 0;
    uint64_t lastAccessTime = 0;
    // logical size -- for non-directory records, read from the unnamed $DATA
    // (0x80) fixed attribute header (ValueLength for resident, DataSize for
    // primary non-resident extent LowestVcn == 0) when present so sizes stay
    // exact even when $FILE_NAME's cached sizes are stale; falls back to
    // $FILE_NAME RealSize (byte offset 48) when no unnamed $DATA header is
    // present (and for directories).
    uint64_t sizeBytes = 0;
    // allocated/on-disk size -- for non-directory records, read from the
    // unnamed $DATA (0x80) fixed attribute header (8-byte rounded resident
    // allocation matching NTFS FileFullDirectoryInfo, or AllocatedLength /
    // compressed TotalAllocated for primary non-resident extent LowestVcn == 0)
    // when present; falls back to $FILE_NAME AllocatedSize (byte offset 40)
    // when no unnamed $DATA header is present (and for directories).
    uint64_t allocatedSizeBytes = 0;
    uint32_t fileAttributes = 0;
    std::u16string fileName;
};

// Parses $STANDARD_INFORMATION, $FILE_NAME, and the fixed attribute header
// size fields of the unnamed $DATA attribute (never $DATA content bytes)
// from an already fixed-up and validated base MFT record buffer (see
// ApplyFixupAndValidate). Returns std::nullopt for MFT extension records,
// if the record has no usable $FILE_NAME attribute, or if any attribute's
// declared length is internally inconsistent with the buffer -- the caller
// skips this one record and continues with the next (tasks.md 4.3), it
// never aborts the surrounding scan.
std::optional<ParsedMftRecord> ParseMftAttributes(const uint8_t* record, size_t recordSize);

struct MftExtent {
    uint64_t lcn = 0;          // starting Logical Cluster Number on volume
    uint64_t clusterCount = 0; // contiguous clusters in this run
};

// Decodes the unnamed non-resident $DATA (0x80) mapping pairs (data runs)
// of MFT record #0 ($MFT itself) so VolumeScanner can stream $MFT extents
// sequentially via ReadFile instead of issuing 1M per-record IOCTLs.
// Returns std::nullopt if the record is malformed, resident, sparse, has
// an $ATTRIBUTE_LIST (0x20, fragmented across extension records), or
// contains out-of-range run headers. NEVER reads file content bytes.
std::optional<std::vector<MftExtent>> ParseMftDataRuns(const uint8_t* record,
                                                       size_t recordSize,
                                                       uint64_t totalVolumeClusters,
                                                       uint64_t* outValidDataSize = nullptr);

} // namespace ffindexsvc
