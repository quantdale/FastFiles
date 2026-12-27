#include "TestHarness.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "ffindexstore/EntryRecord.h"
#include "ffindexstore/FlatHashMap.h"
#include "ffindexstore/Identity.h"
#include "ffindexstore/NamePool.h"
#include "ffindexstore/Projection.h"
#include "ffindexstore/Store.h"

namespace {

using namespace ffindexstore;

EntryRecord MakeEntry(uint64_t frn, uint64_t parentFrn, const std::u16string& name,
                      uint64_t sizeBytes, uint64_t allocBytes, bool allocKnown,
                      uint32_t attrs = 0x20) {
    EntryRecord r{};
    r.id = {frn, 0};
    r.parentId = {parentFrn, 0};
    r.name = name;
    r.sizeBytes = sizeBytes;
    r.allocatedSizeBytes = allocBytes;
    r.allocatedSizeKnown = allocKnown;
    r.creationTime = 100;
    r.lastModifiedTime = 200;
    r.lastAccessTime = 300;
    r.attributes = attrs;
    return r;
}

// ---------------------------------------------------------------------------
// FlatHashMap & FlatChildrenMap invariants
// ---------------------------------------------------------------------------

FF_TEST(IndexStoreContainers, FlatHashMapTombstonesRehashAndIteration) {
    FlatHashMap<uint64_t, uint32_t> map;
    for (uint64_t i = 1; i <= 200; ++i) {
        map.insert(i, static_cast<uint32_t>(i * 10));
    }
    FF_EXPECT_EQ(map.size(), size_t{200});

    // Erase half, verify tombstones don't break lookup for remaining keys.
    for (uint64_t i = 1; i <= 200; i += 2) {
        map.erase(i);
    }
    FF_EXPECT_EQ(map.size(), size_t{100});
    for (uint64_t i = 1; i <= 200; ++i) {
        const auto* val = map.find(i);
        if (i % 2 == 1) {
            FF_EXPECT_EQ(val, nullptr);
        } else {
            FF_REQUIRE_NE(val, nullptr);
            FF_EXPECT_EQ(*val, static_cast<uint32_t>(i * 10));
        }
    }

    // Re-insert into tombstones and churn heavily to trigger compaction rehash.
    for (uint64_t round = 0; round < 5; ++round) {
        for (uint64_t i = 1000 + round * 100; i < 1000 + (round + 1) * 100; ++i) {
            map.insert(i, static_cast<uint32_t>(i));
        }
        for (uint64_t i = 1000 + round * 100; i < 1000 + (round + 1) * 100; ++i) {
            map.erase(i);
        }
    }
    FF_EXPECT_EQ(map.size(), size_t{100});

    size_t iterated = 0;
    for (auto [k, v] : map) {
        FF_EXPECT_EQ(v, static_cast<uint32_t>(k * 10));
        ++iterated;
    }
    FF_EXPECT_EQ(iterated, size_t{100});
}

FF_TEST(IndexStoreContainers, FlatChildrenMapRelocationCompactionAndRemoval) {
    FlatChildrenMap children;
    const EntryKey parentA{1, {10, 0}};
    const EntryKey parentB{1, {20, 0}};

    // Interleaved appends force slice relocations and eventually CompactValues().
    for (uint32_t i = 0; i < 64; ++i) {
        children.insert(parentA, i * 2);
        children.insert(parentB, i * 2 + 1);
    }
    FF_EXPECT_EQ(children.find(parentA).size(), size_t{64});
    FF_EXPECT_EQ(children.find(parentB).size(), size_t{64});
    FF_EXPECT_EQ(children.LiveChildLinkCount(), size_t{128});

    // Remove every child from parentA; parentA should become empty/tombstoned.
    for (uint32_t i = 0; i < 64; ++i) {
        children.remove(parentA, i * 2);
    }
    FF_EXPECT_TRUE(children.find(parentA).empty());
    FF_EXPECT_EQ(children.LiveChildLinkCount(), size_t{64});

    // ShrinkToFit must preserve parentB's slice intact.
    children.ShrinkToFit();
    const auto spanB = children.find(parentB);
    FF_REQUIRE_EQ(spanB.size(), size_t{64});
    std::set<uint32_t> seen(spanB.begin(), spanB.end());
    FF_EXPECT_EQ(seen.size(), size_t{64});
}

// ---------------------------------------------------------------------------
// NamePool deduplication & stability
// ---------------------------------------------------------------------------

FF_TEST(IndexStoreNamePool, DeduplicationCaseSensitivityAndShrinkToFit) {
    NamePool pool;
    const NameId a = pool.Intern(u"README.md");
    const NameId b = pool.Intern(u"README.md");
    const NameId c = pool.Intern(u"readme.md");
    const NameId empty = pool.Intern(u"");
    const NameId unicode = pool.Intern(u"caf\u00E9-\U0001F4C4.txt");

    FF_EXPECT_EQ(a, b);
    FF_EXPECT_NE(a, c);
    FF_EXPECT_EQ(pool.UniqueNameCount(), size_t{4});
    FF_EXPECT_EQ(pool.Get(a), std::u16string_view(u"README.md"));
    FF_EXPECT_EQ(pool.Get(c), std::u16string_view(u"readme.md"));
    FF_EXPECT_EQ(pool.Get(empty), std::u16string_view(u""));
    FF_EXPECT_EQ(pool.Get(unicode), std::u16string_view(u"caf\u00E9-\U0001F4C4.txt"));

    // Force multiple rehashes then ShrinkToFit.
    std::vector<NameId> ids;
    for (int i = 0; i < 300; ++i) {
        std::u16string s = u"file_" + std::u16string(1, static_cast<char16_t>(u'a' + (i % 26))) +
                           std::u16string(1, static_cast<char16_t>(u'0' + (i / 26)));
        ids.push_back(pool.Intern(s));
    }
    pool.ShrinkToFit();
    FF_EXPECT_EQ(pool.Get(a), std::u16string_view(u"README.md"));
    FF_EXPECT_EQ(pool.Get(unicode), std::u16string_view(u"caf\u00E9-\U0001F4C4.txt"));
    FF_EXPECT_EQ(pool.Intern(u"README.md"), a);
}

// ---------------------------------------------------------------------------
// Projection: reparenting, cycle detection, aggregates, trigrams, memory budget
// ---------------------------------------------------------------------------

FF_TEST(IndexStoreProjection, PartialUpsertPreservesAllocatedStateAndReparents) {
    Projection proj;
    constexpr VolumeRowId kVol = 1;
    proj.Upsert(kVol, MakeEntry(5, 5, u"C:", 0, 0, true, 0x10));
    proj.Upsert(kVol, MakeEntry(10, 5, u"DirA", 0, 0, true, 0x10));
    proj.Upsert(kVol, MakeEntry(11, 5, u"DirB", 0, 0, true, 0x10));
    proj.Upsert(kVol, MakeEntry(100, 10, u"data.bin", 500, 4096, true));

    // Partial update without allocatedSize bit must preserve allocatedSizeBytes=4096 & known=true.
    EntryRecord partial = MakeEntry(100, 11, u"moved.bin", 600, 0, false);
    proj.UpsertPartial(kVol, partial, kEntryFieldParentId | kEntryFieldName | kEntryFieldSizeBytes);

    const auto* entry = proj.Find(kVol, {100, 0});
    FF_REQUIRE_NE(entry, nullptr);
    FF_EXPECT_EQ(entry->parentFrn, (FileId{11, 0}));
    FF_EXPECT_EQ(entry->sizeBytes, 600u);
    FF_EXPECT_TRUE(entry->allocatedSizeKnown);
    FF_EXPECT_EQ(entry->allocatedSizeBytes, 4096u);
    FF_EXPECT_EQ(proj.Names().Get(entry->nameId), std::u16string_view(u"moved.bin"));
    FF_EXPECT_TRUE(proj.ChildIndices(kVol, {10, 0}).empty());
    FF_EXPECT_EQ(proj.ChildIndices(kVol, {11, 0}).size(), size_t{1});

    const auto path = proj.ReconstructPath(kVol, {100, 0});
    FF_EXPECT_TRUE(path.reachedRoot);
    FF_EXPECT_EQ(path.path, u"C:\\DirB\\moved.bin");
}

FF_TEST(IndexStoreProjection, CycleDetectionAndOverflowSafeFolderAggregate) {
    Projection proj;
    constexpr VolumeRowId kVol = 1;

    // Cycle: 20 -> 21 -> 20 must terminate safely with reachedRoot == false.
    proj.Upsert(kVol, MakeEntry(20, 21, u"LoopA", 0, 0, true, 0x10));
    proj.Upsert(kVol, MakeEntry(21, 20, u"LoopB", 0, 0, true, 0x10));
    const auto cyclePath = proj.ReconstructPath(kVol, {20, 0});
    FF_EXPECT_FALSE(cyclePath.reachedRoot);

    // Aggregate completeness & UINT64_MAX saturation.
    proj.Upsert(kVol, MakeEntry(1, 1, u"Root", 0, 0, true, 0x10));
    proj.Upsert(kVol, MakeEntry(2, 1, u"Sub", 0, 0, true, 0x10));
    proj.Upsert(kVol, MakeEntry(3, 2, u"known.bin", 100, 4096, true));
    proj.Upsert(kVol, MakeEntry(4, 2, u"unknown.bin", 200, 0, false));

    const auto agg = proj.GetFolderAggregate(kVol, {1, 0});
    FF_REQUIRE_TRUE(agg.has_value());
    FF_EXPECT_EQ(agg->itemCount, 3u); // Sub + known.bin + unknown.bin
    FF_EXPECT_EQ(agg->totalSizeBytes, 300u);
    FF_EXPECT_EQ(agg->totalAllocatedSizeBytes, 4096u);
    FF_EXPECT_EQ(agg->allocatedBytesKnownCount, 2u); // Sub + known.bin
    FF_EXPECT_EQ(agg->allocatedBytesTotalCount, 3u);
    FF_EXPECT_FALSE(agg->complete);

    // Overflowing sizeBytes saturates at UINT64_MAX and flags truncatedOrOverflowed.
    const uint64_t nearMax = (std::numeric_limits<uint64_t>::max)() - 10;
    proj.Upsert(kVol, MakeEntry(50, 1, u"huge1.bin", nearMax, 4096, true));
    proj.Upsert(kVol, MakeEntry(51, 1, u"huge2.bin", 100, 4096, true));
    const auto overflowAgg = proj.GetFolderAggregate(kVol, {1, 0});
    FF_REQUIRE_TRUE(overflowAgg.has_value());
    FF_EXPECT_EQ(overflowAgg->totalSizeBytes, (std::numeric_limits<uint64_t>::max)());
    FF_EXPECT_TRUE(overflowAgg->truncatedOrOverflowed);
    FF_EXPECT_FALSE(overflowAgg->complete);

    // Unknown root returns nullopt.
    FF_EXPECT_FALSE(proj.GetFolderAggregate(kVol, {9999, 0}).has_value());
}

FF_TEST(IndexStoreProjection, TrigramAcceleratorSupersetAndMemoryBreakdownParity) {
    Projection proj;
    constexpr VolumeRowId kVol = 1;
    proj.SetBulkScanActive(true);
    proj.Upsert(kVol, MakeEntry(1, 1, u"C:", 0, 0, true, 0x10));
    proj.Upsert(kVol, MakeEntry(2, 1, u"QuarterlyReport2026.pdf", 1024, 4096, true));
    proj.Upsert(kVol, MakeEntry(3, 1, u"notes.txt", 128, 4096, true));
    proj.SetBulkScanActive(false); // revives accelerator

    const auto candidates = proj.FilenameCandidateIndices(u"report");
    FF_REQUIRE_TRUE(candidates.has_value());
    bool foundReport = false;
    for (uint32_t slot : *candidates) {
        if (proj.EntryAt(slot).frn == FileId{2, 0}) {
            foundReport = true;
        }
    }
    FF_EXPECT_TRUE(foundReport);

    // Modeled category sum must exactly match EstimatedMemoryBytes().
    const auto breakdown = proj.GetMemoryBreakdown();
    FF_EXPECT_EQ(breakdown.modeledCategoryBytes, proj.EstimatedMemoryBytes());
    FF_EXPECT_EQ(breakdown.entryCount, proj.EntryCount());

    // Explicit volume eviction marks volume cold and removes resident rows.
    proj.EvictVolume(kVol);
    FF_EXPECT_TRUE(proj.NeedsReload(kVol));
    FF_EXPECT_EQ(proj.EntryCount(), size_t{0});
}

FF_TEST(IndexStoreProjection, CharMaskAndShortQueryAccelerationSuperset) {
    // Verify ComputeAsciiFoldCharMask properties: case folding, distinct bits, non-ASCII bit 63.
    FF_EXPECT_EQ(Projection::ComputeAsciiFoldCharMask(u""), 0u);
    FF_EXPECT_EQ(Projection::ComputeAsciiFoldCharMask(u"AbC09._- "),
                 Projection::ComputeAsciiFoldCharMask(u"abc09._- "));
    FF_EXPECT_NE(Projection::ComputeAsciiFoldCharMask(u"a"),
                 Projection::ComputeAsciiFoldCharMask(u"z"));
    FF_EXPECT_NE(Projection::ComputeAsciiFoldCharMask(u"."),
                 Projection::ComputeAsciiFoldCharMask(u"_"));
    FF_EXPECT_NE((Projection::ComputeAsciiFoldCharMask(u"caf\u00E9") & (uint64_t{1} << 63)), 0u);

    Projection proj;
    constexpr VolumeRowId kVol = 1;
    proj.Upsert(kVol, MakeEntry(1, 1, u"C:", 0, 0, true, 0x10));

    // Populate diverse filenames (mixed case, digits, symbols, non-ASCII).
    const std::vector<std::u16string> names = {
        u"alpha_01.txt", u"beta_02.log", u"gamma_03.cpp", u"delta_04.h",
        u"QuickZip_9.zip", u"report_Z.pdf", u"Report_A.pdf", u"Quartz_99.bin",
        u"notes-2026.md", u"my file.doc", u"caf\u00E9_z.txt", u"plain.dat",
        u"item_10.bin", u"item_11.bin", u"item_12.bin", u"item_13.bin",
        u"item_14.bin", u"item_15.bin", u"item_16.bin", u"item_17.bin",
    };
    uint64_t nextFrn = 10;
    for (const auto& name : names) {
        proj.Upsert(kVol, MakeEntry(nextFrn++, 1, name, 100, 4096, true));
    }
    // Insert then remove an entry to verify tombstoned slots have zeroed charMask64.
    const uint64_t removedFrn = 500;
    proj.Upsert(kVol, MakeEntry(removedFrn, 1, u"removed_qz_9.txt", 100, 4096, true));
    proj.Remove(kVol, {removedFrn, 0});

    const auto foldAscii = [](std::u16string_view s) {
        std::u16string out;
        out.reserve(s.size());
        for (char16_t ch : s) {
            if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + (u'a' - u'A'));
            out.push_back(ch);
        }
        return out;
    };

    const auto verifyShortQuery = [&](std::u16string_view needle) {
        const auto candidates = proj.FilenameCandidateIndices(needle);
        FF_REQUIRE_TRUE(candidates.has_value());
        FF_EXPECT_TRUE(candidates->size() < proj.EntryCount());

        std::set<uint64_t> returnedFrns;
        for (uint32_t slot : *candidates) {
            const auto& entry = proj.EntryAt(slot);
            // Must never emit tombstoned slots.
            FF_EXPECT_NE(proj.Find(entry.volumeRowId, entry.frn), nullptr);
            FF_EXPECT_NE(entry.frn, (FileId{removedFrn, 0}));
            returnedFrns.insert(entry.frn.low);
        }

        // Zero false negatives: every live entry containing needle must be present.
        const std::u16string foldedNeedle = foldAscii(needle);
        proj.ForEachEntry([&](const EntryKey&, const ProjectionEntry& entry) {
            const std::u16string foldedName = foldAscii(proj.Names().Get(entry.nameId));
            if (foldedName.find(foldedNeedle) != std::u16string::npos) {
                FF_EXPECT_TRUE(returnedFrns.contains(entry.frn.low));
            }
        });
    };

    // 1-char and 2-char accelerated queries.
    verifyShortQuery(u"z");
    verifyShortQuery(u"q");
    verifyShortQuery(u"9");
    verifyShortQuery(u"qz");
    verifyShortQuery(u"z9");
    verifyShortQuery(u"ab");

    // Cap enforcement on 1-char query: many entries contain 'i', so cap=1 returns nullopt.
    FF_EXPECT_FALSE(proj.FilenameCandidateIndices(u"i", /*maximumCandidates=*/1).has_value());

    // Combined trigram + 1-char mask query: {u"report", u"z"} must contain "report_Z.pdf"
    // and exclude "Report_A.pdf".
    const std::vector<std::u16string> combo = {u"report", u"z"};
    const auto comboCandidates = proj.FilenameCandidateIndices(std::span<const std::u16string>(combo));
    FF_REQUIRE_TRUE(comboCandidates.has_value());
    bool foundReportZ = false;
    bool foundReportA = false;
    for (uint32_t slot : *comboCandidates) {
        const auto name = proj.Names().Get(proj.EntryAt(slot).nameId);
        if (name == u"report_Z.pdf") foundReportZ = true;
        if (name == u"Report_A.pdf") foundReportA = true;
    }
    FF_EXPECT_TRUE(foundReportZ);
    FF_EXPECT_FALSE(foundReportA);
}

FF_TEST(IndexStoreProjection, MultiTrigramIntersectionAvoidsPrematureBailout) {
    Projection proj;
    constexpr VolumeRowId kVol = 1;
    proj.Upsert(kVol, MakeEntry(1, 1, u"C:", 0, 0, true, 0x10));

    uint64_t frn = 10;
    // 20 entries with "abc" only, 20 with "bcd" only, 20 with "xyz" only.
    for (int i = 0; i < 20; ++i) {
        const std::u16string suffix = std::u16string(1, static_cast<char16_t>(u'0' + (i / 10))) +
                                      std::u16string(1, static_cast<char16_t>(u'0' + (i % 10))) + u".dat";
        proj.Upsert(kVol, MakeEntry(frn++, 1, u"abc_only_" + suffix, 10, 4096, true));
        proj.Upsert(kVol, MakeEntry(frn++, 1, u"bcd_only_" + suffix, 10, 4096, true));
        proj.Upsert(kVol, MakeEntry(frn++, 1, u"xyz_only_" + suffix, 10, 4096, true));
    }
    // Only 2 entries contain "abcd" and only 2 contain both "abc" and "xyz".
    const uint64_t abcd1 = frn++;
    const uint64_t abcd2 = frn++;
    proj.Upsert(kVol, MakeEntry(abcd1, 1, u"abcd_hit_1.dat", 10, 4096, true));
    proj.Upsert(kVol, MakeEntry(abcd2, 1, u"abcd_hit_2.dat", 10, 4096, true));

    const uint64_t both1 = frn++;
    const uint64_t both2 = frn++;
    proj.Upsert(kVol, MakeEntry(both1, 1, u"abc_and_xyz_1.dat", 10, 4096, true));
    proj.Upsert(kVol, MakeEntry(both2, 1, u"abc_and_xyz_2.dat", 10, 4096, true));

    // Every individual posting ("abc"=24, "bcd"=22, "xyz"=22) exceeds cap=5,
    // yet each multi-trigram intersection has size 2 <= 5 and MUST NOT bail out!
    constexpr size_t kCap = 5;
    const auto abcdHits = proj.FilenameCandidateIndices(u"abcd", kCap);
    FF_REQUIRE_TRUE(abcdHits.has_value());
    FF_REQUIRE_EQ(abcdHits->size(), size_t{2});
    std::set<uint64_t> abcdFrns;
    for (uint32_t slot : *abcdHits) abcdFrns.insert(proj.EntryAt(slot).frn.low);
    FF_EXPECT_TRUE(abcdFrns.contains(abcd1));
    FF_EXPECT_TRUE(abcdFrns.contains(abcd2));

    const std::vector<std::u16string> multiNeedles = {u"abc", u"xyz"};
    const auto multiHits = proj.FilenameCandidateIndices(
        std::span<const std::u16string>(multiNeedles), kCap);
    FF_REQUIRE_TRUE(multiHits.has_value());
    FF_REQUIRE_EQ(multiHits->size(), size_t{2});
    std::set<uint64_t> multiFrns;
    for (uint32_t slot : *multiHits) multiFrns.insert(proj.EntryAt(slot).frn.low);
    FF_EXPECT_TRUE(multiFrns.contains(both1));
    FF_EXPECT_TRUE(multiFrns.contains(both2));

    // By contrast, a single trigram whose posting (24) exceeds cap (5) still returns nullopt.
    FF_EXPECT_FALSE(proj.FilenameCandidateIndices(u"abc", kCap).has_value());
}

FF_TEST(IndexStoreProjection, MemoryBreakdownMatchesEstimatedBytesWithCharMasks) {
    Projection proj;
    constexpr VolumeRowId kVol = 1;
    proj.Upsert(kVol, MakeEntry(1, 1, u"C:", 0, 0, true, 0x10));
    for (uint64_t i = 2; i <= 40; ++i) {
        const std::u16string name = u"file_" + std::u16string(1, static_cast<char16_t>(u'a' + (i % 26))) + u".txt";
        proj.Upsert(kVol, MakeEntry(i, 1, name, i * 10, 4096, true));
    }

    const auto checkInvariant = [](const Projection& p) {
        const auto b = p.GetMemoryBreakdown();
        FF_EXPECT_EQ(b.modeledCategoryBytes, p.EstimatedMemoryBytes());
        FF_EXPECT_EQ(b.filenameIndexCharMaskBytes, b.filenameIndexCharMaskSlots * sizeof(uint64_t));
        FF_EXPECT_TRUE(b.filenameIndexCharMaskSlots >= p.EntryCount());
    };

    checkInvariant(proj);
    FF_EXPECT_TRUE(proj.GetMemoryBreakdown().filenameIndexCharMaskBytes > 0u);

    // Mutate with removals and slot reuse; invariant must stay exact.
    for (uint64_t i = 10; i < 25; ++i) {
        proj.Remove(kVol, {i, 0});
    }
    checkInvariant(proj);
    for (uint64_t i = 100; i < 110; ++i) {
        proj.Upsert(kVol, MakeEntry(i, 1, u"reused_slot.bin", 512, 4096, true));
    }
    checkInvariant(proj);

    // Verify invariant after RebuildVolumeFromStore (compaction + shrink path).
    Store store;
    FF_REQUIRE_TRUE(store.Open(":memory:"));
    VolumeKey vk{};
    vk.serialNumber = 0x55667788;
    const auto volOpt = store.GetOrCreateVolume(vk);
    FF_REQUIRE_TRUE(volOpt.has_value());
    std::vector<EntryChange> batch;
    batch.push_back({EntryChangeKind::Upsert, MakeEntry(5, 5, u"C:", 0, 0, true, 0x10), kEntryFieldMaskAll});
    for (uint64_t i = 10; i < 40; ++i) {
        batch.push_back({EntryChangeKind::Upsert, MakeEntry(i, 5, u"rebuilt_entry.txt", 128, 4096, true), kEntryFieldMaskAll});
    }
    FF_REQUIRE_TRUE(store.ApplyBatch(*volOpt, batch));

    Projection rebuilt;
    FF_REQUIRE_TRUE(rebuilt.RebuildVolumeFromStore(store, *volOpt, batch.size()));
    checkInvariant(rebuilt);
}

// ---------------------------------------------------------------------------
// Store (:memory: SQLite): schema, transactions, partial masks, CTE, integrity
// ---------------------------------------------------------------------------

FF_TEST(IndexStoreSqlite, InMemoryCrudPartialMaskCteAndRebuild) {
    Store store;
    bool integrityFailed = false;
    FF_REQUIRE_TRUE(store.Open(":memory:", &integrityFailed));
    FF_EXPECT_FALSE(integrityFailed);

    VolumeKey key{};
    key.volumeGuid = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    key.serialNumber = 0xAABBCCDD;

    bool created = false;
    const auto volOpt = store.GetOrCreateVolume(key, &created);
    FF_REQUIRE_TRUE(volOpt.has_value());
    FF_EXPECT_TRUE(created);
    const VolumeRowId vol = *volOpt;

    // Idempotent GetOrCreateVolume returns identical VolumeRowId.
    bool createdAgain = true;
    const auto volAgain = store.GetOrCreateVolume(key, &createdAgain);
    FF_REQUIRE_TRUE(volAgain.has_value());
    FF_EXPECT_EQ(*volAgain, vol);
    FF_EXPECT_FALSE(createdAgain);

    // Atomic batch upsert with NULL vs 0 allocated size.
    const std::vector<EntryChange> initial = {
        {EntryChangeKind::Upsert, MakeEntry(5, 5, u"C:", 0, 0, true, 0x10), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(10, 5, u"Docs", 0, 0, true, 0x10), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(11, 10, u"zero_known.txt", 0, 0, true), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(12, 10, u"alloc_unknown.txt", 500, 0, false), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(13, 10, u"big.bin", 3000, 4096, true), kEntryFieldMaskAll},
    };
    FF_REQUIRE_TRUE(store.ApplyBatch(vol, initial));
    FF_EXPECT_EQ(store.CountEntries(vol), 5u);

    // Partial update on big.bin omitting allocatedSizeBytes must preserve 4096 & known=true.
    EntryRecord sizeUpdate = MakeEntry(13, 10, u"big.bin", 3500, 0, false);
    FF_REQUIRE_TRUE(store.ApplyBatch(vol, {{EntryChangeKind::Upsert, sizeUpdate, kEntryFieldSizeBytes}}));
    const auto foundBig = store.FindEntry(vol, {13, 0});
    FF_REQUIRE_TRUE(foundBig.has_value());
    FF_EXPECT_EQ(foundBig->sizeBytes, 3500u);
    FF_EXPECT_TRUE(foundBig->allocatedSizeKnown);
    FF_EXPECT_EQ(foundBig->allocatedSizeBytes, 4096u);

    // Verify NULL vs 0 distinction persisted cleanly.
    const auto foundZero = store.FindEntry(vol, {11, 0});
    FF_REQUIRE_TRUE(foundZero.has_value());
    FF_EXPECT_TRUE(foundZero->allocatedSizeKnown);
    FF_EXPECT_EQ(foundZero->allocatedSizeBytes, 0u);

    const auto foundUnknown = store.FindEntry(vol, {12, 0});
    FF_REQUIRE_TRUE(foundUnknown.has_value());
    FF_EXPECT_FALSE(foundUnknown->allocatedSizeKnown);

    // Recursive CTE aggregate matches Projection::GetFolderAggregate.
    const auto cteAgg = store.GetFolderAggregate(vol, {10, 0});
    FF_EXPECT_EQ(cteAgg.itemCount, 3u);
    FF_EXPECT_EQ(cteAgg.totalSizeBytes, 4000u);
    FF_EXPECT_EQ(cteAgg.totalAllocatedSizeBytes, 4096u);
    FF_EXPECT_EQ(cteAgg.allocatedBytesKnownCount, 2u);
    FF_EXPECT_EQ(cteAgg.allocatedBytesTotalCount, 3u);

    // Rebuild projection from store and verify parity.
    Projection rebuilt;
    FF_REQUIRE_TRUE(rebuilt.RebuildVolumeFromStore(store, vol, 5));
    FF_EXPECT_EQ(rebuilt.EntryCount(), size_t{5});
    const auto projAgg = rebuilt.GetFolderAggregate(vol, {10, 0});
    FF_REQUIRE_TRUE(projAgg.has_value());
    FF_EXPECT_EQ(projAgg->itemCount, cteAgg.itemCount);
    FF_EXPECT_EQ(projAgg->totalSizeBytes, cteAgg.totalSizeBytes);
    FF_EXPECT_EQ(projAgg->totalAllocatedSizeBytes, cteAgg.totalAllocatedSizeBytes);
    FF_EXPECT_EQ(projAgg->allocatedBytesKnownCount, cteAgg.allocatedBytesKnownCount);

    // Early stop in ForEachEntryUntil returns true (not an error) and stops streaming.
    size_t visited = 0;
    FF_EXPECT_TRUE(store.ForEachEntryUntil(vol, [&](const EntryRecord&) {
        ++visited;
        return visited < 2;
    }));
    FF_EXPECT_EQ(visited, size_t{2});

    // ForgetVolume refuses currently-available volume, succeeds once marked unavailable.
    FF_EXPECT_FALSE(store.ForgetVolume(vol));
    FF_REQUIRE_TRUE(store.SetVolumeAvailable(vol, false, 999));
    FF_REQUIRE_TRUE(store.ForgetVolume(vol));
    FF_EXPECT_EQ(store.CountEntries(vol), 0u);
    FF_EXPECT_FALSE(store.GetVolumeMetadata(vol).has_value());
}

FF_TEST(IndexStoreSqlite, IntegrityClassificationIsFailSafeAgainstDataLoss) {
    // Only SQLITE_CORRUPT (11) and SQLITE_NOTADB (26) (plus extended codes) classify as Corrupt.
    FF_EXPECT_EQ(Store::ClassifyIntegrityStep(11), Store::IntegrityVerdict::Corrupt);
    FF_EXPECT_EQ(Store::ClassifyIntegrityStep(11 | (1 << 8)), Store::IntegrityVerdict::Corrupt);
    FF_EXPECT_EQ(Store::ClassifyIntegrityStep(26), Store::IntegrityVerdict::Corrupt);

    // Transient / resource errors (BUSY=5, LOCKED=6, NOMEM=7, IOERR=10) MUST be Inconclusive.
    for (int code : {5, 6, 7, 10, 13, 14, 1}) {
        FF_EXPECT_EQ(Store::ClassifyIntegrityStep(code), Store::IntegrityVerdict::Inconclusive);
    }

    // Corrupt non-database file on disk must fail Open with outIntegrityFailed == true.
    const std::filesystem::path corruptDb =
        std::filesystem::temp_directory_path() /
        ("ff_tier1_corrupt_" + std::to_string(GetCurrentProcessId()) + ".db");
    {
        FILE* f = nullptr;
        FF_REQUIRE_EQ(fopen_s(&f, corruptDb.string().c_str(), "wb"), 0);
        FF_REQUIRE_NE(f, nullptr);
        if (f != nullptr) {
            const char garbage[4096] = "NOT A VALID SQLITE DATABASE FILE";
            FF_EXPECT_EQ(fwrite(garbage, 1, sizeof(garbage), f), sizeof(garbage));
            fclose(f);
        }
    }
    Store store;
    bool integrityFailed = false;
    FF_EXPECT_FALSE(store.Open(corruptDb.string(), &integrityFailed));
    FF_EXPECT_TRUE(integrityFailed);
    std::error_code ec;
    std::filesystem::remove(corruptDb, ec);
}

FF_TEST(IndexStoreSqlite, RepeatedBatchUpsertUpdateRemoveAndColdFtsConsistency) {
    // Use a temporary on-disk database so StoreReadSession can open a concurrent
    // read connection and query the FTS5 cold trigram index directly.
    const std::filesystem::path tempDb =
        std::filesystem::temp_directory_path() /
        ("ff_tier1_fts_consistency_" + std::to_string(GetCurrentProcessId()) + ".db");
    std::error_code ec;
    std::filesystem::remove(tempDb, ec);
    std::filesystem::remove(tempDb.string() + "-wal", ec);
    std::filesystem::remove(tempDb.string() + "-shm", ec);

    struct TempCleanup {
        std::filesystem::path path;
        ~TempCleanup() {
            std::error_code cleanupEc;
            std::filesystem::remove(path, cleanupEc);
            std::filesystem::remove(path.string() + "-wal", cleanupEc);
            std::filesystem::remove(path.string() + "-shm", cleanupEc);
        }
    } cleanup{tempDb};

    Store store;
    FF_REQUIRE_TRUE(store.Open(tempDb.string()));
    VolumeKey key{};
    key.serialNumber = 0x11223344;
    const auto volOpt = store.GetOrCreateVolume(key);
    FF_REQUIRE_TRUE(volOpt.has_value());
    const VolumeRowId vol = *volOpt;

    // Batch 1: fresh inserts (ASCII, mixed-case, Unicode, surrogate emoji) + name-less partial insert.
    std::vector<EntryChange> batch1 = {
        {EntryChangeKind::Upsert, MakeEntry(5, 5, u"C:", 0, 0, true, 0x10), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(10, 5, u"AlphaReport.pdf", 100, 4096, true), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(11, 5, u"Beta_Notes.txt", 200, 4096, true), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(12, 5, u"Caf\u00E9_\U0001F4C4_doc.md", 300, 4096, true), kEntryFieldMaskAll},
        // Name-less partial insert creates map row without FTS5 row initially.
        {EntryChangeKind::Upsert, MakeEntry(13, 5, u"ignored.tmp", 50, 4096, true),
         kEntryFieldParentId | kEntryFieldSizeBytes},
    };
    FF_REQUIRE_TRUE(store.ApplyBatch(vol, batch1));

    // Batch 2: rename FRN 10 (AlphaReport -> OmegaSummary), assign name to FRN 13,
    // delete FRN 11, and insert a brand new FRN 14.
    std::vector<EntryChange> batch2 = {
        {EntryChangeKind::Upsert, MakeEntry(10, 5, u"OmegaSummary.pdf", 150, 4096, true), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(13, 5, u"DeltaNamed.log", 75, 4096, true), kEntryFieldName | kEntryFieldSizeBytes},
        {EntryChangeKind::Remove, MakeEntry(11, 5, u"", 0, 0, false), kEntryFieldMaskAll},
        {EntryChangeKind::Upsert, MakeEntry(14, 5, u"FreshInsert_2026.cpp", 400, 4096, true), kEntryFieldMaskAll},
    };
    FF_REQUIRE_TRUE(store.ApplyBatch(vol, batch2));

    // Batch 3: re-insert previously deleted FRN 11 with a new name.
    std::vector<EntryChange> batch3 = {
        {EntryChangeKind::Upsert, MakeEntry(11, 5, u"RebornBeta.rs", 250, 4096, true), kEntryFieldMaskAll},
    };
    FF_REQUIRE_TRUE(store.ApplyBatch(vol, batch3));

    auto reader = store.OpenReadSession();
    FF_REQUIRE_NE(reader.get(), nullptr);

    const auto queryNeedle = [&](std::string_view needle) {
        std::set<uint64_t> frns;
        FF_EXPECT_TRUE(reader->ForEachEntryWithAsciiNameUntil(vol, needle, [&](const EntryRecord& r) {
            frns.insert(r.id.low);
            return true;
        }));
        return frns;
    };

    // Old name "alphareport" must NOT match FRN 10 anymore; new name "omegasummary" MUST match FRN 10.
    const auto alphaHits = queryNeedle("alphareport");
    FF_EXPECT_FALSE(alphaHits.contains(10));
    const auto omegaHits = queryNeedle("omegasummary");
    FF_EXPECT_TRUE(omegaHits.contains(10));
    // Surrogate-bearing FRN 12 stays in the conservative side-set (zero false negatives).
    FF_EXPECT_TRUE(omegaHits.contains(12));

    // Name-less partial row later named "DeltaNamed.log" must be indexed in FTS5.
    const auto deltaHits = queryNeedle("deltanamed");
    FF_EXPECT_TRUE(deltaHits.contains(13));

    // Deleted and re-inserted FRN 11 must match "rebornbeta" and NOT old "beta_notes".
    FF_EXPECT_FALSE(queryNeedle("beta_notes").contains(11));
    FF_EXPECT_TRUE(queryNeedle("rebornbeta").contains(11));

    // Fresh insert FRN 14 must match "freshinsert".
    FF_EXPECT_TRUE(queryNeedle("freshinsert").contains(14));

    // Verify ForEachEntry reused scratch buffer decodes ASCII & Unicode identically.
    std::set<std::u16string> allNames;
    FF_EXPECT_TRUE(store.ForEachEntry(vol, [&](const EntryRecord& r) {
        allNames.insert(r.name);
    }));
    FF_EXPECT_TRUE(allNames.contains(u"OmegaSummary.pdf"));
    FF_EXPECT_TRUE(allNames.contains(u"RebornBeta.rs"));
    FF_EXPECT_TRUE(allNames.contains(u"Caf\u00E9_\U0001F4C4_doc.md"));
    FF_EXPECT_TRUE(allNames.contains(u"DeltaNamed.log"));
    FF_EXPECT_TRUE(allNames.contains(u"FreshInsert_2026.cpp"));

    reader->Close();
    store.Close(true);
}

FF_TEST(IndexStoreProjection, CsrTrigramCowMutationsGallopingIntersectionAndDeepCycles) {
    // Verify ProjectionEntry packing eliminated unnecessary padding.
    FF_EXPECT_TRUE(sizeof(ProjectionEntry) <= 96u);

    Store store;
    FF_REQUIRE_TRUE(store.Open(":memory:"));
    VolumeKey vk{};
    vk.serialNumber = 0xCAFEBABE;
    const auto volOpt = store.GetOrCreateVolume(vk);
    FF_REQUIRE_TRUE(volOpt.has_value());
    const VolumeRowId vol = *volOpt;

    std::vector<EntryChange> batch;
    batch.push_back({EntryChangeKind::Upsert, MakeEntry(5, 5, u"C:", 0, 0, true, 0x10), kEntryFieldMaskAll});
    // Build a deep chain of 80 directories (exceeds stack depth 64 -> tests heap spill).
    uint64_t parent = 5;
    for (uint64_t d = 1; d <= 80; ++d) {
        const uint64_t frn = 100 + d;
        batch.push_back({EntryChangeKind::Upsert, MakeEntry(frn, parent, u"d", 0, 0, true, 0x10), kEntryFieldMaskAll});
        parent = frn;
    }
    const uint64_t deepFileFrn = 999;
    batch.push_back({EntryChangeKind::Upsert, MakeEntry(deepFileFrn, parent, u"deep_leaf.txt", 42, 4096, true), kEntryFieldMaskAll});

    // Populate skewed posting sizes for galloping intersection: 600 entries with "common",
    // only 3 with both "common" and "zzq".
    for (uint64_t i = 0; i < 600; ++i) {
        const std::u16string name = (i == 17 || i == 250 || i == 589)
            ? (u"common_zzq_" + std::u16string(1, static_cast<char16_t>(u'a' + (i % 26))) + u".dat")
            : (u"common_item_" + std::u16string(1, static_cast<char16_t>(u'a' + (i % 26))) + u".dat");
        batch.push_back({EntryChangeKind::Upsert, MakeEntry(2000 + i, 5, name, 100, 4096, true), kEntryFieldMaskAll});
    }
    FF_REQUIRE_TRUE(store.ApplyBatch(vol, batch));

    Projection proj;
    FF_REQUIRE_TRUE(proj.RebuildVolumeFromStore(store, vol, batch.size()));

    const auto checkMemInvariant = [&]() {
        const auto bd = proj.GetMemoryBreakdown();
        FF_EXPECT_EQ(bd.modeledCategoryBytes, proj.EstimatedMemoryBytes());
        FF_EXPECT_EQ(bd.filenameIndexCharMaskBytes, bd.filenameIndexCharMaskSlots * sizeof(uint64_t));
    };
    checkMemInvariant();

    // Deep path reconstruction (> 64 segments) + FindNoTouch check.
    FF_REQUIRE_NE(proj.FindNoTouch(vol, {deepFileFrn, 0}), nullptr);
    FF_EXPECT_EQ(proj.FindNoTouch(vol, {999999, 0}), nullptr);
    const auto deepPath = proj.ReconstructPath(vol, {deepFileFrn, 0});
    FF_EXPECT_TRUE(deepPath.reachedRoot);
    FF_EXPECT_TRUE(deepPath.path.starts_with(u"C:\\d\\d\\"));
    FF_EXPECT_TRUE(deepPath.path.ends_with(u"\\deep_leaf.txt"));

    // Deep cycle (> 64 nodes) must terminate cleanly with reachedRoot == false.
    for (uint64_t c = 0; c < 72; ++c) {
        const uint64_t frn = 5000 + c;
        const uint64_t nextParent = 5000 + ((c + 1) % 72);
        proj.Upsert(vol, MakeEntry(frn, nextParent, u"cyc", 0, 0, true, 0x10));
    }
    const auto deepCycle = proj.ReconstructPath(vol, {5000, 0});
    FF_EXPECT_FALSE(deepCycle.reachedRoot);

    // Galloping intersection on CSR postings: {"common", "zzq"} -> exact 3 hits even with cap=5.
    const std::vector<std::u16string> skewed = {u"common", u"zzq"};
    const auto hits = proj.FilenameCandidateIndices(std::span<const std::u16string>(skewed), /*maximumCandidates=*/5);
    FF_REQUIRE_TRUE(hits.has_value());
    FF_REQUIRE_EQ(hits->size(), size_t{3});
    std::set<uint64_t> hitFrns;
    for (uint32_t slot : *hits) hitFrns.insert(proj.EntryAt(slot).frn.low);
    FF_EXPECT_TRUE(hitFrns.contains(2017));
    FF_EXPECT_TRUE(hitFrns.contains(2250));
    FF_EXPECT_TRUE(hitFrns.contains(2589));

    // Copy-on-write CSR mutation: remove all 3 "zzq" entries, verify 0 hits, then re-insert one.
    proj.Remove(vol, {2017, 0});
    proj.Remove(vol, {2250, 0});
    proj.Remove(vol, {2589, 0});
    checkMemInvariant();
    const auto emptyHits = proj.FilenameCandidateIndices(std::span<const std::u16string>(skewed), 5);
    FF_REQUIRE_TRUE(emptyHits.has_value());
    FF_EXPECT_EQ(emptyHits->size(), size_t{0});

    proj.Upsert(vol, MakeEntry(9001, 5, u"common_zzq_new.dat", 100, 4096, true));
    checkMemInvariant();
    const auto rebornHits = proj.FilenameCandidateIndices(std::span<const std::u16string>(skewed), 5);
    FF_REQUIRE_TRUE(rebornHits.has_value());
    FF_REQUIRE_EQ(rebornHits->size(), size_t{1});
    FF_EXPECT_EQ(proj.EntryAt((*rebornHits)[0]).frn.low, 9001u);
}

} // namespace

FF_TEST_MAIN("tier1:indexstore")
