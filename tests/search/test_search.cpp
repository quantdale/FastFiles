#include "ffsearch/Search.h"
#include "ffsearch/History.h"
#include "ffsearch/Path.h"
#include "ffprotocol/UiProtocol.h"

#include <cstdio>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <windows.h>
#include "../TestSupport.h"

using namespace fftest;


int main() {
    const auto registry = ffsearch::FilterRegistry::WithDefaults();
    std::vector<ffsearch::Candidate> entries{
        {L"report", L"C:\\work", 10, 30, false, 20, 1, 2, 1},
        {L"report_final.docx", L"C:\\work", 20, 20, false, 10, 1, 3, 1},
        {L"annual_report.docx", L"C:\\work\\nested", 30, 10, false, 30, 1, 4, 2},
        {L"report_other.txt", L"D:\\elsewhere", 40, 40, false, 40, 2, 5, 5},
    };
    ffsearch::SearchRequest request{ffsearch::ParseQuery(L"report", registry),
                                    ffsearch::SearchScope::CurrentFolder, L"C:\\work"};
    auto response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.size() == 2, "current-folder scope excludes nested and other drives");
    Check(response.results[0].tier == ffsearch::MatchTier::Exact && response.results[0].candidate.name == L"report",
          "exact match ranks before prefix");

    request.scope = ffsearch::SearchScope::CurrentFolderAndSubfolders;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.size() == 3, "subfolder scope includes nested entries");
    Check(response.results[1].candidate.name == L"report_final.docx", "prefix ranks before mid-name substring");

    request.scope = ffsearch::SearchScope::CurrentDrive;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.size() == 3, "current-drive scope excludes other volumes");
    request.scope = ffsearch::SearchScope::AllIndexedLocations;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.size() == 4, "all-indexed scope spans volumes");
    entries[3].persistentIndexed = false;
    request.persistentOnly = true;
    request.scope = ffsearch::SearchScope::CurrentFolderAndSubfolders;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.size() == 3,
          "indexed-subfolder scope excludes degraded-only records");
    request.scope = ffsearch::SearchScope::AllIndexedLocations;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.size() == 3 && response.results.back().candidate.name != L"report_other.txt",
          "persistent-only broad search excludes degraded-only candidates");
    request.persistentOnly = false;
    request.maxResults = 2;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.size() == 2 && response.truncated,
          "bounded search reports truncation instead of growing results without limit");
    // performance-closure-and-multisurface-acceleration review-C/D finding 1:
    // the retained rows must be the TOP-N by the requested order (Exact
    // 'report', then the shorter Prefix 'report_other.txt'), never the worst N
    // the swapped comparator used to keep.
    Check(response.results.size() == 2
              && response.results[0].candidate.name == L"report"
              && response.results[1].candidate.name == L"report_other.txt",
          "bounded search retains the top-N by the requested sort, not the worst N");
    request.maxResults = 0;

    request.sortField = ffsearch::SortField::Size;
    request.descending = true;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.front().candidate.sizeBytes == 40, "explicit descending size sort works");
    request.sortField = ffsearch::SortField::Modified;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.front().candidate.modifiedTime == 40, "explicit descending modified sort works");
    request.sortField = ffsearch::SortField::Created;
    request.descending = false;
    response = ffsearch::ExecuteSearch(entries, request);
    Check(response.results.front().candidate.createdTime == 10, "explicit ascending created sort works");

    Check(ffsearch::ParentPath(L"C:\\Users") == L"C:\\",
          "drive child parent preserves the root separator");
    Check(ffsearch::ParentPath(L"\\\\?\\C:\\Users") == L"\\\\?\\C:\\",
          "extended drive child parent preserves the namespace root");
    Check(ffsearch::ParentPath(L"\\\\server\\share\\folder") == L"\\\\server\\share",
          "UNC child parent preserves the share root");
    Check(ffsearch::ParentPath(L"\\\\?\\UNC\\server\\share\\folder") == L"\\\\?\\UNC\\server\\share",
          "extended UNC child parent preserves the share root");
    Check(ffsearch::LeafName(L"C:\\") == L"C:\\" &&
              ffsearch::LeafName(L"\\\\?\\C:\\") == L"\\\\?\\C:\\",
          "root leaf names retain their complete root spelling");
    Check(ffsearch::SameVolume(L"C:\\", L"C:\\Users") &&
              ffsearch::SameVolume(L"\\\\?\\C:\\", L"C:\\Users") &&
              !ffsearch::SameVolume(L"C:\\", L"D:\\"),
          "current-drive scope recognizes normal and extended drive spellings");

    const std::vector<ffsearch::Candidate> extendedEntries{
        {L"file.txt", L"\\\\?\\C:\\Users", 1, 0, false, 0, 1, 1, 1},
        {L"other.txt", L"\\\\?\\D:\\Elsewhere", 1, 0, false, 0, 2, 2, 2},
    };
    ffsearch::SearchRequest extendedRequest{ffsearch::ParseQuery(L"file", registry),
                                             ffsearch::SearchScope::CurrentDrive,
                                             L"\\\\?\\C:\\"};
    Check(ffsearch::ExecuteSearch(extendedEntries, extendedRequest).results.size() == 1,
          "extended drive current-drive scope filters by volume");

    request.chunkSize = 1;
    int checks = 0;
    response = ffsearch::ExecuteSearch(entries, request, [&] { return ++checks >= 2; });
    Check(response.cancelled && response.results.empty() && response.candidatesVisited == 1,
          "chunk cancellation discards stale partial results");

    Check(ffsearch::OrdinalContains(L"xxInvoiceyy", L"invoice"), "ordinal substring matches middle case-insensitively");
    std::wstring surrogateName = L"file_";
    surrogateName.push_back(static_cast<wchar_t>(0xD83D));
    surrogateName.push_back(static_cast<wchar_t>(0xDE00));
    surrogateName += L".txt";
    Check(ffsearch::GlobMatches(surrogateName, L"file_?.txt"), "question wildcard consumes one surrogate pair");
    Check(!ffsearch::GlobMatches(surrogateName, L"file_??.txt"), "wildcard never splits surrogate pairs");
    const std::vector<ffsearch::Candidate> unicodeEntries{
        {L"client's report (v2).docx", L"C:\\資料", 1, 0, false},
        {L"résumé final.txt", L"C:\\café", 1, 0, false},
        {L"данные_日本語.txt", L"C:\\mixed scripts", 1, 0, false},
        {surrogateName, L"C:\\emoji", 1, 0, false},
    };
    ffsearch::SearchRequest unicodeRequest{ffsearch::ParseQuery(L"name:\"client's report (v2).docx\"", registry)};
    Check(ffsearch::ExecuteSearch(unicodeEntries, unicodeRequest).results.size() == 1,
          "quoted punctuation and spaces match literally");
    const LCID originalLocale = GetThreadLocale();
    unicodeRequest.query = ffsearch::ParseQuery(L"FINAL.TXT", registry);
    SetThreadLocale(MAKELCID(MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), SORT_DEFAULT));
    const size_t englishCount = ffsearch::ExecuteSearch(unicodeEntries, unicodeRequest).results.size();
    SetThreadLocale(MAKELCID(MAKELANGID(LANG_TURKISH, SUBLANG_DEFAULT), SORT_DEFAULT));
    const size_t turkishCount = ffsearch::ExecuteSearch(unicodeEntries, unicodeRequest).results.size();
    SetThreadLocale(originalLocale);
    Check(englishCount == 1 && turkishCount == englishCount, "ordinal matching is locale independent");

    std::vector<ffsearch::Candidate> largeIndex;
    largeIndex.reserve(300000);
    for (size_t index = 0; index < 300000; ++index) {
        std::wstring name = L"item_" + std::to_wstring(index) + L".txt";
        if (index % 10000 == 0) name += L"_targetneedle";
        largeIndex.push_back({std::move(name), L"C:\\synthetic", index, index, false});
    }
    ffsearch::SearchRequest largeRequest{ffsearch::ParseQuery(L"targetneedle", registry)};
    const auto started = std::chrono::steady_clock::now();
    const auto largeResponse = ffsearch::ExecuteSearch(largeIndex, largeRequest);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    Check(largeResponse.results.size() == 30, "large synthetic index returns complete results");
    Check(elapsed < std::chrono::seconds(15), "hundreds-of-thousands scan remains responsive");
    largeRequest.chunkSize = 512;
    int largeCancellationChecks = 0;
    const auto cancelledLarge = ffsearch::ExecuteSearch(largeIndex, largeRequest, [&] { return ++largeCancellationChecks >= 2; });
    Check(cancelledLarge.cancelled && cancelledLarge.candidatesVisited == 512,
          "large in-flight scan cancels at the next chunk and discards results");

    std::vector<ffsearch::Candidate> hierarchy{
        {L"C:\\", L"", 0, 0, true, 0, 1, 10, 10},
        {L"work", L"C:\\", 0, 0, true, 0, 1, 11, 10},
        {L"nested", L"C:\\work", 0, 0, true, 0, 1, 12, 11},
        {L"file.txt", L"C:\\work\\nested", 1, 0, false, 0, 1, 13, 12},
    };
    const auto path = ffsearch::ReconstructPath(hierarchy, 3);
    Check(path.complete && path.segments.size() == 4 && path.segments.back() == L"file.txt",
          "deep parent-id chain reconstructs root-to-entry");
    hierarchy.erase(hierarchy.begin() + 2);
    const auto partial = ffsearch::ReconstructPath(hierarchy, 2);
    Check(!partial.complete && partial.unresolvedParentId == 12 && partial.segments.back() == L"file.txt",
          "broken parent chain returns partial resolution and stop id");

    // indexed-search-allocated-size D6: Size on Disk sort matrix. Logical and
    // allocated values intentionally differ; unknown sorts after every known row
    // in both directions, known zero participates numerically, and ties fall back
    // to the deterministic alphabetical secondary ordering.
    std::vector<ffsearch::Candidate> allocatedEntries{
        {L"a.txt", L"C:\\work", 100, 0, false, 0, 1, 2, 1, true, 80, true},
        {L"b.txt", L"C:\\work", 50, 0, false, 0, 1, 3, 1, true, 0, true},
        {L"c.txt", L"C:\\work", 75, 0, false, 0, 1, 4, 1, true, 40, true},
        {L"d.txt", L"C:\\work", 25, 0, false, 0, 1, 5, 1, true, 0, false},
        {L"e.txt", L"C:\\work", 90, 0, false, 0, 1, 6, 1, true, 80, true},
    };
    ffsearch::SearchRequest allocatedRequest{ffsearch::ParseQuery(L"txt", registry),
                                              ffsearch::SearchScope::AllIndexedLocations};
    allocatedRequest.maxResults = 0;

    allocatedRequest.sortField = ffsearch::SortField::AllocatedSize;
    allocatedRequest.descending = false;
    auto asc = ffsearch::ExecuteSearch(allocatedEntries, allocatedRequest);
    Check(asc.results.size() == 5, "allocated-size sort returns every candidate");
    Check(asc.results[0].candidate.name == L"b.txt" && asc.results[0].candidate.allocatedSizeBytes == 0 &&
              asc.results[0].candidate.allocatedSizeKnown,
          "allocated ascending: known zero first");
    Check(asc.results[1].candidate.name == L"c.txt" && asc.results[1].candidate.allocatedSizeBytes == 40,
          "allocated ascending: known 40 second");
    Check(asc.results[2].candidate.name == L"a.txt" && asc.results[3].candidate.name == L"e.txt",
          "allocated ascending: known-80 tie breaks alphabetically (a before e)");
    Check(asc.results[4].candidate.name == L"d.txt" && !asc.results[4].candidate.allocatedSizeKnown,
          "allocated ascending: unknown last");

    allocatedRequest.descending = true;
    auto desc = ffsearch::ExecuteSearch(allocatedEntries, allocatedRequest);
    Check(desc.results[0].candidate.allocatedSizeBytes == 80 && desc.results[1].candidate.allocatedSizeBytes == 80,
          "allocated descending: known 80 first");
    Check(desc.results[2].candidate.allocatedSizeBytes == 40 && desc.results[3].candidate.allocatedSizeBytes == 0,
          "allocated descending: known 40 then known zero");
    Check(desc.results[4].candidate.name == L"d.txt" && !desc.results[4].candidate.allocatedSizeKnown,
          "allocated descending: unknown still last");

    // Logical Size sort is unchanged and independent: ascending by logical size
    // orders d(25) first, which differs from the allocated order above.
    allocatedRequest.sortField = ffsearch::SortField::Size;
    allocatedRequest.descending = false;
    auto logicalAsc = ffsearch::ExecuteSearch(allocatedEntries, allocatedRequest);
    Check(logicalAsc.results[0].candidate.name == L"d.txt" && logicalAsc.results[0].candidate.sizeBytes == 25,
          "logical Size sort (ascending) first by logical bytes, independent of allocated");

    const auto historyPath = std::filesystem::temp_directory_path() / L"fastfiles-search-tests" / L"history.txt";
    ffsearch::SearchHistory history;
    Check(history.Record(L"first query", historyPath) && history.Record(L"second query", historyPath),
          "search history records locally");
    ffsearch::SearchHistory reloaded;
    Check(reloaded.Load(historyPath) && reloaded.Queries().size() == 2 && reloaded.Queries().front() == L"second query",
          "search history persists and recalls newest first");
    Check(reloaded.Timestamps().size() == 2 && reloaded.Timestamps().front() != 0,
          "search history persists execution timestamps");
    reloaded.SetRecordingEnabled(false);
    Check(reloaded.Record(L"disabled query", historyPath) && reloaded.Queries().size() == 2,
          "disabled recording preserves existing entries without adding new ones");
    Check(reloaded.Clear(historyPath) && reloaded.Queries().empty() && !std::filesystem::exists(historyPath),
          "clear history removes entries and persisted file");

    // Non-ASCII round-trip (workstream E): the history file must persist
    // wide characters as UTF-8, not truncate them to one byte via the
    // default-C-locale wofstream path.
    const auto unicodeHistoryPath = std::filesystem::temp_directory_path() / L"fastfiles-search-tests" / L"history-unicode.txt";
    ffsearch::SearchHistory unicodeHistory;
    Check(unicodeHistory.Record(L"résumé データ", unicodeHistoryPath)
              && unicodeHistory.Record(L"café", unicodeHistoryPath),
          "unicode history records locally");
    ffsearch::SearchHistory unicodeReloaded;
    Check(unicodeReloaded.Load(unicodeHistoryPath) && unicodeReloaded.Queries().size() == 2
              && unicodeReloaded.Queries().front() == L"café"
              && unicodeReloaded.Queries().back() == L"résumé データ",
          "non-ASCII history round-trips through UTF-8 without truncation");

    const auto boundedHistoryPath = std::filesystem::temp_directory_path() / L"fastfiles-search-tests" / L"history-bounded.txt";
    ffsearch::SearchHistory boundedHistory;
    const std::wstring maximumQuery(ffprotocol::kMaxIndexedSearchQueryLengthChars, L'x');
    Check(boundedHistory.Record(maximumQuery, boundedHistoryPath),
          "search history accepts the protocol maximum query length");
    Check(boundedHistory.Queries().size() == 1 && boundedHistory.Queries().front().size() ==
              ffprotocol::kMaxIndexedSearchQueryLengthChars,
          "search history retains a maximum-length query without truncating it");
    Check(!boundedHistory.Record(maximumQuery + L'x', boundedHistoryPath) &&
              boundedHistory.Queries().size() == 1,
          "search history rejects a query above the protocol maximum");
    Check(!std::filesystem::exists(boundedHistoryPath.wstring() + L".tmp"),
          "search history atomic save removes its temporary file after commit");

    const auto malformedHistoryPath = std::filesystem::temp_directory_path() / L"fastfiles-search-tests" / L"history-malformed.txt";
    {
        std::ofstream malformed(malformedHistoryPath, std::ios::binary | std::ios::trunc);
        malformed << "1\tvalid query\n2\t";
        const char invalidUtf8[] = {static_cast<char>(0xC3), static_cast<char>(0x28), '\n'};
        malformed.write(invalidUtf8, static_cast<std::streamsize>(sizeof(invalidUtf8)));
        malformed << "3\t" << std::string(ffprotocol::kMaxIndexedSearchQueryLengthChars + 1, 'y') << '\n';
    }
    ffsearch::SearchHistory malformedHistory;
    Check(malformedHistory.Load(malformedHistoryPath) && malformedHistory.Queries().size() == 1 &&
              malformedHistory.Queries().front() == L"valid query",
          "search history ignores malformed UTF-8 and overlong persisted queries");

    // Path normalization: 2-char drive roots, forward slashes, and case-insensitive extended UNC.
    Check(ffsearch::SameVolume(L"c:", L"C:\\Users\\Alice"), "SameVolume recognizes 2-char drive root");
    Check(ffsearch::SameVolume(L"C:/Users/Alice", L"c:\\Other"), "SameVolume normalizes forward slashes");
    Check(ffsearch::VolumeId(L"c:") == ffsearch::VolumeId(L"C:\\foo"), "VolumeId matches 2-char drive root");
    Check(ffsearch::SameVolume(L"\\\\?\\unc\\Server\\Share\\dir", L"\\\\server\\share\\file"),
          "SameVolume matches case-insensitive extended UNC prefix");

    // ResultLess tie-break by name before folder, and ExecuteSearchViews honors persistentOnly.
    {
        std::vector<ffsearch::SearchResult> tieBreak{
            {{L"beta.txt", L"C:\\a", 10, 0, false, 0, 1, 1, 0, true}, ffsearch::MatchTier::Exact},
            {{L"alpha.txt", L"C:\\z", 10, 0, false, 0, 1, 2, 0, true}, ffsearch::MatchTier::Exact},
        };
        ffsearch::SortResults(tieBreak, ffsearch::SortField::Size, false);
        Check(tieBreak[0].candidate.name == L"alpha.txt" && tieBreak[1].candidate.name == L"beta.txt",
              "ResultLess breaks ties by ordinal filename before folder");

        std::vector<ffsearch::Candidate> mixed{
            {L"keep.txt", L"C:\\a", 1, 0, false, 0, 1, 10, 0, true},
            {L"transient.txt", L"C:\\a", 1, 0, false, 0, 1, 11, 0, false},
        };
        ffsearch::SearchRequest viewReq{ffsearch::ParseQuery(L"txt", registry),
                                        ffsearch::SearchScope::AllIndexedLocations};
        viewReq.persistentOnly = true;
        auto viewRes = ffsearch::ExecuteSearchViews(
            [&](const ffsearch::CandidateViewVisitor& visit) {
                for (const auto& c : mixed) {
                    std::u16string name16(c.name.begin(), c.name.end());
                    ffsearch::CandidateView v{name16, c.folder, c.sizeBytes, c.modifiedTime, c.isDirectory,
                                              c.createdTime, c.volumeId, c.id, c.parentId, c.persistentIndexed};
                    if (!visit(v)) break;
                }
            },
            viewReq,
            [&](const ffsearch::CandidateView& v) -> std::optional<ffsearch::Candidate> {
                for (const auto& c : mixed) {
                    if (c.id == v.id) return c;
                }
                return std::nullopt;
            });
        Check(viewRes.results.size() == 1 && viewRes.results.front().candidate.name == L"keep.txt",
              "ExecuteSearchViews honors persistentOnly on AllIndexedLocations scope");
    }

    std::error_code cleanupError;
    std::filesystem::remove(historyPath.parent_path(), cleanupError);
    return fftest::FailureCount() == 0 ? 0 : 1;
}
