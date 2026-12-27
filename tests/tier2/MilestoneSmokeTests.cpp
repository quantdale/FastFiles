#include "TestHarness.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "DegradedModeEnumerator.h"
#include "IndexPipeline.h"
#include "SnapshotPublisher.h"
#include "UiServer.h"
#include "ffipc/PipeFraming.h"
#include "ffipc/PipeListener.h"
#include "ffprotocol/Frame.h"
#include "ffprotocol/Records.h"
#include "ffprotocol/SnapshotFormat.h"
#include "ffprotocol/StorageSnapshotFormat.h"
#include "ffprotocol/UiProtocol.h"
#include "ffsetup/SecurityDescriptors.h"

namespace {

std::wstring UniqueToken(const wchar_t* tag) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t ticks = GetTickCount64();
    return std::wstring(tag) + L"_" + std::to_wstring(GetCurrentProcessId()) +
           L"_" + std::to_wstring(ticks) + L"_" + std::to_wstring(seq);
}

struct ScopedTempDir {
    std::filesystem::path path;

    explicit ScopedTempDir(const wchar_t* tag) {
        path = std::filesystem::temp_directory_path() / (L"ff_smoke_" + UniqueToken(tag));
        std::filesystem::create_directories(path);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string PathToUtf8(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

ffprotocol::MftRecordV2 MakeMftV2(uint64_t frn, uint64_t parentFrn, const std::u16string& name,
                                  uint64_t sizeBytes, uint64_t allocBytes, uint32_t attrs = 0x20) {
    ffprotocol::MftRecordV2 r{};
    r.fixed.fileReferenceNumber = frn;
    r.fixed.parentFileReferenceNumber = parentFrn;
    r.fixed.creationTime = 100;
    r.fixed.lastModifiedTime = 200;
    r.fixed.lastAccessTime = 300;
    r.fixed.sizeBytes = sizeBytes;
    r.fixed.allocatedSizeBytes = allocBytes;
    r.fixed.fileAttributes = attrs;
    r.fileName = name;
    r.fixed.fileNameLengthChars = static_cast<uint16_t>(name.size());
    return r;
}

std::optional<std::map<std::wstring, ffprotocol::SnapshotDirectory>> ReadMappedSnapshotSection(
    const std::wstring& sectionName, uint64_t expectedGeneration) {
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, sectionName.c_str());
    if (mapping == nullptr) {
        return std::nullopt;
    }
    const auto* base = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    if (base == nullptr) {
        CloseHandle(mapping);
        return std::nullopt;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    const bool queried = VirtualQuery(base, &mbi, sizeof(mbi)) == sizeof(mbi);
    std::optional<std::map<std::wstring, ffprotocol::SnapshotDirectory>> parsed;
    if (queried && mbi.RegionSize >= sizeof(ffprotocol::SnapshotSharedHeader)) {
        ffprotocol::SnapshotSharedHeader header{};
        std::memcpy(&header, base, sizeof(header));
        if (ffprotocol::IsSnapshotFormatCompatible(header.formatVersion) &&
            header.generation == expectedGeneration &&
            header.payloadSizeBytes <= ffprotocol::kSnapshotMaximumPayloadBytes &&
            sizeof(header) + header.payloadSizeBytes <= mbi.RegionSize) {
            parsed = ffprotocol::ParseSnapshot(base + sizeof(header),
                                               static_cast<size_t>(header.payloadSizeBytes));
        }
    }

    UnmapViewOfFile(base);
    CloseHandle(mapping);
    return parsed;
}

std::optional<ffprotocol::StorageSnapshotPayload> ReadMappedStorageSnapshotSection(
    const std::wstring& sectionName, uint64_t expectedPayloadBytes) {
    if (expectedPayloadBytes == 0 || expectedPayloadBytes > ffprotocol::kStorageSnapshotMaxBytes) {
        return std::nullopt;
    }
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, sectionName.c_str());
    if (mapping == nullptr) {
        return std::nullopt;
    }
    const auto* base = static_cast<const uint8_t*>(
        MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(expectedPayloadBytes)));
    if (base == nullptr) {
        CloseHandle(mapping);
        return std::nullopt;
    }
    const auto parsed =
        ffprotocol::ParseStorageSnapshot(base, static_cast<size_t>(expectedPayloadBytes));
    UnmapViewOfFile(base);
    CloseHandle(mapping);
    return parsed;
}

// ---------------------------------------------------------------------------
// Smoke 1: On-disk SQLite WAL + IndexPipeline persistence, cold search, reconcile
// ---------------------------------------------------------------------------

FF_TEST(smoke_sqlite_wal_pipeline, PersistRebuildColdSearchAndReconcile) {
    ScopedTempDir tmp(L"wal");
    const std::string dbPath = PathToUtf8(tmp.path / L"index.db");

    ffindexstore::VolumeKey volKey{};
    volKey.volumeGuid = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                         0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01};
    volKey.serialNumber = 0x12345678;

    ffindexstore::VolumeRowId volId = 0;
    {
        ffengine::IndexPipeline pipeline;
        bool integrityFailed = false;
        FF_REQUIRE_TRUE(pipeline.Open(dbPath, &integrityFailed));
        FF_EXPECT_FALSE(integrityFailed);

        volId = pipeline.ResolveVolume(volKey);
        FF_REQUIRE_NE(volId, 0);

        ffprotocol::VolumeSetting setting{};
        setting.key = L"Z:\\";
        setting.enabled = true;
        pipeline.SetVolumeRules(volId, setting);

        // Initial MFT ingestion (commit-before-project).
        FF_REQUIRE_TRUE(pipeline.ApplyMftBatch(volId, {
            MakeMftV2(5, 5, u"Z:", 0, 0, 0x10),
            MakeMftV2(10, 5, u"Projects", 0, 0, 0x10),
            MakeMftV2(11, 10, u"QuarterlyBudget.xlsx", 2048, 4096),
            MakeMftV2(12, 10, u"StaleRemovedFile.tmp", 512, 4096),
        }));
        FF_REQUIRE_TRUE(pipeline.MarkScanComplete(volId));
        pipeline.Close();
    }

    // Reopen on disk, rebuild, evict volume to force durable WAL StoreReadSession cold search.
    {
        ffengine::IndexPipeline pipeline;
        bool integrityFailed = false;
        FF_REQUIRE_TRUE(pipeline.Open(dbPath, &integrityFailed));
        FF_EXPECT_FALSE(integrityFailed);

        ffprotocol::VolumeSetting setting{};
        setting.key = L"Z:\\";
        setting.enabled = true;
        pipeline.SetVolumeRules(volId, setting);

        size_t rebuiltVolumes = 0;
        pipeline.RebuildAll([&](ffindexstore::VolumeRowId id) {
            if (id == volId) ++rebuiltVolumes;
        });
        FF_EXPECT_EQ(rebuiltVolumes, size_t{1});

        // Unload from RAM projection to force real on-disk WAL StoreReadSession cold search.
        pipeline.UnloadVolumeFromProjection(volId);
        FF_REQUIRE_TRUE(pipeline.IsVolumeEvicted(volId));

        ffprotocol::IndexedSearchRequest req{};
        req.requestId = 1;
        req.scope = 3; // AllIndexedLocations
        req.sortField = 0; // Relevance
        req.maxResults = 50;
        req.query = L"budget";

        ffengine::IndexPipeline::SearchTimings timings{};
        const auto resp = pipeline.SearchIndexed(req, &timings);
        FF_EXPECT_EQ(resp.status, ffprotocol::IndexedSearchStatus::Completed);
        FF_EXPECT_TRUE(timings.coldSearchUsed);
        FF_REQUIRE_EQ(resp.candidates.size(), size_t{1});
        FF_EXPECT_EQ(resp.candidates[0].name, L"QuarterlyBudget.xlsx");
        FF_EXPECT_TRUE(resp.candidates[0].allocatedSizeKnown);
        FF_EXPECT_EQ(resp.candidates[0].allocatedSizeBytes, 4096u);

        // Reconciliation pass observes root + Projects + QuarterlyBudget, omitting StaleRemovedFile.
        pipeline.BeginReconciliationPass(volId);
        FF_REQUIRE_TRUE(pipeline.ApplyMftBatch(volId, {
            MakeMftV2(5, 5, u"Z:", 0, 0, 0x10),
            MakeMftV2(10, 5, u"Projects", 0, 0, 0x10),
            MakeMftV2(11, 10, u"QuarterlyBudget.xlsx", 2048, 4096),
        }));
        pipeline.FinishReconciliationPass(volId);

        ffprotocol::IndexedSearchRequest staleReq = req;
        staleReq.requestId = 2;
        staleReq.query = L"StaleRemovedFile";
        const auto staleResp = pipeline.SearchIndexed(staleReq);
        FF_EXPECT_EQ(staleResp.status, ffprotocol::IndexedSearchStatus::Completed);
        FF_EXPECT_TRUE(staleResp.candidates.empty());

        pipeline.Close();
    }
}

FF_TEST(smoke_sqlite_wal_pipeline, OrphanFrnResilienceReturnsValidMatches) {
    ScopedTempDir tmp(L"orphan");
    const std::string dbPath = PathToUtf8(tmp.path / L"index.db");

    ffindexstore::VolumeKey volKey{};
    volKey.volumeGuid = {0x21, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                         0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x02};
    volKey.serialNumber = 0x22334455;

    ffengine::IndexPipeline pipeline;
    bool integrityFailed = false;
    FF_REQUIRE_TRUE(pipeline.Open(dbPath, &integrityFailed));
    FF_EXPECT_FALSE(integrityFailed);

    const auto volId = pipeline.ResolveVolume(volKey);
    FF_REQUIRE_NE(volId, 0);

    ffprotocol::VolumeSetting setting{};
    setting.key = L"Z:\\";
    setting.enabled = true;
    pipeline.SetVolumeRules(volId, setting);

    // Valid subtree plus orphaned children whose parent FRNs do not exist.
    FF_REQUIRE_TRUE(pipeline.ApplyMftBatch(volId, {
        MakeMftV2(5, 5, u"Z:", 0, 0, 0x10),
        MakeMftV2(10, 5, u"ValidDir", 0, 0, 0x10),
        MakeMftV2(11, 10, u"orphan_target_good1.txt", 1024, 4096),
        MakeMftV2(12, 10, u"orphan_target_good2.txt", 2048, 4096),
        MakeMftV2(200, 999999, u"orphan_target_dangling.txt", 512, 4096),
        MakeMftV2(202, 888888, u"BrokenDir", 0, 0, 0x10),
        MakeMftV2(201, 202, u"orphan_target_chain.txt", 256, 4096),
    }));
    FF_REQUIRE_TRUE(pipeline.MarkScanComplete(volId));

    ffprotocol::IndexedSearchRequest req{};
    req.requestId = 1;
    req.scope = 3; // AllIndexedLocations
    req.sortField = 0; // Relevance
    req.maxResults = 50;
    req.query = L"orphan_target";

    // Hot projection search MUST return Completed with all valid matches (never Unavailable).
    const auto hotResp = pipeline.SearchIndexed(req);
    FF_EXPECT_EQ(hotResp.status, ffprotocol::IndexedSearchStatus::Completed);
    FF_REQUIRE_EQ(hotResp.candidates.size(), size_t{2});
    bool sawGood1 = false;
    bool sawGood2 = false;
    for (const auto& c : hotResp.candidates) {
        if (c.name == L"orphan_target_good1.txt") sawGood1 = true;
        if (c.name == L"orphan_target_good2.txt") sawGood2 = true;
    }
    FF_EXPECT_TRUE(sawGood1);
    FF_EXPECT_TRUE(sawGood2);

    // Cold durable WAL search MUST also skip orphans and return Completed with valid matches.
    pipeline.UnloadVolumeFromProjection(volId);
    FF_REQUIRE_TRUE(pipeline.IsVolumeEvicted(volId));
    ffengine::IndexPipeline::SearchTimings coldTimings{};
    req.requestId = 2;
    const auto coldResp = pipeline.SearchIndexed(req, &coldTimings);
    FF_EXPECT_EQ(coldResp.status, ffprotocol::IndexedSearchStatus::Completed);
    FF_EXPECT_TRUE(coldTimings.coldSearchUsed);
    FF_REQUIRE_EQ(coldResp.candidates.size(), size_t{2});

    pipeline.Close();
}

FF_TEST(smoke_sqlite_wal_pipeline, BfsSnapshotExportKeepsShallowDirectories) {
    ScopedTempDir tmp(L"bfs");
    const std::string dbPath = PathToUtf8(tmp.path / L"index.db");

    ffindexstore::VolumeKey volKey{};
    volKey.volumeGuid = {0x31, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                         0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x03};
    volKey.serialNumber = 0x33445566;

    ffengine::IndexPipeline pipeline;
    bool integrityFailed = false;
    FF_REQUIRE_TRUE(pipeline.Open(dbPath, &integrityFailed));
    FF_EXPECT_FALSE(integrityFailed);

    const auto volId = pipeline.ResolveVolume(volKey);
    FF_REQUIRE_NE(volId, 0);

    // Deep lexicographically earlier chain C:\A\b\c\d\e\f alongside shallow top-level dirs.
    FF_REQUIRE_TRUE(pipeline.ApplyMftBatch(volId, {
        MakeMftV2(5, 5, u"C:", 0, 0, 0x10),
        MakeMftV2(10, 5, u"A", 0, 0, 0x10),
        MakeMftV2(11, 10, u"b", 0, 0, 0x10),
        MakeMftV2(12, 11, u"c", 0, 0, 0x10),
        MakeMftV2(13, 12, u"d", 0, 0, 0x10),
        MakeMftV2(14, 13, u"e", 0, 0, 0x10),
        MakeMftV2(15, 14, u"f", 0, 0, 0x10),
        MakeMftV2(16, 10, u"a1", 0, 0, 0x10),
        MakeMftV2(17, 16, u"a2", 0, 0, 0x10),
        MakeMftV2(20, 5, u"Users", 0, 0, 0x10),
        MakeMftV2(21, 5, u"Windows", 0, 0, 0x10),
    }));
    FF_REQUIRE_TRUE(pipeline.MarkScanComplete(volId));

    const auto verifyShallowCap4 = [](const ffprotocol::PooledSnapshotMap& snap) {
        FF_REQUIRE_EQ(snap.size(), size_t{4});
        FF_EXPECT_EQ(snap.count(L"C:"), size_t{1});
        FF_EXPECT_EQ(snap.count(L"C:\\A"), size_t{1});
        FF_EXPECT_EQ(snap.count(L"C:\\Users"), size_t{1});
        FF_EXPECT_EQ(snap.count(L"C:\\Windows"), size_t{1});
        FF_EXPECT_EQ(snap.count(L"C:\\A\\b"), size_t{0});
        FF_EXPECT_EQ(snap.count(L"C:\\A\\b\\c\\d\\e\\f"), size_t{0});
        FF_EXPECT_EQ(snap.count(L"C:\\A\\a1"), size_t{0});
    };

    // Hot projection BFS export.
    const auto hotExport = pipeline.ExportDirectorySnapshotBoundedPooled(volId, L"C:", 4);
    verifyShallowCap4(hotExport);

    // Cold WAL BFS frontier export (force volume to stay evicted during export).
    pipeline.SetProjectionMemoryBudget(128);
    pipeline.UnloadVolumeFromProjection(volId);
    FF_REQUIRE_TRUE(pipeline.IsVolumeEvicted(volId));
    const auto coldExport = pipeline.ExportDirectorySnapshotBoundedPooled(volId, L"C:", 4);
    verifyShallowCap4(coldExport);

    pipeline.Close();
}

FF_TEST(smoke_sqlite_wal_pipeline, SubtreeScopedSearchMatchesExactFolderAndRespectsExclusions) {
    ScopedTempDir tmp(L"subtree");
    const std::string dbPath = PathToUtf8(tmp.path / L"index.db");

    ffindexstore::VolumeKey volKey{};
    volKey.volumeGuid = {0x51, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                         0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x05};
    volKey.serialNumber = 0x55667788;

    ffengine::IndexPipeline pipeline;
    bool integrityFailed = false;
    FF_REQUIRE_TRUE(pipeline.Open(dbPath, &integrityFailed));
    FF_EXPECT_FALSE(integrityFailed);

    const auto volId = pipeline.ResolveVolume(volKey);
    FF_REQUIRE_NE(volId, 0);

    ffprotocol::VolumeSetting setting{};
    setting.key = L"Z:\\";
    setting.enabled = true;
    pipeline.SetVolumeRules(volId, setting);

    // Ingest a hierarchy containing direct children, nested/deep subfolders,
    // an excluded subtree, and component-boundary sibling folders.
    FF_REQUIRE_TRUE(pipeline.ApplyMftBatch(volId, {
        MakeMftV2(5, 5, u"Z:", 0, 0, 0x10),
        MakeMftV2(10, 5, u"Work", 0, 0, 0x10),
        MakeMftV2(11, 10, u"DirectMatch.txt", 1024, 4096),
        MakeMftV2(12, 10, u"OtherFile.log", 256, 4096),
        MakeMftV2(20, 10, u"Sub", 0, 0, 0x10),
        MakeMftV2(21, 20, u"NestedMatch.txt", 2048, 4096),
        MakeMftV2(22, 20, u"Deep", 0, 0, 0x10),
        MakeMftV2(23, 22, u"DeepMatch.txt", 4096, 4096),
        MakeMftV2(30, 10, u"Excluded", 0, 0, 0x10),
        MakeMftV2(31, 30, u"ExcludedMatch.txt", 512, 4096),
        MakeMftV2(40, 5, u"WorkSibling", 0, 0, 0x10),
        MakeMftV2(41, 40, u"SiblingMatch.txt", 768, 4096),
        MakeMftV2(50, 5, u"OtherRoot", 0, 0, 0x10),
        MakeMftV2(51, 50, u"OtherRootMatch.txt", 900, 4096),
    }));
    FF_REQUIRE_TRUE(pipeline.MarkScanComplete(volId));

    // Apply exclusion rule after ingestion so ExcludedMatch.txt remains resident
    // in Projection and must be filtered by the O(subtree) search rule check.
    setting.rules = {
        {L"Z:\\Work\\Excluded", false},
    };
    pipeline.SetVolumeRules(volId, setting);

    // 1) CurrentFolder (scope=0) on Z:\Work -> only DirectMatch.txt, examining only direct children.
    {
        ffprotocol::IndexedSearchRequest req{};
        req.requestId = 1;
        req.scope = 0; // CurrentFolder
        req.sortField = 0; // Relevance
        req.maxResults = 50;
        req.query = L"Match";
        req.scopePath = L"Z:\\Work";

        ffengine::IndexPipeline::SearchTimings timings{};
        const auto resp = pipeline.SearchIndexed(req, &timings);
        FF_EXPECT_EQ(resp.status, ffprotocol::IndexedSearchStatus::Completed);
        FF_REQUIRE_EQ(resp.candidates.size(), size_t{1});
        FF_EXPECT_EQ(resp.candidates[0].name, L"DirectMatch.txt");
        FF_EXPECT_EQ(resp.candidates[0].folder, L"Z:\\Work");
        FF_EXPECT_EQ(timings.projectionRowsExamined, size_t{4});
    }

    // 2) CurrentFolderAndSubfolders (scope=1) on Z:\Work -> exact 3 non-excluded descendants;
    //    excludes Z:\Work\Excluded, Z:\WorkSibling, and Z:\OtherRoot without scanning siblings.
    {
        ffprotocol::IndexedSearchRequest req{};
        req.requestId = 2;
        req.scope = 1; // CurrentFolderAndSubfolders
        req.sortField = 0; // Relevance
        req.maxResults = 50;
        req.query = L"Match";
        req.scopePath = L"Z:\\Work";

        ffengine::IndexPipeline::SearchTimings timings{};
        const auto resp = pipeline.SearchIndexed(req, &timings);
        FF_EXPECT_EQ(resp.status, ffprotocol::IndexedSearchStatus::Completed);
        FF_REQUIRE_EQ(resp.candidates.size(), size_t{3});
        FF_EXPECT_EQ(timings.projectionRowsExamined, size_t{8});

        std::unordered_map<std::wstring, std::wstring> found;
        for (const auto& c : resp.candidates) {
            found.emplace(c.name, c.folder);
        }
        FF_EXPECT_EQ(found.count(L"DirectMatch.txt"), size_t{1});
        FF_EXPECT_EQ(found[L"DirectMatch.txt"], L"Z:\\Work");
        FF_EXPECT_EQ(found.count(L"NestedMatch.txt"), size_t{1});
        FF_EXPECT_EQ(found[L"NestedMatch.txt"], L"Z:\\Work\\Sub");
        FF_EXPECT_EQ(found.count(L"DeepMatch.txt"), size_t{1});
        FF_EXPECT_EQ(found[L"DeepMatch.txt"], L"Z:\\Work\\Sub\\Deep");
        FF_EXPECT_EQ(found.count(L"ExcludedMatch.txt"), size_t{0});
        FF_EXPECT_EQ(found.count(L"SiblingMatch.txt"), size_t{0});
        FF_EXPECT_EQ(found.count(L"OtherRootMatch.txt"), size_t{0});
    }

    // 3) CurrentFolderAndSubfolders on deeper subfolder Z:\Work\Sub -> exact 2 matches, 3 rows examined.
    {
        ffprotocol::IndexedSearchRequest req{};
        req.requestId = 3;
        req.scope = 1; // CurrentFolderAndSubfolders
        req.sortField = 0;
        req.maxResults = 50;
        req.query = L"Match";
        req.scopePath = L"Z:\\Work\\Sub";

        ffengine::IndexPipeline::SearchTimings timings{};
        const auto resp = pipeline.SearchIndexed(req, &timings);
        FF_EXPECT_EQ(resp.status, ffprotocol::IndexedSearchStatus::Completed);
        FF_REQUIRE_EQ(resp.candidates.size(), size_t{2});
        FF_EXPECT_EQ(timings.projectionRowsExamined, size_t{3});
    }

    pipeline.Close();
}

// ---------------------------------------------------------------------------
// Smoke 2: Real Win32 Named-Pipe IPC framing, bounds rejection, squat rejection
// ---------------------------------------------------------------------------

FF_TEST(smoke_ipc_named_pipe, OverlappedRoundTripBoundsRejectionAndSquatGuard) {
    const std::wstring pipeName = L"\\\\.\\pipe\\FastFiles.Smoke." + UniqueToken(L"ipc");
    auto sd = ffsetup::BuildCurrentUserPipeSecurityDescriptor();
    FF_REQUIRE_TRUE(sd.has_value());

    std::atomic<int> validFramesReceived{0};
    std::atomic<int> invalidFramesRejected{0};

    ffipc::PipeListener listener;
    const bool started = listener.Start(pipeName, &sd->attributes, [&](HANDLE serverPipe) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        ffipc::ReceivedFrame frame{};
        const auto status = ffipc::ReadFrameOverlappedDetailed(
            serverPipe, listener.ShutdownEvent(), deadline, &frame);
        if (status == ffipc::FrameReadStatus::Success) {
            ++validFramesReceived;
            (void)ffipc::WriteFrameOverlapped(
                serverPipe, frame.header.messageType, frame.payload.data(),
                static_cast<uint32_t>(frame.payload.size()), listener.ShutdownEvent(), deadline);
        } else if (status == ffipc::FrameReadStatus::InvalidFrame) {
            ++invalidFramesRejected;
        }
        FlushFileBuffers(serverPipe);
        DisconnectNamedPipe(serverPipe);
        CloseHandle(serverPipe);
    });
    FF_REQUIRE_TRUE(started);

    // Pipe-name squatting MUST fail loudly via FILE_FLAG_FIRST_PIPE_INSTANCE.
    ffipc::PipeListener squatter;
    FF_EXPECT_FALSE(squatter.Start(pipeName, &sd->attributes, [](HANDLE h) { CloseHandle(h); }));

    const auto connectClient = [&]() -> HANDLE {
        return CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    };

    // 1) Valid framed echo round-trip.
    {
        HANDLE client = connectClient();
        FF_REQUIRE_NE(client, INVALID_HANDLE_VALUE);
        const std::vector<uint8_t> payload = {0x10, 0x20, 0x30, 0x40};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        FF_REQUIRE_TRUE(ffipc::WriteFrameOverlapped(
            client, 12 /* Heartbeat */, payload.data(), static_cast<uint32_t>(payload.size()), deadline));
        const auto reply = ffipc::ReadFrameOverlapped(client, deadline);
        FF_REQUIRE_TRUE(reply.has_value());
        FF_EXPECT_EQ(reply->header.messageType, uint16_t{12});
        FF_EXPECT_TRUE(reply->payload == payload);
        CloseHandle(client);
    }

    // 2) Oversized frame header (> kMaxFrameSize) rejected before payload allocation.
    {
        HANDLE client = connectClient();
        FF_REQUIRE_NE(client, INVALID_HANDLE_VALUE);
        ffprotocol::FrameHeader badHeader{ffprotocol::kMaxFrameSize + 1, ffprotocol::kCurrentStructVersion, 12};
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD written = 0;
        const BOOL ok = WriteFile(client, &badHeader, sizeof(badHeader), &written, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            (void)WaitForSingleObject(ov.hEvent, 2000);
            (void)GetOverlappedResult(client, &ov, &written, FALSE);
        }
        CloseHandle(ov.hEvent);
        // Wait for the server to reject the frame and close the pipe (no reply echoed).
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        const auto noReply = ffipc::ReadFrameOverlapped(client, deadline);
        FF_EXPECT_FALSE(noReply.has_value());
        CloseHandle(client);
    }

    listener.Stop();
    FF_EXPECT_EQ(validFramesReceived.load(), 1);
    FF_EXPECT_EQ(invalidFramesRejected.load(), 1);
}

// ---------------------------------------------------------------------------
// Smoke 3: Real SnapshotPublisher generation-named kernel file mapping
// ---------------------------------------------------------------------------

FF_TEST(smoke_snapshot_section, StartPublishesValidGenerationAndUpdatesMonotonically) {
    DWORD sessionId = 0;
    FF_REQUIRE_TRUE(ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) != FALSE);
    const std::wstring prefixOverride = L"Local\\FastFiles.SmokeSnap." + UniqueToken(L"snap");

    ffengine::SnapshotPublisher publisher;
    FF_REQUIRE_TRUE(publisher.Start(sessionId, prefixOverride));
    FF_EXPECT_EQ(publisher.CurrentGeneration(), ffengine::SnapshotPublisher::kFirstGeneration);

    // First generation published by Start() must be readable and parseable (empty snapshot).
    const auto gen1 = ReadMappedSnapshotSection(publisher.CurrentSectionName(),
                                                ffengine::SnapshotPublisher::kFirstGeneration);
    FF_REQUIRE_TRUE(gen1.has_value());
    FF_EXPECT_TRUE(gen1->empty());

    // Publish populated pooled snapshot -> monotonic generation increment and exact read-back.
    ffprotocol::PooledSnapshotMap model;
    ffprotocol::PooledSnapshotDirectoryBuilder builder;
    builder.SetStatus(ffprotocol::DirectoryEnumerationStatus::Success);
    builder.AddEntry(std::wstring_view(L"alpha.txt"), false, 512, 4096, true, 0x20, 1, 2, 0, 0, 0, 0, 0);
    model.emplace(L"C:\\SmokeDir", std::move(builder).Build());

    const uint64_t gen2Id = publisher.Publish(model);
    FF_REQUIRE_EQ(gen2Id, ffengine::SnapshotPublisher::kFirstGeneration + 1);
    const auto gen2 = ReadMappedSnapshotSection(publisher.CurrentSectionName(), gen2Id);
    FF_REQUIRE_TRUE(gen2.has_value());
    FF_REQUIRE_EQ(gen2->count(L"C:\\SmokeDir"), size_t{1});
    FF_REQUIRE_EQ(gen2->at(L"C:\\SmokeDir").entries.size(), size_t{1});
    FF_EXPECT_EQ(gen2->at(L"C:\\SmokeDir").entries[0].name, L"alpha.txt");
    FF_EXPECT_EQ(gen2->at(L"C:\\SmokeDir").entries[0].sizeBytes, 512u);

    publisher.Stop();
}

// ---------------------------------------------------------------------------
// Smoke 4: End-to-end UiServer degraded browsing over real FS + pipe + snapshot
// ---------------------------------------------------------------------------

FF_TEST(smoke_uiserver_degraded_e2e, SubscribeRequestDirectoryAndReadMappedSnapshot) {
    ScopedTempDir tmp(L"degraded");
    {
        std::ofstream f(tmp.path / L"hello.txt", std::ios::binary);
        f << "FastFiles smoke payload";
    }
    std::filesystem::create_directory(tmp.path / L"SubDir");

    // Verify direct degraded enumeration first.
    const std::wstring targetDir = tmp.path.wstring();
    const auto directEnum = ffengine::EnumerateDirectoryDegraded(targetDir);
    FF_REQUIRE_EQ(directEnum.status, ffengine::EnumerationStatus::Success);
    FF_EXPECT_EQ(directEnum.entries.size(), size_t{2});

    DWORD sessionId = 0;
    FF_REQUIRE_TRUE(ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) != FALSE);

    const std::wstring pipeName = L"\\\\.\\pipe\\FastFiles.SmokeUi." + UniqueToken(L"ui");
    const std::wstring snapPrefix = L"Local\\FastFiles.SmokeUiSnap." + UniqueToken(L"uisnap");

    ffengine::UiServer server;
    ffengine::UiServer::StartOptions opts{pipeName, snapPrefix};
    FF_REQUIRE_TRUE(server.Start(sessionId, opts));

    HANDLE client = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    FF_REQUIRE_NE(client, INVALID_HANDLE_VALUE);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    FF_REQUIRE_TRUE(ffipc::WriteFrameOverlapped(
        client, static_cast<uint16_t>(ffprotocol::UiMessageType::Subscribe), nullptr, 0, deadline));

    // Receive SubscribeAck and extract the snapshot section prefix.
    const auto ackFrame = ffipc::ReadFrameOverlapped(client, deadline);
    FF_REQUIRE_TRUE(ackFrame.has_value());
    FF_REQUIRE_EQ(ackFrame->header.messageType,
                  static_cast<uint16_t>(ffprotocol::UiMessageType::SubscribeAck));
    FF_REQUIRE_TRUE(ackFrame->payload.size() >= sizeof(ffprotocol::SubscribeAckPayload));

    ffprotocol::SubscribeAckPayload ack{};
    std::memcpy(&ack, ackFrame->payload.data(), sizeof(ack));
    FF_REQUIRE_NE(ack.generationId, 0u);
    const std::wstring sectionPrefix(
        reinterpret_cast<const wchar_t*>(ackFrame->payload.data() + sizeof(ack)),
        ack.sectionNameLengthChars);

    // Send RequestDirectory for our real temporary directory.
    std::vector<uint8_t> reqPayload(sizeof(ffprotocol::RequestDirectoryHeader) +
                                    targetDir.size() * sizeof(wchar_t));
    ffprotocol::RequestDirectoryHeader reqHdr{static_cast<uint16_t>(targetDir.size())};
    std::memcpy(reqPayload.data(), &reqHdr, sizeof(reqHdr));
    std::memcpy(reqPayload.data() + sizeof(reqHdr), targetDir.data(), targetDir.size() * sizeof(wchar_t));
    FF_REQUIRE_TRUE(ffipc::WriteFrameOverlapped(
        client, static_cast<uint16_t>(ffprotocol::UiMessageType::RequestDirectory),
        reqPayload.data(), static_cast<uint32_t>(reqPayload.size()), deadline));

    // Read frames until NewGeneration arrives (skipping initial EngineStatus).
    uint64_t newGen = 0;
    for (int i = 0; i < 8 && newGen == 0; ++i) {
        const auto msg = ffipc::ReadFrameOverlapped(client, deadline);
        FF_REQUIRE_TRUE(msg.has_value());
        if (msg->header.messageType == static_cast<uint16_t>(ffprotocol::UiMessageType::NewGeneration)) {
            FF_REQUIRE_EQ(msg->payload.size(), sizeof(ffprotocol::NewGenerationPayload));
            ffprotocol::NewGenerationPayload genPayload{};
            std::memcpy(&genPayload, msg->payload.data(), sizeof(genPayload));
            newGen = genPayload.generationId;
        }
    }
    FF_REQUIRE_TRUE(newGen > ack.generationId);

    // Map the published generation directly (zero IPC per read) and verify real files!
    const std::wstring genSection = sectionPrefix + L"." + std::to_wstring(newGen);
    const auto snapshot = ReadMappedSnapshotSection(genSection, newGen);
    FF_REQUIRE_TRUE(snapshot.has_value());

    bool foundTarget = false;
    for (const auto& [dirPath, dirListing] : *snapshot) {
        if (ffprotocol::WindowsPathEqual(dirPath, targetDir)) {
            foundTarget = true;
            FF_EXPECT_EQ(dirListing.status, ffprotocol::DirectoryEnumerationStatus::Success);
            FF_EXPECT_EQ(dirListing.entries.size(), size_t{2});
            bool foundHello = false;
            bool foundSub = false;
            for (const auto& entry : dirListing.entries) {
                if (entry.name == L"hello.txt" && !entry.isDirectory && entry.sizeBytes == 23) {
                    foundHello = true;
                } else if (entry.name == L"SubDir" && entry.isDirectory) {
                    foundSub = true;
                }
            }
            FF_EXPECT_TRUE(foundHello);
            FF_EXPECT_TRUE(foundSub);
        }
    }
    FF_EXPECT_TRUE(foundTarget);

    CloseHandle(client);
    server.Stop();
}

FF_TEST(smoke_uiserver_degraded_e2e, BroadIndexedSearchTruncatesCleanlyWithinWireFrameBudget) {
    ScopedTempDir tmp(L"wirebudget");
    const std::string dbPath = PathToUtf8(tmp.path / L"index.db");

    ffindexstore::VolumeKey volKey{};
    volKey.volumeGuid = {0x41, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                         0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x04};
    volKey.serialNumber = 0x44556677;

    ffengine::IndexPipeline pipeline;
    bool integrityFailed = false;
    FF_REQUIRE_TRUE(pipeline.Open(dbPath, &integrityFailed));
    FF_EXPECT_FALSE(integrityFailed);

    const auto volId = pipeline.ResolveVolume(volKey);
    FF_REQUIRE_NE(volId, 0);

    ffprotocol::VolumeSetting setting{};
    setting.key = L"Z:\\";
    setting.enabled = true;
    pipeline.SetVolumeRules(volId, setting);

    // Populate >4,000 entries matching 1-char query "a" with realistic folder +
    // filename lengths so the ranked 4,096-candidate set exceeds the 1 MiB wire frame.
    std::vector<ffprotocol::MftRecordV2> batch;
    batch.reserve(4206);
    batch.push_back(MakeMftV2(5, 5, u"Z:", 0, 0, 0x10));
    batch.push_back(MakeMftV2(10, 5, u"Workspace", 0, 0, 0x10));
    batch.push_back(MakeMftV2(11, 10, u"FastFilesRegression", 0, 0, 0x10));
    batch.push_back(MakeMftV2(12, 11, u"WireFrameBudgetDirectory", 0, 0, 0x10));
    batch.push_back(MakeMftV2(13, 12, u"NestedLevelOne", 0, 0, 0x10));
    batch.push_back(MakeMftV2(14, 13, u"NestedLevelTwo", 0, 0, 0x10));

    for (uint32_t i = 0; i < 4200; ++i) {
        std::u16string name = u"alpha_wire_budget_candidate_entry_";
        name.push_back(static_cast<char16_t>(u'0' + (i / 1000) % 10));
        name.push_back(static_cast<char16_t>(u'0' + (i / 100) % 10));
        name.push_back(static_cast<char16_t>(u'0' + (i / 10) % 10));
        name.push_back(static_cast<char16_t>(u'0' + i % 10));
        name.append(u".dat");
        batch.push_back(MakeMftV2(1000u + i, 14, name, 4096u + i, 8192u));
    }
    FF_REQUIRE_TRUE(pipeline.ApplyMftBatch(volId, batch));
    FF_REQUIRE_TRUE(pipeline.MarkScanComplete(volId));

    DWORD sessionId = 0;
    FF_REQUIRE_TRUE(ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) != FALSE);

    const std::wstring pipeName = L"\\\\.\\pipe\\FastFiles.SmokeBudget." + UniqueToken(L"budget");
    const std::wstring snapPrefix = L"Local\\FastFiles.SmokeBudgetSnap." + UniqueToken(L"bsnap");

    ffengine::UiServer server;
    server.onRequestIndexedSearch = [&](const ffprotocol::IndexedSearchRequest& req,
                                        const ffengine::UiServer::SearchCancellation& cancel) {
        return pipeline.SearchIndexed(req, nullptr, cancel);
    };
    ffengine::UiServer::StartOptions opts{pipeName, snapPrefix};
    FF_REQUIRE_TRUE(server.Start(sessionId, opts));

    HANDLE client = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    FF_REQUIRE_NE(client, INVALID_HANDLE_VALUE);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    FF_REQUIRE_TRUE(ffipc::WriteFrameOverlapped(
        client, static_cast<uint16_t>(ffprotocol::UiMessageType::Subscribe), nullptr, 0, deadline));

    const auto ackFrame = ffipc::ReadFrameOverlapped(client, deadline);
    FF_REQUIRE_TRUE(ackFrame.has_value());
    FF_REQUIRE_EQ(ackFrame->header.messageType,
                  static_cast<uint16_t>(ffprotocol::UiMessageType::SubscribeAck));

    ffprotocol::IndexedSearchRequest searchReq{};
    searchReq.requestId = 42;
    searchReq.scope = 3; // AllIndexedLocations
    searchReq.sortField = 0; // Relevance
    searchReq.descending = false;
    searchReq.maxResults = ffprotocol::kMaxIndexedSearchResultCount;
    searchReq.query = L"a";

    const auto reqPayload = ffprotocol::SerializeIndexedSearchRequest(searchReq);
    FF_REQUIRE_FALSE(reqPayload.empty());
    FF_REQUIRE_TRUE(ffipc::WriteFrameOverlapped(
        client, static_cast<uint16_t>(ffprotocol::UiMessageType::RequestIndexedSearch),
        reqPayload.data(), static_cast<uint32_t>(reqPayload.size()), deadline));

    std::optional<ffipc::ReceivedFrame> resultFrame;
    for (int i = 0; i < 16 && !resultFrame.has_value(); ++i) {
        const auto msg = ffipc::ReadFrameOverlapped(client, deadline);
        FF_REQUIRE_TRUE(msg.has_value());
        if (msg->header.messageType ==
            static_cast<uint16_t>(ffprotocol::UiMessageType::IndexedSearchResultV2)) {
            resultFrame = msg;
        }
    }
    FF_REQUIRE_TRUE(resultFrame.has_value());
    FF_EXPECT_TRUE(resultFrame->payload.size() + sizeof(ffprotocol::FrameHeader) <=
                   ffprotocol::kMaxFrameSize);

    const auto parsed = ffprotocol::ParseIndexedSearchResponseV2(
        resultFrame->payload.data(), resultFrame->payload.size());
    FF_REQUIRE_TRUE(parsed.has_value());
    FF_EXPECT_EQ(parsed->requestId, 42u);
    FF_EXPECT_EQ(parsed->status, ffprotocol::IndexedSearchStatus::Completed);
    FF_EXPECT_TRUE(parsed->truncated);
    FF_EXPECT_TRUE(!parsed->candidates.empty());
    FF_EXPECT_TRUE(parsed->candidates.size() < ffprotocol::kMaxIndexedSearchResultCount);

    CloseHandle(client);
    server.Stop();
    pipeline.Close();
}

FF_TEST(smoke_uiserver_degraded_e2e, StorageSnapshotExportOverNamedPipeAndSharedMemoryRoundTrip) {
    ScopedTempDir tmp(L"storsnap");
    const std::string dbPath = PathToUtf8(tmp.path / L"index.db");

    ffindexstore::VolumeKey volKey{};
    volKey.volumeGuid = {0x61, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                         0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x06};
    volKey.serialNumber = 0x66778899;

    ffengine::IndexPipeline pipeline;
    bool integrityFailed = false;
    FF_REQUIRE_TRUE(pipeline.Open(dbPath, &integrityFailed));
    FF_EXPECT_FALSE(integrityFailed);

    const auto volId = pipeline.ResolveVolume(volKey);
    FF_REQUIRE_NE(volId, 0);

    ffprotocol::VolumeSetting setting{};
    setting.key = L"Z:\\";
    setting.enabled = true;
    pipeline.SetVolumeRules(volId, setting);

    constexpr uint32_t kAttrCompressed = 0x00000800u;
    constexpr uint32_t kAttrRecallOnDataAccess = 0x00400000u;
    FF_REQUIRE_TRUE(pipeline.ApplyMftBatch(volId, {
        MakeMftV2(5, 5, u"Z:", 0, 0, 0x10),
        MakeMftV2(10, 5, u"Docs", 0, 0, 0x10),
        MakeMftV2(11, 10, u"report.pdf", 12345, 16384, 0x20),
        MakeMftV2(12, 10, u"cloud.bin", 50000, 0, 0x20u | kAttrRecallOnDataAccess),
        MakeMftV2(13, 10, u"Nested", 0, 0, 0x10),
        MakeMftV2(14, 13, u"archive.zip", 8192, 4096, 0x20u | kAttrCompressed),
        MakeMftV2(20, 5, u"Ignored", 0, 0, 0x10),
        MakeMftV2(21, 20, u"secret.dat", 999, 4096, 0x20),
    }));
    FF_REQUIRE_TRUE(pipeline.MarkScanComplete(volId));

    // Add exclusion rule after ingest to verify ExportStorageSnapshot honors volume rules too.
    setting.rules = {
        {L"Z:\\Ignored", false},
    };
    pipeline.SetVolumeRules(volId, setting);

    DWORD sessionId = 0;
    FF_REQUIRE_TRUE(ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) != FALSE);

    const std::wstring pipeName = L"\\\\.\\pipe\\FastFiles.SmokeStorSnap." + UniqueToken(L"ss");
    const std::wstring snapPrefix = L"Local\\FastFiles.SmokeStorSnapDir." + UniqueToken(L"ssd");

    ffengine::UiServer server;
    server.onRequestStorageSnapshot = [&](const std::wstring& scopePath) {
        return pipeline.ExportStorageSnapshot(scopePath);
    };
    ffengine::UiServer::StartOptions opts{pipeName, snapPrefix};
    FF_REQUIRE_TRUE(server.Start(sessionId, opts));

    HANDLE client = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    FF_REQUIRE_NE(client, INVALID_HANDLE_VALUE);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    FF_REQUIRE_TRUE(ffipc::WriteFrameOverlapped(
        client, static_cast<uint16_t>(ffprotocol::UiMessageType::Subscribe), nullptr, 0, deadline));
    const auto ackFrame = ffipc::ReadFrameOverlapped(client, deadline);
    FF_REQUIRE_TRUE(ackFrame.has_value());
    FF_REQUIRE_EQ(ackFrame->header.messageType,
                  static_cast<uint16_t>(ffprotocol::UiMessageType::SubscribeAck));

    const auto sendAndReadStorageReady =
        [&](uint64_t requestId, const std::wstring& scopePath)
            -> std::optional<ffprotocol::StorageSnapshotReady> {
        const auto reqPayload = ffprotocol::SerializeRequestStorageSnapshot({requestId, scopePath});
        FF_REQUIRE_FALSE(reqPayload.empty());
        FF_REQUIRE_TRUE(ffipc::WriteFrameOverlapped(
            client, static_cast<uint16_t>(ffprotocol::UiMessageType::RequestStorageSnapshot),
            reqPayload.data(), static_cast<uint32_t>(reqPayload.size()), deadline));

        for (int i = 0; i < 16; ++i) {
            const auto msg = ffipc::ReadFrameOverlapped(client, deadline);
            FF_REQUIRE_TRUE(msg.has_value());
            if (msg->header.messageType ==
                static_cast<uint16_t>(ffprotocol::UiMessageType::StorageSnapshotReady)) {
                return ffprotocol::ParseStorageSnapshotReady(msg->payload.data(), msg->payload.size());
            }
        }
        return std::nullopt;
    };

    // 1) Subfolder export: Z:\Docs -> Ready + OpenFileMappingW(FILE_MAP_READ) -> ParseStorageSnapshot.
    {
        const auto ready = sendAndReadStorageReady(101, L"Z:\\Docs");
        FF_REQUIRE_TRUE(ready.has_value());
        FF_EXPECT_EQ(ready->requestId, 101u);
        FF_REQUIRE_EQ(ready->status, ffprotocol::StorageSnapshotStatus::Ready);
        FF_REQUIRE_TRUE(ready->payloadBytes > 0);
        FF_REQUIRE_FALSE(ready->sectionName.empty());

        const auto snap = ReadMappedStorageSnapshotSection(ready->sectionName, ready->payloadBytes);
        FF_REQUIRE_TRUE(snap.has_value());
        FF_EXPECT_EQ(snap->rootPath, L"Z:\\Docs");
        FF_EXPECT_FALSE(snap->isPartial);
        FF_REQUIRE_EQ(snap->nodes.size(), size_t{5});

        std::unordered_map<std::wstring, uint32_t> idxByName;
        for (uint32_t i = 0; i < static_cast<uint32_t>(snap->nodes.size()); ++i) {
            const auto& n = snap->nodes[i];
            std::wstring name(snap->namePool.data() + n.nameOffset, n.nameLen);
            idxByName.emplace(std::move(name), i);
        }

        FF_REQUIRE_EQ(idxByName.count(L"Docs"), size_t{1});
        FF_REQUIRE_EQ(idxByName.count(L"report.pdf"), size_t{1});
        FF_REQUIRE_EQ(idxByName.count(L"cloud.bin"), size_t{1});
        FF_REQUIRE_EQ(idxByName.count(L"Nested"), size_t{1});
        FF_REQUIRE_EQ(idxByName.count(L"archive.zip"), size_t{1});

        const auto& rootNode = snap->nodes[idxByName[L"Docs"]];
        FF_EXPECT_EQ(idxByName[L"Docs"], 0u);
        FF_EXPECT_EQ(rootNode.parentIdx, UINT32_MAX);
        FF_EXPECT_TRUE((rootNode.flags & ffprotocol::kStorageSnapFlagDir) != 0);

        const auto& reportNode = snap->nodes[idxByName[L"report.pdf"]];
        FF_EXPECT_EQ(reportNode.parentIdx, 0u);
        FF_EXPECT_EQ(reportNode.logicalBytes, 12345u);
        FF_EXPECT_EQ(reportNode.allocatedBytes, 16384u);
        FF_EXPECT_TRUE((reportNode.flags & ffprotocol::kStorageSnapFlagAllocatedKnown) != 0);

        const auto& cloudNode = snap->nodes[idxByName[L"cloud.bin"]];
        FF_EXPECT_EQ(cloudNode.parentIdx, 0u);
        FF_EXPECT_EQ(cloudNode.logicalBytes, 50000u);
        FF_EXPECT_TRUE((cloudNode.flags & ffprotocol::kStorageSnapFlagCloudPlaceholder) != 0);

        const uint32_t nestedIdx = idxByName[L"Nested"];
        const auto& archiveNode = snap->nodes[idxByName[L"archive.zip"]];
        FF_EXPECT_EQ(archiveNode.parentIdx, nestedIdx);
        FF_EXPECT_EQ(archiveNode.logicalBytes, 8192u);
        FF_EXPECT_EQ(archiveNode.allocatedBytes, 4096u);
        FF_EXPECT_TRUE((archiveNode.flags & ffprotocol::kStorageSnapFlagSparseOrCompressed) != 0);
    }

    // 2) Volume root export: Z:\ excludes Z:\Ignored per VolumeSetting rules.
    {
        const auto ready = sendAndReadStorageReady(102, L"Z:\\");
        FF_REQUIRE_TRUE(ready.has_value());
        FF_EXPECT_EQ(ready->requestId, 102u);
        FF_REQUIRE_EQ(ready->status, ffprotocol::StorageSnapshotStatus::Ready);

        const auto snap = ReadMappedStorageSnapshotSection(ready->sectionName, ready->payloadBytes);
        FF_REQUIRE_TRUE(snap.has_value());
        FF_EXPECT_EQ(snap->rootPath, L"Z:\\");
        FF_REQUIRE_EQ(snap->nodes.size(), size_t{6}); // Z:\, Docs, report.pdf, cloud.bin, Nested, archive.zip
        for (const auto& n : snap->nodes) {
            const std::wstring name(snap->namePool.data() + n.nameOffset, n.nameLen);
            FF_EXPECT_NE(name, L"Ignored");
            FF_EXPECT_NE(name, L"secret.dat");
        }
    }

    // 3) Unindexed volume request returns NotIndexed with zero payload and empty section name.
    {
        const auto ready = sendAndReadStorageReady(103, L"Y:\\Missing");
        FF_REQUIRE_TRUE(ready.has_value());
        FF_EXPECT_EQ(ready->requestId, 103u);
        FF_EXPECT_EQ(ready->status, ffprotocol::StorageSnapshotStatus::NotIndexed);
        FF_EXPECT_EQ(ready->payloadBytes, 0u);
        FF_EXPECT_TRUE(ready->sectionName.empty());
    }

    CloseHandle(client);
    server.Stop();
    pipeline.Close();
}

} // namespace

FF_TEST_MAIN("tier2:milestone-smoke")
