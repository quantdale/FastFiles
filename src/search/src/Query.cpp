#include "ffsearch/Query.h"
#include "ffsearch/Path.h"
#include "ffsearch/Search.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <emmintrin.h>
#include <intrin.h>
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

template <typename CharT>
bool FoldedWindowEquals(const CharT* haystack, size_t start, std::u16string_view folded) noexcept {
    static_assert(sizeof(CharT) == 2);
    for (size_t index = 0; index < folded.size(); ++index) {
        if (FoldAscii16Char(static_cast<char16_t>(haystack[start + index])) != folded[index]) return false;
    }
    return true;
}

// SSE2-accelerated ASCII case-insensitive substring search over 16-bit code
// units (both char16_t and Windows wchar_t). For any lowercase ASCII letter
// `a` in [0x61..0x7A], `(ch | 0x20) == a` holds iff `ch == a` or `ch == a-32`
// across all 65,536 uint16_t values, so non-ASCII haystack code units never
// false-match. For non-letters `<= 0x7F`, direct equality is exact.
template <typename CharT>
bool Sse2ContainsFold(std::basic_string_view<CharT> haystack, std::u16string_view folded) noexcept {
    static_assert(sizeof(CharT) == 2);
    const size_t n = haystack.size();
    const size_t m = folded.size();
    if (m == 0) return true;
    if (n < m) return false;
    const CharT* const data = haystack.data();

    const char16_t first = folded[0];
    const bool firstIsLetter = (first >= u'a' && first <= u'z');
    const __m128i vCaseBit = _mm_set1_epi16(0x0020);
    const __m128i vFirst = _mm_set1_epi16(static_cast<short>(first));

    if (m == 1) {
        size_t pos = 0;
        for (; pos + 8 <= n; pos += 8) {
            __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
            if (firstIsLetter) chunk = _mm_or_si128(chunk, vCaseBit);
            if (_mm_movemask_epi8(_mm_cmpeq_epi16(chunk, vFirst)) != 0) return true;
        }
        for (; pos < n; ++pos) {
            if (FoldAscii16Char(static_cast<char16_t>(data[pos])) == first) return true;
        }
        return false;
    }

    const char16_t last = folded[m - 1];
    const bool lastIsLetter = (last >= u'a' && last <= u'z');
    const __m128i vLast = _mm_set1_epi16(static_cast<short>(last));
    const size_t numStarts = n - m + 1;
    size_t pos = 0;
    for (; pos + 8 <= numStarts; pos += 8) {
        __m128i cFirst = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
        __m128i cLast = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos + m - 1));
        if (firstIsLetter) cFirst = _mm_or_si128(cFirst, vCaseBit);
        if (lastIsLetter) cLast = _mm_or_si128(cLast, vCaseBit);
        int mask = _mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi16(cFirst, vFirst),
                                                   _mm_cmpeq_epi16(cLast, vLast)));
        while (mask != 0) {
            unsigned long bit = 0;
            _BitScanForward(&bit, static_cast<unsigned long>(mask));
            const size_t start = pos + (bit >> 1);
            if (m == 2) return true;
            bool innerEq = true;
            for (size_t k = 1; k + 1 < m; ++k) {
                if (FoldAscii16Char(static_cast<char16_t>(data[start + k])) != folded[k]) {
                    innerEq = false;
                    break;
                }
            }
            if (innerEq) return true;
            mask &= ~(3 << bit);
        }
    }
    for (; pos < numStarts; ++pos) {
        if (FoldAscii16Char(static_cast<char16_t>(data[pos])) == first &&
            FoldAscii16Char(static_cast<char16_t>(data[pos + m - 1])) == last) {
            if (m == 2 || FoldedWindowEquals(data, pos, folded)) return true;
        }
    }
    return false;
}

template <typename CharT>
bool AsciiFoldStartsWith16(std::basic_string_view<CharT> value, std::u16string_view foldedPrefix) noexcept {
    static_assert(sizeof(CharT) == 2);
    if (value.size() < foldedPrefix.size()) return false;
    return FoldedWindowEquals(value.data(), 0, foldedPrefix);
}

template <typename CharT>
bool AsciiFoldEndsWith16(std::basic_string_view<CharT> value, std::u16string_view foldedSuffix) noexcept {
    static_assert(sizeof(CharT) == 2);
    if (value.size() < foldedSuffix.size()) return false;
    return FoldedWindowEquals(value.data(), value.size() - foldedSuffix.size(), foldedSuffix);
}

// Public prepared-needle surface (declared in Query.h); defined at namespace
// scope below together with the other exported matchers.

constexpr wchar_t FoldAsciiWideChar(wchar_t value) {
    return value >= L'A' && value <= L'Z' ? static_cast<wchar_t>(value + (L'a' - L'A')) : value;
}

// Single dispatch point for prepared literal matching over projection views.
bool OrdinalContains16Prepared(std::u16string_view haystack, std::wstring_view needle,
                               std::u16string_view foldedNeedle,
                               const std::array<size_t, 128>& /*shifts*/,
                               bool nameIsAscii,
                               char16_t /*anchor*/, size_t /*anchorIndex*/) {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    if (!foldedNeedle.empty() && nameIsAscii) {
        return Sse2ContainsFold(haystack, foldedNeedle);
    }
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

// Pre-compiled O(1) extension matcher for `ext:` and `kind:` predicates.
// Finds the final '.' once via reverse scan, rejects impossible lengths via
// a 64-bit length bitmask, packs short (<= 8 char) pure-ASCII extensions into
// a uint64_t for inline/open-addressed lookup with zero Win32 calls, and falls
// back to exact CompareStringOrdinal whenever any non-ASCII code unit appears.
struct CompiledExtensionSet {
    static constexpr size_t kMaxInlineKeys = 4;

    size_t minLen = (std::numeric_limits<size_t>::max)();
    size_t maxLen = 0;
    uint64_t lenMask = 0;
    std::array<uint64_t, kMaxInlineKeys> inlineKeys{};
    size_t inlineCount = 0;
    std::vector<uint64_t> hashTable;
    unsigned hashShift = 58;
    std::vector<std::string> longAsciiLower;
    std::vector<std::wstring> rawExts;
    std::vector<std::wstring> nonAsciiExts;

    static CompiledExtensionSet Build(const std::vector<std::wstring>& exts) {
        CompiledExtensionSet set;
        set.rawExts = exts;
        std::vector<uint64_t> shortKeys;
        shortKeys.reserve(exts.size());
        for (const auto& ext : exts) {
            if (ext.empty()) continue;
            if (ext.size() < set.minLen) set.minLen = ext.size();
            if (ext.size() > set.maxLen) set.maxLen = ext.size();
            if (ext.size() < 64) set.lenMask |= (uint64_t{1} << ext.size());
            bool pureAsciiNonNull = true;
            for (wchar_t ch : ext) {
                if (ch == 0 || ch > 0x7F) {
                    pureAsciiNonNull = false;
                    break;
                }
            }
            if (!pureAsciiNonNull) {
                set.nonAsciiExts.push_back(ext);
            } else if (ext.size() <= 8) {
                uint64_t key = 0;
                for (size_t i = 0; i < ext.size(); ++i) {
                    unsigned ch = static_cast<unsigned>(ext[i]);
                    if (ch >= 'A' && ch <= 'Z') ch += 32u;
                    key |= static_cast<uint64_t>(ch) << (i * 8u);
                }
                if (std::find(shortKeys.begin(), shortKeys.end(), key) == shortKeys.end()) {
                    shortKeys.push_back(key);
                }
            } else {
                std::string lowered;
                lowered.resize(ext.size());
                for (size_t i = 0; i < ext.size(); ++i) {
                    unsigned ch = static_cast<unsigned>(ext[i]);
                    if (ch >= 'A' && ch <= 'Z') ch += 32u;
                    lowered[i] = static_cast<char>(ch);
                }
                set.longAsciiLower.push_back(std::move(lowered));
            }
        }
        if (shortKeys.size() <= kMaxInlineKeys) {
            set.inlineCount = shortKeys.size();
            for (size_t i = 0; i < shortKeys.size(); ++i) set.inlineKeys[i] = shortKeys[i];
        } else {
            size_t tableSize = 16;
            unsigned bits = 4;
            while (tableSize < shortKeys.size() * 2) {
                tableSize <<= 1;
                ++bits;
            }
            set.hashShift = 64u - bits;
            set.hashTable.assign(tableSize, 0);
            const size_t mask = tableSize - 1;
            for (uint64_t key : shortKeys) {
                size_t pos = static_cast<size_t>((key * 0x9E3779B97F4A7C15ULL) >> set.hashShift) & mask;
                while (set.hashTable[pos] != 0) pos = (pos + 1) & mask;
                set.hashTable[pos] = key;
            }
        }
        return set;
    }

    static CompiledExtensionSet BuildFromLiterals(std::initializer_list<const wchar_t*> list) {
        std::vector<std::wstring> exts;
        exts.reserve(list.size());
        for (const wchar_t* s : list) exts.emplace_back(s);
        return Build(exts);
    }

    template <typename CharT>
    bool MatchesName(std::basic_string_view<CharT> name) const noexcept {
        static_assert(sizeof(CharT) == 2);
        size_t dot = name.size();
        const CharT* const data = name.data();
        while (dot > 0 && data[dot - 1] != static_cast<CharT>('.')) --dot;
        if (dot == 0) return false;
        const size_t extLen = name.size() - dot;
        if (extLen < minLen || extLen > maxLen) return false;
        if (extLen < 64 && (lenMask & (uint64_t{1} << extLen)) == 0) return false;

        if (extLen <= 8) {
            uint64_t key = 0;
            bool pureAscii = true;
            for (size_t i = 0; i < extLen; ++i) {
                const unsigned ch = static_cast<unsigned>(data[dot + i]);
                if (ch == 0 || ch > 0x7Fu) {
                    pureAscii = false;
                    break;
                }
                const unsigned folded = (ch >= 'A' && ch <= 'Z') ? (ch + 32u) : ch;
                key |= static_cast<uint64_t>(folded) << (i * 8u);
            }
            if (pureAscii) {
                if (inlineCount > 0) {
                    for (size_t i = 0; i < inlineCount; ++i) {
                        if (inlineKeys[i] == key) return true;
                    }
                } else if (!hashTable.empty()) {
                    const size_t mask = hashTable.size() - 1;
                    size_t pos = static_cast<size_t>((key * 0x9E3779B97F4A7C15ULL) >> hashShift) & mask;
                    while (true) {
                        const uint64_t slot = hashTable[pos];
                        if (slot == key) return true;
                        if (slot == 0) break;
                        pos = (pos + 1) & mask;
                    }
                }
                if (nonAsciiExts.empty()) return false;
                const wchar_t* extPtr = reinterpret_cast<const wchar_t*>(data + dot);
                for (const auto& candidateExt : nonAsciiExts) {
                    if (candidateExt.size() == extLen &&
                        CompareStringOrdinal(extPtr, static_cast<int>(extLen),
                                             candidateExt.data(), static_cast<int>(extLen), TRUE) == CSTR_EQUAL) {
                        return true;
                    }
                }
                return false;
            }
        } else if (!longAsciiLower.empty()) {
            bool pureAscii = true;
            for (size_t i = 0; i < extLen; ++i) {
                const unsigned ch = static_cast<unsigned>(data[dot + i]);
                if (ch == 0 || ch > 0x7Fu) {
                    pureAscii = false;
                    break;
                }
            }
            if (pureAscii) {
                for (const auto& target : longAsciiLower) {
                    if (target.size() != extLen) continue;
                    bool eq = true;
                    for (size_t i = 0; i < extLen; ++i) {
                        unsigned ch = static_cast<unsigned>(data[dot + i]);
                        if (ch >= 'A' && ch <= 'Z') ch += 32u;
                        if (static_cast<char>(ch) != target[i]) {
                            eq = false;
                            break;
                        }
                    }
                    if (eq) return true;
                }
                if (nonAsciiExts.empty()) return false;
            }
        }

        // Non-ASCII fallback: exact Win32 CompareStringOrdinal parity.
        const wchar_t* extPtr = reinterpret_cast<const wchar_t*>(data + dot);
        for (const auto& candidateExt : rawExts) {
            if (candidateExt.size() == extLen &&
                CompareStringOrdinal(extPtr, static_cast<int>(extLen),
                                     candidateExt.data(), static_cast<int>(extLen), TRUE) == CSTR_EQUAL) {
                return true;
            }
        }
        return false;
    }
};

// Conservative mandatory-literal extractor for ECMAScript case-insensitive
// regexes. Returns empty prefilter if any top-level alternation exists or no
// mandatory pure-ASCII literal runs can be proven. Zero false negatives.
struct RegexPrefilter {
    std::u16string prefixFolded;
    std::u16string suffixFolded;
    std::vector<std::u16string> requiredFoldedLiterals;

    bool Empty() const noexcept {
        return prefixFolded.empty() && suffixFolded.empty() && requiredFoldedLiterals.empty();
    }

    template <typename CharT>
    bool MightMatch(std::basic_string_view<CharT> name) const noexcept {
        static_assert(sizeof(CharT) == 2);
        if (!prefixFolded.empty() && !AsciiFoldStartsWith16(name, prefixFolded)) return false;
        if (!suffixFolded.empty() && !AsciiFoldEndsWith16(name, suffixFolded)) return false;
        for (const auto& lit : requiredFoldedLiterals) {
            if (!Sse2ContainsFold(name, lit)) return false;
        }
        return true;
    }
};

bool IsEscapableLiteralPunct(wchar_t ch) noexcept {
    switch (ch) {
        case L'.': case L'-': case L'_': case L'\\': case L'/':
        case L'+': case L'*': case L'?': case L'(': case L')':
        case L'[': case L']': case L'{': case L'}': case L'^':
        case L'$': case L'|':
            return true;
        default:
            return false;
    }
}

bool IsRegexMetaChar(wchar_t ch) noexcept {
    switch (ch) {
        case L'^': case L'$': case L'\\': case L'.': case L'*':
        case L'+': case L'?': case L'(': case L')': case L'[':
        case L']': case L'{': case L'}': case L'|':
            return true;
        default:
            return false;
    }
}

RegexPrefilter ExtractRegexPrefilter(std::wstring_view pattern) {
    RegexPrefilter prefilter;
    if (pattern.empty()) return prefilter;

    struct Run {
        std::u16string folded;
        bool startsAtAnchor = false;
        bool endsAtAnchor = false;
    };
    std::vector<Run> runs;
    std::u16string current;
    bool currentStartsAtAnchor = false;
    bool anchoredStart = false;

    const auto flushRun = [&](bool endsAtAnchor) {
        if (!current.empty()) {
            runs.push_back({std::move(current), currentStartsAtAnchor, endsAtAnchor});
            current.clear();
        }
        currentStartsAtAnchor = false;
    };

    size_t i = 0;
    const size_t n = pattern.size();
    while (i < n) {
        const wchar_t ch = pattern[i];
        if (ch == L'|') {
            // Top-level alternation: no single literal is mandatory across all branches.
            return RegexPrefilter{};
        }
        if (ch == L'^') {
            flushRun(false);
            if (i == 0) anchoredStart = true;
            ++i;
            continue;
        }
        if (ch == L'$') {
            flushRun(i + 1 == n);
            ++i;
            continue;
        }
        if (ch == L'[') {
            flushRun(false);
            ++i;
            bool inClass = true;
            while (i < n && inClass) {
                if (pattern[i] == L'\\' && i + 1 < n) {
                    i += 2;
                } else if (pattern[i] == L']') {
                    ++i;
                    inClass = false;
                } else {
                    ++i;
                }
            }
            if (i < n && (pattern[i] == L'*' || pattern[i] == L'+' || pattern[i] == L'?')) ++i;
            continue;
        }
        if (ch == L'(') {
            flushRun(false);
            int depth = 1;
            ++i;
            while (i < n && depth > 0) {
                if (pattern[i] == L'\\' && i + 1 < n) {
                    i += 2;
                } else if (pattern[i] == L'[') {
                    ++i;
                    while (i < n && pattern[i] != L']') {
                        if (pattern[i] == L'\\' && i + 1 < n) i += 2;
                        else ++i;
                    }
                    if (i < n) ++i;
                } else if (pattern[i] == L'(') {
                    ++depth;
                    ++i;
                } else if (pattern[i] == L')') {
                    --depth;
                    ++i;
                } else {
                    ++i;
                }
            }
            continue;
        }
        if (ch == L'.' || ch == L'*' || ch == L'+' || ch == L'?' || ch == L'{' || ch == L'}' || ch == L')') {
            flushRun(false);
            ++i;
            continue;
        }

        wchar_t lit = 0;
        bool isLit = false;
        size_t nextIdx = i + 1;
        if (ch == L'\\') {
            if (i + 1 < n && IsEscapableLiteralPunct(pattern[i + 1])) {
                lit = pattern[i + 1];
                isLit = true;
                nextIdx = i + 2;
            } else {
                flushRun(false);
                i = (i + 1 < n) ? (i + 2) : n;
                continue;
            }
        } else if (!IsRegexMetaChar(ch)) {
            lit = ch;
            isLit = true;
            nextIdx = i + 1;
        }

        if (!isLit || lit > 0x7F) {
            flushRun(false);
            i = nextIdx;
            continue;
        }

        // Check quantifier immediately following this literal atom.
        const wchar_t quant = nextIdx < n ? pattern[nextIdx] : L'\0';
        if (quant == L'*' || quant == L'?' || quant == L'{') {
            // Possibly zero occurrences -> NOT mandatory.
            flushRun(false);
            i = nextIdx + 1;
            continue;
        }
        if (current.empty() && anchoredStart && i == 1) {
            currentStartsAtAnchor = true;
        }
        current.push_back(FoldAscii16Char(static_cast<char16_t>(lit)));
        if (quant == L'+') {
            // At least one occurrence is mandatory, then break the contiguous run.
            flushRun(false);
            i = nextIdx + 1;
            continue;
        }
        i = nextIdx;
    }
    flushRun(false);

    for (auto& run : runs) {
        if (run.startsAtAnchor && prefilter.prefixFolded.empty()) {
            prefilter.prefixFolded = run.folded;
        } else if (run.endsAtAnchor && prefilter.suffixFolded.empty()) {
            prefilter.suffixFolded = run.folded;
        } else {
            prefilter.requiredFoldedLiterals.push_back(std::move(run.folded));
        }
    }
    return prefilter;
}

struct RawToken {
    std::wstring text;
    bool quoted = false;
    bool startsQuoted = false;
};

std::vector<RawToken> TokenizeRich(std::wstring_view text) {
    std::vector<RawToken> tokens;
    tokens.reserve(8);
    std::wstring current;
    current.reserve(text.size());
    bool quoted = false;
    bool tokenHadQuotes = false;
    bool tokenStartsQuoted = false;
    for (wchar_t c : text) {
        if (c == L'"') {
            if (!quoted && current.empty() && !tokenHadQuotes) {
                tokenStartsQuoted = true;
            }
            quoted = !quoted;
            tokenHadQuotes = true;
            continue;
        }
        if (!quoted && iswspace(c)) {
            if (!current.empty()) {
                tokens.push_back({std::move(current), tokenHadQuotes, tokenStartsQuoted});
                current.clear();
                current.reserve(text.size());
                tokenHadQuotes = false;
                tokenStartsQuoted = false;
            }
            continue;
        }
        if (!quoted && c == L'|') {
            if (!current.empty()) {
                tokens.push_back({std::move(current), tokenHadQuotes, tokenStartsQuoted});
                current.clear();
                current.reserve(text.size());
                tokenHadQuotes = false;
                tokenStartsQuoted = false;
            }
            tokens.push_back({L"|", false, false});
            continue;
        }
        current.push_back(c);
    }
    if (!current.empty()) {
        tokens.push_back({std::move(current), tokenHadQuotes, tokenStartsQuoted});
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
    if (value.empty()) return std::nullopt;
    const std::wstring lowered = Lower(value);
    constexpr uint64_t kKiB = 1024ULL;
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    if (lowered == L"empty") return SizeFilter{SizeFilter::Op::Equal, 0};
    if (lowered == L"tiny") return SizeFilter{SizeFilter::Op::Range, 1ULL, 10ULL * kKiB};
    if (lowered == L"small") return SizeFilter{SizeFilter::Op::Range, 10ULL * kKiB + 1ULL, 100ULL * kKiB};
    if (lowered == L"medium") return SizeFilter{SizeFilter::Op::Range, 100ULL * kKiB + 1ULL, 1ULL * kMiB};
    if (lowered == L"large") return SizeFilter{SizeFilter::Op::Range, 1ULL * kMiB + 1ULL, 16ULL * kMiB};
    if (lowered == L"huge") return SizeFilter{SizeFilter::Op::Range, 16ULL * kMiB + 1ULL, 128ULL * kMiB};
    if (lowered == L"gigantic") return SizeFilter{SizeFilter::Op::Greater, 128ULL * kMiB};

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

std::optional<SYSTEMTIME> ParseRangeDayLocalMidnight(std::wstring_view value) {
    const std::wstring lowered = Lower(value);
    if (lowered == L"today") {
        return CurrentLocalMidnight(CurrentFileTime());
    }
    if (lowered == L"yesterday") {
        const auto localToday = CurrentLocalMidnight(CurrentFileTime());
        if (!localToday) return std::nullopt;
        return ShiftLocalCalendarDays(*localToday, -1);
    }
    return ParseDayLocalMidnight(value);
}

std::optional<FilterValue> ParseDateFilter(std::wstring_view value) {
    if (value.empty()) return std::nullopt;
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
    if (lowered == L"last24hours" || lowered == L"last7days" || lowered == L"last30days") {
        const uint64_t days = lowered == L"last24hours" ? 1ULL : (lowered == L"last7days" ? 7ULL : 30ULL);
        const uint64_t now = CurrentFileTime();
        const uint64_t span = days * kFileTimeTicksPerDay;
        const uint64_t startUtc = now > span ? now - span : 0ULL;
        uint64_t endUtc = now;
        if (const auto localToday = CurrentLocalMidnight(now)) {
            if (const auto localEnd = LocalDayEndInclusiveUtc(*localToday)) {
                endUtc = (std::max)(endUtc, *localEnd);
            }
        }
        return DateFilter{DateFilter::Op::Range, startUtc, endUtc};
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
        const auto firstLocal = ParseRangeDayLocalMidnight(value.substr(0, range));
        const auto secondLocal = ParseRangeDayLocalMidnight(value.substr(range + 2));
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
        return DateFilter{DateFilter::Op::LessThan, *cutoff};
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
        while (!part.empty() && iswspace(part.front())) part.erase(0, 1);
        while (!part.empty() && iswspace(part.back())) part.pop_back();
        if (part.starts_with(L"*.")) part.erase(0, 2);
        while (!part.empty() && part.front() == L'.') part.erase(0, 1);
        if (!part.empty()) exts.push_back(std::move(part));
        if (sep == raw.size()) break;
        start = sep + 1;
    }
    return exts;
}

std::wstring NormalizePathSeparators(std::wstring_view value) {
    std::wstring result(value);
    std::replace(result.begin(), result.end(), L'/', L'\\');
    return result;
}

std::wstring BuildFullPathWide(std::wstring_view folder, std::wstring_view name) {
    std::wstring combined;
    combined.reserve(folder.size() + 1 + name.size());
    combined.append(folder);
    if (!combined.empty() && combined.back() != L'\\' && combined.back() != L'/') combined.push_back(L'\\');
    combined.append(name);
    return combined;
}

std::wstring BuildFullPath16(std::wstring_view folder, std::u16string_view name) {
    std::wstring combined;
    combined.reserve(folder.size() + 1 + name.size());
    combined.append(folder);
    if (!combined.empty() && combined.back() != L'\\' && combined.back() != L'/') combined.push_back(L'\\');
    for (char16_t ch : name) combined.push_back(static_cast<wchar_t>(ch));
    return combined;
}

std::vector<std::wstring> ExtractGlobLiteralRuns(std::wstring_view pattern) {
    std::vector<std::wstring> runs;
    size_t start = 0;
    while (start < pattern.size()) {
        const size_t wild = pattern.find_first_of(L"*?", start);
        const size_t end = wild == std::wstring_view::npos ? pattern.size() : wild;
        if (end > start) {
            runs.emplace_back(pattern.substr(start, end - start));
        }
        if (wild == std::wstring_view::npos) break;
        start = wild + 1;
    }
    return runs;
}

Predicate MakeOptionalNamePredicate(std::wstring_view term) {
    if (term.find_first_of(L"*?") != std::wstring_view::npos) {
        std::wstring pattern(term);
        return [pattern = std::move(pattern)](const Candidate& c) { return GlobMatches(c.name, pattern); };
    }
    const auto needle = PrepareAsciiFoldNeedle(term);
    return [needle](const Candidate& c) { return AsciiFoldContains(c.name, needle); };
}

ViewPredicate MakeOptionalNameViewPredicate(std::wstring_view term) {
    if (term.find_first_of(L"*?") != std::wstring_view::npos) {
        std::wstring pattern(term);
        return [pattern = std::move(pattern)](const CandidateView& c) { return GlobMatches16(c.name, pattern); };
    }
    std::wstring text(term);
    const auto foldedText = IsAscii(text) ? FoldAscii16(text) : std::u16string{};
    const auto foldedShifts = BuildAsciiShifts(foldedText);
    const size_t foldedAnchorIndex = ChooseAsciiAnchor(foldedText);
    const char16_t foldedAnchor = foldedText.empty() ? 0 : foldedText[foldedAnchorIndex];
    return [text = std::move(text), foldedText, foldedShifts, foldedAnchor, foldedAnchorIndex](const CandidateView& c) {
        return OrdinalContains16Prepared(c.name, text, foldedText, foldedShifts,
                                         c.nameIsAscii, foldedAnchor, foldedAnchorIndex);
    };
}

void RecordLiteralNameTerm(Query& query, std::wstring_view term, bool negated, bool hasOr) {
    if (negated || term.empty()) return;
    if (query.primaryTerm.empty()) query.primaryTerm = std::wstring(term);
    query.highlightTerms.emplace_back(term);
    if (!hasOr && IsAscii(term)) {
        query.foldedAsciiLiteralTerms.push_back(FoldAscii16(term));
    }
}

void RecordGlobNameTerm(Query& query, std::wstring_view pattern, bool negated, bool hasOr) {
    if (negated || pattern.empty()) return;
    const auto runs = ExtractGlobLiteralRuns(pattern);
    std::wstring bestPrimary;
    for (const auto& run : runs) {
        if (run == L".") continue;
        query.highlightTerms.push_back(run);
        if (!hasOr && run.size() >= 3 && IsAscii(run)) {
            query.foldedAsciiLiteralTerms.push_back(FoldAscii16(run));
        }
        const bool runIsDotPrefixed = !run.empty() && run.front() == L'.';
        const bool bestIsDotPrefixed = !bestPrimary.empty() && bestPrimary.front() == L'.';
        if (bestPrimary.empty() ||
            (!runIsDotPrefixed && bestIsDotPrefixed) ||
            (runIsDotPrefixed == bestIsDotPrefixed && run.size() > bestPrimary.size())) {
            bestPrimary = run;
        }
    }
    if (query.primaryTerm.empty() && !bestPrimary.empty()) {
        query.primaryTerm = std::move(bestPrimary);
    }
}

std::wstring NormalizeKindAlias(std::wstring_view raw) {
    const std::wstring x = Lower(raw);
    if (x == L"doc") return L"document";
    if (x == L"pic") return L"image";
    if (x == L"zip") return L"archive";
    if (x == L"exe") return L"executable";
    if (x == L"dir") return L"folder";
    return x;
}

enum class KindCategory : uint8_t {
    Folder,
    File,
    Image,
    Document,
    Video,
    Audio,
    Archive,
    Code,
    Executable,
};

KindCategory ParseKindCategory(const std::wstring& k) noexcept {
    if (k == L"folder") return KindCategory::Folder;
    if (k == L"file") return KindCategory::File;
    if (k == L"image") return KindCategory::Image;
    if (k == L"document") return KindCategory::Document;
    if (k == L"video") return KindCategory::Video;
    if (k == L"audio") return KindCategory::Audio;
    if (k == L"archive") return KindCategory::Archive;
    if (k == L"code") return KindCategory::Code;
    return KindCategory::Executable;
}

const CompiledExtensionSet* CompiledKindExtensions(KindCategory cat) {
    static const CompiledExtensionSet kImage = CompiledExtensionSet::BuildFromLiterals(
        {L"png", L"jpg", L"jpeg", L"gif", L"bmp", L"webp", L"svg", L"ico", L"tif", L"tiff", L"heic", L"heif", L"avif", L"jfif", L"psd", L"raw", L"dng"});
    static const CompiledExtensionSet kDocument = CompiledExtensionSet::BuildFromLiterals(
        {L"pdf", L"doc", L"docx", L"txt", L"md", L"rtf", L"odt", L"xls", L"xlsx", L"csv", L"ppt", L"pptx"});
    static const CompiledExtensionSet kVideo = CompiledExtensionSet::BuildFromLiterals(
        {L"mp4", L"mkv", L"avi", L"mov", L"wmv", L"webm", L"m4v", L"flv", L"ts"});
    static const CompiledExtensionSet kAudio = CompiledExtensionSet::BuildFromLiterals(
        {L"mp3", L"wav", L"flac", L"aac", L"ogg", L"m4a", L"wma", L"opus"});
    static const CompiledExtensionSet kArchive = CompiledExtensionSet::BuildFromLiterals(
        {L"zip", L"7z", L"rar", L"tar", L"gz", L"bz2", L"xz", L"zst", L"cab", L"iso"});
    static const CompiledExtensionSet kCode = CompiledExtensionSet::BuildFromLiterals(
        {L"cpp", L"c", L"h", L"hpp", L"cs", L"py", L"js", L"ts", L"tsx", L"jsx", L"rs", L"go", L"java", L"kt", L"rb", L"php", L"html", L"css", L"scss", L"json", L"xml", L"yaml", L"yml", L"toml", L"sql", L"ps1", L"sh", L"cmake"});
    static const CompiledExtensionSet kExecutable = CompiledExtensionSet::BuildFromLiterals(
        {L"exe", L"msi", L"dll", L"bat", L"cmd", L"com", L"ps1"});
    switch (cat) {
        case KindCategory::Image: return &kImage;
        case KindCategory::Document: return &kDocument;
        case KindCategory::Video: return &kVideo;
        case KindCategory::Audio: return &kAudio;
        case KindCategory::Archive: return &kArchive;
        case KindCategory::Code: return &kCode;
        case KindCategory::Executable: return &kExecutable;
        case KindCategory::Folder:
        case KindCategory::File:
            return nullptr;
    }
    return nullptr;
}

Predicate MakeKindPredicate(const std::wstring& k) {
    const KindCategory cat = ParseKindCategory(k);
    if (cat == KindCategory::Folder) return [](const Candidate& c) { return c.isDirectory; };
    if (cat == KindCategory::File) return [](const Candidate& c) { return !c.isDirectory; };
    const CompiledExtensionSet* set = CompiledKindExtensions(cat);
    return [set](const Candidate& c) {
        return !c.isDirectory && set->MatchesName(std::wstring_view(c.name));
    };
}

ViewPredicate MakeKindViewPredicate(const std::wstring& k) {
    const KindCategory cat = ParseKindCategory(k);
    if (cat == KindCategory::Folder) return [](const CandidateView& c) { return c.isDirectory; };
    if (cat == KindCategory::File) return [](const CandidateView& c) { return !c.isDirectory; };
    const CompiledExtensionSet* set = CompiledKindExtensions(cat);
    return [set](const CandidateView& c) {
        return !c.isDirectory && set->MatchesName(c.name);
    };
}

bool MatchesFullPathWide(std::wstring_view folder, std::wstring_view name, const AsciiFoldNeedle& needle) {
    if (AsciiFoldContains(folder, needle) || AsciiFoldContains(name, needle)) return true;
    return AsciiFoldContains(BuildFullPathWide(folder, name), needle);
}

bool MatchesFullPath16(std::wstring_view folder, std::u16string_view name, const AsciiFoldNeedle& needle) {
    if (AsciiFoldContains(folder, needle)) return true;
    return AsciiFoldContains(BuildFullPath16(folder, name), needle);
}

bool IsDrivePrefixedToken(std::wstring_view token) {
    return token.size() >= 3 && iswalpha(token[0]) && token[1] == L':'
        && (token[2] == L'\\' || token[2] == L'/');
}

bool IsBareDriveToken(std::wstring_view token) {
    return token.size() == 2 && iswalpha(token[0]) && token[1] == L':';
}

std::wstring NormalizePathGlobPattern(std::wstring_view normalizedPath) {
    if (!normalizedPath.starts_with(L"*") && !IsDrivePrefixedToken(normalizedPath)) {
        return L"*" + std::wstring(normalizedPath);
    }
    return std::wstring(normalizedPath);
}

bool IsCategoryMacroKey(std::wstring_view normalizedKey) {
    return normalizedKey == L"video" || normalizedKey == L"pic" || normalizedKey == L"image" ||
           normalizedKey == L"audio" || normalizedKey == L"doc" || normalizedKey == L"code" ||
           normalizedKey == L"zip" || normalizedKey == L"archive" || normalizedKey == L"exe" ||
           normalizedKey == L"file" || normalizedKey == L"dir";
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
        auto compiled = std::make_shared<CompiledExtensionSet>(
            CompiledExtensionSet::Build(SplitExtensions(std::get<std::wstring>(v))));
        return [compiled](const Candidate& c) {
            return compiled->MatchesName(std::wstring_view(c.name));
        };
    }, [](const FilterValue& v) {
        auto compiled = std::make_shared<CompiledExtensionSet>(
            CompiledExtensionSet::Build(SplitExtensions(std::get<std::wstring>(v))));
        return [compiled](const CandidateView& c) {
            return compiled->MatchesName(c.name);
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
        return FilterValue(NormalizePathSeparators(value));
    }, [](const FilterValue& value) -> Predicate {
        const auto& text = std::get<std::wstring>(value);
        if (text.empty()) {
            return [](const Candidate& candidate) { return candidate.isDirectory; };
        }
        const auto needle = PrepareAsciiFoldNeedle(text);
        return [needle](const Candidate& candidate) {
            return AsciiFoldContains(candidate.folder, needle) ||
                   (candidate.isDirectory && AsciiFoldContains(candidate.name, needle));
        };
    }, [](const FilterValue& value) -> ViewPredicate {
        const auto& text = std::get<std::wstring>(value);
        if (text.empty()) {
            return [](const CandidateView& candidate) { return candidate.isDirectory; };
        }
        const auto needle = PrepareAsciiFoldNeedle(text);
        const auto foldedText = IsAscii(text) ? FoldAscii16(text) : std::u16string{};
        const auto foldedShifts = BuildAsciiShifts(foldedText);
        const size_t foldedAnchorIndex = ChooseAsciiAnchor(foldedText);
        const char16_t foldedAnchor = foldedText.empty() ? 0 : foldedText[foldedAnchorIndex];
        return [needle, text, foldedText, foldedShifts, foldedAnchor, foldedAnchorIndex](const CandidateView& candidate) {
            return AsciiFoldContains(candidate.folder, needle) ||
                   (candidate.isDirectory &&
                    OrdinalContains16Prepared(candidate.name, text, foldedText, foldedShifts,
                                              candidate.nameIsAscii, foldedAnchor, foldedAnchorIndex));
        };
    }});
    defaults.Register(L"dir", {[](std::wstring_view value) -> std::optional<FilterValue> {
        return FilterValue(std::wstring(value));
    }, [](const FilterValue& value) -> Predicate {
        const auto& text = std::get<std::wstring>(value);
        if (text.empty()) {
            return [](const Candidate& candidate) { return candidate.isDirectory; };
        }
        auto namePred = MakeOptionalNamePredicate(text);
        return [namePred = std::move(namePred)](const Candidate& candidate) {
            return candidate.isDirectory && namePred(candidate);
        };
    }, [](const FilterValue& value) -> ViewPredicate {
        const auto& text = std::get<std::wstring>(value);
        if (text.empty()) {
            return [](const CandidateView& candidate) { return candidate.isDirectory; };
        }
        auto namePred = MakeOptionalNameViewPredicate(text);
        return [namePred = std::move(namePred)](const CandidateView& candidate) {
            return candidate.isDirectory && namePred(candidate);
        };
    }});
    defaults.Register(L"file", {[](std::wstring_view value) -> std::optional<FilterValue> {
        return FilterValue(std::wstring(value));
    }, [](const FilterValue& value) -> Predicate {
        const auto& text = std::get<std::wstring>(value);
        if (text.empty()) {
            return [](const Candidate& candidate) { return !candidate.isDirectory; };
        }
        auto namePred = MakeOptionalNamePredicate(text);
        return [namePred = std::move(namePred)](const Candidate& candidate) {
            return !candidate.isDirectory && namePred(candidate);
        };
    }, [](const FilterValue& value) -> ViewPredicate {
        const auto& text = std::get<std::wstring>(value);
        if (text.empty()) {
            return [](const CandidateView& candidate) { return !candidate.isDirectory; };
        }
        auto namePred = MakeOptionalNameViewPredicate(text);
        return [namePred = std::move(namePred)](const CandidateView& candidate) {
            return !candidate.isDirectory && namePred(candidate);
        };
    }});
    defaults.Register(L"path", {[](std::wstring_view value) -> std::optional<FilterValue> {
        return value.empty() ? std::nullopt : std::optional<FilterValue>(NormalizePathSeparators(value));
    }, [](const FilterValue& value) -> Predicate {
        const auto& text = std::get<std::wstring>(value);
        if (text.find_first_of(L"*?") != std::wstring::npos) {
            const std::wstring pattern = NormalizePathGlobPattern(text);
            return [pattern](const Candidate& candidate) {
                return GlobMatches(BuildFullPathWide(candidate.folder, candidate.name), pattern);
            };
        }
        const auto needle = PrepareAsciiFoldNeedle(text);
        return [needle](const Candidate& candidate) { return MatchesFullPathWide(candidate.folder, candidate.name, needle); };
    }, [](const FilterValue& value) -> ViewPredicate {
        const auto& text = std::get<std::wstring>(value);
        if (text.find_first_of(L"*?") != std::wstring::npos) {
            const std::wstring pattern = NormalizePathGlobPattern(text);
            return [pattern](const CandidateView& candidate) {
                return GlobMatches(BuildFullPath16(candidate.folder, candidate.name), pattern);
            };
        }
        const auto needle = PrepareAsciiFoldNeedle(text);
        return [needle](const CandidateView& candidate) { return MatchesFullPath16(candidate.folder, candidate.name, needle); };
    }});
    defaults.Register(L"size", {ParseSizeFilter, MakeSizePredicate, [](const FilterValue& value) {
        const auto filter = std::get<SizeFilter>(value);
        return [filter](const CandidateView& c) { switch (filter.op) { case SizeFilter::Op::Equal: return c.sizeBytes == filter.first; case SizeFilter::Op::Greater: return c.sizeBytes > filter.first; case SizeFilter::Op::GreaterEqual: return c.sizeBytes >= filter.first; case SizeFilter::Op::Less: return c.sizeBytes < filter.first; case SizeFilter::Op::LessEqual: return c.sizeBytes <= filter.first; case SizeFilter::Op::Range: return c.sizeBytes >= filter.first && c.sizeBytes <= filter.second; } return false; };
    }});
    // allocated-size-search-filter D1/D2/D3: ondisk: (and allocated: alias)
    // reuse the SizeFilter numeric grammar and gate every numeric predicate on
    // allocatedSizeKnown.
    auto makeAllocatedView = [](const FilterValue& value) {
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
    };
    defaults.Register(L"ondisk", {ParseSizeFilter, MakeAllocatedSizePredicate, makeAllocatedView});
    defaults.Register(L"allocated", {ParseSizeFilter, MakeAllocatedSizePredicate, makeAllocatedView});
    auto makeModifiedView = [](const FilterValue& value) {
        const auto filter = std::get<DateFilter>(value);
        return [filter](const CandidateView& c) { return EvalDateFilter(filter, c.modifiedTime); };
    };
    defaults.Register(L"modified", {ParseDateFilter, MakeDatePredicate, makeModifiedView});
    defaults.Register(L"dm", {ParseDateFilter, MakeDatePredicate, makeModifiedView});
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
        auto prefilter = std::make_shared<RegexPrefilter>(ExtractRegexPrefilter(pattern));
        return [compiled, prefilter](const Candidate& c) {
            if (!prefilter->MightMatch(std::wstring_view(c.name))) return false;
            try { return std::regex_search(c.name, *compiled); } catch (const std::regex_error&) { return false; }
        };
    }, [](const FilterValue& v) {
        const auto pattern = std::get<std::wstring>(v);
        auto compiled = std::make_shared<std::wregex>(pattern, std::regex_constants::ECMAScript | std::regex_constants::icase);
        auto prefilter = std::make_shared<RegexPrefilter>(ExtractRegexPrefilter(pattern));
        return [compiled, prefilter](const CandidateView& c) {
            if (!prefilter->MightMatch(c.name)) return false;
            const auto* first = reinterpret_cast<const wchar_t*>(c.name.data());
            const auto* last = first + c.name.size();
            try { return std::regex_search(first, last, *compiled); } catch (const std::regex_error&) { return false; }
        };
    }});
    defaults.Register(L"kind", {[](std::wstring_view v) -> std::optional<FilterValue> {
        const auto x = NormalizeKindAlias(v);
        return (x == L"document" || x == L"image" || x == L"video" || x == L"audio" || x == L"archive" ||
                x == L"code" || x == L"executable" || x == L"folder" || x == L"file")
            ? std::optional<FilterValue>(x) : std::nullopt;
    }, [](const FilterValue& v) {
        return MakeKindPredicate(std::get<std::wstring>(v));
    }, [](const FilterValue& v) {
        return MakeKindViewPredicate(std::get<std::wstring>(v));
    }});
    const auto registerCategoryMacro = [&](std::wstring alias, std::wstring canonicalKind) {
        defaults.Register(std::move(alias), {[](std::wstring_view v) -> std::optional<FilterValue> {
            return FilterValue(std::wstring(v));
        }, [canonicalKind](const FilterValue& v) -> Predicate {
            const auto& term = std::get<std::wstring>(v);
            auto kindPred = MakeKindPredicate(canonicalKind);
            if (term.empty()) return kindPred;
            auto namePred = MakeOptionalNamePredicate(term);
            return [kindPred = std::move(kindPred), namePred = std::move(namePred)](const Candidate& c) {
                return kindPred(c) && namePred(c);
            };
        }, [canonicalKind](const FilterValue& v) -> ViewPredicate {
            const auto& term = std::get<std::wstring>(v);
            auto kindPred = MakeKindViewPredicate(canonicalKind);
            if (term.empty()) return kindPred;
            auto namePred = MakeOptionalNameViewPredicate(term);
            return [kindPred = std::move(kindPred), namePred = std::move(namePred)](const CandidateView& c) {
                return kindPred(c) && namePred(c);
            };
        }});
    };
    registerCategoryMacro(L"video", L"video");
    registerCategoryMacro(L"pic", L"image");
    registerCategoryMacro(L"image", L"image");
    registerCategoryMacro(L"audio", L"audio");
    registerCategoryMacro(L"doc", L"document");
    registerCategoryMacro(L"code", L"code");
    registerCategoryMacro(L"zip", L"archive");
    registerCategoryMacro(L"archive", L"archive");
    registerCategoryMacro(L"exe", L"executable");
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
    if (diagnostics == nullptr) {
        for (const auto& predicate : predicates) {
            if (!predicate(candidate)) return false;
        }
        return true;
    }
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
    return Sse2ContainsFold(haystack, needle.folded);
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

        bool branchHadInvalidFilter = false;
        for (const auto& rawTok : branchTokens) {
            std::wstring token = rawTok.text;
            bool negated = false;
            if (!rawTok.startsQuoted && token.size() >= 2 && (token[0] == L'!' || token[0] == L'-')) {
                const bool explicitBang = token[0] == L'!';
                const std::wstring_view rest = std::wstring_view(token).substr(1);
                const size_t restColon = rest.find(L':');
                const bool isNegatedFilter = restColon != std::wstring_view::npos &&
                                             (registry.Find(rest.substr(0, restColon)) != nullptr ||
                                              IsBareDriveToken(rest) || IsDrivePrefixedToken(rest));
                if (explicitBang || branchTokens.size() > 1 || isNegatedFilter) {
                    negated = true;
                    token.erase(0, 1);
                }
            }
            // Bare drive prefix (e.g. c:) matches the corresponding volume/folder
            // prefix (C:\...) rather than becoming an unrecognized key or 100% match.
            if (!rawTok.quoted && IsBareDriveToken(token)) {
                std::wstring driveRoot;
                driveRoot.push_back(token[0]);
                driveRoot.push_back(L':');
                driveRoot.push_back(L'\\');
                addPredicate(
                    [driveRoot](const Candidate& candidate) { return SameVolume(driveRoot, candidate.folder); },
                    [driveRoot](const CandidateView& candidate) { return SameVolume(driveRoot, candidate.folder); },
                    true, PredicateKind::FolderName, negated);
                continue;
            }
            // Drive-prefixed path tokens (e.g. C:\Users\foo or C:/Users/foo) match
            // full path instead of being misread as an unknown filter key "C".
            if (IsDrivePrefixedToken(token)) {
                const std::wstring normalized = NormalizePathSeparators(token);
                if (!negated) {
                    const size_t lastSlash = normalized.find_last_of(L'\\');
                    const std::wstring_view leaf = lastSlash == std::wstring::npos
                        ? std::wstring_view(normalized)
                        : std::wstring_view(normalized).substr(lastSlash + 1);
                    const std::wstring displayTerm = !leaf.empty() ? std::wstring(leaf) : normalized;
                    if (query.primaryTerm.empty()) query.primaryTerm = displayTerm;
                    query.highlightTerms.push_back(displayTerm);
                }
                if (normalized.find_first_of(L"*?") != std::wstring::npos) {
                    const std::wstring pattern = NormalizePathGlobPattern(normalized);
                    addPredicate(
                        [pattern](const Candidate& candidate) { return GlobMatches(BuildFullPathWide(candidate.folder, candidate.name), pattern); },
                        [pattern](const CandidateView& candidate) { return GlobMatches(BuildFullPath16(candidate.folder, candidate.name), pattern); },
                        true, PredicateKind::FolderName, negated);
                } else {
                    const auto needle = PrepareAsciiFoldNeedle(normalized);
                    addPredicate(
                        [needle](const Candidate& candidate) { return MatchesFullPathWide(candidate.folder, candidate.name, needle); },
                        [needle](const CandidateView& candidate) { return MatchesFullPath16(candidate.folder, candidate.name, needle); },
                        true, PredicateKind::FolderName, negated);
                }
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
                        const auto* stringVal = std::get_if<std::wstring>(&*parsed);
                        const bool folderHasValue = normalizedKey == L"folder" && stringVal != nullptr && !stringVal->empty();
                        const bool requiresFolder = folderHasValue || normalizedKey == L"path";
                        const PredicateKind kind = normalizedKey == L"name" ? PredicateKind::LiteralName
                            : (folderHasValue || normalizedKey == L"path") ? PredicateKind::FolderName
                            : normalizedKey == L"ext" ? PredicateKind::Extension
                            : normalizedKey == L"size" ? PredicateKind::Size
                            : (normalizedKey == L"ondisk" || normalizedKey == L"allocated") ? PredicateKind::AllocatedSize
                            : (normalizedKey == L"modified" || normalizedKey == L"dm" || normalizedKey == L"date" || normalizedKey == L"created") ? PredicateKind::Modified
                            : (normalizedKey == L"kind" || normalizedKey == L"is" || normalizedKey == L"folder" || IsCategoryMacroKey(normalizedKey)) ? PredicateKind::Kind
                            : PredicateKind::Unknown;
                        if (kind == PredicateKind::LiteralName && !negated && stringVal != nullptr) {
                            simpleLiteralTerm = *stringVal;
                            RecordLiteralNameTerm(query, *stringVal, false, hasOr);
                        } else if (normalizedKey == L"ext" && !negated && !hasOr && stringVal != nullptr) {
                            const auto exts = SplitExtensions(*stringVal);
                            if (exts.size() == 1) {
                                const std::wstring dotExt = L"." + exts.front();
                                if (dotExt.size() >= 3 && IsAscii(dotExt)) {
                                    query.foldedAsciiLiteralTerms.push_back(FoldAscii16(dotExt));
                                }
                            }
                        } else if (normalizedKey == L"regex" && !negated && !hasOr && stringVal != nullptr) {
                            const RegexPrefilter prefilter = ExtractRegexPrefilter(*stringVal);
                            auto pushTerm = [&](const std::u16string& lit) {
                                if (!lit.empty()) {
                                    query.foldedAsciiLiteralTerms.push_back(lit);
                                }
                            };
                            if (prefilter.prefixFolded.size() >= 3) pushTerm(prefilter.prefixFolded);
                            if (prefilter.suffixFolded.size() >= 3) pushTerm(prefilter.suffixFolded);
                            for (const auto& lit : prefilter.requiredFoldedLiterals) {
                                if (lit.size() >= 3) pushTerm(lit);
                            }
                        } else if (IsCategoryMacroKey(normalizedKey) && !negated && stringVal != nullptr && !stringVal->empty()) {
                            if (stringVal->find_first_of(L"*?") != std::wstring::npos) {
                                RecordGlobNameTerm(query, *stringVal, false, hasOr);
                            } else {
                                RecordLiteralNameTerm(query, *stringVal, false, hasOr);
                            }
                        }
                        const ViewPredicate viewPredicate = definition->makeViewPredicate
                            ? definition->makeViewPredicate(*parsed) : ViewPredicate{};
                        addPredicate(definition->makePredicate(*parsed), viewPredicate, requiresFolder, kind, negated);
                    } else {
                        query.invalidFilters.push_back(std::wstring(key));
                        branchHadInvalidFilter = true;
                    }
                    continue;
                }
                query.unrecognizedKeys.push_back(std::wstring(key));
            }
            // Relative paths / multi-segment folder+name tokens (e.g. src\ui\SearchPanel
            // or FastFiles/README) match against folder + "\" + name rather than leaf only.
            if (token.find_first_of(L"\\/") != std::wstring::npos) {
                const std::wstring normalized = NormalizePathSeparators(token);
                if (!negated) {
                    const size_t lastSlash = normalized.find_last_of(L'\\');
                    const std::wstring_view leaf = lastSlash == std::wstring::npos
                        ? std::wstring_view(normalized)
                        : std::wstring_view(normalized).substr(lastSlash + 1);
                    const std::wstring displayTerm = !leaf.empty() ? std::wstring(leaf) : normalized;
                    if (displayTerm.find_first_of(L"*?") != std::wstring::npos) {
                        const auto runs = ExtractGlobLiteralRuns(displayTerm);
                        for (const auto& run : runs) {
                            if (run != L".") {
                                if (query.primaryTerm.empty()) query.primaryTerm = run;
                                query.highlightTerms.push_back(run);
                            }
                        }
                    } else {
                        if (query.primaryTerm.empty()) query.primaryTerm = displayTerm;
                        query.highlightTerms.push_back(displayTerm);
                    }
                }
                if (normalized.find_first_of(L"*?") != std::wstring::npos) {
                    const std::wstring pattern = NormalizePathGlobPattern(normalized);
                    addPredicate(
                        [pattern](const Candidate& candidate) { return GlobMatches(BuildFullPathWide(candidate.folder, candidate.name), pattern); },
                        [pattern](const CandidateView& candidate) { return GlobMatches(BuildFullPath16(candidate.folder, candidate.name), pattern); },
                        true, PredicateKind::FolderName, negated);
                } else {
                    const auto needle = PrepareAsciiFoldNeedle(normalized);
                    addPredicate(
                        [needle](const Candidate& candidate) { return MatchesFullPathWide(candidate.folder, candidate.name, needle); },
                        [needle](const CandidateView& candidate) { return MatchesFullPath16(candidate.folder, candidate.name, needle); },
                        true, PredicateKind::FolderName, negated);
                }
                continue;
            }
            if (token.find_first_of(L"*?") != std::wstring::npos) {
                RecordGlobNameTerm(query, token, negated, hasOr);
                addPredicate([token](const Candidate& candidate) { return GlobMatches(candidate.name, token); },
                             [token](const CandidateView& candidate) { return GlobMatches16(candidate.name, token); },
                             false, PredicateKind::GlobName, negated);
            } else {
                if (!negated) {
                    simpleLiteralTerm = token;
                    RecordLiteralNameTerm(query, token, false, hasOr);
                }
                const auto foldedToken = IsAscii(token) ? FoldAscii16(token) : std::u16string{};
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
        // Prevent incomplete/invalid filters (e.g., "ext:", "size:>", "dm:", "kind:")
        // from producing an empty predicate list that matches 100% of the index.
        const bool branchEmpty = hasOr ? branch.predicates.empty() : query.predicates.empty();
        if (branchEmpty && branchHadInvalidFilter) {
            addPredicate(
                [](const Candidate&) { return false; },
                [](const CandidateView&) { return false; },
                false, PredicateKind::Unknown, false);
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
    const size_t minLen = (std::min)(left.size(), right.size());
    for (size_t i = 0; i < minLen; ++i) {
        unsigned a = static_cast<unsigned>(left[i]);
        unsigned b = static_cast<unsigned>(right[i]);
        if (a > 0x7Fu || b > 0x7Fu) {
            return CompareStringOrdinal(reinterpret_cast<const wchar_t*>(left.data() + i),
                                        static_cast<int>(left.size() - i),
                                        right.data() + i, static_cast<int>(right.size() - i),
                                        TRUE) - CSTR_EQUAL;
        }
        // Windows CompareStringOrdinal(..., TRUE) folds ASCII to UPPERCASE
        // (so 'a'..'z' fold to 'A'..'Z' and sort before '_' == 0x5F).
        if (a >= 'a' && a <= 'z') a -= 32u;
        if (b >= 'a' && b <= 'z') b -= 32u;
        if (a != b) return a < b ? -1 : 1;
    }
    return left.size() < right.size() ? -1 : left.size() > right.size() ? 1 : 0;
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

constexpr bool IsWordSeparator16(char16_t ch) noexcept {
    return ch == u' ' || ch == u'-' || ch == u'_' || ch == u'.' || ch == u'\\' || ch == u'/';
}

bool IsWordBoundary16(char16_t prev, char16_t curr) noexcept {
    if (IsWordSeparator16(prev)) return true;
    const bool prevLower = (prev >= u'a' && prev <= u'z') ||
                           (prev > 0x7f && iswlower(static_cast<wint_t>(prev)) != 0);
    const bool currUpper = (curr >= u'A' && curr <= u'Z') ||
                           (curr > 0x7f && iswupper(static_cast<wint_t>(curr)) != 0);
    return prevLower && currUpper;
}

MatchTier ClassifySubstringOrBoundary16(std::u16string_view name, std::wstring_view term) {
    if (term.size() > name.size()) return MatchTier::PathOnly;
    bool foundAny = false;
    if (IsAscii(term)) {
        for (size_t start = 1; start + term.size() <= name.size(); ++start) {
            bool equal = true;
            for (size_t index = 0; index < term.size(); ++index) {
                if (FoldAscii16Char(name[start + index])
                    != static_cast<char16_t>(FoldAsciiWideChar(term[index]))) {
                    equal = false;
                    break;
                }
            }
            if (equal) {
                if (IsWordBoundary16(name[start - 1], name[start])) return MatchTier::WordBoundary;
                foundAny = true;
            }
        }
    } else {
        for (size_t start = 1; start + term.size() <= name.size(); ++start) {
            if (CompareOrdinal16(name.substr(start, term.size()), term) == 0) {
                if (IsWordBoundary16(name[start - 1], name[start])) return MatchTier::WordBoundary;
                foundAny = true;
            }
        }
    }
    return foundAny ? MatchTier::Substring : MatchTier::PathOnly;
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
    return ClassifySubstringOrBoundary16(name, term);
}

} // namespace ffsearch
