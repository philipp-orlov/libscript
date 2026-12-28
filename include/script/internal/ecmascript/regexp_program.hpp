// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What a pattern is compiled to: for the matcher (ecmascript/regexp.cpp) and the compiler of native matchers (vm/jit/regexp_jit.cpp).
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "script/internal/common.hpp"
#include "script/internal/ecmascript/regexp.hpp"

namespace script {
namespace internal {
namespace ecmascript {
namespace regex {

using Ranges = std::vector<std::pair<char32_t, char32_t>>;

/// `max` of a loop without one.
inline constexpr std::uint32_t kUnbounded = 0xffffffffu;

/// One code unit a word, operands after it.
enum Op : std::uint32_t
{
    OpMatch,
    OpLit,        // unit
    OpLitBack,    // unit
    OpLit2,       // unit unit
    OpLit2Back,   // unit unit
    OpStr,        // offset length
    OpSet,        // set
    OpSetBack,    // set
    OpSetU,       // set
    OpSetUBack,   // set
    OpGreedy,     // set min max: the whole loop of a set, one unit at a time
    OpGreedyU,    // set min max: the same, a code point at a time
    OpSplit,      // target: try on, and that if it fails
    OpSplitLazy,  // target: try that, and on if it fails
    OpJump,       // target
    OpSave,       // register
    OpClear,      // first end: registers
    OpMark,       // register: the position, to know a loop's pass took nothing
    OpCheckProgress,  // register
    OpCheckCounted,   // register counter min: the same, once the minimum is done
    OpLoopInit,   // counter
    OpLoopEnter,  // counter min max greedy exit
    OpLoopNext,   // counter
    OpLineStart,
    OpLineStartM,
    OpLineEnd,
    OpLineEndM,
    OpWord,       // negated folds
    OpBackRef,    // group
    OpBackRefBack,
    OpBackRefFold,  // group: ignoring case
    OpBackRefFoldBack,
    OpLookBegin,  // register
    OpLookEnd,    // register
    OpNegBegin,   // register target
    OpNegEnd,     // register
};

struct CodeSet
{
    std::uint32_t low[8] = {};  ///< below 256
    Ranges high;                ///< the rest, as bare pairs to search
    char32_t highLo = 0, highHi = 0;  ///< the span of `high` (empty: 0, 0)
    bool has(std::uint32_t c) const noexcept
    {
        if (c < 256)
            return low[c >> 5] >> (c & 31) & 1;
        if (c < highLo || c > highHi)
            return false;
        if (high.size() <= 8) {
            // A few ranges (a class of some characters): looked at in turn.
            for (const auto& [lo, hi] : high)
                if (c >= lo && c <= hi)
                    return true;
            return false;
        }
        auto it = std::upper_bound(high.begin(), high.end(), c, [](char32_t v, const std::pair<char32_t, char32_t>& x) { return v < x.first; });
        return it != high.begin() && c <= std::prev(it)->second;
    }
    explicit CodeSet(const Ranges& r)
    {
        for (const auto& [lo, hi] : r) {
            for (char32_t c = lo; c <= hi && c < 256; ++c)
                low[c >> 5] |= 1u << (c & 31);
            if (hi >= 256)
                high.emplace_back(std::max<char32_t>(lo, 256), hi);
        }
        if (!high.empty()) {
            highLo = high.front().first;
            highHi = high.front().second;
            for (const auto& [lo, hi] : high) {
                highLo = std::min(highLo, lo);
                highHi = std::max(highHi, hi);
            }
        }
    }
};

/// Code for one program. `release` gives it back.
struct NativeMatcher
{
    virtual ~NativeMatcher() = default;
    /// Looks for a match in the `length` units at `s`, at `at` or after it: 1 with the bounds in the frame's registers,
    /// 0 for none, 2 when there is no memory for its stack.
    std::uint32_t (SCRIPT_JIT_ABI* run)(NativeFrame* frame, const char16_t* s, std::uint32_t length, std::uint32_t at) = nullptr;
};

/// What the first units of every match are, for a search of many places at a time (`findLead`): up to eight ways to begin
/// (alternatives), one bit each. Unit `u` at place `d` fits the ways in `low[d][b & 15] & high[d][b >> 4]`, where `b` is `u`
/// or, past 255, 255. A place that fits a way may begin a match; one that fits none does not.
struct LeadScan
{
    static constexpr unsigned kMost = 6;
    std::uint8_t low[kMost][16] = {}, high[kMost][16] = {};
    unsigned units = 0;  ///< the places looked at, 2 to `kMost`; 0: no such search
};

/// A set of units to look for sixteen at a time (`findInSet`): `rows[u & 15]` has bit `u >> 4` for each unit `u` below 128;
/// `set` says which of the others are in it (null: none).
struct SetScan
{
    std::uint8_t rows[16] = {};
    const CodeSet* set = nullptr;
};

/// Which pairs of neighbors a text has, of units below 128: a capital letter is the small one (`c | 32`).
struct TextPairs
{
    std::uint64_t bits[64] = {};
    static unsigned of(unsigned a, unsigned b) noexcept
    {
        const auto six = [](unsigned c) { return (c & 31) | (c >> 1 & 32); };
        return six(a) << 6 | six(b);
    }
    void read(std::u16string_view s) noexcept
    {
        std::fill(std::begin(bits), std::end(bits), 0);
        for (std::size_t i = 1; i < s.size(); ++i)
            if ((s[i - 1] | s[i]) < 128)
                add(of(s[i - 1], s[i]));
    }
    void add(unsigned pair) noexcept { bits[pair >> 6] |= std::uint64_t(1) << (pair & 63); }
    bool has(unsigned pair) const noexcept { return bits[pair >> 6] >> (pair & 63) & 1; }
};

/// What every match of a program has in it: one of `ways` texts, of which some pairs are kept (`TextPairs::of`).
struct NeededPairs
{
    static constexpr unsigned kWays = 12, kPairs = 3;
    std::uint16_t pairs[kWays][kPairs] = {};
    std::uint8_t ways = 0;  ///< 0: nothing is known
    /// Whether a text with the pairs `t` can have a match.
    bool in(const TextPairs& t) const noexcept
    {
        for (unsigned k = 0; k < ways; ++k)
            if (t.has(pairs[k][0]) && t.has(pairs[k][1]) && t.has(pairs[k][2]))
                return true;
        return ways == 0;
    }
};

struct Program : std::enable_shared_from_this<Program>
{
    std::vector<std::uint32_t> code;
    std::vector<CodeSet> sets;
    std::u16string literals;
    std::uint32_t groups = 1;
    std::uint32_t registers = 2;
    std::vector<NamedGroup> names;
    unsigned flags = 0;
    std::uint32_t shortest = 0;  ///< no match has fewer units
    bool anchored = false;       ///< only the start of the input can begin a match
    std::int32_t firstSet = -1;  ///< every match begins with one of these units
    std::int32_t firstUnit = -1; ///< when that is one unit, the unit
    bool oneStart = false;       ///< a match begins where the search does (sticky, or `anchored`), with a unit of `starts`
    std::uint32_t starts[8] = {};  ///< those below 256
    /// With no `firstSet`, a program not `anchored`: a match begins with a unit of `edgeSet`, or at the start of the input
    /// (`edges & 1`), or at its end (`edges & 2`). 0: not known to.
    std::uint8_t edges = 0;
    std::int32_t edgeSet = -1;
    NeededPairs needed;
    bool leadWorth = false;      ///< that is a set of units often met: `lead` may tell more
    std::u16string source;       ///< the pattern, when `leadWorth`
    mutable LeadScan lead;       ///< made with the native matcher, its one reader (`noteLead`)

    /// The native matcher, once the program has run hot (vm/jit/regexp_jit.cpp): made once, by whichever thread gets there.
    mutable std::atomic<NativeMatcher*> native{nullptr};
    mutable std::atomic<NativeMatcher*> made{nullptr};  ///< the same from a helper thread, for `native` to take over
    mutable std::atomic<std::uint32_t> heat{0};  ///< matches tried; past `kNoNative` there is none to be had

    /// Whether a look at the first unit says there is no match at `at`, no more than the length, or after it.
    bool refuses(std::u16string_view s, std::size_t at) const noexcept
    {
        if (!oneStart)
            return false;
        if (at == s.size())
            return true;
        const char16_t c = s[at];
        return c < 256 && !(starts[c >> 5] >> (c & 31) & 1);
    }

    Program() = default;
    ~Program();
};

/// The state of a match that a native matcher has the matcher do one instruction for.
struct StepState
{
    const Program* program;
    Matcher* matcher;
    const char16_t* s;
    std::int32_t length;
    std::int32_t pos;
    std::int32_t* regs;
    std::uint32_t* stack;
    std::size_t sp;
};
/// Runs the instruction at `pc`, one of those that only test or move (no jump): false when it fails.
bool step(StepState& state, std::uint32_t pc);
/// Where `unit` is first found in [at, length), or `length`.
std::int32_t findUnit(const char16_t* s, std::int32_t at, std::int32_t length, char16_t unit) noexcept;
/// Where a unit of the set is first found in [at, length), or `length`.
std::int32_t findInSet(const char16_t* s, std::int32_t at, std::int32_t length, const SetScan& scan) noexcept;
/// Finds the `lead` of a program whose native matcher is about to be made.
void noteLead(const Program& program);
/// The first place in [at, length) that `lead` lets begin a match, or `length`.
std::int32_t findLead(const char16_t* s, std::int32_t at, std::int32_t length, const LeadScan& lead) noexcept;

}  // namespace regex
}  // namespace ecmascript
}  // namespace internal
}  // namespace script
