#include <cstdio>

#include <windows.h>

#include "ffsearch/Query.h"
#include "../TestSupport.h"

using namespace fftest;

static int TestDateBoundariesAndDiagnostics(const ffsearch::FilterRegistry& registry);
static void TestRichSearchOperators(const ffsearch::FilterRegistry& registry,
                                    uint64_t noonTime, uint64_t yesterdayTime);
static void TestRichPathRegexAndDateOperators(const ffsearch::FilterRegistry& registry,
                                              uint64_t noonTime, uint64_t yesterdayTime);
static void TestModifiedLessThanFilter(const ffsearch::FilterRegistry& registry,
                                       uint64_t noonTime, uint64_t sixDaysTime, uint64_t eightDaysTime);


int main() {
    const auto registry = ffsearch::FilterRegistry::WithDefaults();
    const auto files = ffsearch::ParseQuery(L"kind:file", registry);
    Check(files.invalidFilters.empty() && files.viewCompatible, "kind:file is an additive owning/view-compatible predicate");
    for (bool directory : {false, true}) {
        ffsearch::Candidate candidate{L"zero-byte", L"C:\\Root", 0, 0, directory};
        ffsearch::CandidateView view{u"zero-byte", candidate.folder, 0, 0, directory};
        Check(files.Matches(candidate) == !directory && files.MatchesView(view) == !directory &&
              files.MatchesWithoutFolder(candidate) == !directory && files.MatchesViewWithoutFolder(view) == !directory,
              "file predicate includes zero-byte files and excludes directories before bounded admission in every matcher");
    }
    static const ffsearch::Candidate report{L"quarterly report.pdf", L"C:\\Program Files\\Reports", 2 * 1024 * 1024, 0, false};
    static const ffsearch::CandidateView reportView{u"quarterly report.pdf", report.folder, report.sizeBytes,
                                             report.modifiedTime, report.isDirectory, report.createdTime,
                                             report.volumeId, report.id, report.parentId, report.persistentIndexed};

    auto quoted = ffsearch::ParseQuery(L"folder:\"Program Files\" ext:.PDF quarterly", registry);
    Check(quoted.Matches(report), "quoted filter values and extension matching are ANDed");
    Check(quoted.viewCompatible && quoted.MatchesView(reportView),
          "projection-backed view matching agrees with owning candidate matching");
    Check(ffsearch::ParseQuery(L"*.pdf", registry).Matches(report), "asterisk wildcard matches filename");
    Check(ffsearch::ParseQuery(L"quarterly?report.pdf", registry).Matches(report), "question-mark wildcard matches one character");
    Check(ffsearch::ParseQuery(L"quarterly report", registry).Matches(report), "unquoted whitespace creates ANDed terms");
    Check(ffsearch::ParseQuery(L"size:>1MB", registry).Matches(report), "size greater-than supports binary units");
    Check(ffsearch::ParseQuery(L"size:1MB..3MB", registry).Matches(report), "inclusive size range matches");
    Check(ffsearch::ParseQuery(L"size:>=2MB size:<=2MB size:=2097152B", registry).Matches(report),
          "size equality and inclusive comparison operators support explicit units");
    Check(ffsearch::ParseQuery(L"size:<3MB", registry).Matches(report), "size less-than comparison matches");
    Check(!ffsearch::ParseQuery(L"size:wat", registry).invalidFilters.empty(), "invalid size value is reported");
    Check(!ffsearch::ParseQuery(L"size:18446744073709551616GB", registry).invalidFilters.empty(), "overflowing size is rejected");
    Check(ffsearch::ParseQuery(L"modified:today", registry).invalidFilters.empty(), "today is a valid modified-date value");
    Check(ffsearch::ParseQuery(L"modified:>7d", registry).invalidFilters.empty(), "relative modified-date offsets are valid");
    Check(ffsearch::ParseQuery(L"modified:2024-01-01", registry).invalidFilters.empty(), "absolute modified dates are valid");
    Check(ffsearch::ParseQuery(L"modified:2024-01-01..2024-12-31", registry).invalidFilters.empty(), "modified-date ranges are valid");
    Check(!ffsearch::ParseQuery(L"modified:not-a-date", registry).invalidFilters.empty(), "invalid modified value is reported");
    Check(!ffsearch::ParseQuery(L"modified:>d", registry).invalidFilters.empty(), "empty relative modified offset is rejected");
    Check(!ffsearch::ParseQuery(L"kind:spreadsheet", registry).invalidFilters.empty(), "unknown kind category is rejected");
    Check(!ffsearch::ParseQuery(L"ext:", registry).invalidFilters.empty(), "empty extension is rejected");
    Check(!ffsearch::ParseQuery(L"name:", registry).invalidFilters.empty(), "empty name filter is rejected");
    Check(!ffsearch::ParseQuery(L"folder:\"\"", registry).invalidFilters.empty(), "empty quoted folder filter is rejected");
    auto unknown = ffsearch::ParseQuery(L"owner:alice", registry);
    Check(unknown.unrecognizedKeys.size() == 1 && unknown.unrecognizedKeys.front() == L"owner", "unknown filter key is reported");
    Check(!unknown.Matches(report), "unknown filter is retained as literal text");
    Check(ffsearch::ParseQuery(L"kind:document", registry).Matches(report), "minimal document kind category matches");
    for (const std::wstring queryText : {L"*.pdf", L"quarterly?report.pdf", L"quarterly report",
                                          L"size:>1MB", L"modified:>7d", L"kind:document",
                                          L"folder:Reports"}) {
        const auto parsed = ffsearch::ParseQuery(queryText, registry);
        Check(parsed.viewCompatible && parsed.Matches(report) == parsed.MatchesView(reportView),
              "view matcher preserves the owning matcher result for a built-in predicate");
    }
    std::wstring emojiName = L"file_";
    emojiName.push_back(static_cast<wchar_t>(0xD83D));
    emojiName.push_back(static_cast<wchar_t>(0xDE00));
    emojiName += L".txt";
    static const ffsearch::Candidate emoji{emojiName, L"C:\\emoji", 1, 0, false};
    static const ffsearch::CandidateView emojiView{u"file_\U0001F600.txt", emoji.folder, emoji.sizeBytes,
                                            emoji.modifiedTime, emoji.isDirectory, emoji.createdTime,
                                            emoji.volumeId, emoji.id, emoji.parentId, emoji.persistentIndexed};
    const auto emojiQuery = ffsearch::ParseQuery(L"file_?.txt", registry);
    Check(emojiQuery.Matches(emoji) == emojiQuery.MatchesView(emojiView),
          "view glob matching preserves surrogate-pair semantics");
    const auto simpleLiteral = ffsearch::ParseQuery(L"REPORT", registry);
    Check(simpleLiteral.simpleLiteralName && simpleLiteral.MatchesView(reportView),
          "simple literal queries use the prepared projection matcher");
    static const ffsearch::Candidate upperAscii{L"Report.TXT", L"C:\\ascii", 1, 0, false};
    static const ffsearch::CandidateView upperAsciiView{u"Report.TXT", upperAscii.folder, upperAscii.sizeBytes,
                                                 upperAscii.modifiedTime, upperAscii.isDirectory,
                                                 upperAscii.createdTime, upperAscii.volumeId, upperAscii.id,
                                                 upperAscii.parentId, upperAscii.persistentIndexed};
    const auto shortLiteral = ffsearch::ParseQuery(L"ph", registry);
    const auto bmhLiteral = ffsearch::ParseQuery(L"phot", registry);
    Check(shortLiteral.Matches(upperAscii) == bmhLiteral.Matches(upperAscii),
          "short and BMH-range needles agree on the same mixed-case candidate");
    Check(simpleLiteral.Matches(upperAscii) == simpleLiteral.MatchesView(upperAsciiView) &&
              simpleLiteral.MatchesView(upperAsciiView),
          "uppercase ASCII names use the ordinal fallback without false negatives");
    static const ffsearch::Candidate unicode{L"\u00C5ngstr\u00F6m-report.txt", L"C:\\unicode", 1, 0, false};
    static const ffsearch::CandidateView unicodeView{u"\u00C5ngstr\u00F6m-report.txt", unicode.folder, unicode.sizeBytes,
                                              unicode.modifiedTime, unicode.isDirectory, unicode.createdTime,
                                              unicode.volumeId, unicode.id, unicode.parentId, unicode.persistentIndexed};
    const auto unicodeQuery = ffsearch::ParseQuery(L"\u00E5NGSTR\u00D6M", registry);
    Check(unicodeQuery.Matches(unicode) == unicodeQuery.MatchesView(unicodeView) && unicodeQuery.MatchesView(unicodeView),
          "non-ASCII literal matching preserves ordinal case-insensitive fallback semantics");
    auto extended = ffsearch::FilterRegistry::WithDefaults();
    extended.Register(L"owner", {[](std::wstring_view value) -> std::optional<ffsearch::FilterValue> { return std::wstring(value); }, [](const ffsearch::FilterValue&) { return [](const ffsearch::Candidate&) { return true; }; }});
    Check(ffsearch::ParseQuery(L"ext:pdf", extended).Matches(report), "registering a new key leaves existing filters unchanged");
    return TestDateBoundariesAndDiagnostics(registry);
}

// Split from main so neither frame trips /analyze C6262 (16 KiB stack budget).
static int TestDateBoundariesAndDiagnostics(const ffsearch::FilterRegistry& registry) {
    // Date filters use LOCAL calendar day boundaries converted to UTC FILETIME
    // via TzSpecificLocalTimeToSystemTime so non-UTC timezones compare accurately
    // against UTC NTFS modifiedTime values.
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER nowTicks{};
    nowTicks.LowPart = nowFt.dwLowDateTime;
    nowTicks.HighPart = nowFt.dwHighDateTime;
    SYSTEMTIME utcNow{};
    SYSTEMTIME localNow{};
    if (!FileTimeToSystemTime(&nowFt, &utcNow) || !SystemTimeToTzSpecificLocalTime(nullptr, &utcNow, &localNow)) {
        Check(false, "local-time conversion is available for date-boundary tests");
        return fftest::FailureCount() == 0 ? 0 : 1;
    }
    SYSTEMTIME localMidnight = localNow;
    localMidnight.wHour = 0;
    localMidnight.wMinute = 0;
    localMidnight.wSecond = 0;
    localMidnight.wMilliseconds = 0;
    SYSTEMTIME utcMidnight{};
    FILETIME midnightFt{};
    if (!TzSpecificLocalTimeToSystemTime(nullptr, &localMidnight, &utcMidnight) ||
        !SystemTimeToFileTime(&utcMidnight, &midnightFt)) {
        Check(false, "local midnight to UTC conversion is available for date-boundary tests");
        return fftest::FailureCount() == 0 ? 0 : 1;
    }
    ULARGE_INTEGER midnightTicks{};
    midnightTicks.LowPart = midnightFt.dwLowDateTime;
    midnightTicks.HighPart = midnightFt.dwHighDateTime;
    constexpr uint64_t kDay = 24ULL * 60 * 60 * 10'000'000;
    const ffsearch::Candidate savedNow{L"saved-now.txt", L"C:\\dates", 1,
                                       nowTicks.QuadPart > 10'000'000 ? nowTicks.QuadPart - 10'000'000 : nowTicks.QuadPart, false};
    const ffsearch::Candidate noonToday{L"today.txt", L"C:\\dates", 1,
                                        midnightTicks.QuadPart + kDay / 2, false};
    const ffsearch::Candidate lastTickYesterday{L"yesterday.txt", L"C:\\dates", 1,
                                                midnightTicks.QuadPart - 1, false};
    const ffsearch::Candidate sixDaysAgo{L"six.txt", L"C:\\dates", 1,
                                         midnightTicks.QuadPart - 6 * kDay, false};
    const ffsearch::Candidate eightDaysAgo{L"eight.txt", L"C:\\dates", 1,
                                           midnightTicks.QuadPart - 8 * kDay, false};
    const auto today = ffsearch::ParseQuery(L"modified:today", registry);
    Check(today.Matches(savedNow), "modified:today matches a file saved one second ago in any timezone");
    Check(today.Matches(noonToday), "modified:today matches a file stamped this local afternoon");
    Check(!today.Matches(lastTickYesterday), "modified:today excludes the last tick of yesterday local time");
    const auto lastTwoDays = ffsearch::ParseQuery(L"modified:>2d", registry);
    Check(lastTwoDays.Matches(noonToday) && lastTwoDays.Matches(lastTickYesterday),
          "modified:>2d covers the current and previous local day");
    const auto upperDay = ffsearch::ParseQuery(L"modified:>1D", registry);
    Check(upperDay.invalidFilters.empty() && upperDay.Matches(savedNow),
          "modified:>1D accepts uppercase D and matches a file saved now");
    Check(!ffsearch::ParseQuery(L"modified:>999999999999999999d", registry).invalidFilters.empty(),
          "overflowing relative day offset is rejected without underflow");
    const auto lastWeek = ffsearch::ParseQuery(L"modified:>7d", registry);
    Check(lastWeek.Matches(sixDaysAgo), "modified:>7d includes six local days ago");
    Check(!lastWeek.Matches(eightDaysAgo), "modified:>7d excludes eight local days ago");
    TestModifiedLessThanFilter(registry, noonToday.modifiedTime, sixDaysAgo.modifiedTime, eightDaysAgo.modifiedTime);

    // kind:<file-category> must exclude directories even if the directory name
    // ends with a matching extension, and name: must populate primaryTerm.
    const ffsearch::Candidate fakeImageDir{L"photos.jpg", L"C:\\dates", 0, 0, true};
    const ffsearch::CandidateView fakeImageDirView{u"photos.jpg", fakeImageDir.folder, 0, 0, true};
    const auto imageQuery = ffsearch::ParseQuery(L"kind:image", registry);
    Check(!imageQuery.Matches(fakeImageDir) && !imageQuery.MatchesView(fakeImageDirView),
          "kind:image excludes directories named photos.jpg");
    const auto nameQuery = ffsearch::ParseQuery(L"name:report", registry);
    Check(nameQuery.primaryTerm == L"report", "name: filter populates primaryTerm for relevance ranking");

    // Invalid filter tokens are reported (not silently dropped) while the
    // valid remainder of the query still executes.
    auto mixedInvalid = ffsearch::ParseQuery(L"size:abc report", registry);
    Check(mixedInvalid.invalidFilters.size() == 1 && mixedInvalid.invalidFilters.front() == L"size",
          "an invalid size value is surfaced as an invalid filter key");
    static const ffsearch::Candidate plainReport{L"report.pdf", L"C:\\docs", 1, 0, false};
    Check(mixedInvalid.Matches(plainReport), "the valid remainder of a query with an invalid filter still executes");
    auto mixedUnknown = ffsearch::ParseQuery(L"owner:alice budget", registry);
    Check(mixedUnknown.unrecognizedKeys.size() == 1 && mixedUnknown.unrecognizedKeys.front() == L"owner",
          "unknown filter keys are surfaced alongside normal execution");

    TestRichSearchOperators(registry, noonToday.modifiedTime, lastTickYesterday.modifiedTime);
    TestRichPathRegexAndDateOperators(registry, noonToday.modifiedTime, lastTickYesterday.modifiedTime);
    return fftest::FailureCount() == 0 ? 0 : 1;
}

static void TestRichSearchOperators(const ffsearch::FilterRegistry& registry,
                                    uint64_t noonTime, uint64_t yesterdayTime) {
    static const ffsearch::Candidate plainReport{L"report.pdf", L"C:\\docs", 1, 0, false};
    const ffsearch::Candidate cppFile{L"WindowShell.cpp", L"D:\\src\\ui", 1572864, noonTime, false, noonTime};
    const ffsearch::CandidateView cppView{u"WindowShell.cpp", cppFile.folder, cppFile.sizeBytes, cppFile.modifiedTime, false, cppFile.createdTime};
    const ffsearch::Candidate draftDoc{L"report_draft.pdf", L"D:\\docs", 0, yesterdayTime, false, yesterdayTime};
    const ffsearch::CandidateView draftView{u"report_draft.pdf", draftDoc.folder, draftDoc.sizeBytes, draftDoc.modifiedTime, false, draftDoc.createdTime};

    const auto orQuery = ffsearch::ParseQuery(L"ext:cpp OR ext:pdf", registry);
    Check(orQuery.Matches(cppFile) && orQuery.Matches(draftDoc) && orQuery.MatchesView(cppView) && orQuery.MatchesView(draftView),
          "OR disjunction matches either branch in owning and view matchers");
    const auto pipeOr = ffsearch::ParseQuery(L"window|draft", registry);
    Check(pipeOr.Matches(cppFile) && pipeOr.Matches(draftDoc) && !pipeOr.Matches(plainReport),
          "pipe | disjunction splits inline terms cleanly");
    const auto negQuery = ffsearch::ParseQuery(L"report -draft", registry);
    Check(negQuery.Matches(plainReport) && !negQuery.Matches(draftDoc) && !negQuery.MatchesView(draftView),
          "-negation excludes matching candidates");
    const auto negFilter = ffsearch::ParseQuery(L"-ext:pdf -kind:folder", registry);
    Check(negFilter.Matches(cppFile) && !negFilter.Matches(draftDoc),
          "negated filter keys exclude matching candidates");
    const auto multiExt = ffsearch::ParseQuery(L"ext:cpp;h;hpp", registry);
    Check(multiExt.Matches(cppFile) && multiExt.MatchesView(cppView) && !multiExt.Matches(draftDoc),
          "multi-extension ext: matches semicolon-separated extensions");
    const auto decimalSize = ffsearch::ParseQuery(L"size:>=1.5m size:<2g", registry);
    Check(decimalSize.invalidFilters.empty() && decimalSize.Matches(cppFile) && !decimalSize.Matches(draftDoc),
          "decimal and shorthand size units parse and evaluate accurately");
}

static void TestRichPathRegexAndDateOperators(const ffsearch::FilterRegistry& registry,
                                              uint64_t noonTime, uint64_t yesterdayTime) {
    static const ffsearch::Candidate plainReport{L"report.pdf", L"C:\\docs", 1, 0, false};
    const ffsearch::Candidate cppFile{L"WindowShell.cpp", L"D:\\src\\ui", 1572864, noonTime, false, noonTime};
    const ffsearch::CandidateView cppView{u"WindowShell.cpp", cppFile.folder, cppFile.sizeBytes, cppFile.modifiedTime, false, cppFile.createdTime};
    const ffsearch::Candidate draftDoc{L"report_draft.pdf", L"D:\\docs", 0, yesterdayTime, false, yesterdayTime};
    const ffsearch::CandidateView draftView{u"report_draft.pdf", draftDoc.folder, draftDoc.sizeBytes, draftDoc.modifiedTime, false, draftDoc.createdTime};
    (void)draftView;
    const auto pathQuery = ffsearch::ParseQuery(L"path:src\\ui\\window", registry);
    Check(pathQuery.Matches(cppFile) && pathQuery.MatchesView(cppView) && !pathQuery.Matches(draftDoc),
          "path: matches across folder and filename boundary");
    const auto drivePathQuery = ffsearch::ParseQuery(L"D:\\src\\ui", registry);
    Check(drivePathQuery.unrecognizedKeys.empty() && drivePathQuery.Matches(cppFile) && !drivePathQuery.Matches(plainReport),
          "Windows drive-prefixed path is not misparsed as an unknown filter key");
    const auto regexQuery = ffsearch::ParseQuery(L"regex:^window.*\\.cpp$", registry);
    Check(regexQuery.invalidFilters.empty() && regexQuery.Matches(cppFile) && regexQuery.MatchesView(cppView) && !regexQuery.Matches(draftDoc),
          "regex: matches valid patterns case-insensitively");
    Check(!ffsearch::ParseQuery(L"regex:[unclosed", registry).invalidFilters.empty(),
          "invalid regex syntax is rejected cleanly without throwing");
    const auto emptyQuery = ffsearch::ParseQuery(L"is:empty", registry);
    Check(emptyQuery.Matches(draftDoc) && !emptyQuery.Matches(cppFile), "is:empty matches zero-byte files only");
    const auto codeKind = ffsearch::ParseQuery(L"kind:code", registry);
    Check(codeKind.Matches(cppFile) && codeKind.MatchesView(cppView) && !codeKind.Matches(draftDoc),
          "kind:code matches source code files");
    const auto yestDate = ffsearch::ParseQuery(L"date:yesterday", registry);
    Check(yestDate.invalidFilters.empty() && yestDate.Matches(draftDoc) && !yestDate.Matches(cppFile),
          "date:yesterday matches yesterday files and excludes today");
    const auto createdToday = ffsearch::ParseQuery(L"created:today", registry);
    Check(createdToday.invalidFilters.empty() && createdToday.Matches(cppFile) && !createdToday.Matches(draftDoc),
          "created: filters on creation timestamp");
}

static void TestModifiedLessThanFilter(const ffsearch::FilterRegistry& registry,
                                       uint64_t noonTime, uint64_t sixDaysTime, uint64_t eightDaysTime) {
    const ffsearch::Candidate noonToday{L"today.txt", L"C:\\dates", 1, noonTime, false};
    const ffsearch::Candidate sixDaysAgo{L"six.txt", L"C:\\dates", 1, sixDaysTime, false};
    const ffsearch::Candidate eightDaysAgo{L"eight.txt", L"C:\\dates", 1, eightDaysTime, false};

    const auto* modDef = registry.Find(L"modified");
    Check(modDef != nullptr, "modified filter definition is registered");
    if (modDef != nullptr) {
        const auto parsedLt = modDef->parseValue(L"<7d");
        const auto parsedGt = modDef->parseValue(L">7d");
        Check(parsedLt.has_value() && std::holds_alternative<ffsearch::DateFilter>(*parsedLt) &&
                  std::get<ffsearch::DateFilter>(*parsedLt).op == ffsearch::DateFilter::Op::LessThan,
              "modified:<7d parses as DateFilter::Op::LessThan");
        Check(parsedGt.has_value() && std::holds_alternative<ffsearch::DateFilter>(*parsedGt) &&
                  std::get<ffsearch::DateFilter>(*parsedGt).op == ffsearch::DateFilter::Op::GreaterThan,
              "modified:>7d parses as DateFilter::Op::GreaterThan");
        if (parsedLt && parsedGt) {
            Check(std::get<ffsearch::DateFilter>(*parsedLt).first ==
                      std::get<ffsearch::DateFilter>(*parsedGt).first,
                  "modified:<7d and modified:>7d share the exact local calendar cutoff");
        }
    }
    const auto olderThanWeek = ffsearch::ParseQuery(L"modified:<7d", registry);
    const auto olderThanWeekUpper = ffsearch::ParseQuery(L"modified:<7D", registry);
    Check(olderThanWeek.invalidFilters.empty() && olderThanWeekUpper.invalidFilters.empty(),
          "modified:<7d and modified:<7D are valid queries");
    Check(!olderThanWeek.Matches(noonToday) && !olderThanWeek.Matches(sixDaysAgo) &&
              olderThanWeek.Matches(eightDaysAgo) && olderThanWeekUpper.Matches(eightDaysAgo),
          "modified:<7d matches eight days ago and excludes recent files (opposite to >7d)");
    const ffsearch::CandidateView sixDaysView{u"six.txt", sixDaysAgo.folder, 1, sixDaysAgo.modifiedTime, false};
    const ffsearch::CandidateView eightDaysView{u"eight.txt", eightDaysAgo.folder, 1, eightDaysAgo.modifiedTime, false};
    Check(!olderThanWeek.MatchesView(sixDaysView) && olderThanWeek.MatchesView(eightDaysView),
          "modified:<7d MatchesView agrees with owning matcher");
    Check(!ffsearch::ParseQuery(L"modified:<d", registry).invalidFilters.empty(),
          "empty relative modified:<d offset is rejected");
    Check(!ffsearch::ParseQuery(L"modified:<999999999999999999d", registry).invalidFilters.empty(),
          "overflowing modified:<Nd offset is rejected");
}
