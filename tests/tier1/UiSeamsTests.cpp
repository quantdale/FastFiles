#include "TestHarness.h"

#include <cmath>
#include <cstdint>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "ffprotocol/SnapshotFormat.h"
#include "ffui/AsyncResultGate.h"
#include "ffui/AsyncWorkAdmission.h"
#include "ffui/IconLru.h"
#include "ffui/SelectionIdentity.h"
#include "ffui/SnapshotAggregate.h"
#include "ffui/SnapshotFreshness.h"
#include "ffui/SnapshotPathLookup.h"
#include "ffui/StoragePercentage.h"
#include "ffui/StorageRanking.h"
#include "ffui/TreemapLayout.h"
#include "ffui/UiaEvents.h"
#include "ffui/UiaIdentity.h"
#include "ffui/UiaLifetime.h"

namespace {

using namespace ffui;

// ---------------------------------------------------------------------------
// Async gating, work admission, and IconLru
// ---------------------------------------------------------------------------

FF_TEST(UiAsyncAndCache, ResultGateWorkAdmissionAndIconLru) {
    AsyncResultGate gate;
    FF_EXPECT_FALSE(gate.Accept(AsyncResultToken{0, 0}));

    const auto tok1 = gate.Begin(10);
    FF_EXPECT_TRUE(gate.Accept(tok1));

    // Newer request on same source retires previous token.
    const auto tok2 = gate.Begin(10);
    FF_EXPECT_FALSE(gate.Accept(tok1));
    FF_EXPECT_TRUE(gate.Accept(tok2));

    // Source switch or invalidation retires previous token.
    const auto tok3 = gate.Invalidate(11);
    FF_EXPECT_FALSE(gate.Accept(tok2));
    FF_EXPECT_TRUE(gate.Accept(tok3));

    // AdmitAsyncWork prunes completed futures and enforces saturation limit.
    std::promise<void> p1;
    std::promise<void> p2;
    std::vector<std::shared_future<void>> work = {p1.get_future().share(), p2.get_future().share()};
    FF_EXPECT_FALSE(AdmitAsyncWork(work, 2));
    p1.set_value();
    FF_EXPECT_TRUE(AdmitAsyncWork(work, 2));
    FF_EXPECT_EQ(work.size(), size_t{1});
    p2.set_value();
    FF_EXPECT_TRUE(AdmitAsyncWork(work, 1));
    FF_EXPECT_TRUE(work.empty());

    // IconLru promotes touched keys and evicts oldest first.
    IconLru lru;
    lru.Touch(L"a.ico");
    lru.Touch(L"b.ico");
    lru.Touch(L"c.ico");
    lru.Touch(L"a.ico"); // a is now newest; b is oldest
    const auto evicted = lru.TrimTo(2);
    FF_REQUIRE_EQ(evicted.size(), size_t{1});
    FF_EXPECT_EQ(evicted[0], L"b.ico");
    FF_EXPECT_EQ(lru.Size(), size_t{2});
    lru.Clear();
    FF_EXPECT_EQ(lru.Size(), size_t{0});
}

// ---------------------------------------------------------------------------
// Snapshot freshness, lookup, and reparse-safe subtree aggregation
// ---------------------------------------------------------------------------

FF_TEST(UiSnapshot, FreshnessTransitionsLookupAndReparseSafeAggregate) {
    SnapshotFreshness f;
    FF_EXPECT_EQ(f.state, SnapshotViewState::Loading);
    FF_EXPECT_FALSE(f.AcceptGeneration(0));

    f.AnnounceGeneration(2);
    FF_EXPECT_FALSE(f.AcceptGeneration(1)); // older than announced -> rejected
    FF_EXPECT_TRUE(f.AcceptGeneration(2));
    FF_EXPECT_EQ(f.state, SnapshotViewState::Current);
    FF_EXPECT_TRUE(f.HasLastKnownGood());

    // Transient failure preserves last-known-good via StaleWithError.
    FF_EXPECT_TRUE(f.Fail(SnapshotFailureReason::Disconnected, 3));
    FF_EXPECT_EQ(f.state, SnapshotViewState::StaleWithError);
    FF_EXPECT_FALSE(f.AcceptGeneration(2)); // stale gen cannot clear newer error
    FF_EXPECT_TRUE(f.AcceptGeneration(3));
    FF_EXPECT_EQ(f.state, SnapshotViewState::Current);

    // Confirmed terminal failure forces Unavailable even with last-known-good.
    FF_EXPECT_TRUE(f.ForceUnavailable(SnapshotFailureReason::NoLongerAvailable, 4));
    FF_EXPECT_EQ(f.state, SnapshotViewState::Unavailable);

    // Engine restart resets generation baseline.
    f.ResetForNewSource();
    FF_EXPECT_TRUE(f.AcceptGeneration(1));
    FF_EXPECT_EQ(f.state, SnapshotViewState::Current);

    // Snapshot aggregate: excludes reparse-point directory recursion and detects missing children.
    std::map<std::wstring, ffprotocol::SnapshotDirectory> snap;
    ffprotocol::SnapshotDirectory root{};
    root.status = ffprotocol::DirectoryEnumerationStatus::Success;
    ffprotocol::SnapshotDirectoryEntry file1{};
    file1.name = L"a.bin";
    file1.sizeBytes = 100;
    file1.allocatedSizeBytes = 4096;
    file1.allocatedSizeKnown = true;
    ffprotocol::SnapshotDirectoryEntry subDir{};
    subDir.name = L"Sub";
    subDir.isDirectory = true;
    subDir.allocatedSizeKnown = true;
    ffprotocol::SnapshotDirectoryEntry junction{};
    junction.name = L"LinkToRoot";
    junction.isDirectory = true;
    junction.attributes = kSnapshotFileAttributeReparsePoint;
    junction.allocatedSizeKnown = true;
    root.entries = {file1, subDir, junction};
    snap[L"C:\\Root"] = root;

    ffprotocol::SnapshotDirectory sub{};
    sub.status = ffprotocol::DirectoryEnumerationStatus::Success;
    ffprotocol::SnapshotDirectoryEntry file2{};
    file2.name = L"b.bin";
    file2.sizeBytes = 250;
    file2.allocatedSizeBytes = 0;
    file2.allocatedSizeKnown = false; // makes allocatedComplete false
    sub.entries = {file2};
    snap[L"C:\\Root\\Sub"] = sub;

    // Also add a directory at the junction path to prove reparse point is NOT traversed.
    ffprotocol::SnapshotDirectory linkTarget{};
    linkTarget.status = ffprotocol::DirectoryEnumerationStatus::Success;
    ffprotocol::SnapshotDirectoryEntry hiddenFile{};
    hiddenFile.name = L"should_not_count.bin";
    hiddenFile.sizeBytes = 99999;
    linkTarget.entries = {hiddenFile};
    snap[L"C:\\Root\\LinkToRoot"] = linkTarget;

    FF_EXPECT_NE(FindSnapshotDirectory(snap, L"c:\\root"), nullptr);
    const auto agg = AggregateSnapshotDirectory(snap, L"C:\\Root");
    FF_EXPECT_TRUE(agg.complete);
    FF_EXPECT_FALSE(agg.allocatedComplete);
    FF_EXPECT_EQ(agg.itemCount, 4u); // a.bin + Sub + LinkToRoot + b.bin (not should_not_count.bin)
    FF_EXPECT_EQ(agg.totalSizeBytes, 350u);
    FF_EXPECT_EQ(agg.totalAllocatedSizeBytes, 4096u);
    FF_EXPECT_EQ(agg.allocatedBytesKnownCount, 3u);
    FF_EXPECT_EQ(agg.allocatedBytesTotalCount, 4u);
}

// ---------------------------------------------------------------------------
// Selection identity: stable FRN tracking & anti-downgrade guard
// ---------------------------------------------------------------------------

FF_TEST(UiSelection, PreservesFrnAcrossRenameAndRefusesIndexedToDegradedDowngrade) {
    const std::vector<SelectionIdentity> before = {
        MakeSelectionIdentity(L"C:\\Dir", L"old_name.txt", 1, 500, 0),
        MakeSelectionIdentity(L"C:\\Dir", L"degraded.txt", 0, 0, 0),
    };
    const auto captured = CaptureSelectionIdentityState(before, {{0, 1}, 0, 1});

    // Item 0 renamed and reordered to index 1; item 1 became indexed (must NOT falsely match degraded).
    const std::vector<SelectionIdentity> after = {
        MakeSelectionIdentity(L"C:\\Dir", L"degraded.txt", 1, 999, 0), // now indexed
        MakeSelectionIdentity(L"C:\\Dir", L"new_name.txt", 1, 500, 0), // same FRN!
    };
    const auto restored = RestoreSelectionIndexState(after, captured);
    FF_REQUIRE_EQ(restored.selectedIndices.size(), size_t{1});
    FF_EXPECT_TRUE(restored.selectedIndices.count(1) == 1);
    FF_EXPECT_EQ(restored.selectionAnchor, 1);
    FF_EXPECT_EQ(restored.focusIndex, -1); // degraded->indexed did not guess by path
}

// ---------------------------------------------------------------------------
// Treemap layout: containment, non-overlap, tiny catch-all, hit-test
// ---------------------------------------------------------------------------

FF_TEST(UiTreemap, ContainmentNonOverlapCatchAllAndClientHitTest) {
    auto makeNode = [](std::wstring name, uint64_t size, bool isDir = false,
                       bool calculating = false) {
        auto n = std::make_unique<TreemapNode>();
        n->name = std::move(name);
        n->path = L"C:\\Root\\" + n->name;
        n->isDirectory = isDir;
        n->sizeBytes = size;
        n->totalSizeBytes = size;
        n->allocatedSizeBytes = size;
        n->allocatedSizeKnown = !calculating;
        n->calculating = calculating;
        return n;
    };

    std::vector<std::unique_ptr<TreemapNode>> owned;
    owned.push_back(makeNode(L"BigA", 60000));
    owned.push_back(makeNode(L"BigB", 30000));
    owned.push_back(makeNode(L"Tiny1", 10));
    owned.push_back(makeNode(L"Tiny2", 20));
    owned.push_back(makeNode(L"Tiny3", 5));
    owned.push_back(makeNode(L"PendingDir", 0, true, true));

    std::vector<TreemapNode*> raw;
    for (auto& n : owned) raw.push_back(n.get());

    std::vector<TreemapRect> rects;
    std::vector<std::unique_ptr<TreemapNode>> synthetics;
    LayoutTreemap(rects, 0.0f, 0.0f, 100.0f, 100.0f, raw, 0, &synthetics);

    // 3 tiny known nodes collapse into 1 synthetic catch-all; PendingDir stays separate!
    FF_REQUIRE_EQ(synthetics.size(), size_t{1});
    FF_EXPECT_TRUE(synthetics[0]->synthetic);
    FF_EXPECT_EQ(synthetics[0]->aggregateItemCount, 3u);
    FF_EXPECT_EQ(synthetics[0]->totalSizeBytes, 35u);
    FF_REQUIRE_EQ(rects.size(), size_t{4}); // BigA, BigB, PendingDir, Other small items

    // Every rectangle must be finite, non-negative, contained in [0,100]^2, and pairwise disjoint.
    constexpr float kEps = 1e-3f;
    for (size_t i = 0; i < rects.size(); ++i) {
        const auto& r = rects[i];
        FF_EXPECT_TRUE(std::isfinite(r.x) && std::isfinite(r.y));
        FF_EXPECT_TRUE(std::isfinite(r.width) && std::isfinite(r.height));
        FF_EXPECT_TRUE(r.width >= 0.0f && r.height >= 0.0f);
        FF_EXPECT_TRUE(r.x >= -kEps && r.y >= -kEps);
        FF_EXPECT_TRUE(r.x + r.width <= 100.0f + kEps);
        FF_EXPECT_TRUE(r.y + r.height <= 100.0f + kEps);

        for (size_t j = i + 1; j < rects.size(); ++j) {
            const auto& o = rects[j];
            const bool disjoint = (r.x + r.width <= o.x + kEps) || (o.x + o.width <= r.x + kEps) ||
                                  (r.y + r.height <= o.y + kEps) || (o.y + o.height <= r.y + kEps);
            FF_EXPECT_TRUE(disjoint);
        }
    }

    // Client-to-normalized hit test resolves center of the first rectangle back to its node.
    const auto& first = rects.front();
    const float normX = first.x + first.width * 0.5f;
    const float normY = first.y + first.height * 0.5f;
    const float offsetX = 240.0f;
    const float offsetY = 48.0f;
    const float viewW = 800.0f;
    const float viewH = 600.0f;
    const float clientX = offsetX + normX * (viewW / 100.0f);
    const float clientY = offsetY + normY * (viewH / 100.0f);
    FF_EXPECT_EQ(HitTestClientPoint(rects, clientX, clientY, offsetX, offsetY, viewW, viewH), first.node);
}

// ---------------------------------------------------------------------------
// Storage ranking, percentage, and UIA identity/lifetime/events
// ---------------------------------------------------------------------------

FF_TEST(UiStorageAndUia, ScopeNormalizationPercentageRankingAndUiaContracts) {
    // Scope normalization & traversal rejection.
    const auto driveScope = NormalizeStorageRankingScope(L"\\\\?\\C:\\Work\\Proj\\");
    FF_REQUIRE_TRUE(driveScope.has_value());
    FF_EXPECT_EQ(driveScope->matchPath, L"C:\\Work\\Proj");
    FF_EXPECT_TRUE(driveScope->indexedSupported);

    const auto uncScope = NormalizeStorageRankingScope(L"\\\\?\\UNC\\Srv\\Share\\Dir");
    FF_REQUIRE_TRUE(uncScope.has_value());
    FF_EXPECT_EQ(uncScope->matchPath, L"\\\\Srv\\Share\\Dir");
    FF_EXPECT_FALSE(uncScope->indexedSupported);

    FF_EXPECT_FALSE(NormalizeStorageRankingScope(L"C:\\Work\\..\\Windows").has_value());
    FF_EXPECT_FALSE(NormalizeStorageRankingScope(L"relative\\path").has_value());
    FF_EXPECT_FALSE(NormalizeStorageRankingScope(L"\\\\SrvOnly").has_value());

    // Containment boundary & relative display location.
    FF_EXPECT_TRUE(StorageRankingContains(*driveScope, L"c:\\work\\proj\\sub"));
    FF_EXPECT_FALSE(StorageRankingContains(*driveScope, L"C:\\Work\\Proj2\\sub"));
    FF_EXPECT_EQ(StorageRankingLocationText(L"C:\\Work\\Proj", L"C:\\Work\\Proj"), L"This folder");
    FF_EXPECT_EQ(StorageRankingLocationText(L"C:\\Work\\Proj", L"C:\\Work\\Proj\\Sub\\Deep"), L"Sub\\Deep");

    // StoragePercentage: known 0 is 0.0%; unknown row or 0 parent is unknown "—".
    const auto zeroKnown = ComputeStoragePercentage(0, 1000, true);
    FF_EXPECT_TRUE(zeroKnown.known);
    FF_EXPECT_EQ(zeroKnown.display, L"0.0%");
    FF_EXPECT_FALSE(ComputeStoragePercentage(100, 1000, false).known);
    FF_EXPECT_FALSE(ComputeStoragePercentage(100, 0, true).known);
    // Large uint64 values do not overflow.
    const auto huge = ComputeStoragePercentage((std::numeric_limits<uint64_t>::max)(),
                                               (std::numeric_limits<uint64_t>::max)(), true);
    FF_EXPECT_TRUE(huge.known);
    FF_EXPECT_TRUE(StoragePercentageNearlyEqual(huge.sortKey, 1.0));

    // UIA identity prefers FRN over path; owner token retires cleanly; router dispatches safely.
    const uint64_t frnHash1 = UiaItemIdentityHash(1, 42, 0, L"C:\\Old.txt");
    const uint64_t frnHash2 = UiaItemIdentityHash(1, 42, 0, L"C:\\Renamed.txt");
    FF_EXPECT_EQ(frnHash1, frnHash2);
    FF_EXPECT_NE(UiaItemIdentityHash(0, 0, 0, L"C:\\A.txt"), UiaItemIdentityHash(0, 0, 0, L"C:\\B.txt"));

    UiaOwnerState owner;
    FF_EXPECT_TRUE(owner.alive.load());
    owner.alive.store(false);
    FF_EXPECT_FALSE(owner.alive.load());

    UiaEventRouter router;
    router.Notify(UiaEventNotification{}); // null-safe no-op
    int delivered = 0;
    router.Set([](const UiaEventNotification& n, void* ctx) {
        if (n.kind == UiaEventKind::Invoked) {
            ++(*static_cast<int*>(ctx));
        }
    }, &delivered);
    UiaEventNotification ev{};
    ev.kind = UiaEventKind::Invoked;
    router.Notify(ev);
    FF_EXPECT_EQ(delivered, 1);
    router.Clear();
    router.Notify(ev);
    FF_EXPECT_EQ(delivered, 1);
}

} // namespace

FF_TEST_MAIN("tier1:ui-seams")
