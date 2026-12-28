// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/ecmascript/unicode.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "base/utf16.hpp"
#include "script/config.hpp"

namespace script {
namespace internal {
namespace ecmascript {
namespace unicode {

namespace {

struct CaseRun
{
    std::uint32_t start;
    std::uint16_t count;
    std::uint8_t stride;
    std::int32_t delta;
};

struct SpecialCase
{
    std::uint32_t code;
    std::uint32_t mapped[3];
};

struct PropertyEntry
{
    const char* names;  ///< "short|long|other"
    std::uint32_t offset;
    std::uint32_t size;
};

struct GcGroup
{
    const char* names;
    std::uint32_t mask;  ///< over the rows of kGcTable
};

#include "unicode_tables.inc"

template <std::size_t N>
char32_t mapRun(const CaseRun (&runs)[N], char32_t c)
{
    const CaseRun* end = runs + N;
    const CaseRun* run = std::upper_bound(runs, end, std::uint32_t(c), [](std::uint32_t v, const CaseRun& r) { return v < r.start; });
    if (run == runs)
        return c;
    --run;
    const std::uint32_t distance = std::uint32_t(c) - run->start;
    if (distance / run->stride >= run->count || distance % run->stride != 0)
        return c;
    return char32_t(std::int64_t(c) + run->delta);
}

Ranges decode(const unsigned char* data, std::size_t size)
{
    Ranges out;
    const unsigned char* end = data + size;
    std::uint32_t at = 0;
    const auto next = [&]() {
        std::uint32_t value = 0;
        int shift = 0;
        for (;;) {
            const unsigned char b = *data++;
            value |= std::uint32_t(b & 0x7f) << shift;
            if (!(b & 0x80))
                return value;
            shift += 7;
        }
    };
    while (data < end) {
        const std::uint32_t lo = at + next();
        const std::uint32_t hi = lo + next();
        out.emplace_back(char32_t(lo), char32_t(hi));
        at = hi + 1;
    }
    return out;
}

bool inRanges(const Ranges& ranges, char32_t c)
{
    auto it = std::upper_bound(ranges.begin(), ranges.end(), c, [](char32_t v, const std::pair<char32_t, char32_t>& r) { return v < r.first; });
    return it != ranges.begin() && c <= std::prev(it)->second;
}

struct CaseTables
{
    std::vector<std::vector<char32_t>> groups;
    std::vector<std::pair<char32_t, std::uint32_t>> groupOf;  ///< sorted
};

/// `runs` has every character that `canon` changes.
template <class Canon, std::size_t N>
CaseTables buildCase(const CaseRun (&runs)[N], Canon&& canon)
{
    // Those and what they map to are all that can have company. Each with what it canonicalizes to, in the order of that:
    // the characters of one group are next to each other.
    std::vector<std::pair<char32_t, char32_t>> byCanon;
    byCanon.reserve(4096);
    for (const CaseRun& run : runs) {
        for (std::uint32_t i = 0; i < run.count; ++i) {
            const char32_t c = run.start + i * run.stride, to = canon(c);
            if (to != c) {
                byCanon.emplace_back(to, c);
                byCanon.emplace_back(to, to);
            }
        }
    }
    std::sort(byCanon.begin(), byCanon.end());
    byCanon.erase(std::unique(byCanon.begin(), byCanon.end()), byCanon.end());
    CaseTables out;
    for (std::size_t at = 0, end = 0; at < byCanon.size(); at = end) {
        for (end = at; end < byCanon.size() && byCanon[end].first == byCanon[at].first;)
            ++end;
        if (end - at < 2)
            continue;
        const std::uint32_t index = std::uint32_t(out.groups.size());
        std::vector<char32_t> members;
        for (std::size_t i = at; i < end; ++i) {
            members.push_back(byCanon[i].second);
            out.groupOf.emplace_back(byCanon[i].second, index);
        }
        out.groups.push_back(std::move(members));
    }
    std::sort(out.groupOf.begin(), out.groupOf.end());
    return out;
}

const CaseTables& caseTablesFor(bool foldMode)
{
    if (foldMode) {
        static const CaseTables folded = buildCase(kFoldRuns, [](char32_t c) { return simpleFold(c); });
        return folded;
    }
    static const CaseTables legacy = buildCase(kUpperRuns, [](char32_t c) { return c > 0xffff ? c : legacyCanonical(c); });
    return legacy;
}

#if SCRIPT_UNICODE_PROPERTIES
bool nameMatches(const char* names, std::string_view wanted)
{
    while (*names) {
        const char* bar = std::strchr(names, '|');
        const std::size_t size = bar ? std::size_t(bar - names) : std::strlen(names);
        if (std::string_view(names, size) == wanted)
            return true;
        if (!bar)
            return false;
        names = bar + 1;
    }
    return false;
}

template <std::size_t N>
const PropertyEntry* findEntry(const PropertyEntry (&table)[N], std::string_view wanted)
{
    for (const PropertyEntry& row : table) {
        if (nameMatches(row.names, wanted))
            return &row;
    }
    return nullptr;
}

Ranges entryRanges(const PropertyEntry& row) { return decode(kPropertyData + row.offset, row.size); }

bool generalCategory(std::string_view value, Ranges& out)
{
    if (const PropertyEntry* row = findEntry(kGcTable, value)) {
        out = entryRanges(*row);
        return true;
    }
    for (const GcGroup& group : kGcGroups) {
        if (!nameMatches(group.names, value))
            continue;
        for (std::size_t i = 0; i < sizeof(kGcTable) / sizeof(kGcTable[0]); ++i) {
            if (group.mask >> i & 1) {
                Ranges part = entryRanges(kGcTable[i]);
                out.insert(out.end(), part.begin(), part.end());
            }
        }
        std::sort(out.begin(), out.end());
        return true;
    }
    return false;
}
#endif

}  // namespace

bool isIdStart(char32_t c)
{
    static const Ranges ranges = decode(kIdStartData, sizeof(kIdStartData));
    return inRanges(ranges, c);
}

bool isIdContinue(char32_t c)
{
    static const Ranges ranges = decode(kIdContinueData, sizeof(kIdContinueData));
    return inRanges(ranges, c);
}

char32_t simpleUpper(char32_t c) { return mapRun(kUpperRuns, c); }
char32_t simpleLower(char32_t c) { return mapRun(kLowerRuns, c); }
char32_t simpleFold(char32_t c) { return mapRun(kFoldRuns, c); }

int fullUpper(char32_t c, char32_t out[3])
{
    const SpecialCase* end = kSpecialUpper + sizeof(kSpecialUpper) / sizeof(kSpecialUpper[0]);
    const SpecialCase* row = std::lower_bound(kSpecialUpper, end, std::uint32_t(c), [](const SpecialCase& r, std::uint32_t v) { return r.code < v; });
    if (row != end && row->code == c) {
        int n = 0;
        while (n < 3 && row->mapped[n])
            out[n] = row->mapped[n], ++n;
        return n;
    }
    out[0] = simpleUpper(c);
    return 1;
}

char32_t legacyCanonical(char32_t c)
{
    char32_t mapped[3];
    if (fullUpper(c, mapped) != 1)
        return c;
    if (c >= 128 && mapped[0] < 128)
        return c;
    if (mapped[0] > 0xffff)
        return c;
    return mapped[0];
}

const std::vector<char32_t>* caseEquivalents(char32_t c, bool foldMode)
{
    const CaseTables& tables = caseTablesFor(foldMode);
    auto it = std::lower_bound(tables.groupOf.begin(), tables.groupOf.end(), std::make_pair(c, std::uint32_t(0)));
    return it == tables.groupOf.end() || it->first != c ? nullptr : &tables.groups[it->second];
}

void addCaseEquivalents(char32_t lo, char32_t hi, bool foldMode, Ranges& out)
{
    const CaseTables& tables = caseTablesFor(foldMode);
    auto it = std::lower_bound(tables.groupOf.begin(), tables.groupOf.end(), std::make_pair(lo, std::uint32_t(0)));
    for (; it != tables.groupOf.end() && it->first <= hi; ++it)
        for (const char32_t member : tables.groups[it->second])
            if (member < lo || member > hi)
                out.emplace_back(member, member);
}

const std::vector<std::vector<char32_t>>& caseGroups(bool foldMode) { return caseTablesFor(foldMode).groups; }

bool lookupProperty(std::string_view name, std::string_view value, Ranges& out)
{
    if (value.empty()) {
        if (name == "Any") {
            out.emplace_back(0, 0x10ffff);
            return true;
        }
        if (name == "ASCII") {
            out.emplace_back(0, 0x7f);
            return true;
        }
    }
#if SCRIPT_UNICODE_PROPERTIES
    if (!value.empty()) {
        if (name == "General_Category" || name == "gc")
            return generalCategory(value, out);
        const PropertyEntry* row = nullptr;
        if (name == "Script" || name == "sc")
            row = findEntry(kScriptTable, value);
        else if (name == "Script_Extensions" || name == "scx")
            row = findEntry(kScriptExtTable, value);
        if (!row)
            return false;
        out = entryRanges(*row);
        return true;
    }
    if (name == "Assigned") {
        const PropertyEntry* unassigned = findEntry(kGcTable, "Cn");
        char32_t at = 0;
        for (const auto& [lo, hi] : entryRanges(*unassigned)) {
            if (lo > at)
                out.emplace_back(at, lo - 1);
            at = hi + 1;
        }
        if (at <= 0x10ffff)
            out.emplace_back(at, 0x10ffff);
        return true;
    }
    if (const PropertyEntry* row = findEntry(kBinaryTable, name)) {
        out = entryRanges(*row);
        return true;
    }
    return generalCategory(name, out);
#else
    return false;
#endif
}

bool lookupStringProperty(std::string_view name, Ranges& out, std::vector<std::u32string>& strings)
{
#if SCRIPT_UNICODE_PROPERTIES
    // (In the order of `kStringPropertyData`; the last is all of them.)
    static const char* const kStringProperties[] = {"Basic_Emoji", "Emoji_Keycap_Sequence", "RGI_Emoji_Modifier_Sequence",
                                                    "RGI_Emoji_Flag_Sequence", "RGI_Emoji_Tag_Sequence", "RGI_Emoji_ZWJ_Sequence"};
    const bool all = name == "RGI_Emoji";
    bool found = false;
    const unsigned char* data = kStringPropertyData;
    const auto next = [&]() {
        std::uint32_t value = 0;
        for (int shift = 0;; shift += 7) {
            const unsigned char b = *data++;
            value |= std::uint32_t(b & 0x7f) << shift;
            if (!(b & 0x80))
                return value;
        }
    };
    for (const char* const property : kStringProperties) {
        const bool wanted = all || name == property;
        found |= wanted;
        const std::uint32_t size = next();
        if (wanted) {
            const Ranges part = decode(data, size);
            out.insert(out.end(), part.begin(), part.end());
        }
        data += size;
        for (std::uint32_t count = next(); count > 0; --count) {
            std::u32string s;
            for (std::uint32_t length = next(); length > 0; --length)
                s.push_back(char32_t(next()));
            if (wanted)
                strings.push_back(std::move(s));
        }
    }
    if (all)
        std::sort(out.begin(), out.end());
    return found;
#else
    (void)name, (void)out, (void)strings;
    return false;
#endif
}

#if SCRIPT_UNICODE_PROPERTIES
namespace {

/// The normalization data, read out of the tables at the first use.
struct Normalization
{
    struct Run
    {
        char32_t first, last;
        std::uint8_t cls;
    };
    struct Mapping
    {
        char32_t code;
        std::uint32_t at;  ///< in `mapped`
        std::uint8_t count;
        bool compatibility;
    };
    struct Pair
    {
        char32_t first, second, composed;
    };
    std::vector<Run> classes;
    std::vector<Mapping> mappings;
    std::vector<char32_t> mapped;
    std::vector<Pair> pairs;  ///< sorted by first, then second
    std::vector<char32_t> seconds;  ///< the second of each pair, sorted

    Normalization()
    {
        const auto number = [](const unsigned char*& p) {
            std::uint32_t v = 0;
            for (int shift = 0;; shift += 7) {
                const unsigned char b = *p++;
                v |= std::uint32_t(b & 0x7f) << shift;
                if (!(b & 0x80))
                    return v;
            }
        };
        char32_t at = 0;
        for (const unsigned char* p = kCombiningClassData; p < kCombiningClassData + sizeof(kCombiningClassData);) {
            const char32_t first = at + number(p);
            const char32_t last = first + number(p);
            classes.push_back(Run{first, last, *p++});
            at = last + 1;
        }
        at = 0;
        for (const unsigned char* p = kDecompositionData; p < kDecompositionData + sizeof(kDecompositionData);) {
            at += number(p);
            const unsigned char head = *p++;
            Mapping m{at, std::uint32_t(mapped.size()), std::uint8_t(head >> 2), (head & 1) != 0};
            for (int i = 0; i < m.count; ++i)
                mapped.push_back(number(p));
            // A canonical pair that composition makes again.
            if (m.count == 2 && !(head & 3))
                pairs.push_back(Pair{mapped[m.at], mapped[m.at + 1], at});
            mappings.push_back(m);
        }
        std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) {
            return a.first != b.first ? a.first < b.first : a.second < b.second;
        });
        for (const Pair& p : pairs)
            seconds.push_back(p.second);
        std::sort(seconds.begin(), seconds.end());
    }

    std::uint8_t combiningClass(char32_t c) const
    {
        auto it = std::upper_bound(classes.begin(), classes.end(), c, [](char32_t v, const Run& r) { return v < r.first; });
        if (it == classes.begin())
            return 0;
        --it;
        return c <= it->last ? it->cls : 0;
    }

    void decompose(char32_t c, bool compatibility, std::vector<char32_t>& out) const
    {
        if (c >= 0xAC00 && c < 0xAC00 + 11172) {  // a Hangul syllable, by arithmetic
            const char32_t s = c - 0xAC00;
            out.push_back(0x1100 + s / 588);
            out.push_back(0x1161 + s % 588 / 28);
            if (s % 28)
                out.push_back(0x11A7 + s % 28);
            return;
        }
        auto it = std::lower_bound(mappings.begin(), mappings.end(), c, [](const Mapping& m, char32_t v) { return m.code < v; });
        if (it == mappings.end() || it->code != c || (it->compatibility && !compatibility)) {
            out.push_back(c);
            return;
        }
        for (int i = 0; i < it->count; ++i)
            decompose(mapped[it->at + std::uint32_t(i)], compatibility, out);
    }

    /// What `first` and `second` compose to; 0 when nothing.
    char32_t composed(char32_t first, char32_t second) const
    {
        if (first >= 0x1100 && first < 0x1100 + 19 && second >= 0x1161 && second < 0x1161 + 21)
            return 0xAC00 + ((first - 0x1100) * 21 + (second - 0x1161)) * 28;
        if (first >= 0xAC00 && first < 0xAC00 + 11172 && (first - 0xAC00) % 28 == 0 && second > 0x11A7 && second < 0x11A7 + 28)
            return first + (second - 0x11A7);
        auto it = std::lower_bound(pairs.begin(), pairs.end(), std::make_pair(first, second), [](const Pair& p, const auto& v) {
            return p.first != v.first ? p.first < v.first : p.second < v.second;
        });
        return it != pairs.end() && it->first == first && it->second == second ? it->composed : 0;
    }
};

const Normalization& normalization()
{
    static const Normalization data;
    return data;
}

/// The units that a normal form leaves as they are, whatever stands around them: a bit for each, by the four forms, made for
/// 64 units at a time when one of them is asked for. A first surrogate stands for all of its code points.
struct Stable
{
    std::atomic<std::uint64_t> bits[4][1024], known[4][16];

    bool has(char16_t unit, bool compose, bool compatibility)
    {
        const unsigned form = (compose ? 1 : 0) + (compatibility ? 2 : 0), at = unit >> 6;
        if (!(known[form][at >> 6].load(std::memory_order_acquire) >> (at & 63) & 1)) {
            std::uint64_t word = 0;
            for (unsigned k = 0; k < 64; ++k)
                word |= std::uint64_t(ofUnit(char16_t(at * 64 + k), compose, compatibility)) << k;
            bits[form][at].store(word, std::memory_order_relaxed);
            known[form][at >> 6].fetch_or(std::uint64_t(1) << (at & 63), std::memory_order_release);
        }
        return bits[form][at].load(std::memory_order_relaxed) >> (unit & 63) & 1;
    }
    static bool ofUnit(char16_t unit, bool compose, bool compatibility)
    {
        if (!base::isHighSurrogate(unit))
            return ofPoint(unit, compose, compatibility);
        for (char16_t low = base::kFirstLowSurrogate; base::isLowSurrogate(low); ++low)
            if (!ofPoint(base::joinSurrogates(unit, low), compose, compatibility))
                return false;
        return true;
    }
    /// No mark, nothing that is composed with what stands before it, and itself when it is taken apart (and composed again).
    static bool ofPoint(char32_t c, bool compose, bool compatibility)
    {
        const Normalization& data = normalization();
        if (data.combiningClass(c))
            return false;
        if (compose) {
            if ((c >= 0x1161 && c < 0x1161 + 21) || (c > 0x11A7 && c < 0x11A7 + 28))
                return false;
            if (std::binary_search(data.seconds.begin(), data.seconds.end(), c))
                return false;
        }
        std::vector<char32_t> parts;
        data.decompose(c, compatibility, parts);
        for (std::size_t i = 1; compose && parts.size() > 1;) {
            const char32_t both = data.composed(parts[0], parts[i]);
            if (!both)
                return false;
            parts[0] = both;
            parts.erase(parts.begin() + std::ptrdiff_t(i));
        }
        return parts.size() == 1 && parts[0] == c;
    }
};

}  // namespace

bool isNormal(std::u16string_view text, bool compose, bool compatibility)
{
    static Stable stable;
    std::size_t i = 0;
    for (std::uint64_t four; i + 4 <= text.size(); i += 4) {
        std::memcpy(&four, text.data() + i, 8);
        if (four & 0xFF80FF80FF80FF80u)
            break;
    }
    while (i < text.size() && text[i] < 0x80)
        ++i;
    for (; i < text.size(); ++i)
        if (!stable.has(text[i], compose, compatibility))
            return false;
    return true;
}

std::u16string normalize(std::u16string_view text, bool compose, bool compatibility, std::size_t most)
{
    const Normalization& data = normalization();
    std::vector<char32_t> points;
    points.reserve(text.size());
    // (Of at most four of these is one character composed.)
    for (std::size_t i = 0; i < text.size() && points.size() <= most * (compose ? 4 : 1); ++i) {
        char32_t c = text[i];
        if (base::isHighSurrogate(c) && i + 1 < text.size() && base::isLowSurrogate(text[i + 1]))
            c = base::joinSurrogates(c, text[++i]);
        data.decompose(c, compatibility, points);
    }
    // Canonical order: each run of combining marks sorted by class, marks of one class as they were.
    for (std::size_t i = 0; i < points.size();) {
        if (!data.combiningClass(points[i])) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < points.size() && data.combiningClass(points[j]))
            ++j;
        std::stable_sort(points.begin() + std::ptrdiff_t(i), points.begin() + std::ptrdiff_t(j),
                         [&](char32_t a, char32_t b) { return data.combiningClass(a) < data.combiningClass(b); });
        i = j;
    }
    if (compose) {
        std::size_t out = 0, starter = std::size_t(-1);
        for (std::size_t i = 0; i < points.size(); ++i) {
            const char32_t c = points[i];
            const std::uint8_t cls = data.combiningClass(c);
            if (starter != std::size_t(-1)) {
                // Blocked by a mark between it and the starter whose class is not lower.
                const bool blocked = out - 1 > starter && data.combiningClass(points[out - 1]) >= cls;
                const char32_t both = blocked ? 0 : data.composed(points[starter], c);
                if (both) {
                    points[starter] = both;
                    continue;
                }
            }
            if (!cls)
                starter = out;
            points[out++] = c;
        }
        points.resize(out);
    }
    std::u16string result;
    result.reserve(points.size());
    for (const char32_t c : points)
        base::appendCodePointUtf16(result, c);
    return result;
}
#else
bool isNormal(std::u16string_view, bool, bool)
{
    return true;
}
std::u16string normalize(std::u16string_view text, bool, bool, std::size_t)
{
    return std::u16string(text);
}
#endif

}  // namespace unicode
}  // namespace ecmascript
}  // namespace internal
}  // namespace script
