#include "ffsearch/Query.h"
#include "ffsearch/Search.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <memory>
#include <regex>
#include <windows.h>

namespace ffsearch {

// performance-closure-and-multisurface-acceleration 7.3: ordinal comparison
// between a NamePool UTF-16 view and a wide-character string. Declared here so
// the anonymous-namespace helpers below and the search accumulator can share
// one implementation.
int CompareOrdinal16(std::u16string_view left, std::wstring_view right);

namespace {

using Clock = std::chrono::steady_clock;
thread_local MatchDiagnostics* gActiveDiagnostics = nullptr;

class DiagnosticsScope {
public:
    explicit DiagnosticsScope(MatchDiagnostics* diagnostics)
        : previous_(gActiveDiagnostics) {
        gActiveDiagnostics = diagnostics;
    }

    ~DiagnosticsScope() {
        gActiveDiagnostics = previous_;
    }

private:
    MatchDiagnostics* previous_;
};

std::wstring Lower(std::wstring_view value) {
    std::wstring result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return result;
}

bool IsAscii(std::wstring_view value) {
    return std::all_of(value.begin(), value.end(), [](wchar_t ch) { return ch <= 0x7f; });
}

std::u16string FoldAscii16(std::wstring_view value) {
    std::u16string result;
    result.reserve(value.size());
    for (wchar_t ch : value) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
        result.push_back(static_cast<char16_t>(ch));
    }
    return result;
}

uint8_t AsciiFrequency(char16_t value) {
    switch (value) {
        case u'e': return 255;
        case u't': return 245;
        case u'a': return 235;
        case u'o': return 230;
        case u'i': return 225;
        case u'n': return 220;
        case u's': return 210;
        case u'h': return 205;
        case u'r': return 200;
        case u'd': return 185;
        case u'l': return 180;
        case u'c': return 165;
        case u'u': return 155;
        case u'm': return 150;
        case u'w': return 145;
        case u'f': return 140;
        case u'g': return 135;
        case u'y': return 130;
        case u'p': return 110;
        case u'b': return 100;
        case u'v': return 90;
        case u'k': return 80;
        case u'j': return 60;
        case u'x': return 50;
        case u'q': return 30;
        case u'z': return 20;
        case u'_': return 40;
        default: return 70;
    }
}

size_t ChooseAsciiAnchor(std::u16string_view needle) {
    size_t anchor = 0;
    for (size_t index = 1; index < needle.size(); ++index) {
        if (AsciiFrequency(needle[index]) < AsciiFrequency(needle[anchor])) anchor = index;
    }
    return anchor;
}

std::array<size_t, 128> BuildAsciiShifts(std::u16string_view needle) {
    std::array<size_t, 128> shifts{};
    shifts.fill(needle.size());
    if (needle.size() < 2) return shifts;
    for (size_t index = 0; index + 1 < needle.size(); ++index) {
        const size_t shift = needle.size() - 1 - index;
        shifts[needle[index]] = shift;
        // Mixed-case haystacks index the table with their raw character; map
        // the uppercase spelling of every folded needle character to the same
        // skip so bad-character shifts stay effective. Skip values only ever
        // change speed, never the match decision.
        if (needle[index] >= u'a' && needle[index] <= u'z') {
            shifts[static_cast<size_t>(needle[index]) - (u'a' - u'A')] = shift;
        }
    }
    return shifts;
}

constexpr char16_t FoldAscii16Char(char16_t value) {
    return value >= u'A' && value <= u'Z' ? static_cast<char16_t>(value + (u'a' - u'A')) : value;
}

bool FoldedWindowEquals16(std::u16string_view haystack, size_t start, std::u16string_view folded) {
    for (size_t index = 0; index < folded.size(); ++index) {
        if (FoldAscii16Char(haystack[start + index]) != folded[index]) return false;
    }
    return true;
}

// Anchor scan over any-case ASCII haystacks. The window bound below also
// closes an out-of-bounds read the previous exact-match variant had when an
// anchor occurrence sat within the final anchorIndex+1 code units.
bool AnchorContainsFold(std::u16string_view haystack, std::u16string_view folded,
                        char16_t anchor, size_t anchorIndex) {
    if (folded.empty()) return true;
    if (haystack.size() < folded.size()) return false;
    for (size_t position = anchorIndex; position < haystack.size(); ++position) {
        if (FoldAscii16Char(haystack[position]) != anchor) continue;
        const size_t start = position - anchorIndex;
        if (start + folded.size() > haystack.size()) return false;
        if (FoldedWindowEquals16(haystack, start, folded)) return true;
    }
    return false;
}

bool BoyerMooreHorspoolContains(std::u16string_view haystack, std::u16string_view needle,
                                const std::array<size_t, 128>& shifts) {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    const size_t lastIndex = needle.size() - 1;
    size_t position = lastIndex;
    while (position < haystack.size()) {
        const char16_t rawTail = haystack[position];
        if (FoldAscii16Char(rawTail) == needle.back() &&
            FoldedWindowEquals16(haystack, position - lastIndex, needle)) {
            return true;
        }
        position += rawTail < shifts.size() ? shifts[rawTail] : needle.size();
    }
    return false;
}

// Public prepared-needle surface (declared in Query.h); defined at namespace
// scope below together with the other exported matchers.

constexpr wchar_t FoldAsciiWideChar(wchar_t value) {
    return value >= L'A' && value <= L'Z' ? static_cast<wchar_t>(value + (L'a' - L'A')) : value;
}

bool FoldedWindowEqualsWide(std::wstring_view haystack, size_t start, std::u16string_view folded) {
    for (size_t index = 0; index < folded.size(); ++index) {
        if (static_cast<char16_t>(FoldAsciiWideChar(haystack[start + index])) != folded[index]) return false;
    }
    return true;
}

bool AnchorContainsFoldWide(std::wstring_view haystack, const AsciiFoldNeedle& needle) {
    const std::u16string_view folded(needle.folded);
    for (size_t position = needle.anchorIndex; position < haystack.size(); ++position) {
        if (static_cast<char16_t>(FoldAsciiWideChar(haystack[position])) != needle.anchor) continue;
        const size_t start = position - needle.anchorIndex;
        if (start + folded.size() > haystack.size()) return false;
        if (FoldedWindowEqualsWide(haystack, start, folded)) return true;
    }
    return false;
}

bool BoyerMooreHorspoolContainsWide(std::wstring_view haystack, const AsciiFoldNeedle& needle) {
    const std::u16string_view folded(needle.folded);
    const size_t lastIndex = folded.size() - 1;
    size_t position = lastIndex;
    while (position < haystack.size()) {
        const wchar_t rawTail = haystack[position];
        if (static_cast<char16_t>(FoldAsciiWideChar(rawTail)) == folded.back() &&
            FoldedWindowEqualsWide(haystack, position - lastIndex, folded)) {
            return true;
        }
        const size_t raw = static_cast<size_t>(rawTail);
        position += raw < needle.shifts.size() ? needle.shifts[raw] : folded.size();
    }
    return false;
}

// Single dispatch point for prepared literal matching over projection views.
// `shifts` must be built once by the caller via BuildAsciiShifts(foldedNeedle).
bool OrdinalContains16Prepared(std::u16string_view haystack, std::wstring_view needle,
                               std::u16string_view foldedNeedle,
                               const std::array<size_t, 128>& shifts,
                               bool nameIsAscii,
                               char16_t anchor, size_t anchorIndex) {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    if (!foldedNeedle.empty() && nameIsAscii) {
        return foldedNeedle.size() >= 4
            ? BoyerMooreHorspoolContains(haystack, foldedNeedle, shifts)
            : AnchorContainsFold(haystack, foldedNeedle, anchor, anchorIndex);
    }
    for (size_t index = 0; index + needle.size() <= haystack.size(); ++index) {
        if (CompareOrdinal16(haystack.substr(index, needle.size()), needle) == 0) return true;
    }
    return false;
}

bool OrdinalContains16(std::u16string_view haystack, std::wstring_view needle) {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    for (size_t index = 0; index + needle.size() <= haystack.size(); ++index) {
        if (CompareOrdinal16(haystack.substr(index, needle.size()), needle) == 0) return true;
    }
    return false;
}

bool GlobMatches16(std::u16string_view text, std::wstring_view pattern) {
    const auto width = [](std::u16string_view value, size_t offset) -> size_t {
        if (offset + 1 < value.size() && IS_HIGH_SURROGATE(value[offset]) && IS_LOW_SURROGATE(value[offset + 1])) return 2;
        return 1;
    };
    size_t textIndex = 0, patternIndex = 0, star = std::wstring_view::npos, saved = 0;
    while (textIndex < text.size()) {
        if (patternIndex < pattern.size() && pattern[patternIndex] == L'?') {
            textIndex += width(text, textIndex);
            ++patternIndex;
        } else if (patternIndex < pattern.size() && pattern[patternIndex] != L'*') {
            const size_t textWidth = width(text, textIndex);
            const size_t patternWidth = pattern[patternIndex] >= 0xD800 && pattern[patternIndex] <= 0xDBFF &&
                patternIndex + 1 < pattern.size() && pattern[patternIndex + 1] >= 0xDC00 && pattern[patternIndex + 1] <= 0xDFFF ? 2 : 1;
            if (textWidth == patternWidth && CompareOrdinal16(text.substr(textIndex, textWidth),
                                                                pattern.substr(patternIndex, patternWidth)) == 0) {
                textIndex += textWidth;
                patternIndex += patternWidth;
            } else if (star != std::wstring_view::npos) {
                patternIndex = star + 1;
                saved += width(text, saved);
                textIndex = saved;
            } else {
                return false;
            }
        } else if (patternIndex < pattern.size() && pattern[patternIndex] == L'*') {
            star = patternIndex++;
            saved = textIndex;
        } else if (star != std::wstring_view::npos) {
            patternIndex = star + 1;
            saved += width(text, saved);
            textIndex = saved;
        } else {
            return false;
        }
    }
    while (patternIndex < pattern.size() && pattern[patternIndex] == L'*') ++patternIndex;
    return patternIndex == pattern.size();
}

bool HasOrdinalExtension16(std::u16string_view name, std::wstring_view extension) {
    const size_t dot = name.find_last_of(u'.');
    return dot != std::u16string_view::npos && CompareOrdinal16(name.substr(dot + 1), extension) == 0;
}

bool HasOrdinalExtensionWide(std::wstring_view name, std::wstring_view extension) {
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return false;
    const std::wstring_view ext = name.substr(dot + 1);
    return ext.size() == extension.size() &&
        CompareStringOrdinal(ext.data(), static_cast<int>(ext.size()),
                             extension.data(), static_cast<int>(extension.size()), TRUE) == CSTR_EQUAL;
}

struct RawToken {
    std::wstring text;
    bool quoted = false;
};

std::vector<RawToken> TokenizeRich(std::wstring_view text) {
    std::vector<RawToken> tokens;
    tokens.reserve(8);
    std::wstring current;
    current.reserve(text.size());
    bool quoted = false;
    bool tokenHadQuotes = false;
    for (wchar_t c : text) {
        if (c == L'"') {
            quoted = !quoted;
            tokenHadQuotes = true;
            continue;
        }
        if (!quoted && iswspace(c)) {
            if (!current.empty()) {
                tokens.push_back({std::move(current), tokenHadQuotes});
                current.clear();
                current.reserve(text.size());
                tokenHadQuotes = false;
            }
            continue;
        }
        if (!quoted && c == L'|') {
            if (!current.empty()) {
                tokens.push_back({std::move(current), tokenHadQuotes});
                current.clear();
                current.reserve(text.size());
                tokenHadQuotes = false;
            }
            tokens.push_back({L"|", false});
            continue;
        }
        current.push_back(c);
    }
    if (!current.empty()) {
        tokens.push_back({std::move(current), tokenHadQuotes});
    }
    return tokens;
}

std::optional<uint64_t> ParseSize(std::wstring_view text) {
    if (text.empty()) return std::nullopt;
    size_t pos = 0;
    uint64_t intPart = 0;
    size_t intDigits = 0;
    while (pos < text.size() && iswdigit(text[pos])) {
        const uint64_t digit = static_cast<uint64_t>(text[pos] - L'0');
        if (intPart > (UINT64_MAX - digit) / 10) return std::nullopt;
        intPart = intPart * 10 + digit;
        ++pos;
        ++intDigits;
    }
    bool hasFraction = false;
    double fracPart = 0.0;
    double fracScale = 0.1;
    if (pos < text.size() && text[pos] == L'.') {
        ++pos;
        size_t fracDigits = 0;
        while (pos < text.size() && iswdigit(text[pos])) {
            fracPart += static_cast<double>(text[pos] - L'0') * fracScale;
            fracScale *= 0.1;
            ++pos;
            ++fracDigits;
        }
        if (fracDigits == 0) return std::nullopt;
        hasFraction = true;
    }
    if (intDigits == 0 && !hasFraction) return std::nullopt;

    const std::wstring unit = Lower(text.substr(pos));
    uint64_t multiplier = 1;
    if (unit == L"k" || unit == L"kb" || unit == L"kib") multiplier = 1024ULL;
    else if (unit == L"m" || unit == L"mb" || unit == L"mib") multiplier = 1024ULL * 1024ULL;
    else if (unit == L"g" || unit == L"gb" || unit == L"gib") multiplier = 1024ULL * 1024ULL * 1024ULL;
    else if (unit == L"t" || unit == L"tb" || unit == L"tib") multiplier = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    else if (!unit.empty() && unit != L"b") return std::nullopt;

    if (!hasFraction) {
        if (intPart > UINT64_MAX / multiplier) return std::nullopt;
        return intPart * multiplier;
    }
    if (intPart > UINT64_MAX / multiplier) return std::nullopt;
    const uint64_t whole = intPart * multiplier;
    const uint64_t extra = static_cast<uint64_t>(std::llround(fracPart * static_cast<double>(multiplier)));
    if (extra > UINT64_MAX - whole) return std::nullopt;
    return whole + extra;
}

std::optional<FilterValue> ParseSizeFilter(std::wstring_view value) {
    const size_t range = value.find(L"..");
    if (range != std::wstring_view::npos) { auto a = ParseSize(value.substr(0, range)); auto b = ParseSize(value.substr(range + 2)); if (!a || !b || *a > *b) return std::nullopt; return SizeFilter{SizeFilter::Op::Range, *a, *b}; }
    SizeFilter::Op op = SizeFilter::Op::Equal; size_t offset = 0;
    if (value.starts_with(L">=")) { op = SizeFilter::Op::GreaterEqual; offset = 2; }
    else if (value.starts_with(L"<=")) { op = SizeFilter::Op::LessEqual; offset = 2; }
    else if (value.starts_with(L">")) { op = SizeFilter::Op::Greater; offset = 1; }
    else if (value.starts_with(L"<")) { op = SizeFilter::Op::Less; offset = 1; }
    else if (value.starts_with(L"=")) offset = 1;
    auto size = ParseSize(value.substr(offset)); if (!size) return std::nullopt; return SizeFilter{op, *size};
}

Predicate MakeSizePredicate(const FilterValue& value) {
    const auto filter = std::get<SizeFilter>(value);
    return [filter](const Candidate& c) { switch (filter.op) { case SizeFilter::Op::Equal: return c.sizeBytes == filter.first; case SizeFilter::Op::Greater: return c.sizeBytes > filter.first; case SizeFilter::Op::GreaterEqual: return c.sizeBytes >= filter.first; case SizeFilter::Op::Less: return c.sizeBytes < filter.first; case SizeFilter::Op::LessEqual: return c.sizeBytes <= filter.first; case SizeFilter::Op::Range: return c.sizeBytes >= filter.first && c.sizeBytes <= filter.second; } return false; };
}

// allocated-size-search-filter D2/D3: ondisk: reuses the SizeFilter value
// grammar (operators, ranges, B/KB/MB/GB) but evaluates allocatedSizeBytes
// only when allocatedSizeKnown==true. UNKNOWN never matches a numeric
// predicate in either direction and never falls back to logical size.
Predicate MakeAllocatedSizePredicate(const FilterValue& value) {
    const auto filter = std::get<SizeFilter>(value);
    return [filter](const Candidate& c) {
        if (!c.allocatedSizeKnown) return false;
        switch (filter.op) {
            case SizeFilter::Op::Equal: return c.allocatedSizeBytes == filter.first;
            case SizeFilter::Op::Greater: return c.allocatedSizeBytes > filter.first;
            case SizeFilter::Op::GreaterEqual: return c.allocatedSizeBytes >= filter.first;
            case SizeFilter::Op::Less: return c.allocatedSizeBytes < filter.first;
            case SizeFilter::Op::LessEqual: return c.allocatedSizeBytes <= filter.first;
            case SizeFilter::Op::Range: return c.allocatedSizeBytes >= filter.first && c.allocatedSizeBytes <= filter.second;
        }
        return false;
    };
}

uint64_t CurrentFileTime() { FILETIME ft{}; GetSystemTimeAsFileTime(&ft); ULARGE_INTEGER value{}; value.LowPart = ft.dwLowDateTime; value.HighPart = ft.dwHighDateTime; return value.QuadPart; }

constexpr uint64_t kFileTimeTicksPerDay = 24ULL * 60 * 60 * 10'000'000;

std::optional<uint64_t> LocalSystemTimeToUtcFileTime(const SYSTEMTIME& localTime) {
    SYSTEMTIME utcTime{};
    if (!TzSpecificLocalTimeToSystemTime(nullptr, &localTime, &utcTime)) {
        return std::nullopt;
    }
    FILETIME ft{};
    if (!SystemTimeToFileTime(&utcTime, &ft)) {
        return std::nullopt;
    }
    ULARGE_INTEGER value{};
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    return value.QuadPart;
}

std::optional<SYSTEMTIME> ShiftLocalCalendarDays(const SYSTEMTIME& localMidnight, int64_t deltaDays) {
    FILETIME ft{};
    if (!SystemTimeToFileTime(&localMidnight, &ft)) {
        return std::nullopt;
    }
    ULARGE_INTEGER value{};
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    if (deltaDays >= 0) {
        const uint64_t uDays = static_cast<uint64_t>(deltaDays);
        if (uDays > ((std::numeric_limits<uint64_t>::max)() - value.QuadPart) / kFileTimeTicksPerDay) {
            return std::nullopt;
        }
        value.QuadPart += uDays * kFileTimeTicksPerDay;
    } else {
        const uint64_t uDays = static_cast<uint64_t>(-(deltaDays + 1)) + 1ULL;
        if (uDays > value.QuadPart / kFileTimeTicksPerDay) {
            return std::nullopt;
        }
        value.QuadPart -= uDays * kFileTimeTicksPerDay;
    }
    FILETIME shiftedFt{value.LowPart, value.HighPart};
    SYSTEMTIME shifted{};
    if (!FileTimeToSystemTime(&shiftedFt, &shifted)) {
        return std::nullopt;
    }
    shifted.wHour = 0;
    shifted.wMinute = 0;
    shifted.wSecond = 0;
    shifted.wMilliseconds = 0;
    return shifted;
}

std::optional<SYSTEMTIME> ParseDayLocalMidnight(std::wstring_view value) {
    if (value.size() != 10 || value[4] != L'-' || value[7] != L'-') return std::nullopt;
    for (size_t index = 0; index < value.size(); ++index) {
        if (index != 4 && index != 7 && !iswdigit(value[index])) return std::nullopt;
    }
    SYSTEMTIME time{};
    time.wYear = static_cast<WORD>(_wtoi(std::wstring(value.substr(0, 4)).c_str()));
    time.wMonth = static_cast<WORD>(_wtoi(std::wstring(value.substr(5, 2)).c_str()));
    time.wDay = static_cast<WORD>(_wtoi(std::wstring(value.substr(8, 2)).c_str()));
    FILETIME validate{};
    if (!SystemTimeToFileTime(&time, &validate)) return std::nullopt;
    return time;
}

// Converts a UTC FILETIME to the local calendar date's midnight SYSTEMTIME.
std::optional<SYSTEMTIME> CurrentLocalMidnight(uint64_t nowUtc) {
    const FILETIME nowFileTime{static_cast<DWORD>(nowUtc & 0xFFFFFFFFu), static_cast<DWORD>(nowUtc >> 32)};
    SYSTEMTIME utcNow{};
    SYSTEMTIME localNow{};
    if (!FileTimeToSystemTime(&nowFileTime, &utcNow) ||
        !SystemTimeToTzSpecificLocalTime(nullptr, &utcNow, &localNow)) {
        return std::nullopt;
    }
    localNow.wHour = 0;
    localNow.wMinute = 0;
    localNow.wSecond = 0;
    localNow.wMilliseconds = 0;
    return localNow;
}

std::optional<uint64_t> LocalDayEndInclusiveUtc(const SYSTEMTIME& localMidnight) {
    const auto nextLocal = ShiftLocalCalendarDays(localMidnight, 1);
    if (!nextLocal) return std::nullopt;
    const auto nextUtc = LocalSystemTimeToUtcFileTime(*nextLocal);
    if (!nextUtc || *nextUtc == 0) return std::nullopt;
    return *nextUtc - 1;
}

std::optional<FilterValue> ParseDateFilter(std::wstring_view value) {
    const std::wstring lowered = Lower(value);
    if (lowered == L"today") {
        // Local-day convention: [local midnight, next local midnight) in UTC FILETIME.
        const auto localToday = CurrentLocalMidnight(CurrentFileTime());
        if (!localToday) {
            const uint64_t now = CurrentFileTime();
            const uint64_t day = now - now % kFileTimeTicksPerDay;
            return DateFilter{DateFilter::Op::Range, day, day + kFileTimeTicksPerDay - 1};
        }
        const auto startUtc = LocalSystemTimeToUtcFileTime(*localToday);
        const auto endUtc = LocalDayEndInclusiveUtc(*localToday);
        if (!startUtc || !endUtc || *startUtc > *endUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::Range, *startUtc, *endUtc};
    }
    if (lowered == L"yesterday") {
        const auto localToday = CurrentLocalMidnight(CurrentFileTime());
        if (!localToday) return std::nullopt;
        const auto localYesterday = ShiftLocalCalendarDays(*localToday, -1);
        if (!localYesterday) return std::nullopt;
        const auto startUtc = LocalSystemTimeToUtcFileTime(*localYesterday);
        const auto endUtc = LocalDayEndInclusiveUtc(*localYesterday);
        if (!startUtc || !endUtc || *startUtc > *endUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::Range, *startUtc, *endUtc};
    }
    if (lowered == L"thisweek" || lowered == L"week") {
        const auto localToday = CurrentLocalMidnight(CurrentFileTime());
        if (!localToday) return std::nullopt;
        const auto startLocal = ShiftLocalCalendarDays(*localToday, -static_cast<int64_t>(localToday->wDayOfWeek));
        if (!startLocal) return std::nullopt;
        const auto startUtc = LocalSystemTimeToUtcFileTime(*startLocal);
        const auto endUtc = LocalDayEndInclusiveUtc(*localToday);
        if (!startUtc || !endUtc || *startUtc > *endUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::Range, *startUtc, *endUtc};
    }
    if (lowered == L"thismonth" || lowered == L"month") {
        const auto localToday = CurrentLocalMidnight(CurrentFileTime());
        if (!localToday) return std::nullopt;
        SYSTEMTIME monthStart = *localToday;
        monthStart.wDay = 1;
        const auto startUtc = LocalSystemTimeToUtcFileTime(monthStart);
        const auto endUtc = LocalDayEndInclusiveUtc(*localToday);
        if (!startUtc || !endUtc || *startUtc > *endUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::Range, *startUtc, *endUtc};
    }
    if (lowered == L"thisyear" || lowered == L"year") {
        const auto localToday = CurrentLocalMidnight(CurrentFileTime());
        if (!localToday) return std::nullopt;
        SYSTEMTIME yearStart = *localToday;
        yearStart.wMonth = 1;
        yearStart.wDay = 1;
        const auto startUtc = LocalSystemTimeToUtcFileTime(yearStart);
        const auto endUtc = LocalDayEndInclusiveUtc(*localToday);
        if (!startUtc || !endUtc || *startUtc > *endUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::Range, *startUtc, *endUtc};
    }
    const size_t range = value.find(L"..");
    if (range != std::wstring_view::npos) {
        const auto firstLocal = ParseDayLocalMidnight(value.substr(0, range));
        const auto secondLocal = ParseDayLocalMidnight(value.substr(range + 2));
        if (!firstLocal || !secondLocal) return std::nullopt;
        const auto firstUtc = LocalSystemTimeToUtcFileTime(*firstLocal);
        const auto secondEndUtc = LocalDayEndInclusiveUtc(*secondLocal);
        if (!firstUtc || !secondEndUtc || *firstUtc > *secondEndUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::Range, *firstUtc, *secondEndUtc};
    }
    const auto parseRelativeDays = [&](std::wstring_view digits) -> std::optional<uint64_t> {
        if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](wchar_t ch) { return iswdigit(ch) != 0; })) {
            return std::nullopt;
        }
        uint64_t days = 0;
        for (wchar_t ch : digits) {
            const uint64_t digit = static_cast<uint64_t>(ch - L'0');
            if (days > ((std::numeric_limits<uint64_t>::max)() - digit) / 10) return std::nullopt;
            days = days * 10 + digit;
        }
        const uint64_t back = days == 0 ? 0 : days - 1;
        if (back > static_cast<uint64_t>((std::numeric_limits<int64_t>::max)())) return std::nullopt;
        const auto localToday = CurrentLocalMidnight(CurrentFileTime());
        if (!localToday) return std::nullopt;
        const auto earliestLocal = ShiftLocalCalendarDays(*localToday, -static_cast<int64_t>(back));
        if (!earliestLocal) return std::nullopt;
        const auto earliestUtc = LocalSystemTimeToUtcFileTime(*earliestLocal);
        if (!earliestUtc || *earliestUtc == 0) return std::nullopt;
        return *earliestUtc - 1;
    };
    if (value.starts_with(L">") && value.size() >= 2 && (value.back() == L'd' || value.back() == L'D')) {
        const auto cutoff = parseRelativeDays(value.substr(1, value.size() - 2));
        if (!cutoff) return std::nullopt;
        return DateFilter{DateFilter::Op::GreaterThan, *cutoff};
    }
    if (value.starts_with(L"<") && value.size() >= 2 && (value.back() == L'd' || value.back() == L'D')) {
        const auto cutoff = parseRelativeDays(value.substr(1, value.size() - 2));
        if (!cutoff) return std::nullopt;
        return DateFilter{DateFilter::Op::GreaterThan, *cutoff};
    }
    if (value.starts_with(L">=")) {
        const auto dayLocal = ParseDayLocalMidnight(value.substr(2));
        if (!dayLocal) return std::nullopt;
        const auto startUtc = LocalSystemTimeToUtcFileTime(*dayLocal);
        if (!startUtc || *startUtc == 0) return std::nullopt;
        return DateFilter{DateFilter::Op::GreaterThan, *startUtc - 1};
    }
    if (value.starts_with(L">")) {
        const auto dayLocal = ParseDayLocalMidnight(value.substr(1));
        if (!dayLocal) return std::nullopt;
        const auto endUtc = LocalDayEndInclusiveUtc(*dayLocal);
        if (!endUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::GreaterThan, *endUtc};
    }
    if (value.starts_with(L"<=")) {
        const auto dayLocal = ParseDayLocalMidnight(value.substr(2));
        if (!dayLocal) return std::nullopt;
        const auto endUtc = LocalDayEndInclusiveUtc(*dayLocal);
        if (!endUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::LessThan, *endUtc + 1};
    }
    if (value.starts_with(L"<")) {
        const auto dayLocal = ParseDayLocalMidnight(value.substr(1));
        if (!dayLocal) return std::nullopt;
        const auto startUtc = LocalSystemTimeToUtcFileTime(*dayLocal);
        if (!startUtc) return std::nullopt;
        return DateFilter{DateFilter::Op::LessThan, *startUtc};
    }
    const auto dayLocal = ParseDayLocalMidnight(value);
    if (!dayLocal) return std::nullopt;
    const auto startUtc = LocalSystemTimeToUtcFileTime(*dayLocal);
    const auto endUtc = LocalDayEndInclusiveUtc(*dayLocal);
    if (!startUtc || !endUtc || *startUtc > *endUtc) return std::nullopt;
    return DateFilter{DateFilter::Op::EqualDay, *startUtc, *endUtc};
}

bool EvalDateFilter(const DateFilter& filter, uint64_t timestamp) {
    switch (filter.op) {
        case DateFilter::Op::GreaterThan: return timestamp > filter.first;
        case DateFilter::Op::LessThan: return timestamp < filter.first;
        case DateFilter::Op::EqualDay:
        case DateFilter::Op::Range: return timestamp >= filter.first && timestamp <= filter.second;
    }
    return false;
}

Predicate MakeDatePredicate(const FilterValue& value) {
    const auto filter = std::get<DateFilter>(value);
    return [filter](const Candidate& c) { return EvalDateFilter(filter, c.modifiedTime); };
}

Predicate MakeCreatedDatePredicate(const FilterValue& value) {
    const auto filter = std::get<DateFilter>(value);
    return [filter](const Candidate& c) { return EvalDateFilter(filter, c.createdTime); };
}

std::vector<std::wstring> SplitExtensions(std::wstring_view raw) {
    std::vector<std::wstring> exts;
    size_t start = 0;
    while (start <= raw.size()) {
        size_t sep = raw.find_first_of(L";,", start);
        if (sep == std::wstring_view::npos) sep = raw.size();
        std::wstring part(raw.substr(start, sep - start));
        if (!part.empty() && part.front() == L'.') part.erase(0, 1);
        if (!part.empty()) exts.push_back(std::move(part));
        if (sep == raw.size()) break;
        start = sep + 1;
    }
    return exts;
}

bool MatchesKindWide(const std::wstring& k, const Candidate& c) {
    if (k == L"folder") return c.isDirectory;
    if (k == L"file") return !c.isDirectory;
    if (c.isDirectory) return false;
    auto anyExt = [&](std::initializer_list<const wchar_t*> list) {
        for (const wchar_t* ext : list) {
            if (HasOrdinalExtensionWide(c.name, ext)) return true;
        }
        return false;
    };
    if (k == L"image") return anyExt({L"png", L"jpg", L"jpeg", L"gif", L"bmp", L"webp", L"svg", L"ico", L"tif", L"tiff", L"heic", L"heif", L"avif", L"jfif", L"psd", L"raw", L"dng"});
    if (k == L"document") return anyExt({L"pdf", L"doc", L"docx", L"txt", L"md", L"rtf", L"odt", L"xls", L"xlsx", L"csv", L"ppt", L"pptx"});
    if (k == L"video") return anyExt({L"mp4", L"mkv", L"avi", L"mov", L"wmv", L"webm", L"m4v", L"flv", L"ts"});
    if (k == L"audio") return anyExt({L"mp3", L"wav", L"flac", L"aac", L"ogg", L"m4a", L"wma", L"opus"});
    if (k == L"archive") return anyExt({L"zip", L"7z", L"rar", L"tar", L"gz", L"bz2", L"xz", L"zst", L"cab", L"iso"});
    if (k == L"code") return anyExt({L"cpp", L"c", L"h", L"hpp", L"cs", L"py", L"js", L"ts", L"tsx", L"jsx", L"rs", L"go", L"java", L"kt", L"rb", L"php", L"html", L"css", L"scss", L"json", L"xml", L"yaml", L"yml", L"toml", L"sql", L"ps1", L"sh", L"cmake"});
    return anyExt({L"exe", L"msi", L"dll", L"bat", L"cmd", L"com", L"ps1"});
}

bool MatchesKind16(const std::wstring& k, const CandidateView& c) {
    if (k == L"folder") return c.isDirectory;
    if (k == L"file") return !c.isDirectory;
    if (c.isDirectory) return false;
    auto anyExt = [&](std::initializer_list<const wchar_t*> list) {
        for (const wchar_t* ext : list) {
            if (HasOrdinalExtension16(c.name, ext)) return true;
        }
        return false;
    };
    if (k == L"image") return anyExt({L"png", L"jpg", L"jpeg", L"gif", L"bmp", L"webp", L"svg", L"ico", L"tif", L"tiff", L"heic", L"heif", L"avif", L"jfif", L"psd", L"raw", L"dng"});
    if (k == L"document") return anyExt({L"pdf", L"doc", L"docx", L"txt", L"md", L"rtf", L"odt", L"xls", L"xlsx", L"csv", L"ppt", L"pptx"});
    if (k == L"video") return anyExt({L"mp4", L"mkv", L"avi", L"mov", L"wmv", L"webm", L"m4v", L"flv", L"ts"});
    if (k == L"audio") return anyExt({L"mp3", L"wav", L"flac", L"aac", L"ogg", L"m4a", L"wma", L"opus"});
    if (k == L"archive") return anyExt({L"zip", L"7z", L"rar", L"tar", L"gz", L"bz2", L"xz", L"zst", L"cab", L"iso"});
    if (k == L"code") return anyExt({L"cpp", L"c", L"h", L"hpp", L"cs", L"py", L"js", L"ts", L"tsx", L"jsx", L"rs", L"go", L"java", L"kt", L"rb", L"php", L"html", L"css", L"scss", L"json", L"xml", L"yaml", L"yml", L"toml", L"sql", L"ps1", L"sh", L"cmake"});
    return anyExt({L"exe", L"msi", L"dll", L"bat", L"cmd", L"com", L"ps1"});
}

bool MatchesFullPathWide(std::wstring_view folder, std::wstring_view name, const AsciiFoldNeedle& needle) {
    if (AsciiFoldContains(folder, needle) || AsciiFoldContains(name, needle)) return true;
    std::wstring combined;
    combined.reserve(folder.size() + 1 + name.size());
    combined.append(folder);
    if (!combined.empty() && combined.back() != L'\\' && combined.back() != L'/') combined.push_back(L'\\');
    combined.append(name);
    return AsciiFoldContains(combined, needle);
}

bool MatchesFullPath16(std::wstring_view folder, std::u16string_view name, const AsciiFoldNeedle& needle) {
    if (AsciiFoldContains(folder, needle)) return true;
    std::wstring combined;
    combined.reserve(folder.size() + 1 + name.size());
    combined.append(folder);
    if (!combined.empty() && combined.back() != L'\\' && combined.back() != L'/') combined.push_back(L'\\');
    for (char16_t ch : name) combined.push_back(static_cast<wchar_t>(ch));
    return AsciiFoldContains(combined, needle);
}

bool IsDrivePrefixedToken(std::wstring_view token) {
    return token.size() >= 3 && iswalpha(token[0]) && token[1] == L':'
        && (token[2] == L'\\' || token[2] == L'/');
}

} // namespace

void FilterRegistry::Register(std::wstring key, FilterDefinition definition) { definitions_[Lower(key)] = std::move(definition); }
const FilterDefinition* FilterRegistry::Find(std::wstring_view key) const { const auto it = definitions_.find(Lower(key)); return it == definitions_.end() ? nullptr : &it->second; }

const FilterRegistry& FilterRegistry::WithDefaults() {
    static const FilterRegistry kCachedDefaults = []() {
        FilterRegistry defaults;
    defaults.Register(L"ext", {[](std::wstring_view v) -> std::optional<FilterValue> {
        const auto exts = SplitExtensions(v);
        if (exts.empty()) return std::nullopt;
        return FilterValue(std::wstring(v));
    }, [](const FilterValue& v) {
        const auto exts = SplitExtensions(std::get<std::wstring>(v));
        return [exts](const Candidate& c) {
            return std::any_of(exts.begin(), exts.end(), [&](const std::wstring& ext) {
                return HasOrdinalExtensionWide(c.name, ext);
            });
        };
    }, [](const FilterValue& v) {
        const auto exts = SplitExtensions(std::get<std::wstring>(v));
        return [exts](const CandidateView& c) {
            return std::any_of(exts.begin(), exts.end(), [&](const std::wstring& ext) {
                return HasOrdinalExtension16(c.name, ext);
            });
        };
    }});
    defaults.Register(L"name", {[](std::wstring_view value) -> std::optional<FilterValue> {
        return value.empty() ? std::nullopt : std::optional<FilterValue>(std::wstring(value));
    }, [](const FilterValue& value) {
        const auto needle = PrepareAsciiFoldNeedle(std::get<std::wstring>(value));
        return [needle](const Candidate& candidate) { return AsciiFoldContains(candidate.name, needle); };
    }, [](const FilterValue& value) {
        const auto text = std::get<std::wstring>(value);
        const auto foldedText = IsAscii(text) ? FoldAscii16(text) : std::u16string{};
        const auto foldedShifts = BuildAsciiShifts(foldedText);
        const size_t foldedAnchorIndex = ChooseAsciiAnchor(foldedText);
        const char16_t foldedAnchor = foldedText.empty() ? 0 : foldedText[foldedAnchorIndex];
        return [text, foldedText, foldedShifts, foldedAnchor, foldedAnchorIndex](const CandidateView& candidate) {
            return OrdinalContains16Prepared(candidate.name, text, foldedText, foldedShifts,
                                             candidate.nameIsAscii, foldedAnchor, foldedAnchorIndex);
        };
    }});
    defaults.Register(L"folder", {[](std::wstring_view value) -> std::optional<FilterValue> {
        return value.empty() ? std::nullopt : std::optional<FilterValue>(std::wstring(value));
    }, [](const FilterValue& value) {
        const auto needle = PrepareAsciiFoldNeedle(std::get<std::wstring>(value));
        return [needle](const Candidate& candidate) { return AsciiFoldContains(candidate.folder, needle); };
    }, [](const FilterValue& value) {
        const auto needle = PrepareAsciiFoldNeedle(std::get<std::wstring>(value));
        return [needle](const CandidateView& candidate) { return AsciiFoldContains(candidate.folder, needle); };
    }});
    defaults.Register(L"path", {[](std::wstring_view value) -> std::optional<FilterValue> {
        return value.empty() ? std::nullopt : std::optional<FilterValue>(std::wstring(value));
    }, [](const FilterValue& value) {
        const auto needle = PrepareAsciiFoldNeedle(std::get<std::wstring>(value));
        return [needle](const Candidate& candidate) { return MatchesFullPathWide(candidate.folder, candidate.name, needle); };
    }, [](const FilterValue& value) {
        const auto needle = PrepareAsciiFoldNeedle(std::get<std::wstring>(value));
        return [needle](const CandidateView& candidate) { return MatchesFullPath16(candidate.folder, candidate.name, needle); };
    }});
    defaults.Register(L"size", {ParseSizeFilter, MakeSizePredicate, [](const FilterValue& value) {
        const auto filter = std::get<SizeFilter>(value);
        return [filter](const CandidateView& c) { switch (filter.op) { case SizeFilter::Op::Equal: return c.sizeBytes == filter.first; case SizeFilter::Op::Greater: return c.sizeBytes > filter.first; case SizeFilter::Op::GreaterEqual: return c.sizeBytes >= filter.first; case SizeFilter::Op::Less: return c.sizeBytes < filter.first; case SizeFilter::Op::LessEqual: return c.sizeBytes <= filter.first; case SizeFilter::Op::Range: return c.sizeBytes >= filter.first && c.sizeBytes <= filter.second; } return false; };
    }});
    // allocated-size-search-filter D1/D2/D3: ondisk: is the single canonical
    // allocated-size key, reusing the SizeFilter numeric grammar and gating
    // every numeric predicate on allocatedSizeKnown.
    defaults.Register(L"ondisk", {ParseSizeFilter, MakeAllocatedSizePredicate, [](const FilterValue& value) {
        const auto filter = std::get<SizeFilter>(value);
        return [filter](const CandidateView& c) {
            if (!c.allocatedSizeKnown) return false;
            switch (filter.op) {
                case SizeFilter::Op::Equal: return c.allocatedSizeBytes == filter.first;
                case SizeFilter::Op::Greater: return c.allocatedSizeBytes > filter.first;
                case SizeFilter::Op::GreaterEqual: return c.allocatedSizeBytes >= filter.first;
                case SizeFilter::Op::Less: return c.allocatedSizeBytes < filter.first;
                case SizeFilter::Op::LessEqual: return c.allocatedSizeBytes <= filter.first;
                case SizeFilter::Op::Range: return c.allocatedSizeBytes >= filter.first && c.allocatedSizeBytes <= filter.second;
            }
            return false;
        };
    }});
    auto makeModifiedView = [](const FilterValue& value) {
        const auto filter = std::get<DateFilter>(value);
        return [filter](const CandidateView& c) { return EvalDateFilter(filter, c.modifiedTime); };
    };
    defaults.Register(L"modified", {ParseDateFilter, MakeDatePredicate, makeModifiedView});
    defaults.Register(L"date", {ParseDateFilter, MakeDatePredicate, makeModifiedView});
    defaults.Register(L"created", {ParseDateFilter, MakeCreatedDatePredicate, [](const FilterValue& value) {
        const auto filter = std::get<DateFilter>(value);
        return [filter](const CandidateView& c) { return EvalDateFilter(filter, c.createdTime); };
    }});
    defaults.Register(L"is", {[](std::wstring_view v) -> std::optional<FilterValue> {
        const auto x = Lower(v);
        return (x == L"folder" || x == L"dir" || x == L"file" || x == L"empty")
            ? std::optional<FilterValue>(x) : std::nullopt;
    }, [](const FilterValue& v) {
        const auto k = std::get<std::wstring>(v);
        return [k](const Candidate& c) {
            if (k == L"folder" || k == L"dir") return c.isDirectory;
            if (k == L"file") return !c.isDirectory;
            if (k == L"empty") return !c.isDirectory && c.sizeBytes == 0;
            return false;
        };
    }, [](const FilterValue& v) {
        const auto k = std::get<std::wstring>(v);
        return [k](const CandidateView& c) {
            if (k == L"folder" || k == L"dir") return c.isDirectory;
            if (k == L"file") return !c.isDirectory;
            if (k == L"empty") return !c.isDirectory && c.sizeBytes == 0;
            return false;
        };
    }});
    defaults.Register(L"regex", {[](std::wstring_view v) -> std::optional<FilterValue> {
        if (v.empty() || v.size() > 256) return std::nullopt;
        try {
            std::wregex test(v.begin(), v.end(), std::regex_constants::ECMAScript | std::regex_constants::icase);
            (void)test;
            return FilterValue(std::wstring(v));
        } catch (const std::regex_error&) {
            return std::nullopt;
        }
    }, [](const FilterValue& v) {
        const auto pattern = std::get<std::wstring>(v);
        auto compiled = std::make_shared<std::wregex>(pattern, std::regex_constants::ECMAScript | std::regex_constants::icase);
        return [compiled](const Candidate& c) {
            try { return std::regex_search(c.name, *compiled); } catch (const std::regex_error&) { return false; }
        };
    }, [](const FilterValue& v) {
        const auto pattern = std::get<std::wstring>(v);
        auto compiled = std::make_shared<std::wregex>(pattern, std::regex_constants::ECMAScript | std::regex_constants::icase);
        return [compiled](const CandidateView& c) {
            std::wstring name;
            name.reserve(c.name.size());
            for (char16_t ch : c.name) name.push_back(static_cast<wchar_t>(ch));
            try { return std::regex_search(name, *compiled); } catch (const std::regex_error&) { return false; }
        };
    }});
    defaults.Register(L"kind", {[](std::wstring_view v) -> std::optional<FilterValue> {
        const auto x = Lower(v);
        return (x == L"document" || x == L"image" || x == L"video" || x == L"audio" || x == L"archive" ||
                x == L"code" || x == L"executable" || x == L"folder" || x == L"file")
            ? std::optional<FilterValue>(x) : std::nullopt;
    }, [](const FilterValue& v) {
        const auto k = std::get<std::wstring>(v);
        return [k](const Candidate& c) { return MatchesKindWide(k, c); };
    }, [](const FilterValue& v) {
        const auto k = std::get<std::wstring>(v);
        return [k](const CandidateView& c) { return MatchesKind16(k, c); };
    }});
        return defaults;
    }();
    return kCachedDefaults;
}

bool Query::Matches(const Candidate& candidate) const {
    if (!orBranches.empty()) {
        return std::any_of(orBranches.begin(), orBranches.end(), [&](const QueryBranch& b) {
            return std::all_of(b.predicates.begin(), b.predicates.end(), [&](const auto& p) { return p(candidate); });
        });
    }
    return std::all_of(predicates.begin(), predicates.end(), [&](const auto& p) { return p(candidate); });
}
bool Query::MatchesWithoutFolder(const Candidate& candidate) const {
    if (!orBranches.empty()) {
        return std::any_of(orBranches.begin(), orBranches.end(), [&](const QueryBranch& b) {
            return std::all_of(b.predicatesWithoutFolder.begin(), b.predicatesWithoutFolder.end(),
                               [&](const auto& p) { return p(candidate); });
        });
    }
    return std::all_of(predicatesWithoutFolder.begin(), predicatesWithoutFolder.end(),
                       [&](const auto& predicate) { return predicate(candidate); });
}
namespace {

bool EvaluateViewPredicates(const std::vector<ViewPredicate>& predicates,
                            const std::vector<PredicateKind>& kinds,
                            const CandidateView& candidate,
                            MatchDiagnostics* diagnostics) {
    DiagnosticsScope scope(diagnostics);
    for (size_t index = 0; index < predicates.size(); ++index) {
        const PredicateKind kind = index < kinds.size() ? kinds[index] : PredicateKind::Unknown;
        if (diagnostics != nullptr) {
            ++diagnostics->predicateEvaluations;
            if (kind == PredicateKind::LiteralName || kind == PredicateKind::GlobName ||
                kind == PredicateKind::FolderName) {
                ++diagnostics->termEvaluations;
            }
        }
        const auto start = diagnostics != nullptr ? Clock::now() : Clock::time_point{};
        const bool matched = predicates[index](candidate);
        if (diagnostics != nullptr) {
            const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            diagnostics->predicateDispatchMs += elapsed;
            switch (kind) {
                case PredicateKind::LiteralName:
                    ++diagnostics->substringSearches;
                    diagnostics->substringMatchingMs += elapsed;
                    break;
                case PredicateKind::GlobName:
                    ++diagnostics->globMatches;
                    diagnostics->globMatchingMs += elapsed;
                    break;
                case PredicateKind::FolderName:
                    ++diagnostics->substringSearches;
                    diagnostics->folderMatchingMs += elapsed;
                    break;
                case PredicateKind::Extension:
                    ++diagnostics->extensionPredicates;
                    diagnostics->extensionMatchingMs += elapsed;
                    break;
                case PredicateKind::Size:
                case PredicateKind::AllocatedSize:
                case PredicateKind::Modified:
                case PredicateKind::Kind:
                    ++diagnostics->metadataPredicates;
                    diagnostics->metadataMatchingMs += elapsed;
                    break;
                case PredicateKind::Unknown:
                    break;
            }
        }
        if (!matched) {
            if (diagnostics != nullptr) ++diagnostics->earlyRejects;
            return false;
        }
        if (diagnostics != nullptr) ++diagnostics->predicateMatches;
    }
    return true;
}

bool MatchSimpleLiteral(const Query& query, const CandidateView& candidate) {
    return OrdinalContains16Prepared(candidate.name, query.simpleLiteralTerm, query.simpleLiteralFolded,
                                     query.simpleLiteralShifts, candidate.nameIsAscii,
                                     query.simpleLiteralAnchor, query.simpleLiteralAnchorIndex);
}

bool EvaluateSimpleLiteral(const Query& query, const CandidateView& candidate,
                           MatchDiagnostics* diagnostics) {
    if (diagnostics == nullptr) return MatchSimpleLiteral(query, candidate);
    DiagnosticsScope scope(diagnostics);
    if (diagnostics != nullptr) {
        ++diagnostics->predicateEvaluations;
        ++diagnostics->termEvaluations;
        ++diagnostics->substringSearches;
    }
    const auto start = diagnostics != nullptr ? Clock::now() : Clock::time_point{};
    const bool matched = MatchSimpleLiteral(query, candidate);
    if (diagnostics != nullptr) {
        const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        diagnostics->predicateDispatchMs += elapsed;
        diagnostics->substringMatchingMs += elapsed;
        if (matched) ++diagnostics->predicateMatches;
        else ++diagnostics->earlyRejects;
    }
    return matched;
}

} // namespace

bool Query::MatchesView(const CandidateView& candidate, MatchDiagnostics* diagnostics) const {
    if (!viewCompatible) return false;
    if (!orBranches.empty()) {
        return std::any_of(orBranches.begin(), orBranches.end(), [&](const QueryBranch& b) {
            return EvaluateViewPredicates(b.viewPredicates, b.viewPredicateKinds, candidate, diagnostics);
        });
    }
    if (simpleLiteralName) return EvaluateSimpleLiteral(*this, candidate, diagnostics);
    return EvaluateViewPredicates(viewPredicates, viewPredicateKinds, candidate, diagnostics);
}
bool Query::MatchesViewWithoutFolder(const CandidateView& candidate, MatchDiagnostics* diagnostics) const {
    if (!viewCompatible) return false;
    if (!orBranches.empty()) {
        return std::any_of(orBranches.begin(), orBranches.end(), [&](const QueryBranch& b) {
            return EvaluateViewPredicates(b.viewPredicatesWithoutFolder, b.viewPredicateWithoutFolderKinds, candidate, diagnostics);
        });
    }
    if (simpleLiteralName) return EvaluateSimpleLiteral(*this, candidate, diagnostics);
    return EvaluateViewPredicates(viewPredicatesWithoutFolder,
                                  viewPredicateWithoutFolderKinds, candidate, diagnostics);
}
bool OrdinalContains(std::wstring_view h, std::wstring_view n) { if (n.empty()) return true; for (size_t i = 0; i + n.size() <= h.size(); ++i) if (CompareStringOrdinal(h.data() + i, static_cast<int>(n.size()), n.data(), static_cast<int>(n.size()), TRUE) == CSTR_EQUAL) return true; return false; }
bool GlobMatches(std::wstring_view text, std::wstring_view pattern) {
    const auto width = [](std::wstring_view value, size_t offset) -> size_t {
        if (offset + 1 < value.size() && IS_HIGH_SURROGATE(value[offset]) && IS_LOW_SURROGATE(value[offset + 1])) return 2;
        return 1;
    };
    size_t textIndex = 0, patternIndex = 0, star = std::wstring_view::npos, saved = 0;
    while (textIndex < text.size()) {
        if (patternIndex < pattern.size() && pattern[patternIndex] == L'?') {
            textIndex += width(text, textIndex);
            ++patternIndex;
        } else if (patternIndex < pattern.size() && pattern[patternIndex] != L'*') {
            const size_t textWidth = width(text, textIndex);
            const size_t patternWidth = width(pattern, patternIndex);
            if (textWidth == patternWidth && CompareStringOrdinal(text.data() + textIndex, static_cast<int>(textWidth),
                    pattern.data() + patternIndex, static_cast<int>(patternWidth), TRUE) == CSTR_EQUAL) {
                textIndex += textWidth;
                patternIndex += patternWidth;
            } else if (star != std::wstring_view::npos) {
                patternIndex = star + 1;
                saved += width(text, saved);
                textIndex = saved;
            } else return false;
        } else if (patternIndex < pattern.size() && pattern[patternIndex] == L'*') {
            star = patternIndex++;
            saved = textIndex;
        } else if (star != std::wstring_view::npos) {
            patternIndex = star + 1;
            saved += width(text, saved);
            textIndex = saved;
        } else return false;
    }
    while (patternIndex < pattern.size() && pattern[patternIndex] == L'*') ++patternIndex;
    return patternIndex == pattern.size();
}
AsciiFoldNeedle PrepareAsciiFoldNeedle(std::wstring_view value) {
    AsciiFoldNeedle needle;
    needle.value = std::wstring(value);
    needle.ascii = IsAscii(value);
    if (!needle.ascii) return needle;
    needle.folded = FoldAscii16(value);
    if (!needle.folded.empty()) {
        needle.anchorIndex = ChooseAsciiAnchor(needle.folded);
        needle.anchor = needle.folded[needle.anchorIndex];
        needle.shifts = BuildAsciiShifts(needle.folded);
    }
    return needle;
}

bool AsciiFoldContains(std::wstring_view haystack, const AsciiFoldNeedle& needle) {
    // Non-ASCII and empty needles keep exact ordinal semantics via fallback.
    if (!needle.ascii || needle.folded.empty()) return OrdinalContains(haystack, needle.value);
    if (haystack.size() < needle.folded.size()) return false;
    return needle.folded.size() >= 4 ? BoyerMooreHorspoolContainsWide(haystack, needle)
                                     : AnchorContainsFoldWide(haystack, needle);
}

bool AsciiFoldEquals(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size()) return false;
    for (size_t index = 0; index < right.size(); ++index) {
        if (static_cast<char16_t>(FoldAsciiWideChar(left[index])) !=
            FoldAscii16Char(static_cast<char16_t>(right[index]))) {
            return false;
        }
    }
    return true;
}

bool AsciiFoldStartsWith(std::wstring_view value, std::wstring_view prefix) {
    if (value.size() < prefix.size()) return false;
    return AsciiFoldEquals(value.substr(0, prefix.size()), prefix);
}

Query ParseQuery(std::wstring_view text, const FilterRegistry& registry) {
    Query query;
    const auto rawTokens = TokenizeRich(text);

    // Split token stream into OR-separated branches (unquoted "OR" or "|").
    std::vector<std::vector<RawToken>> branches(1);
    for (const auto& rt : rawTokens) {
        if (!rt.quoted && (rt.text == L"|" || rt.text == L"OR")) {
            if (!branches.back().empty()) {
                branches.emplace_back();
            }
            continue;
        }
        branches.back().push_back(rt);
    }
    if (branches.size() > 1 && branches.back().empty()) {
        branches.pop_back();
    }
    const bool hasOr = branches.size() > 1;
    std::wstring simpleLiteralTerm;
    bool hasNegation = false;

    for (const auto& branchTokens : branches) {
        QueryBranch branch;
        const auto addPredicate = [&](Predicate predicate, ViewPredicate viewPredicate, bool requiresFolder,
                                      PredicateKind kind, bool negated) {
            if (negated) {
                hasNegation = true;
                Predicate orig = std::move(predicate);
                predicate = [orig = std::move(orig)](const Candidate& c) { return !orig(c); };
                if (viewPredicate) {
                    ViewPredicate origView = std::move(viewPredicate);
                    viewPredicate = [origView = std::move(origView)](const CandidateView& c) { return !origView(c); };
                }
            }
            if (requiresFolder) {
                query.requiresFolder = true;
            }
            if (hasOr) {
                branch.predicates.push_back(predicate);
                if (!requiresFolder) branch.predicatesWithoutFolder.push_back(std::move(predicate));
                if (!viewPredicate) {
                    query.viewCompatible = false;
                } else {
                    branch.viewPredicates.push_back(viewPredicate);
                    branch.viewPredicateKinds.push_back(kind);
                    if (!requiresFolder) {
                        branch.viewPredicatesWithoutFolder.push_back(std::move(viewPredicate));
                        branch.viewPredicateWithoutFolderKinds.push_back(kind);
                    }
                }
            } else {
                query.predicates.push_back(predicate);
                if (!requiresFolder) {
                    query.predicatesWithoutFolder.push_back(std::move(predicate));
                }
                if (!viewPredicate) {
                    query.viewCompatible = false;
                } else {
                    query.viewPredicates.push_back(viewPredicate);
                    query.viewPredicateKinds.push_back(kind);
                    if (!requiresFolder) {
                        query.viewPredicatesWithoutFolder.push_back(std::move(viewPredicate));
                        query.viewPredicateWithoutFolderKinds.push_back(kind);
                    }
                }
            }
        };

        for (const auto& rawTok : branchTokens) {
            std::wstring token = rawTok.text;
            bool negated = false;
            if (!rawTok.quoted && token.size() >= 2 && (token[0] == L'!' || token[0] == L'-')) {
                const bool explicitBang = token[0] == L'!';
                const std::wstring_view rest = std::wstring_view(token).substr(1);
                const size_t restColon = rest.find(L':');
                const bool isNegatedFilter = restColon != std::wstring_view::npos &&
                                             registry.Find(rest.substr(0, restColon)) != nullptr;
                if (explicitBang || branchTokens.size() > 1 || isNegatedFilter) {
                    negated = true;
                    token.erase(0, 1);
                }
            }
            // Drive-prefixed path tokens (e.g. C:\Users\foo) match full path
            // instead of being misread as an unknown filter key "C".
            if (IsDrivePrefixedToken(token)) {
                const auto needle = PrepareAsciiFoldNeedle(token);
                if (!negated) {
                    if (query.primaryTerm.empty()) query.primaryTerm = token;
                    query.highlightTerms.push_back(token);
                }
                addPredicate(
                    [needle](const Candidate& candidate) { return MatchesFullPathWide(candidate.folder, candidate.name, needle); },
                    [needle](const CandidateView& candidate) { return MatchesFullPath16(candidate.folder, candidate.name, needle); },
                    true, PredicateKind::FolderName, negated);
                continue;
            }

            const size_t colon = token.find(L':');
            if (colon != std::wstring::npos) {
                const auto key = std::wstring_view(token).substr(0, colon);
                const auto value = std::wstring_view(token).substr(colon + 1);
                if (const auto* definition = registry.Find(key)) {
                    const auto parsed = definition->parseValue(value);
                    if (parsed) {
                        const auto normalizedKey = Lower(key);
                        const bool requiresFolder = normalizedKey == L"folder" || normalizedKey == L"path";
                        const PredicateKind kind = normalizedKey == L"name" ? PredicateKind::LiteralName
                            : (normalizedKey == L"folder" || normalizedKey == L"path") ? PredicateKind::FolderName
                            : normalizedKey == L"ext" ? PredicateKind::Extension
                            : normalizedKey == L"size" ? PredicateKind::Size
                            : normalizedKey == L"ondisk" ? PredicateKind::AllocatedSize
                            : (normalizedKey == L"modified" || normalizedKey == L"date" || normalizedKey == L"created") ? PredicateKind::Modified
                            : (normalizedKey == L"kind" || normalizedKey == L"is") ? PredicateKind::Kind
                            : PredicateKind::Unknown;
                        if (kind == PredicateKind::LiteralName && !negated) {
                            simpleLiteralTerm = std::get<std::wstring>(*parsed);
                            if (query.primaryTerm.empty()) query.primaryTerm = simpleLiteralTerm;
                            query.highlightTerms.push_back(simpleLiteralTerm);
                            if (!hasOr && simpleLiteralTerm.size() >= 3 && IsAscii(simpleLiteralTerm)) {
                                query.foldedAsciiLiteralTerms.push_back(FoldAscii16(simpleLiteralTerm));
                            }
                        }
                        const ViewPredicate viewPredicate = definition->makeViewPredicate
                            ? definition->makeViewPredicate(*parsed) : ViewPredicate{};
                        addPredicate(definition->makePredicate(*parsed), viewPredicate, requiresFolder, kind, negated);
                    } else {
                        query.invalidFilters.push_back(std::wstring(key));
                    }
                    continue;
                }
                query.unrecognizedKeys.push_back(std::wstring(key));
            }
            if (token.find_first_of(L"*?") != std::wstring::npos) {
                addPredicate([token](const Candidate& candidate) { return GlobMatches(candidate.name, token); },
                             [token](const CandidateView& candidate) { return GlobMatches16(candidate.name, token); },
                             false, PredicateKind::GlobName, negated);
            } else {
                if (!negated) {
                    if (query.primaryTerm.empty()) query.primaryTerm = token;
                    query.highlightTerms.push_back(token);
                    simpleLiteralTerm = token;
                }
                const auto foldedToken = IsAscii(token) ? FoldAscii16(token) : std::u16string{};
                if (!negated && !hasOr && foldedToken.size() >= 3) {
                    query.foldedAsciiLiteralTerms.push_back(foldedToken);
                }
                const auto foldedTokenShifts = BuildAsciiShifts(foldedToken);
                const size_t foldedAnchorIndex = ChooseAsciiAnchor(foldedToken);
                const char16_t foldedAnchor = foldedToken.empty() ? 0 : foldedToken[foldedAnchorIndex];
                const auto asciiNeedle = PrepareAsciiFoldNeedle(token);
                addPredicate([asciiNeedle](const Candidate& candidate) { return AsciiFoldContains(candidate.name, asciiNeedle); },
                             [token, foldedToken, foldedTokenShifts, foldedAnchor, foldedAnchorIndex](const CandidateView& candidate) {
                                 return OrdinalContains16Prepared(candidate.name, token, foldedToken, foldedTokenShifts,
                                                                  candidate.nameIsAscii, foldedAnchor, foldedAnchorIndex);
                             }, false,
                             PredicateKind::LiteralName, negated);
            }
        }
        if (hasOr) {
            query.orBranches.push_back(std::move(branch));
        }
    }

    if (!hasOr && !hasNegation && query.viewCompatible && !query.requiresFolder && query.predicates.size() == 1 &&
        query.viewPredicateKinds.size() == 1 && query.viewPredicateKinds.front() == PredicateKind::LiteralName &&
        !simpleLiteralTerm.empty()) {
        query.simpleLiteralName = true;
        query.simpleLiteralTerm = std::move(simpleLiteralTerm);
        query.simpleLiteralFolded = IsAscii(query.simpleLiteralTerm)
            ? FoldAscii16(query.simpleLiteralTerm) : std::u16string{};
        query.simpleLiteralAnchorIndex = ChooseAsciiAnchor(query.simpleLiteralFolded);
        query.simpleLiteralAnchor = query.simpleLiteralFolded.empty()
            ? 0 : query.simpleLiteralFolded[query.simpleLiteralAnchorIndex];
        query.simpleLiteralShifts = BuildAsciiShifts(query.simpleLiteralFolded);
    }
    return query;
}

int CompareOrdinal16(std::u16string_view left, std::wstring_view right) {
    if (gActiveDiagnostics != nullptr) ++gActiveDiagnostics->caseInsensitiveComparisons;
    return CompareStringOrdinal(reinterpret_cast<const wchar_t*>(left.data()), static_cast<int>(left.size()),
                                right.data(), static_cast<int>(right.size()), TRUE) - CSTR_EQUAL;
}

namespace {

bool FoldedEquals16(std::u16string_view name, std::wstring_view term) {
    if (name.size() != term.size()) return false;
    if (IsAscii(term)) {
        for (size_t index = 0; index < name.size(); ++index) {
            if (FoldAscii16Char(name[index]) != static_cast<char16_t>(FoldAsciiWideChar(term[index]))) {
                return false;
            }
        }
        return true;
    }
    return CompareOrdinal16(name, term) == 0;
}

bool FoldedStartsWith16(std::u16string_view name, std::wstring_view term) {
    if (term.size() > name.size()) return false;
    if (IsAscii(term)) {
        for (size_t index = 0; index < term.size(); ++index) {
            if (FoldAscii16Char(name[index]) != static_cast<char16_t>(FoldAsciiWideChar(term[index]))) {
                return false;
            }
        }
        return true;
    }
    return CompareOrdinal16(name.substr(0, term.size()), term) == 0;
}

bool FoldedContains16(std::u16string_view name, std::wstring_view term) {
    if (term.empty()) return true;
    if (term.size() > name.size()) return false;
    if (IsAscii(term)) {
        for (size_t start = 0; start + term.size() <= name.size(); ++start) {
            bool equal = true;
            for (size_t index = 0; index < term.size(); ++index) {
                if (FoldAscii16Char(name[start + index])
                    != static_cast<char16_t>(FoldAsciiWideChar(term[index]))) {
                    equal = false;
                    break;
                }
            }
            if (equal) return true;
        }
        return false;
    }
    for (size_t start = 0; start + term.size() <= name.size(); ++start) {
        if (CompareOrdinal16(name.substr(start, term.size()), term) == 0) return true;
    }
    return false;
}

}  // namespace

MatchTier ClassifyMatchView(std::u16string_view name, std::wstring_view term) {
    // review-C finding 1: mirror ClassifyMatch's explicit empty-term guard. A
    // filter-only query carries an empty primaryTerm, and without this the
    // view classifier returned Prefix/Exact where the owning classifier
    // returns Substring -- which made the descending-Relevance admission skip
    // rows the full path retains.
    if (term.empty()) return MatchTier::Substring;
    std::u16string_view stem = name;
    const size_t dot = stem.find_last_of(u'.');
    if (dot != std::u16string_view::npos) stem = stem.substr(0, dot);
    if (FoldedEquals16(stem, term) || FoldedEquals16(name, term)) return MatchTier::Exact;
    if (FoldedStartsWith16(name, term)) return MatchTier::Prefix;
    if (FoldedContains16(name, term)) return MatchTier::Substring;
    return MatchTier::PathOnly;
}

} // namespace ffsearch
