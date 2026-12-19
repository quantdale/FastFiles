#include <cstddef>
#include <string>
#include <stdexcept>

#include "ffindexstore/FlatHashMap.h"
#include "../TestSupport.h"

using namespace fftest;

namespace {

void TestOperatorBracketGrowsBeforeFullCapacity() {
    ffindexstore::FlatHashMap<int, int> map;
    for (int key = 0; key < 128; ++key) {
        map[key] = key * 2;
    }

    Check(map.size() == 128, "operator[] retains every key across growth");
    Check(map.bucket_count() > map.size(), "operator[] grows before reaching full capacity");
    Check(map.find(127) != nullptr && *map.find(127) == 254,
          "operator[] preserves the final value after repeated rehashes");
}

struct ConstantHash {
    size_t operator()(int) const noexcept { return 0; }
};

struct DeferredLowBitHash {
    size_t operator()(int key) const noexcept {
        return static_cast<size_t>(key) << 7;
    }
};

void TestProbeBoundTriggersBoundedGrowth() {
    ffindexstore::FlatHashMap<int, int, DeferredLowBitHash> map;
    for (int key = 0; key < 80; ++key) {
        map.insert(key, key * 3);
    }

    Check(map.size() == 80, "a long valid probe run is recovered by growing the table");
    Check(map.bucket_count() >= 256, "probe-bound recovery grows to a table with usable low bits");
    Check(map.find(79) != nullptr && *map.find(79) == 237,
          "probe-bound recovery preserves the inserted value");
}

void TestProbeDistanceAbortsInsertion() {
    ffindexstore::FlatHashMap<int, int, ConstantHash> map;
    bool threw = false;
    try {
        for (int key = 0; key < 80; ++key) {
            map.insert(key, key);
        }
    } catch (const std::runtime_error& error) {
        threw = std::string(error.what()).find("64") != std::string::npos;
    }

    Check(threw, "insertion aborts with an error after the maximum probe distance");
    Check(map.size() == ffindexstore::FlatHashMap<int, int, ConstantHash>::kMaxProbeDistance,
          "probe abort leaves the successfully inserted keys intact");
    Check(map.find(63) != nullptr && *map.find(63) == 63,
          "the last key before probe abort remains readable");
}

void TestTombstoneReuseAvoidsUnboundedGrowth() {
    ffindexstore::FlatHashMap<int, int> map;
    for (int round = 0; round < 500; ++round) {
        map.insert(round, round);
        map.erase(round);
    }
    Check(map.size() == 0, "repeated insert/erase leaves map empty");
    Check(map.bucket_count() <= 64, "tombstone reuse prevents unbounded table growth");
}

void TestFlatChildrenMapInterleavedInsertsStayLinear() {
    ffindexstore::FlatChildrenMap children;
    constexpr uint32_t kDirectories = 64;
    constexpr uint32_t kTotalRows = 20000;
    for (uint32_t row = 0; row < kTotalRows; ++row) {
        const ffindexstore::EntryKey parent{1, ffindexstore::FileId{row % kDirectories + 1, 0}};
        children.insert(parent, row);
    }
    Check(children.LiveChildLinkCount() == kTotalRows,
          "FlatChildrenMap retains all 20,000 interleaved child links");
    Check(children.ChildLinkCount() <= kTotalRows * 4 + 2048,
          "FlatChildrenMap bounds dead-slot overhead to O(M) under interleaved multi-directory inserts");
    size_t verified = 0;
    for (uint32_t dir = 0; dir < kDirectories; ++dir) {
        const auto span = children.find(ffindexstore::EntryKey{1, ffindexstore::FileId{dir + 1, 0}});
        verified += span.size();
    }
    Check(verified == kTotalRows, "all 20,000 interleaved children are readable across all directories");
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "flat hash map test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    TestOperatorBracketGrowsBeforeFullCapacity();
    TestProbeBoundTriggersBoundedGrowth();
    TestProbeDistanceAbortsInsertion();
    TestTombstoneReuseAvoidsUnboundedGrowth();
    TestFlatChildrenMapInterleavedInsertsStayLinear();

    if (fftest::FailureCount() > 0) {
        std::fprintf(stderr, "%d test(s) failed\n", fftest::FailureCount());
        return 1;
    }
    std::printf("All tests passed.\n");
    return 0;
}
