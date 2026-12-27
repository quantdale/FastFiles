#include "TestHarness.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "ffsearch/History.h"
#include "ffsearch/Path.h"
#include "ffsearch/Query.h"
#include "ffsearch/Search.h"

namespace {

using namespace ffsearch;

Candidate MakeCandidate(std::wstring name, std::wstring folder, uint64_t sizeBytes,
                        uint64_t allocatedBytes, bool allocatedKnown, bool isDir = false,
                        uint64_t id = 1, uint64_t parentId = 0, int64_t volumeId = 1,
                        bool persistent = true) {
    Candidate c{};
    c.name = std::move(name);
    c.folder = std::move(folder);
    c.sizeBytes = sizeBytes;
    c.modifiedTime = 1000 + id;
    c.createdTime = 500 + id;
    c.isDirectory = isDir;
    c.volumeId = volumeId;
    c.id = id;
    c.parentId = parentId;
    c.persistentIndexed = persistent;
    c.allocatedSizeBytes = allocatedBytes;
    c.allocatedSizeKnown = allocatedKnown;
    return c;
}

CandidateView ToView(const Candidate& c, std::u16string& storage) {
    storage.assign(reinterpret_cast<const char16_t*>(c.name.data()), c.name.size());
    bool isAscii = true;
    bool isAsciiLower = true;
    for (char16_t ch : storage) {
        if (ch > 0x7F) {
            isAscii = false;
            isAsciiLower = false;
            break;
        }
        if (ch >= u'A' && ch <= u'Z') {
            isAsciiLower = false;
        }
    }
    CandidateView v{};
    v.name = storage;
    v.folder = c.folder;
    v.sizeBytes = c.sizeBytes;
    v.modifiedTime = c.modifiedTime;
    v.isDirectory = c.isDirectory;
    v.createdTime = c.createdTime;
    v.volumeId = c.volumeId;
    v.id = c.id;
    v.parentId = c.parentId;
    v.persistentIndexed = c.persistentIndexed;
    v.nameAsciiLower = isAsciiLower;
    v.allocatedSizeBytes = c.allocatedSizeBytes;
    v.allocatedSizeKnown = c.allocatedSizeKnown;
    v.nameIsAscii = isAscii;
    return v;
}

// ---------------------------------------------------------------------------
// Path helpers: drive, UNC, and extended-length spellings
// ---------------------------------------------------------------------------

FF_TEST(SearchPath, DriveUncAndExtendedLengthRoots) {
    FF_EXPECT_EQ(ParentPath(L"C:\\Users\\Alice\\file.txt"), L"C:\\Users\\Alice");
    FF_EXPECT_EQ(ParentPath(L"C:\\Users\\"), L"C:\\");
    FF_EXPECT_EQ(ParentPath(L"C:\\"), L"");
    FF_EXPECT_EQ(ParentPath(L"\\\\?\\C:\\"), L"");
    FF_EXPECT_EQ(ParentPath(L"\\\\?\\C:\\Dir\\Sub"), L"\\\\?\\C:\\Dir");
    FF_EXPECT_EQ(ParentPath(L"\\\\server\\share"), L"");
    FF_EXPECT_EQ(ParentPath(L"\\\\server\\share\\sub"), L"\\\\server\\share");
    FF_EXPECT_EQ(ParentPath(L"\\\\?\\UNC\\server\\share"), L"");
    FF_EXPECT_EQ(ParentPath(L"\\\\?\\UNC\\server\\share\\sub"), L"\\\\?\\UNC\\server\\share");

    FF_EXPECT_EQ(LeafName(L"C:\\Users\\Alice\\"), L"Alice");
    FF_EXPECT_EQ(LeafName(L"C:\\"), L"C:\\");
    FF_EXPECT_EQ(LeafName(L"\\\\server\\share"), L"\\\\server\\share");

    FF_EXPECT_TRUE(SameVolume(L"c:\\a\\b", L"\\\\?\\C:\\x\\y"));
    FF_EXPECT_FALSE(SameVolume(L"C:\\a", L"D:\\a"));
    FF_EXPECT_TRUE(SameVolume(L"\\\\Srv\\Share\\a", L"\\\\?\\UNC\\srv\\share\\b"));
    FF_EXPECT_EQ(VolumeId(L"c:\\foo"), VolumeId(L"\\\\?\\C:\\bar"));
}

// ---------------------------------------------------------------------------
// Query parsing, filters, negation, disjunction, and CandidateView parity
// ---------------------------------------------------------------------------

FF_TEST(SearchQuery, FiltersNegationOrBranchesAndViewParity) {
    const auto& reg = FilterRegistry::WithDefaults();

    const std::vector<Candidate> corpus = {
        MakeCandidate(L"DesignDoc.pdf", L"C:\\Work\\Specs", 2048, 4096, true, false, 1),
        MakeCandidate(L"EmptyKnown.txt", L"C:\\Work\\Notes", 0, 0, true, false, 2),
        MakeCandidate(L"UnknownAlloc.txt", L"C:\\Work\\Notes", 512, 0, false, false, 3),
        MakeCandidate(L"temp_cache.tmp", L"C:\\Work\\Build", 8192, 8192, true, false, 4),
        MakeCandidate(L"SubFolder", L"C:\\Work", 0, 0, true, true, 5),
        MakeCandidate(L"Caf\u00E9_Report.md", L"C:\\Work\\Docs", 1500, 4096, true, false, 6),
    };

    const auto checkParity = [&](std::wstring_view queryText, std::vector<uint64_t> expectedIds) {
        const Query q = ParseQuery(queryText, reg);
        std::vector<uint64_t> ownedIds;
        std::vector<uint64_t> viewIds;
        for (const auto& c : corpus) {
            std::u16string name16;
            const CandidateView v = ToView(c, name16);
            if (q.Matches(c)) ownedIds.push_back(c.id);
            if (q.MatchesView(v)) viewIds.push_back(c.id);
        }
        FF_EXPECT_TRUE(ownedIds == expectedIds);
        FF_EXPECT_TRUE(viewIds == expectedIds);
    };

    checkParity(L"ext:pdf size:>1kb", {1});
    checkParity(L"ext:txt !empty", {3});
    // ondisk: must NEVER match candidates whose allocatedSizeKnown is false (id=3).
    checkParity(L"ondisk:>=0", {1, 2, 4, 5, 6});
    checkParity(L"ondisk:0", {2, 5});
    checkParity(L"ondisk:4096..8192", {1, 4, 6});
    checkParity(L"is:folder", {5});
    checkParity(L"is:empty", {2});
    checkParity(L"design OR caf\u00E9", {1, 6});
    checkParity(L"folder:notes ext:txt", {2, 3});
    checkParity(L"temp* -ext:pdf", {4});

    // Unrecognized key & invalid filter diagnostics.
    const Query bad = ParseQuery(L"boguskey:123 size:notanumber", reg);
    FF_EXPECT_EQ(bad.unrecognizedKeys.size(), size_t{1});
    FF_EXPECT_EQ(bad.invalidFilters.size(), size_t{1});
}

FF_TEST(SearchQuery, AsciiFoldNeedleAndGlobEdgeCases) {
    // Exercise both short anchor path (<4 chars) and Boyer-Moore-Horspool (>=4 chars).
    const auto shortNeedle = PrepareAsciiFoldNeedle(L"xy");
    FF_EXPECT_TRUE(shortNeedle.ascii);
    FF_EXPECT_TRUE(AsciiFoldContains(L"abXY", shortNeedle));
    FF_EXPECT_FALSE(AsciiFoldContains(L"abX", shortNeedle));

    const auto longNeedle = PrepareAsciiFoldNeedle(L"RePoRt");
    FF_EXPECT_TRUE(longNeedle.ascii);
    FF_EXPECT_TRUE(AsciiFoldContains(L"2026_ANNUAL_report.pdf", longNeedle));
    FF_EXPECT_FALSE(AsciiFoldContains(L"2026_ANNUAL_repo.pdf", longNeedle));

    // Glob '?' matches a UTF-16 surrogate pair as one character.
    FF_EXPECT_TRUE(GlobMatches(L"a\U0001F4C4b", L"a?b"));
    FF_EXPECT_TRUE(GlobMatches(L"FastFilesEngine.exe", L"fast*engine.???"));
    FF_EXPECT_FALSE(GlobMatches(L"FastFilesEngine.exe", L"fast*svc.exe"));
}

// ---------------------------------------------------------------------------
// Search execution: scopes, match tiers, top-N heap, AdmitView, cancellation
// ---------------------------------------------------------------------------

FF_TEST(SearchExecution, ScopeComponentBoundaryAndMatchTierParity) {
    const auto& reg = FilterRegistry::WithDefaults();
    const std::vector<Candidate> candidates = {
        MakeCandidate(L"app.exe", L"C:\\App", 100, 4096, true, false, 1),
        MakeCandidate(L"app_config.json", L"C:\\App\\Sub", 100, 4096, true, false, 2),
        MakeCandidate(L"my_app_tool.bin", L"C:\\AppData", 100, 4096, true, false, 3),
        MakeCandidate(L"degraded_app.txt", L"C:\\App", 100, 0, false, false, 4, 0, 1, false),
    };

    // CurrentFolderAndSubfolders under C:\App must NOT bleed into C:\AppData.
    SearchRequest req{};
    req.query = ParseQuery(L"app", reg);
    req.scope = SearchScope::CurrentFolderAndSubfolders;
    req.scopePath = L"C:\\App";
    req.persistentOnly = true;
    const auto resp = ExecuteSearch(candidates, req);
    FF_REQUIRE_EQ(resp.results.size(), size_t{2});
    FF_EXPECT_EQ(resp.results[0].candidate.id, 1u); // Exact stem ("app")
    FF_EXPECT_EQ(resp.results[0].tier, MatchTier::Exact);
    FF_EXPECT_EQ(resp.results[1].candidate.id, 2u); // Prefix ("app_config")
    FF_EXPECT_EQ(resp.results[1].tier, MatchTier::Prefix);

    // MatchTier parity between ClassifyMatch and ClassifyMatchView (including empty term).
    for (const auto& c : candidates) {
        std::u16string name16;
        const CandidateView v = ToView(c, name16);
        FF_EXPECT_EQ(ClassifyMatch(c, L"app"), ClassifyMatchView(v.name, L"app"));
        FF_EXPECT_EQ(ClassifyMatch(c, L""), ClassifyMatchView(v.name, L""));
    }
}

FF_TEST(SearchExecution, TopNHeapOrderInvarianceUnknownAllocatedLastAndAdmitViewParity) {
    const auto& reg = FilterRegistry::WithDefaults();
    std::vector<Candidate> items = {
        MakeCandidate(L"item_a.dat", L"C:\\D", 500, 0, false, false, 1),     // unknown alloc
        MakeCandidate(L"item_b.dat", L"C:\\D", 100, 4096, true, false, 2),
        MakeCandidate(L"item_c.dat", L"C:\\D", 900, 0, true, false, 3),      // known 0
        MakeCandidate(L"item_d.dat", L"C:\\D", 300, 16384, true, false, 4),
        MakeCandidate(L"item_e.dat", L"C:\\D", 700, 8192, true, false, 5),
        MakeCandidate(L"item_f.dat", L"C:\\D", 200, 0, false, false, 6),     // unknown alloc
    };

    // In BOTH ascending and descending AllocatedSize sorts, unknown rows MUST sort AFTER known rows.
    for (bool desc : {false, true}) {
        SearchRequest fullReq{};
        fullReq.query = ParseQuery(L"item", reg);
        fullReq.sortField = SortField::AllocatedSize;
        fullReq.descending = desc;
        const auto fullResp = ExecuteSearch(items, fullReq);
        FF_REQUIRE_EQ(fullResp.results.size(), size_t{6});
        // First 4 are known; last 2 are unknown regardless of direction!
        for (size_t i = 0; i < 4; ++i) {
            FF_EXPECT_TRUE(fullResp.results[i].candidate.allocatedSizeKnown);
        }
        FF_EXPECT_FALSE(fullResp.results[4].candidate.allocatedSizeKnown);
        FF_EXPECT_FALSE(fullResp.results[5].candidate.allocatedSizeKnown);
        if (!desc) {
            FF_EXPECT_EQ(fullResp.results[0].candidate.allocatedSizeBytes, 0u);
            FF_EXPECT_EQ(fullResp.results[3].candidate.allocatedSizeBytes, 16384u);
        } else {
            FF_EXPECT_EQ(fullResp.results[0].candidate.allocatedSizeBytes, 16384u);
            FF_EXPECT_EQ(fullResp.results[3].candidate.allocatedSizeBytes, 0u);
        }

        // Bounded top-N (maxResults=3) must retain the BEST 3 regardless of input order,
        // and AdmitView must match ExecuteSearch identically.
        SearchRequest topReq = fullReq;
        topReq.maxResults = 3;
        const auto topForward = ExecuteSearch(items, topReq);
        std::vector<Candidate> reversed(items.rbegin(), items.rend());
        const auto topReverse = ExecuteSearch(reversed, topReq);

        FF_REQUIRE_EQ(topForward.results.size(), size_t{3});
        FF_REQUIRE_EQ(topReverse.results.size(), size_t{3});
        FF_EXPECT_TRUE(topForward.truncated);
        FF_EXPECT_TRUE(topReverse.truncated);

        SearchAccumulator acc(topReq);
        for (const auto& c : reversed) {
            std::u16string name16;
            const CandidateView v = ToView(c, name16);
            if (!topReq.query.MatchesView(v)) continue;
            if (!acc.AdmitView(v)) continue;
            FF_REQUIRE_TRUE(acc.AddViewMatched(c));
        }
        const auto accResp = acc.Finish();
        FF_REQUIRE_EQ(accResp.results.size(), size_t{3});
        FF_EXPECT_TRUE(accResp.truncated);

        for (size_t i = 0; i < 3; ++i) {
            FF_EXPECT_EQ(topForward.results[i].candidate.id, fullResp.results[i].candidate.id);
            FF_EXPECT_EQ(topReverse.results[i].candidate.id, fullResp.results[i].candidate.id);
            FF_EXPECT_EQ(accResp.results[i].candidate.id, fullResp.results[i].candidate.id);
        }
    }
}

FF_TEST(SearchExecution, CooperativeCancellationPathReconstructionAndHistory) {
    const auto& reg = FilterRegistry::WithDefaults();
    std::vector<Candidate> items;
    for (uint64_t i = 1; i <= 20; ++i) {
        items.push_back(MakeCandidate(L"match.txt", L"C:\\D", i, i, true, false, i));
    }

    SearchRequest req{};
    req.query = ParseQuery(L"match", reg);
    req.chunkSize = 4;
    size_t checks = 0;
    const auto cancelled = ExecuteSearch(items, req, [&]() {
        return ++checks >= 2;
    });
    FF_EXPECT_TRUE(cancelled.cancelled);
    FF_EXPECT_TRUE(cancelled.results.empty());
    FF_EXPECT_TRUE(cancelled.candidatesVisited < items.size());

    // ReconstructPath: complete chain and cycle termination.
    const std::vector<Candidate> tree = {
        MakeCandidate(L"C:", L"", 0, 0, true, true, 1, 1),
        MakeCandidate(L"Work", L"", 0, 0, true, true, 2, 1),
        MakeCandidate(L"Doc.txt", L"", 10, 10, true, false, 3, 2),
        MakeCandidate(L"CycleA", L"", 0, 0, true, true, 10, 11),
        MakeCandidate(L"CycleB", L"", 0, 0, true, true, 11, 10),
    };
    const auto okPath = ReconstructPath(tree, 2);
    FF_EXPECT_TRUE(okPath.complete);
    FF_REQUIRE_EQ(okPath.segments.size(), size_t{3});
    FF_EXPECT_EQ(okPath.segments[0], L"C:");
    FF_EXPECT_EQ(okPath.segments[2], L"Doc.txt");

    const auto cyclePath = ReconstructPath(tree, 3);
    FF_EXPECT_FALSE(cyclePath.complete);
    FF_EXPECT_NE(cyclePath.unresolvedParentId, 0u);

    // SearchHistory in-memory dedup-to-front, cap, and disable toggle.
    SearchHistory history(true);
    FF_EXPECT_TRUE(history.RecordQuery(L"alpha", 2));
    FF_EXPECT_TRUE(history.RecordQuery(L"beta", 2));
    FF_EXPECT_TRUE(history.RecordQuery(L"alpha", 2)); // promoted to front
    FF_REQUIRE_EQ(history.Queries().size(), size_t{2});
    FF_EXPECT_EQ(history.Queries()[0], L"alpha");
    FF_EXPECT_EQ(history.Queries()[1], L"beta");
    FF_EXPECT_TRUE(history.RecordQuery(L"gamma", 2)); // evicts beta
    FF_REQUIRE_EQ(history.Queries().size(), size_t{2});
    FF_EXPECT_EQ(history.Queries()[0], L"gamma");
    FF_EXPECT_EQ(history.Queries()[1], L"alpha");

    history.SetRecordingEnabled(false);
    FF_EXPECT_FALSE(history.RecordQuery(L"delta", 2));
    FF_EXPECT_EQ(history.Queries().size(), size_t{2});
}

// ---------------------------------------------------------------------------
// Phase 1 regression tests: query grammar, incomplete filter safety, paths,
// WordBoundary tier, InScope trailing slash, and noisy-path relevance ranking
// ---------------------------------------------------------------------------

FF_TEST(SearchQuery, MultiExtDmAliasSizeBucketsAndRanges) {
    const auto& reg = FilterRegistry::WithDefaults();

    const auto checkParity = [&](const std::vector<Candidate>& corpus,
                                 std::wstring_view queryText,
                                 const std::vector<uint64_t>& expectedIds) {
        const Query q = ParseQuery(queryText, reg);
        std::vector<uint64_t> ownedIds;
        std::vector<uint64_t> viewIds;
        for (const auto& c : corpus) {
            std::u16string name16;
            const CandidateView v = ToView(c, name16);
            if (q.Matches(c)) ownedIds.push_back(c.id);
            if (q.MatchesView(v)) viewIds.push_back(c.id);
        }
        FF_EXPECT_TRUE(ownedIds == expectedIds);
        FF_EXPECT_TRUE(viewIds == expectedIds);
    };

    // Multi-extension parsing: semicolons, commas, optional "*." and leading ".".
    const std::vector<Candidate> extCorpus = {
        MakeCandidate(L"clip.mp4", L"C:\\Media", 100, 4096, true, false, 1),
        MakeCandidate(L"movie.MKV", L"C:\\Media", 200, 4096, true, false, 2),
        MakeCandidate(L"intro.mov", L"C:\\Media", 300, 4096, true, false, 3),
        MakeCandidate(L"readme.txt", L"C:\\Media", 50, 4096, true, false, 4),
        MakeCandidate(L"sample.avi", L"C:\\Media", 400, 4096, true, false, 5),
    };
    checkParity(extCorpus, L"ext:mp4;*.mkv,.mov", {1, 2, 3});
    checkParity(extCorpus, L"!ext:mp4;*.mkv,.mov", {4, 5});

    // dm: date-modified alias (today, last7days, today..today).
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    const uint64_t nowFt = uli.QuadPart;
    constexpr uint64_t kDayTicks = 24ULL * 60 * 60 * 10'000'000;

    std::vector<Candidate> dateCorpus = {
        MakeCandidate(L"today.log", L"C:\\Logs", 100, 4096, true, false, 1),
        MakeCandidate(L"three_days.log", L"C:\\Logs", 100, 4096, true, false, 2),
        MakeCandidate(L"twenty_days.log", L"C:\\Logs", 100, 4096, true, false, 3),
    };
    dateCorpus[0].modifiedTime = nowFt;
    dateCorpus[1].modifiedTime = nowFt - 3ULL * kDayTicks;
    dateCorpus[2].modifiedTime = nowFt - 20ULL * kDayTicks;

    checkParity(dateCorpus, L"dm:today", {1});
    checkParity(dateCorpus, L"dm:today..today", {1});
    checkParity(dateCorpus, L"dm:last7days", {1, 2});
    checkParity(dateCorpus, L"!dm:today", {2, 3});

    // size: named buckets (empty, tiny, large, huge) and a..b ranges.
    constexpr uint64_t kKiB = 1024ULL;
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    const std::vector<Candidate> sizeCorpus = {
        MakeCandidate(L"s_empty.bin", L"C:\\S", 0, 0, true, false, 1),
        MakeCandidate(L"s_tiny.bin", L"C:\\S", 5ULL * kKiB, 8ULL * kKiB, true, false, 2),
        MakeCandidate(L"s_small.bin", L"C:\\S", 50ULL * kKiB, 52ULL * kKiB, true, false, 3),
        MakeCandidate(L"s_medium.bin", L"C:\\S", 512ULL * kKiB, 512ULL * kKiB, true, false, 4),
        MakeCandidate(L"s_large.bin", L"C:\\S", 4ULL * kMiB, 4ULL * kMiB, true, false, 5),
        MakeCandidate(L"s_huge.bin", L"C:\\S", 64ULL * kMiB, 64ULL * kMiB, true, false, 6),
        MakeCandidate(L"s_gigantic.bin", L"C:\\S", 200ULL * kMiB, 200ULL * kMiB, true, false, 7),
    };
    checkParity(sizeCorpus, L"size:empty", {1});
    checkParity(sizeCorpus, L"size:tiny", {2});
    checkParity(sizeCorpus, L"size:large", {5});
    checkParity(sizeCorpus, L"size:huge", {6});
    checkParity(sizeCorpus, L"size:1kb..1mb", {2, 3, 4});
    checkParity(sizeCorpus, L"size:4mb..64mb", {5, 6});
}

FF_TEST(SearchQuery, ShorthandsCategoryMacrosNegationAndIncompleteFilterSafety) {
    const auto& reg = FilterRegistry::WithDefaults();
    const std::vector<Candidate> corpus = {
        MakeCandidate(L"SrcDir", L"C:\\Repo", 0, 0, true, true, 1),
        MakeCandidate(L"demo.mp4", L"C:\\Media", 1024, 4096, true, false, 2),
        MakeCandidate(L"photo.PNG", L"C:\\Media", 2048, 4096, true, false, 3),
        MakeCandidate(L"spec.pdf", L"C:\\Docs", 3072, 4096, true, false, 4),
        MakeCandidate(L"SearchPanel.cpp", L"C:\\Repo\\src\\ui", 4096, 4096, true, false, 5),
        MakeCandidate(L"bundle.zip", L"C:\\Releases", 8192, 8192, true, false, 6),
        MakeCandidate(L"FastFiles.exe", L"C:\\Releases", 16384, 16384, true, false, 7),
    };

    const auto checkParity = [&](std::wstring_view queryText,
                                 const std::vector<uint64_t>& expectedIds) {
        const Query q = ParseQuery(queryText, reg);
        std::vector<uint64_t> ownedIds;
        std::vector<uint64_t> viewIds;
        for (const auto& c : corpus) {
            std::u16string name16;
            const CandidateView v = ToView(c, name16);
            if (q.Matches(c)) ownedIds.push_back(c.id);
            if (q.MatchesView(v)) viewIds.push_back(c.id);
        }
        FF_EXPECT_TRUE(ownedIds == expectedIds);
        FF_EXPECT_TRUE(viewIds == expectedIds);
    };

    // Shorthands: folder:, file:, dir:
    const Query bareFolderQ = ParseQuery(L"folder:", reg);
    FF_EXPECT_FALSE(bareFolderQ.requiresFolder);
    checkParity(L"folder:", {1});
    checkParity(L"dir:", {1});
    checkParity(L"dir:src", {1});
    checkParity(L"file:", {2, 3, 4, 5, 6, 7});
    checkParity(L"file:panel", {5});

    // Category macros: video:, pic:, doc:, code:, zip:, exe:
    checkParity(L"video:", {2});
    checkParity(L"pic:", {3});
    checkParity(L"doc:", {4});
    checkParity(L"code:", {5});
    checkParity(L"code:search", {5});
    checkParity(L"zip:", {6});
    checkParity(L"exe:", {7});

    // !negation over shorthands and category macros
    checkParity(L"!folder:", {2, 3, 4, 5, 6, 7});
    checkParity(L"!dir:", {2, 3, 4, 5, 6, 7});
    checkParity(L"!file:", {1});
    checkParity(L"!video: file:", {3, 4, 5, 6, 7});
    checkParity(L"file: !code: !exe:", {2, 3, 4, 6});

    // Incomplete filter safety: MUST produce 0 matches (never 100% of candidates!).
    for (std::wstring_view incomplete : {L"ext:", L"size:>", L"dm:", L"kind:", L"ext: OR size:>"}) {
        const Query q = ParseQuery(incomplete, reg);
        FF_EXPECT_FALSE(q.invalidFilters.empty());
        for (const auto& c : corpus) {
            std::u16string name16;
            const CandidateView v = ToView(c, name16);
            FF_EXPECT_FALSE(q.Matches(c));
            FF_EXPECT_FALSE(q.MatchesView(v));
        }
    }
}

FF_TEST(SearchQuery, BareDriveAndRelativePathTokens) {
    const auto& reg = FilterRegistry::WithDefaults();
    const std::vector<Candidate> corpus = {
        MakeCandidate(L"SearchPanel.cpp", L"C:\\Repo\\src\\ui", 4096, 4096, true, false, 1),
        MakeCandidate(L"SearchPanel.cpp", L"C:\\Repo\\src\\engine", 4096, 4096, true, false, 2),
        MakeCandidate(L"README.md", L"D:\\Repo\\src\\ui", 512, 4096, true, false, 3),
        MakeCandidate(L"Notes.txt", L"c:\\Users\\Alice", 256, 4096, true, false, 4),
    };

    const auto checkParity = [&](std::wstring_view queryText,
                                 const std::vector<uint64_t>& expectedIds) {
        const Query q = ParseQuery(queryText, reg);
        FF_EXPECT_TRUE(q.unrecognizedKeys.empty());
        FF_EXPECT_TRUE(q.requiresFolder);
        std::vector<uint64_t> ownedIds;
        std::vector<uint64_t> viewIds;
        for (const auto& c : corpus) {
            std::u16string name16;
            const CandidateView v = ToView(c, name16);
            if (q.Matches(c)) ownedIds.push_back(c.id);
            if (q.MatchesView(v)) viewIds.push_back(c.id);
        }
        FF_EXPECT_TRUE(ownedIds == expectedIds);
        FF_EXPECT_TRUE(viewIds == expectedIds);
    };

    checkParity(L"c:", {1, 2, 4});
    checkParity(L"d:", {3});
    checkParity(L"!c:", {3});
    checkParity(L"src\\ui\\SearchPanel", {1});
    checkParity(L"src/ui/SearchPanel", {1});
    checkParity(L"src/ui/README", {3});
}

FF_TEST(SearchExecution, WordBoundaryTierParityAndInScopeTrailingBackslash) {
    struct TierCase {
        const wchar_t* name;
        MatchTier expected;
    };
    const TierCase cases[] = {
        {L"engine.exe", MatchTier::Exact},
        {L"engine_core.cpp", MatchTier::Prefix},
        {L"fast_engine.cpp", MatchTier::WordBoundary},
        {L"fast-engine.cpp", MatchTier::WordBoundary},
        {L"fast engine.cpp", MatchTier::WordBoundary},
        {L"fast.engine.cpp", MatchTier::WordBoundary},
        {L"FastFilesEngine.exe", MatchTier::WordBoundary},
        {L"preengine.cpp", MatchTier::Substring},
        {L"MYENGINE.exe", MatchTier::Substring},
        {L"unrelated.txt", MatchTier::PathOnly},
    };
    for (const auto& tc : cases) {
        const Candidate c = MakeCandidate(tc.name, L"C:\\Work", 100, 4096, true, false, 1);
        std::u16string name16;
        const CandidateView v = ToView(c, name16);
        const MatchTier ownedTier = ClassifyMatch(c, L"engine");
        const MatchTier viewTier = ClassifyMatchView(v.name, L"engine");
        FF_EXPECT_EQ(ownedTier, tc.expected);
        FF_EXPECT_EQ(viewTier, tc.expected);
    }

    // InScope trailing backslash: "C:\Users\" matches "C:\Users" and subfolders
    // without bleeding into sibling prefix "C:\UsersBackup".
    const auto& reg = FilterRegistry::WithDefaults();
    const std::vector<Candidate> scopeCorpus = {
        MakeCandidate(L"a.txt", L"C:\\Users", 10, 4096, true, false, 1),
        MakeCandidate(L"b.txt", L"C:\\Users\\", 10, 4096, true, false, 2),
        MakeCandidate(L"c.txt", L"C:\\Users\\Alice", 10, 4096, true, false, 3),
        MakeCandidate(L"d.txt", L"C:\\UsersBackup", 10, 4096, true, false, 4),
        MakeCandidate(L"e.txt", L"C:\\", 10, 4096, true, false, 5),
    };

    SearchRequest curReq{};
    curReq.query = ParseQuery(L"ext:txt", reg);
    curReq.scope = SearchScope::CurrentFolder;
    curReq.scopePath = L"C:\\Users\\";
    const auto curResp = ExecuteSearch(scopeCorpus, curReq);
    FF_REQUIRE_EQ(curResp.results.size(), size_t{2});
    FF_EXPECT_EQ(curResp.results[0].candidate.id, 1u);
    FF_EXPECT_EQ(curResp.results[1].candidate.id, 2u);

    SearchRequest subReq = curReq;
    subReq.scope = SearchScope::CurrentFolderAndSubfolders;
    subReq.scopePath = L"C:\\Users\\";
    const auto subResp = ExecuteSearch(scopeCorpus, subReq);
    FF_REQUIRE_EQ(subResp.results.size(), size_t{3});
    FF_EXPECT_EQ(subResp.results[0].candidate.id, 1u);
    FF_EXPECT_EQ(subResp.results[1].candidate.id, 2u);
    FF_EXPECT_EQ(subResp.results[2].candidate.id, 3u);

    SearchRequest rootReq = curReq;
    rootReq.scope = SearchScope::CurrentFolder;
    rootReq.scopePath = L"C:\\";
    const auto rootResp = ExecuteSearch(scopeCorpus, rootReq);
    FF_REQUIRE_EQ(rootResp.results.size(), size_t{1});
    FF_EXPECT_EQ(rootResp.results[0].candidate.id, 5u);
}

FF_TEST(SearchExecution, RelevanceDemotesNoisyPathsWithAdmitViewParity) {
    const auto& reg = FilterRegistry::WithDefaults();
    // All candidates match "config" at MatchTier::Prefix. The noisy paths have
    // shorter names so only the relevance noise penalty demotes them.
    const std::vector<Candidate> items = {
        MakeCandidate(L"config1.h", L"C:\\Windows\\WinSxS\\amd64_pkg", 100, 4096, true, false, 1),
        MakeCandidate(L"config2.h", L"C:\\Proj\\node_modules\\pkg", 100, 4096, true, false, 2),
        MakeCandidate(L"config3.h", L"C:\\Proj\\.git\\hooks", 100, 4096, true, false, 3),
        MakeCandidate(L"config_app_settings.json", L"C:\\Proj\\src", 100, 4096, true, false, 4),
        MakeCandidate(L"config_user_profile.json", L"C:\\Users\\Alice\\App", 100, 4096, true, false, 5),
    };

    SearchRequest fullReq{};
    fullReq.query = ParseQuery(L"config", reg);
    fullReq.sortField = SortField::Relevance;
    fullReq.descending = false;
    const auto fullResp = ExecuteSearch(items, fullReq);
    FF_REQUIRE_EQ(fullResp.results.size(), size_t{5});
    // Normal paths must rank strictly ahead of WinSxS / node_modules / .git.
    FF_EXPECT_EQ(fullResp.results[0].candidate.id, 4u);
    FF_EXPECT_EQ(fullResp.results[1].candidate.id, 5u);

    // Bounded top-N (maxResults=2): verify AdmitView preserves exact parity with
    // ExecuteSearch in both forward (noisy-first) and reverse orders and both directions.
    for (bool desc : {false, true}) {
        SearchRequest topReq{};
        topReq.query = ParseQuery(L"config", reg);
        topReq.sortField = SortField::Relevance;
        topReq.descending = desc;
        topReq.maxResults = 2;

        const auto expected = ExecuteSearch(items, topReq);
        FF_REQUIRE_EQ(expected.results.size(), size_t{2});
        FF_EXPECT_TRUE(expected.truncated);

        const std::vector<Candidate> reversed(items.rbegin(), items.rend());
        for (const auto* order : {&items, &reversed}) {
            SearchAccumulator acc(topReq);
            for (const auto& c : *order) {
                std::u16string name16;
                const CandidateView v = ToView(c, name16);
                if (!topReq.query.MatchesView(v)) continue;
                if (!acc.AdmitView(v)) continue;
                FF_REQUIRE_TRUE(acc.AddViewMatched(c));
            }
            const auto actual = acc.Finish();
            FF_REQUIRE_EQ(actual.results.size(), size_t{2});
            FF_EXPECT_TRUE(actual.truncated);
            FF_EXPECT_EQ(actual.results[0].candidate.id, expected.results[0].candidate.id);
            FF_EXPECT_EQ(actual.results[1].candidate.id, expected.results[1].candidate.id);
        }
    }
}

FF_TEST(SearchQuery, CompiledExtensionsUnicodeLongAndKindParity) {
    const auto& reg = FilterRegistry::WithDefaults();
    const std::vector<Candidate> corpus = {
        MakeCandidate(L"main.CPP", L"C:\\Src", 100, 4096, true, false, 1),
        MakeCandidate(L"header.h", L"C:\\Src", 100, 4096, true, false, 2),
        MakeCandidate(L"CMakeLists.cmake", L"C:\\Src", 100, 4096, true, false, 3),
        MakeCandidate(L"dir.cpp", L"C:\\Src", 0, 0, true, true, 4), // directory excluded by kind:code
        MakeCandidate(L"noext", L"C:\\Src", 100, 4096, true, false, 5),
        MakeCandidate(L"trailingdot.", L"C:\\Src", 100, 4096, true, false, 6),
        MakeCandidate(L"menu.caf\u00E9", L"C:\\Docs", 100, 4096, true, false, 7),
        MakeCandidate(L"MENU.CAF\u00C9", L"C:\\Docs", 100, 4096, true, false, 8),
        MakeCandidate(L"archive.verylongextension", L"C:\\Docs", 100, 4096, true, false, 9),
        MakeCandidate(L"script.PS1", L"C:\\Tools", 100, 4096, true, false, 10),
    };

    const auto checkParity = [&](std::wstring_view queryText, const std::vector<uint64_t>& expectedIds) {
        const Query q = ParseQuery(queryText, reg);
        std::vector<uint64_t> ownedIds;
        std::vector<uint64_t> viewIds;
        for (const auto& c : corpus) {
            std::u16string name16;
            const CandidateView v = ToView(c, name16);
            if (q.Matches(c)) ownedIds.push_back(c.id);
            if (q.MatchesView(v)) viewIds.push_back(c.id);
        }
        FF_EXPECT_TRUE(ownedIds == expectedIds);
        FF_EXPECT_TRUE(viewIds == expectedIds);
    };

    checkParity(L"kind:code", {1, 2, 3, 10});
    checkParity(L"ext:cpp;h", {1, 2, 4});
    checkParity(L"ext:caf\u00E9", {7, 8});
    checkParity(L"ext:cpp;caf\u00E9;verylongextension", {1, 4, 7, 8, 9});
    checkParity(L"ext:verylongextension", {9});
}

FF_TEST(SearchQuery, RegexPrefilterAndSse2FoldBoundaries) {
    const auto& reg = FilterRegistry::WithDefaults();
    const std::vector<Candidate> corpus = {
        MakeCandidate(L"WindowShell_0042.cpp", L"C:\\Src", 100, 4096, true, false, 1),
        MakeCandidate(L"window.CPP", L"C:\\Src", 100, 4096, true, false, 2),
        MakeCandidate(L"MyWindowShell.cpp", L"C:\\Src", 100, 4096, true, false, 3),
        MakeCandidate(L"WindowShell.hpp", L"C:\\Src", 100, 4096, true, false, 4),
        MakeCandidate(L"ac.txt", L"C:\\Src", 100, 4096, true, false, 5),
        MakeCandidate(L"abc.txt", L"C:\\Src", 100, 4096, true, false, 6),
        MakeCandidate(L"caf\u00E9_report.md", L"C:\\Src", 100, 4096, true, false, 7),
    };

    const auto checkParity = [&](std::wstring_view queryText, const std::vector<uint64_t>& expectedIds) {
        const Query q = ParseQuery(queryText, reg);
        std::vector<uint64_t> ownedIds;
        std::vector<uint64_t> viewIds;
        for (const auto& c : corpus) {
            std::u16string name16;
            const CandidateView v = ToView(c, name16);
            if (q.Matches(c)) ownedIds.push_back(c.id);
            if (q.MatchesView(v)) viewIds.push_back(c.id);
        }
        FF_EXPECT_TRUE(ownedIds == expectedIds);
        FF_EXPECT_TRUE(viewIds == expectedIds);
    };

    checkParity(L"regex:^window.*\\.cpp$", {1, 2});
    checkParity(L"regex:^window|\\.hpp$", {1, 2, 4});
    checkParity(L"regex:ab?c\\.txt$", {5, 6});
    checkParity(L"regex:caf\u00E9", {7});

    // SSE2 boundary alignments: test 1-char, 2-char, and 5-char needles at every offset 0..24.
    for (const std::wstring& needleStr : {std::wstring(L"Z"), std::wstring(L"qZ"), std::wstring(L"AbCdE")}) {
        const auto needle = PrepareAsciiFoldNeedle(needleStr);
        FF_REQUIRE_TRUE(needle.ascii);
        for (size_t prefixLen = 0; prefixLen <= 24; ++prefixLen) {
            std::wstring hay(prefixLen, L'x');
            hay += L"aBcDe";
            if (needleStr.size() == 1) hay = std::wstring(prefixLen, L'x') + L"z";
            else if (needleStr.size() == 2) hay = std::wstring(prefixLen, L'x') + L"Qz";
            hay += L"yyyyyyy";
            FF_EXPECT_TRUE(AsciiFoldContains(hay, needle));
            FF_EXPECT_FALSE(AsciiFoldContains(std::wstring(prefixLen + 10, L'x'), needle));
        }
    }

    // CompareOrdinal16 ordering parity with Win32 CompareStringOrdinal over all ASCII pairs
    // (crucially verifying '_' (0x5F) sorts AFTER 'a'..'z' because CompareStringOrdinal folds to UPPER).
    for (int a = 32; a < 127; ++a) {
        for (int b = 32; b < 127; ++b) {
            const char16_t lhs[1] = {static_cast<char16_t>(a)};
            const wchar_t rhs[1] = {static_cast<wchar_t>(b)};
            const int actual = CompareOrdinal16(std::u16string_view(lhs, 1), std::wstring_view(rhs, 1));
            const int expected = CompareStringOrdinal(reinterpret_cast<const wchar_t*>(lhs), 1, rhs, 1, TRUE) - CSTR_EQUAL;
            FF_EXPECT_EQ((actual > 0) - (actual < 0), (expected > 0) - (expected < 0));
        }
    }
}

FF_TEST(SearchExecution, NoisePenaltyEdgeCasesAndTopNOrderInvariance) {
    const auto& reg = FilterRegistry::WithDefaults();
    const std::vector<Candidate> items = {
        MakeCandidate(L"log1.txt", L"C:\\Users\\Alice\\AppData/Local/Temp\\sub", 10, 4096, true, false, 1),
        MakeCandidate(L"log2.txt", L"C:\\$Recycle.Bin\\S-1-5-21", 10, 4096, true, false, 2),
        MakeCandidate(L"log_clean_a.txt", L"C:\\Proj\\node_modules_backup", 10, 4096, true, false, 3),
        MakeCandidate(L"log_clean_b.txt", L"C:\\Proj\\.github\\workflows", 10, 4096, true, false, 4),
    };
    SearchRequest req{};
    req.query = ParseQuery(L"log", reg);
    req.sortField = SortField::Relevance;
    req.maxResults = 2;

    const auto fwd = ExecuteSearch(items, req);
    std::vector<Candidate> rev(items.rbegin(), items.rend());
    const auto bwd = ExecuteSearch(rev, req);
    FF_REQUIRE_EQ(fwd.results.size(), size_t{2});
    FF_REQUIRE_EQ(bwd.results.size(), size_t{2});
    // Non-noisy siblings (".github/workflows" len 25 < "node_modules_backup" len 27) MUST outrank noisy Temp & $Recycle.Bin.
    FF_EXPECT_EQ(fwd.results[0].candidate.id, 4u);
    FF_EXPECT_EQ(fwd.results[1].candidate.id, 3u);
    FF_EXPECT_EQ(bwd.results[0].candidate.id, 4u);
    FF_EXPECT_EQ(bwd.results[1].candidate.id, 3u);
}

FF_TEST(SearchExecution, PrePruneBeforeMatchParityAcrossSortsAndOrders) {
    const auto& reg = FilterRegistry::WithDefaults();
    std::vector<Candidate> items;
    const std::vector<std::wstring> names = {
        L"a", L"a.cpp", L"a.tar.gz", L"ab.h", L"alpha.cpp", L"alpha_long_file.cpp",
        L"beta_a.cpp", L"my_a_tool.h", L"zzz_a.txt", L"a_noisy.cpp", L"a_clean.cpp",
        L"index.js", L"readme.md", L"WindowShell.cpp", L"x.py", L"y.rs", L"z.ts"
    };
    uint64_t nextId = 1;
    for (size_t i = 0; i < names.size(); ++i) {
        const std::wstring folder = (i % 3 == 0) ? L"C:\\Proj\\node_modules\\pkg" : L"C:\\Proj\\src";
        items.push_back(MakeCandidate(names[i], folder, 100 + i * 500, 4096 * ((i % 4) + 1),
                                      (i % 5) != 0, false, nextId++));
    }

    const std::vector<std::wstring> queries = {L"a", L"kind:code", L"ext:cpp;h", L"ab"};
    const std::vector<SortField> sorts = {
        SortField::Relevance, SortField::Filename, SortField::Size, SortField::AllocatedSize
    };
    for (const auto& q : queries) {
        for (const SortField sort : sorts) {
            for (const bool desc : {false, true}) {
                for (const bool reversed : {false, true}) {
                    std::vector<Candidate> input = items;
                    if (reversed) std::reverse(input.begin(), input.end());
                    SearchRequest req{};
                    req.query = ParseQuery(q, reg);
                    req.sortField = sort;
                    req.descending = desc;
                    req.maxResults = 4;

                    const auto expected = ExecuteSearch(input, req);
                    SearchAccumulator acc(req);
                    for (const auto& cand : input) {
                        std::u16string u16(reinterpret_cast<const char16_t*>(cand.name.data()), cand.name.size());
                        CandidateView view{};
                        view.name = u16;
                        view.sizeBytes = cand.sizeBytes;
                        view.modifiedTime = cand.modifiedTime;
                        view.createdTime = cand.createdTime;
                        view.isDirectory = cand.isDirectory;
                        view.volumeId = cand.volumeId;
                        view.id = cand.id;
                        view.parentId = cand.parentId;
                        view.persistentIndexed = cand.persistentIndexed;
                        view.allocatedSizeBytes = cand.allocatedSizeBytes;
                        view.allocatedSizeKnown = cand.allocatedSizeKnown;
                        view.nameIsAscii = true;

                        const bool prePruned = acc.CanPrePruneBeforeMatch();
                        if (prePruned && !acc.WouldAdmitView(view)) continue;
                        if (!req.query.MatchesView(view)) continue;
                        if (!prePruned && !acc.AdmitView(view)) continue;
                        FF_REQUIRE_TRUE(acc.AddViewMatched(cand));
                    }
                    const auto actual = acc.Finish();
                    FF_REQUIRE_EQ(actual.truncated, expected.truncated);
                    FF_REQUIRE_EQ(actual.results.size(), expected.results.size());
                    for (size_t i = 0; i < expected.results.size(); ++i) {
                        FF_EXPECT_EQ(actual.results[i].candidate.id, expected.results[i].candidate.id);
                    }
                }
            }
        }
    }
}

} // namespace

FF_TEST_MAIN("tier1:search")
