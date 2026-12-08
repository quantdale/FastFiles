#include "WindowShell.h"
#include "../TestSupport.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace {

using fftest::Check;

WIN32_FILE_ATTRIBUTE_DATA MakeAttrData(DWORD sizeLow, DWORD writeTimeLow) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    data.dwFileAttributes = FILE_ATTRIBUTE_ARCHIVE;
    data.nFileSizeLow = sizeLow;
    data.ftLastWriteTime.dwLowDateTime = writeTimeLow;
    data.ftLastWriteTime.dwHighDateTime = 0x01DB0000;
    return data;
}

bool QueryDiskAttributes(const std::wstring& path, WIN32_FILE_ATTRIBUTE_DATA& out) {
    out = {};
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &out) != FALSE;
}

} // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path tempDir =
        fs::temp_directory_path() / (L"ff_async_attr_cache_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(tempDir, ec);
    fs::create_directories(tempDir, ec);
    const fs::path testFile = tempDir / L"sample.txt";
    const std::wstring path = testFile.wstring();

    ffui::AsyncFileAttributeCache cache;

    // 1. Zero synchronous WM_PAINT I/O: uncached path returns false immediately
    // without touching disk (even after the file exists).
    {
        std::ofstream out(testFile, std::ios::binary);
        out << "initial";
    }
    WIN32_FILE_ATTRIBUTE_DATA readData{};
    Check(!cache.TryGet(path, readData), "TryGet returns false before async lookup completes (zero sync I/O)");

    // 2. Initial lookup succeeds and populates cache; non-forced lookup is a no-op while valid.
    auto req1 = cache.BeginLookup(path, /*forceRefresh=*/false);
    Check(req1.shouldDispatch && req1.generation == 1, "initial lookup dispatches with generation 1");
    WIN32_FILE_ATTRIBUTE_DATA disk1{};
    Check(QueryDiskAttributes(path, disk1), "initial file exists on disk");
    Check(cache.CompleteLookup(path, req1.generation, true, disk1), "initial lookup commits");
    Check(cache.TryGet(path, readData) && readData.nFileSizeLow == 7, "TryGet returns initial 7-byte file size");

    auto reqNoOp = cache.BeginLookup(path, /*forceRefresh=*/false);
    Check(!reqNoOp.shouldDispatch, "non-forced lookup skips when valid entry is cached");

    // 3. External file modification: forced refresh (RefreshSelectionPresentation)
    // bumps generation and commits updated metadata.
    {
        std::ofstream out(testFile, std::ios::binary | std::ios::trunc);
        out << "modified externally with more bytes";
    }
    auto req2 = cache.BeginLookup(path, /*forceRefresh=*/true);
    Check(req2.shouldDispatch && req2.generation > req1.generation,
          "forced refresh dispatches with higher generation");
    // While in-flight, TryGet remains non-blocking and safe.
    Check(cache.TryGet(path, readData), "TryGet remains non-blocking while refresh is in flight");
    WIN32_FILE_ATTRIBUTE_DATA disk2{};
    Check(QueryDiskAttributes(path, disk2), "modified file exists on disk");
    Check(cache.CompleteLookup(path, req2.generation, true, disk2), "forced refresh commits updated metadata");
    Check(cache.TryGet(path, readData) && readData.nFileSizeLow == 35,
          "TryGet reflects externally modified 35-byte file size");

    // 4. File replacement (delete + recreate with different content)
    fs::remove(testFile, ec);
    auto reqDeleted = cache.BeginLookup(path, /*forceRefresh=*/true);
    Check(reqDeleted.shouldDispatch, "refresh after delete dispatches");
    WIN32_FILE_ATTRIBUTE_DATA diskDeleted{};
    const bool deletedOk = QueryDiskAttributes(path, diskDeleted);
    Check(!deletedOk, "deleted file lookup fails on disk");
    Check(cache.CompleteLookup(path, reqDeleted.generation, deletedOk, diskDeleted),
          "failed lookup commits invalidation for matching generation");
    Check(!cache.TryGet(path, readData), "TryGet clears stale metadata after file deletion");

    // Recreate file -> even a NON-forced lookup must retry (failed lookup is never permanently pinned!)
    {
        std::ofstream out(testFile, std::ios::binary);
        out << "recreated!";
    }
    auto reqRecreated = cache.BeginLookup(path, /*forceRefresh=*/false);
    Check(reqRecreated.shouldDispatch,
          "recreated file retries even on non-forced lookup (failed lookup never pinned)");
    WIN32_FILE_ATTRIBUTE_DATA diskRecreated{};
    Check(QueryDiskAttributes(path, diskRecreated), "recreated file exists on disk");
    Check(cache.CompleteLookup(path, reqRecreated.generation, true, diskRecreated),
          "recreated file lookup commits");
    Check(cache.TryGet(path, readData) && readData.nFileSizeLow == 10,
          "TryGet reflects recreated 10-byte file");

    // 5. Unavailable -> available transition after initial failed lookup
    const fs::path missingFile = tempDir / L"delayed.txt";
    const std::wstring missingPath = missingFile.wstring();
    auto reqMissing = cache.BeginLookup(missingPath, /*forceRefresh=*/false);
    Check(reqMissing.shouldDispatch, "initial lookup for unavailable path dispatches");
    Check(cache.CompleteLookup(missingPath, reqMissing.generation, false, {}),
          "failed lookup completes cleanly");
    Check(!cache.TryGet(missingPath, readData), "unavailable path is not valid");
    {
        std::ofstream out(missingFile, std::ios::binary);
        out << "now available";
    }
    auto reqAvailable = cache.BeginLookup(missingPath, /*forceRefresh=*/false);
    Check(reqAvailable.shouldDispatch, "subsequent lookup retries after failed lookup");
    WIN32_FILE_ATTRIBUTE_DATA diskAvail{};
    Check(QueryDiskAttributes(missingPath, diskAvail), "delayed file now exists");
    Check(cache.CompleteLookup(missingPath, reqAvailable.generation, true, diskAvail),
          "available retry commits");
    Check(cache.TryGet(missingPath, readData) && readData.nFileSizeLow == 13,
          "unavailable->available transition succeeds");

    // 6. Rapid selection changes: out-of-order completion guard
    const std::wstring rapidPath = L"C:\\rapid\\file.bin";
    auto rapid1 = cache.BeginLookup(rapidPath, /*forceRefresh=*/true);
    auto rapid2 = cache.BeginLookup(rapidPath, /*forceRefresh=*/true);
    Check(rapid1.shouldDispatch && rapid2.shouldDispatch && rapid2.generation > rapid1.generation,
          "rapid refreshes produce strictly monotonic generations");

    const auto staleData = MakeAttrData(111, 1000);
    const auto freshData = MakeAttrData(222, 2000);
    // Newer lookup completes first
    Check(cache.CompleteLookup(rapidPath, rapid2.generation, true, freshData),
          "newer generation commits");
    // Older lookup arrives late out-of-order -> MUST be rejected!
    Check(!cache.CompleteLookup(rapidPath, rapid1.generation, true, staleData),
          "stale out-of-order completion is rejected");
    Check(cache.TryGet(rapidPath, readData) && readData.nFileSizeLow == 222 &&
              readData.ftLastWriteTime.dwLowDateTime == 2000,
          "newer metadata preserved after stale out-of-order completion");

    // 7. CancelLookup unblocks inFlight if work admission is throttled
    const std::wstring cancelPath = L"C:\\throttled\\file.bin";
    auto cancelReq = cache.BeginLookup(cancelPath, /*forceRefresh=*/false);
    Check(cancelReq.shouldDispatch, "throttled path initial BeginLookup dispatches");
    Check(!cache.BeginLookup(cancelPath, /*forceRefresh=*/false).shouldDispatch,
          "non-forced lookup deduplicates while inFlight");
    cache.CancelLookup(cancelPath, cancelReq.generation);
    Check(cache.BeginLookup(cancelPath, /*forceRefresh=*/false).shouldDispatch,
          "CancelLookup clears inFlight so subsequent lookup dispatches");

    fs::remove_all(tempDir, ec);

    if (fftest::FailureCount() > 0) {
        std::cerr << fftest::FailureCount() << " failure(s)\n";
        return 1;
    }
    return 0;
}
