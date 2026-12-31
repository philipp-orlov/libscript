// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The compiler of native matchers (arm64 and x86-64).
//
// The stack is the matcher's (entries of two or three words, a tag in the last), so the instructions with no template here
// are done by `regex::step`. What an entry names is an index: of an instruction to go on at, of the look at the ways left
// of a choice, or (a greedy loop's) of the code that gives one unit back. `Code::table` says where the code for it is.
//
// The gain over the matcher is in what is not pushed. A choice looks at the next unit once and goes to the first way that
// can begin with it; it leaves something to come back to only when a later way can too. A greedy loop that is followed by
// something its own units cannot begin keeps no way back either. While nothing is pushed a failure is the end of the
// attempt, and a capture has nothing to undo.
#include "regexp_jit.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

#include "base/utf16.hpp"
#include "script/internal/common.hpp"
#include "script/internal/ecmascript/regexp_program.hpp"
#include "script/internal/helpers.hpp"
#include "../builtins_util.hpp"

// An interpreter-only build (SCRIPT_VM_TIERS=0) makes no native matchers either: `regexExec` runs the matcher.
#include "script/config.hpp"

#if SCRIPT_VM_TIERS < 1
#elif defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__))
#include "asm_a64.hpp"
#include "script/internal/code_region.hpp"
#define SCRIPT_VM_REGEXP_JIT 1
#elif defined(__x86_64__) && (defined(__linux__) || defined(_WIN32))
#include "asm_x64.hpp"
#include "script/internal/code_region.hpp"
#define SCRIPT_VM_REGEXP_JIT 1
#endif

namespace script {
namespace internal {
namespace vm {
namespace jit {

namespace regex = ecmascript::regex;

#if defined(SCRIPT_VM_REGEXP_JIT)

namespace {

using namespace ecmascript::regex;

constexpr std::uint32_t kUndo = 0x80000000u, kGreedy = 0x40000000u, kGreedyCodes = 0x20000000u;
constexpr std::uint32_t kIndexMask = 0x1fffffffu;
/// Room every push may count on past the limit, in words.
constexpr std::size_t kRoom = 16;
/// Runs before a program gets machine code, with a run more for every two of its instructions: a long one takes long to
/// compile, and most of a validator's patterns run some ten times on a few letters. `kFar` units ahead count as a run,
/// and so do `kSteps` of the matcher (`Matcher::steps`): a pattern may go back and forth for long on a short text.
constexpr std::uint32_t kHot = 12, kFar = 128, kSteps = 32, kNoNative = 0x40000000u;
constexpr std::uint32_t kGiven = 0x20000000u;  ///< a helper has it, or will
/// The registers a matcher's frame has from the start, and the stack that is kept from one match to the next.
constexpr std::size_t kRegisters = 64, kStackKept = std::size_t(1) << 18;

using Ctx = NativeFrame;

/// The frame for `m`'s registers and stack, whose first entry is the end of the way back: nothing is left to try.
void setFrame(Matcher& m) noexcept
{
    Ctx& c = m.frame;
    c.matcher = &m;
    c.regs = m.registers.data();
    c.stack = m.stack.data();
    c.stack[0] = c.stack[1] = 0;
    c.base = c.stack + 2;
    c.limit = c.stack + m.stack.size() - kRoom;
}

/// Twice the room: false when there is no memory for it.
extern "C" SCRIPT_JIT_ABI bool scriptRegexGrow(Ctx* c) noexcept
{
    const std::ptrdiff_t used = c->sp - c->stack;
    Matcher& m = *c->matcher;
    try {
        m.stack.resize(m.stack.size() * 2);
    } catch (...) {
        return false;
    }
    m.room = 0;  // (the next match looks at how much there is now)
    setFrame(m);
    c->sp = c->stack + used;
    return true;
}

extern "C" SCRIPT_JIT_ABI bool scriptRegexStep(Ctx* c, std::uint32_t pc, const Program* program) noexcept
{
    StepState st{program, c->matcher, c->s, std::int32_t(c->length), std::int32_t(c->pos), c->regs, c->stack,
                 std::size_t(c->sp - c->stack)};
    const bool ok = step(st, pc);
    c->pos = std::uint32_t(st.pos);
    c->sp = c->stack + st.sp;
    return ok;
}

extern "C" SCRIPT_JIT_ABI bool scriptRegexHas(const CodeSet* set, std::uint32_t unit) noexcept { return set->has(unit); }

extern "C" SCRIPT_JIT_ABI std::uint32_t scriptRegexFind(Ctx* c, std::uint32_t at, std::uint32_t unit) noexcept
{
    return std::uint32_t(findUnit(c->s, std::int32_t(at), std::int32_t(c->length), char16_t(unit)));
}

/// `text`: the number of units (32 bits), and the units.
extern "C" SCRIPT_JIT_ABI std::uint32_t scriptRegexFindText(Ctx* c, std::uint32_t at, const std::uint8_t* text) noexcept
{
    std::uint32_t n;
    std::memcpy(&n, text, 4);
    if (at > c->length)
        return c->length;
    return std::uint32_t(std::min<std::size_t>(bi::findUnits({c->s, c->length}, {reinterpret_cast<const char16_t*>(text + 4), n}, at), c->length));
}

extern "C" SCRIPT_JIT_ABI std::uint32_t scriptRegexFindInSet(Ctx* c, std::uint32_t at, const void* scan) noexcept
{
    SetScan own;
    std::memcpy(&own, scan, sizeof own);  // (it stands between instructions, aligned to nothing)
    return std::uint32_t(findInSet(c->s, std::int32_t(at), std::int32_t(c->length), own));
}

extern "C" SCRIPT_JIT_ABI std::uint32_t scriptRegexFindLead(Ctx* c, std::uint32_t at, const LeadScan* lead) noexcept
{
    return std::uint32_t(findLead(c->s, std::int32_t(at), std::int32_t(c->length), *lead));
}

/// What can come first at an instruction: units below 256 by the bit, the others together.
struct First
{
    std::uint32_t low[8] = {};
    bool high = false;
    bool open = false;  ///< anything, or nothing at all
    bool end = false;   ///< the end of the input
    /// When every unit above 255 that can come first is the lead surrogate `lead` of a code point: the trail units
    /// (less 0xDC00) that can follow it. `mixed`: not so (another unit above 255, or code points of several leads).
    std::uint32_t lead = 0;
    bool mixed = false;
    std::uint32_t trail[32] = {};

    void add(std::uint32_t unit)
    {
        if (unit < 256) {
            low[unit >> 5] |= 1u << (unit & 31);
        } else {
            high = true;
            mixed = true;
        }
    }
    void addPoints(char32_t lo, char32_t hi)
    {
        if (lo < 0x10000 || hi - lo >= 1024) {
            mixed = true;
            return;
        }
        for (char32_t c = lo; c <= hi && !mixed; ++c) {
            const std::uint32_t l = base::kFirstSurrogate + ((c - 0x10000) >> 10), t = (c - 0x10000) & 0x3FF;
            if (lead && lead != l)
                mixed = true;
            lead = l;
            trail[t >> 5] |= 1u << (t & 31);
        }
    }
    void add(const CodeSet& set)
    {
        for (int k = 0; k < 8; ++k)
            low[k] |= set.low[k];
        high = high || !set.high.empty();
        for (const auto& [lo, hi] : set.high)
            addPoints(lo, hi);
    }
    void add(const First& o)
    {
        for (int k = 0; k < 8; ++k)
            low[k] |= o.low[k];
        high = high || o.high;
        open = open || o.open;
        end = end || o.end;
        mixed = mixed || o.mixed || (lead && o.lead && lead != o.lead);
        if (!lead)
            lead = o.lead;
        for (int k = 0; k < 32; ++k)
            trail[k] |= o.trail[k];
    }
    /// Units above 255 begin only code points of one lead, which the trail tells apart.
    bool astral() const { return high && !mixed && lead; }
    bool hasTrail(std::uint32_t t) const { return (trail[t >> 5] >> (t & 31) & 1) != 0; }
    bool has(std::uint32_t unit) const { return unit < 256 ? (low[unit >> 5] >> (unit & 31) & 1) != 0 : high; }
    /// `this` and `o` hold no unit in common.
    bool apartFrom(const First& o) const
    {
        if (open || o.open || (high && o.high))
            return false;
        for (int k = 0; k < 8; ++k)
            if (low[k] & o.low[k])
                return false;
        return true;
    }
};

struct Code : NativeMatcher
{
    CodeSpan span;
    std::vector<std::uint64_t> table;  ///< for an index: where its code is
    std::deque<std::vector<std::uint8_t>> data;  ///< the tables the code reads, where they are not in the code itself
    ~Code() override
    {
        if (span)
            releaseCode(span);
    }
};

// The state of a match: the input and its length, the position, the captures and other registers, the stack's top and
// where it is nearly full, the frame, where this attempt began, and the position within a lookaround done in place.
// rax, rcx, rdx, rsi and rdi are free within an instruction. On arm64 none of them is one that a call keeps, so a matcher
// saves nothing on its way in; a call out of it saves them all (`callOut`), and few matchers make any.
#if defined(__aarch64__)
constexpr Reg kIn = R16, kLen = R17, kPos = R18, kRegs = R19, kTop = R20, kLimit = R8, kCtx = R9, kPeek = R10, kAt = R11;
#else
constexpr Reg kIn = RBX, kLen = RBP, kPos = R12, kRegs = R13, kTop = R14, kLimit = R15, kCtx = R8, kPeek = R10, kAt = R9;
#endif

class Compiler
{
public:
    explicit Compiler(const Program& program)
        : p_(program), code_(program.code), n_(std::uint32_t(program.code.size())),
          pairs_(program.flags & (kUnicode | kUnicodeSets)),
          once_((program.flags & kSticky) || (program.anchored && !(program.flags & kMultiline))), at_(n_ + 1), target_(n_ + 1, 0),
          entered_(n_ + 1, 0)
    {
    }

    Code* compile()
    {
        if (n_ > 6000)
            return nullptr;
        out_ = std::make_unique<Code>();
        out_->table.assign(2 * (std::size_t(n_) + 1), 0);
        for (std::uint32_t pc = 0; pc < n_; pc = after(pc))
            markTargets(pc);
        planChains();
        planClean();
        entry();
        for (std::uint32_t pc = 0; pc < n_; pc = after(pc)) {
            if (target_[pc])
                known_.clear();
            if (clean_[pc])
                known_.assign(1, Entry{false, n_});  // only the stack's first entry
            a_.bind(at_[pc]);
            offsets_.emplace_back(pc, a_.here());
            pc_ = pc;
            emit(pc);
        }
        tails();
        if (a_.failed() || a_.outOfReach())
            return nullptr;
        for (const auto& [index, offset] : offsets_)
            out_->table[index] = std::uint64_t(offset);
        out_->span = allocateCode(a_.buf.size());
        if (!out_->span)
            return nullptr;
        for (std::uint64_t& t : out_->table)
            t += reinterpret_cast<std::uint64_t>(out_->span.rx);
        commitCode(out_->span, a_.buf.data(), a_.buf.size());
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        nameCode();
#endif
        out_->run = reinterpret_cast<decltype(out_->run)>(out_->span.rx);
        return out_.release();
    }

private:
    struct Entry
    {
        bool undo;
        std::uint32_t what;  ///< the register to put back, or the instruction to go on at (`n_`: the next attempt)
    };
    struct Stub
    {
        Label in;
        std::vector<Entry> entries;  ///< top last; the last but none is the choice
    };
    struct Later
    {
        Label in;
        Reg pos;
        bool stays;
        std::function<void()> emit;
    };
    /// The ways on from a Split, those of the Splits it leads to straight away among them, in the order they are tried.
    struct Chain
    {
        std::vector<std::uint32_t> alts;
        std::vector<First> firsts;
        std::vector<std::uint8_t> pushes;  ///< a later way may be left to try when this one is taken
        std::uint32_t starts = 0;          ///< those that begin with `^` (not multiline)
        std::uint32_t apart = 0;           ///< per way of units above 255: by the trail of the one lead surrogate `lead`
        std::uint32_t lead = 0;
    };
    static constexpr std::size_t kMostWays = 32;

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    /// For `SCRIPT_VM_PERFMAP` (a line for perf) and `SCRIPT_VM_REGEXDUMP=<dir>` (the code of each matcher in a file).
    void nameCode() const
    {
        static std::atomic<int> serial{0};
        const int id = ++serial;
        std::string name;
        for (char16_t c : p_.source.substr(0, 100))
            name += c > 32 && c < 127 ? char(c) : '~';
        if (std::getenv("SCRIPT_VM_PERFMAP"))
            if (std::FILE* map = std::fopen(("/tmp/perf-" + std::to_string(getpid()) + ".map").c_str(), "a")) {
                std::fprintf(map, "%llx %zx regexp:%d:%s\n", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(out_->span.rx)),
                             a_.buf.size(), id, name.c_str());
                std::fclose(map);
            }
        if (const char* dir = std::getenv("SCRIPT_VM_REGEXDUMP")) {
            if (std::FILE* f = std::fopen((std::string(dir) + "/rx" + std::to_string(id) + ".bin").c_str(), "wb")) {
                std::fwrite(a_.buf.data(), 1, codeEnd_, f);
                std::fclose(f);
            }
            std::fprintf(stderr, "rx%d /%s/ %zu bytes, %u ops:", id, name.c_str(), a_.buf.size(), n_);
            for (std::uint32_t w : code_)
                std::fprintf(stderr, " %d", int(w));
            std::fprintf(stderr, "\n");
        }
    }
#endif

    std::uint32_t size(std::uint32_t pc) const
    {
        switch (code_[pc]) {
            case OpMatch: case OpLineStart: case OpLineStartM: case OpLineEnd: case OpLineEndM: return 1;
            case OpLit2: case OpLit2Back: case OpStr: case OpClear: case OpWord: case OpNegBegin: return 3;
            case OpGreedy: case OpGreedyU: case OpCheckCounted: return 4;
            case OpLoopEnter: return 6;
            default: return 2;
        }
    }
    /// The instruction the code after `pc` is of: past the whole of a lookaround done in place.
    std::uint32_t after(std::uint32_t pc) const
    {
        const std::uint32_t end = peekEnd(pc);
        return end ? end : pc + size(pc);
    }
    /// A lookaround whose inside only tests: no choice, no register written. Its end, or 0.
    std::uint32_t peekEnd(std::uint32_t pc) const
    {
        const bool no = code_[pc] == OpNegBegin;
        if (!no && code_[pc] != OpLookBegin)
            return 0;
        for (std::uint32_t at = pc + size(pc); at < n_; at += size(at)) {
            switch (code_[at]) {
                case OpLit: case OpLitBack: case OpLit2: case OpLit2Back: case OpStr: case OpSet: case OpSetBack: case OpSetU:
                case OpLineStart: case OpLineStartM: case OpLineEnd: case OpLineEndM: case OpBackRef:
                    continue;
                case OpWord:
                    if (code_[at + 2])
                        return 0;
                    continue;
                case OpNegEnd: return no ? at + 2 : 0;
                case OpLookEnd: return no ? 0 : at + 2;
                default: return 0;
            }
        }
        return 0;
    }
    /// The end of the lookahead or lookbehind (not a negative one) that begins at `pc`.
    std::uint32_t lookEnd(std::uint32_t pc) const
    {
        const std::uint32_t r = code_[pc + 1];
        for (pc += 2; pc < n_; pc += size(pc))
            if (code_[pc] == OpLookEnd && code_[pc + 1] == r)
                return pc + 2;
        return n_;
    }
    void markTargets(std::uint32_t pc)
    {
        const auto enter = [&](std::uint32_t to) { target_[to] = entered_[to] = 1; };
        switch (code_[pc]) {
            case OpSplit: case OpSplitLazy: target_[code_[pc + 1]] = target_[pc + 2] = 1; break;
            case OpJump: enter(code_[pc + 1]); break;
            case OpLoopEnter: enter(code_[pc + 5]); enter(pc + 6); break;
            case OpNegBegin:
                if (!peekEnd(pc))
                    enter(code_[pc + 2]);
                break;
            case OpGreedy: case OpGreedyU: target_[pc + 4] = 1; break;
            default: break;
        }
        if (code_[pc] != OpSplit && code_[pc] != OpSplitLazy && code_[pc] != OpJump)
            entered_[after(pc)] = 1;
    }

    // ---- choices ----
    void waysFrom(std::uint32_t pc, std::vector<std::uint32_t>& alts, std::vector<std::uint32_t>& seen)
    {
        if (std::find(seen.begin(), seen.end(), pc) != seen.end())
            return;  // a second time from here is no other way
        seen.push_back(pc);
        const std::uint32_t op = code_[pc];
        const bool split = op == OpSplit || op == OpSplitLazy;
        if (!split || alts.size() + 2 > kMostWays) {
            alts.push_back(pc);
            entered_[pc] = 1;  // (a Split past the most ways gets a chain of its own)
            return;
        }
        const std::uint32_t on = op == OpSplit ? pc + 2 : code_[pc + 1], off = op == OpSplit ? code_[pc + 1] : pc + 2;
        waysFrom(on, alts, seen);
        waysFrom(off, alts, seen);
    }
    /// What each way of a chain can begin with, and after which ways one is left to try.
    void readWays(Chain& c)
    {
        const std::size_t n = c.alts.size();
        bool one = true;
        for (std::size_t k = 0; k < n; ++k) {
            c.firsts.push_back(firstOf(c.alts[k]));
            c.starts |= std::uint32_t(code_[c.alts[k]] == OpLineStart) << k;
            const First& f = c.firsts.back();
            if (f.open || !f.high)
                continue;
            if (f.astral() && (!c.lead || c.lead == f.lead)) {
                c.lead = f.lead;
                c.apart |= 1u << k;
            } else {
                one = false;
            }
        }
        if (!one || !(c.apart & (c.apart - 1)))
            c.apart = 0;  // (another unit above 255, or one way only to tell by its trail)
        for (std::size_t k = 0; k < n; ++k) {
            bool more = false;
            for (std::size_t j = k + 1; j < n && !more; ++j)
                more = meet(c, k, j);
            c.pushes.push_back(more);
        }
    }
    static bool meet(const Chain& c, std::size_t k, std::size_t j)
    {
        const First &f = c.firsts[k], &g = c.firsts[j];
        const auto any = [](const First& x) {
            for (std::uint32_t w : x.low)
                if (w)
                    return true;
            return x.high || x.end;
        };
        if (f.open || g.open)
            return (f.open && g.open) || any(f) || any(g);
        for (int w = 0; w < 8; ++w)
            if (f.low[w] & g.low[w])
                return true;
        if (f.end && g.end)
            return true;
        if (!f.high || !g.high)
            return false;
        if (!(c.apart >> k & c.apart >> j & 1))
            return true;
        for (int w = 0; w < 32; ++w)
            if (f.trail[w] & g.trail[w])
                return true;
        return false;
    }
    /// The Splits this makes code for (`chains_`): those that something else than a Split leads to. The others are part of
    /// the chains of the Splits before them.
    void planChains()
    {
        entered_[0] = 1;
        for (bool more = true; more;) {
            more = false;
            for (std::uint32_t pc = 0; pc < n_; pc = after(pc)) {
                const bool split = code_[pc] == OpSplit || code_[pc] == OpSplitLazy;
                if ((!split && code_[pc] != OpLoopEnter) || !entered_[pc] || chains_.count(pc))
                    continue;
                Chain c;
                if (split) {
                    std::vector<std::uint32_t> seen;
                    waysFrom(pc, c.alts, seen);
                } else {  // whether it goes round again
                    const std::uint32_t on = pc + 6, off = code_[pc + 5];
                    c.alts = {code_[pc + 4] ? on : off, code_[pc + 4] ? off : on};
                    entered_[on] = entered_[off] = 1;
                }
                readWays(c);
                for (std::uint32_t to : c.alts)
                    target_[to] = 1;
                chains_.emplace(pc, std::move(c));
                more = true;
            }
        }
    }

    // ---- what every match has ----
    /// Whether every match has `text` at `lo` to `hi` units from where it begins: the program begins with pieces of a fixed
    /// width (a unit, a string, a capture, an assertion, or a Split of two such ways that meet), and `text` is the longest
    /// literal among them.
    bool textAhead(std::uint32_t* lo, std::uint32_t* hi, std::u16string* text) const
    {
        // The width of the way from `pc` to where it meets `join` (a Jump to it, or arriving at it); false if not fixed.
        const auto width = [&](std::uint32_t pc, std::uint32_t* join, std::uint32_t* w) {
            *w = 0;
            for (int k = 0; k < 16 && pc < n_; ++k) {
                if (*join != ~0u && pc == *join)
                    return true;
                switch (code_[pc]) {
                    case OpSave: case OpLineStart: case OpLineStartM: case OpLineEnd: case OpLineEndM: case OpWord: break;
                    case OpLit: case OpLit2: case OpSet: ++*w; break;
                    case OpStr: *w += code_[pc + 2]; break;
                    case OpJump:
                        if (*join != ~0u && code_[pc + 1] != *join)
                            return false;
                        *join = code_[pc + 1];
                        return true;
                    default: return false;
                }
                pc += size(pc);
            }
            return false;
        };
        std::uint32_t pc = 0, from = 0, to = 0;  // (the distance of `pc`)
        text->clear();
        const auto take = [&](const std::u16string& s) {
            if (s.size() > text->size() && to - from <= (s.size() == 1 ? 3u : 8u)) {
                *text = s;
                *lo = from;
                *hi = to;
            }
            from += std::uint32_t(s.size());
            to += std::uint32_t(s.size());
        };
        for (int k = 0; k < 32 && pc < n_; ++k) {
            switch (code_[pc]) {
                case OpLit: take(std::u16string(1, char16_t(code_[pc + 1]))); break;
                case OpStr: take(p_.literals.substr(code_[pc + 1], code_[pc + 2])); break;
                case OpSave: case OpLineStart: case OpLineStartM: case OpLineEnd: case OpLineEndM: case OpWord: break;
                case OpLit2: case OpSet: ++from; ++to; break;
                case OpSplit: {
                    std::uint32_t join = ~0u, a = 0, b = 0;
                    if (!width(pc + 2, &join, &a) || join == ~0u || !width(code_[pc + 1], &join, &b))
                        return !text->empty();
                    from += std::min(a, b);
                    to += std::max(a, b);
                    pc = join;
                    continue;
                }
                default: return !text->empty();
            }
            pc += size(pc);
        }
        return !text->empty();
    }

    // ---- where nothing is pushed yet ----
    /// `clean_`: the places that every way in reaches with nothing pushed since the attempt began (only the first entry on
    /// the stack). A register written there has nothing to undo; the captures so written (`noUndo_`) are set back where the
    /// next attempt begins.
    void planClean()
    {
        clean_.assign(n_ + 1, 0);
        // 2: not reached yet; 1: clean on every way found so far; 0: not.
        std::vector<std::uint8_t> st(n_ + 1, 2);
        st[0] = 1;
        bool changed = true;
        const auto into = [&](std::uint32_t to, std::uint8_t v) {
            if (to <= n_ && v < st[to]) {
                st[to] = v;
                changed = true;
            }
        };
        const auto ways = [&](std::uint32_t pc, std::uint8_t v) {
            const Chain& c = chains_.at(pc);
            for (std::size_t k = 0; k < c.alts.size(); ++k)
                into(c.alts[k], c.pushes[k] ? 0 : v);
        };
        while (changed) {
            changed = false;
            for (std::uint32_t pc = 0; pc < n_; pc = after(pc)) {
                if (st[pc] == 2)
                    continue;
                const std::uint8_t v = st[pc];
                switch (code_[pc]) {
                    case OpMatch: break;
                    case OpJump: into(code_[pc + 1], v); break;
                    case OpSplit: case OpSplitLazy:
                        if (chains_.count(pc))  // (else the chain it is in has gone on for it)
                            ways(pc, v);
                        break;
                    case OpLoopEnter: ways(pc, v); break;
                    case OpGreedy: case OpGreedyU: into(pc + 4, givesBack(pc) ? 0 : v); break;
                    case OpNegBegin: case OpLookBegin:
                        into(after(pc), peekEnd(pc) ? v : 0);
                        if (code_[pc] == OpNegBegin && !peekEnd(pc))
                            into(code_[pc + 2], 0);
                        break;
                    case OpNegEnd: break;
                    default: into(pc + size(pc), v); break;
                }
            }
        }
        for (std::uint32_t pc = 0; pc < n_; pc = after(pc)) {
            clean_[pc] = st[pc] == 1;
            if (clean_[pc] && code_[pc] == OpSave &&
                std::find(noUndo_.begin(), noUndo_.end(), code_[pc + 1]) == noUndo_.end())
                noUndo_.push_back(code_[pc + 1]);
        }
    }
    /// Whether the greedy loop at `pc` can go on from fewer units than it takes: no when what follows cannot begin with
    /// one of them.
    bool givesBack(std::uint32_t pc)
    {
        return !(endsAt(pc + 4) || firstOf(pc + 4).apartFrom(ofSet(p_.sets[code_[pc + 1]])));
    }

    // ---- what can come first ----
    First firstOf(std::uint32_t pc)
    {
        First f;
        std::vector<std::uint8_t> seen(n_ + 1, 0);
        unsigned budget = 400;
        firstInto(pc, f, seen, budget);
        return f;
    }
    void firstInto(std::uint32_t pc, First& f, std::vector<std::uint8_t>& seen, unsigned& budget)
    {
        while (!f.open) {
            if (!budget--) {
                f.open = true;
                return;
            }
            if (seen[pc])
                return;  // what it can begin with is in already, or is being added
            seen[pc] = 1;
            switch (code_[pc]) {
                case OpLit: f.add(code_[pc + 1]); return;
                case OpLit2: f.add(code_[pc + 1]); f.add(code_[pc + 2]); return;
                case OpStr: f.add(p_.literals[code_[pc + 1]]); return;
                case OpSet: case OpSetU: f.add(p_.sets[code_[pc + 1]]); return;
                case OpGreedy: case OpGreedyU:
                    f.add(p_.sets[code_[pc + 1]]);
                    if (code_[pc + 2] > 0)
                        return;
                    pc += 4;
                    break;
                case OpSplit: case OpSplitLazy:
                    firstInto(code_[pc + 1], f, seen, budget);
                    pc += 2;
                    break;
                case OpJump: pc = code_[pc + 1]; break;
                case OpLoopEnter:
                    // It goes on or it is done: how often it has run is not known here.
                    firstInto(code_[pc + 5], f, seen, budget);
                    pc += 6;
                    break;
                case OpLineEnd: f.end = true; return;
                case OpLineEndM:
                    f.end = true;
                    for (std::uint32_t c : {10u, 13u, 0x2028u})
                        f.add(c);
                    return;
                case OpNegBegin: pc = code_[pc + 2]; break;
                case OpLookBegin:
                    // (Less than it could say: what the lookahead asks for is not taken in.)
                    pc = lookEnd(pc);
                    if (pc >= n_)
                        f.open = true;
                    break;
                case OpSave: case OpClear: case OpMark: case OpCheckProgress: case OpCheckCounted: case OpLoopInit: case OpLoopNext:
                case OpLineStart: case OpLineStartM: case OpWord:
                    pc += size(pc);
                    break;
                default: f.open = true; return;
            }
        }
    }
    static First ofSet(const CodeSet& set)
    {
        First f;
        f.add(set);
        return f;
    }

    // ---- failing ----
    /// Where to go when an instruction fails, with the stack as it is here.
    Label& fail()
    {
        if (peekFail_)
            return *peekFail_;
        if (known_.empty() || known_.front().undo)
            return fail_;
        if (known_.size() == 1 && known_.front().what == n_)
            return retry();
        stubs_.push_back(Stub{Label{}, known_});
        return stubs_.back().in;
    }
    /// The next attempt, with nothing on the stack but its first entry.
    Label& retry() { return once_ ? none_ : retry_; }
    void pushed(bool undo, std::uint32_t what)
    {
        if (!undo)
            known_.clear();  // what is under it does not matter
        if (undo && known_.empty())
            return;
        if (known_.size() >= 6) {
            known_.clear();
            return;
        }
        known_.push_back(Entry{undo, what});
    }

    /// A call of a helper of the runtime; the registers it may change that this code keeps are as before after it.
    void callOut(const void* fn)
    {
#if defined(__aarch64__)
        a_.callKeeping(fn);
#else
        a_.mov32(ctx(offsetof(Ctx, at)), kAt);
        a_.mov(mem(RSP, 8), kPeek);
        a_.callAbs(fn);
        a_.mov(kCtx, mem(RSP, 0));
        a_.mov(kPeek, mem(RSP, 8));
        a_.mov32(kAt, ctx(offsetof(Ctx, at)));
#endif
    }

    // ---- pieces ----
    static Mem ctx(std::size_t offset) { return mem(kCtx, std::int32_t(offset)); }
    static Mem reg(std::uint32_t r) { return mem(kRegs, std::int32_t(r * 4)); }
    void room()
    {
        Later& l = later();
        a_.cmp(kTop, kLimit);
        a_.jcc(CA, l.in);
        auto after = std::make_shared<Label>();
        a_.bind(*after);
        l.emit = [this, after] {
            saveState();
            a_.mov(ctx(offsetof(Ctx, spill)), RSI);
            a_.mov(ctx(offsetof(Ctx, spill) + 8), RDX);
            a_.mov(ctx(offsetof(Ctx, spill) + 16), RAX);
            a_.mov(RDI, kCtx);
            callOut(reinterpret_cast<const void*>(&scriptRegexGrow));
            a_.aluI32(4, RAX, 0xFF);
            a_.jcc(CE, noMemory_);
            loadState();
            a_.mov(RSI, ctx(offsetof(Ctx, spill)));
            a_.mov(RDX, ctx(offsetof(Ctx, spill) + 8));
            a_.mov(RAX, ctx(offsetof(Ctx, spill) + 16));
            a_.mov(kLimit, ctx(offsetof(Ctx, limit)));
            a_.jmp(*after);
        };
    }
    void saveState()
    {
        a_.mov32(ctx(offsetof(Ctx, pos)), kPos);
        a_.mov(ctx(offsetof(Ctx, sp)), kTop);
    }
    void loadState()
    {
        a_.mov32(kPos, ctx(offsetof(Ctx, pos)));
        a_.mov(kTop, ctx(offsetof(Ctx, sp)));
    }
    void push2(Reg value, std::uint32_t tag)
    {
        a_.movImm(RCX, tag);
        a_.store32x2(kTop, 0, value, RCX);
        a_.aluI(0, kTop, 8);
    }
    /// The position, to go on from at what `tag` names in `Code::table`.
    void choice(std::uint32_t tag)
    {
        room();
        push2(kPos, tag);
        pushed(false, tag);
    }
    /// regs[r] = `value`, which is none of rcx and rdx.
    void setRegister(std::uint32_t r, Reg value)
    {
        if (clean_[pc_]) {
            a_.mov32(reg(r), value);
            return;
        }
        room();
        a_.mov32(RDX, reg(r));
        push2(RDX, r | kUndo);
        a_.mov32(reg(r), value);
        pushed(true, r);
    }
    Later& later()
    {
        laters_.push_back(Later{Label{}, pos_, stays_, {}});
        return laters_.back();
    }
    /// The unit at the position, into rax; none left goes to `none`.
    void needUnit(Label& none)
    {
        a_.alu32(7, pos_, kLen);
        a_.jcc(CAE, none);
        a_.movzx16(RAX, mem(kIn, pos_, 2));
    }
    /// On by `n` units (not after the last test of a lookaround).
    void step(std::int32_t n)
    {
        if (!stays_)
            a_.aluI32(0, pos_, n);
    }
    // ---- tables ----
    using Bytes = std::vector<std::uint8_t>;
    /// The address of a table with these bytes, in `d`: behind the code on arm64, a table once however often it is used.
    void table(Reg d, Bytes bytes)
    {
#if defined(__aarch64__)
        const std::size_t hash = std::hash<std::string_view>()(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        const auto [first, last] = tableAt_.equal_range(hash);
        for (auto it = first; it != last; ++it)
            if (tables_[it->second].first == bytes)
                return a_.adr(d, tables_[it->second].second);
        tableAt_.emplace(hash, tables_.size());
        tables_.emplace_back(std::move(bytes), Label{});
        a_.adr(d, tables_.back().second);
#else
        out_->data.push_back(std::move(bytes));
        a_.movImm(d, reinterpret_cast<std::uint64_t>(out_->data.back().data()));
#endif
    }
    static Bytes bytesOf(const First& f)
    {
        Bytes t(256);
        for (std::uint32_t c = 0; c < 256; ++c)
            t[c] = f.has(c);
        return t;
    }
    /// What `findInSet` reads for a set of this program.
    static Bytes scanOf(const CodeSet& set)
    {
        SetScan scan;
        for (std::uint32_t c = 0; c < 128; ++c)
            if (set.low[c >> 5] >> (c & 31) & 1)
                scan.rows[c & 15] = std::uint8_t(scan.rows[c & 15] | (1u << (c >> 4)));
        if (!set.high.empty() || (set.low[4] | set.low[5] | set.low[6] | set.low[7]))
            scan.set = &set;
        Bytes t(sizeof scan);
        std::memcpy(t.data(), &scan, sizeof scan);
        return t;
    }
    static Ranges rangesOf(const CodeSet& set)
    {
        Ranges r;
        for (std::uint32_t c = 0; c < 256; ++c) {
            if (!(set.low[c >> 5] >> (c & 31) & 1))
                continue;
            if (!r.empty() && r.back().second + 1 == c)
                r.back().second = c;
            else
                r.emplace_back(c, c);
        }
        for (const auto& [lo, hi] : set.high) {
            if (lo > 0xffff)
                continue;
            const char32_t top = std::min<char32_t>(hi, 0xffff);
            if (!r.empty() && r.back().second + 1 == lo)
                r.back().second = top;
            else
                r.emplace_back(lo, top);
        }
        return r;
    }
    static Ranges without(const Ranges& r)
    {
        Ranges out;
        char32_t at = 0;
        for (const auto& [lo, hi] : r) {
            if (lo > at)
                out.emplace_back(at, lo - 1);
            at = hi + 1;
        }
        if (at <= 0xffff)
            out.emplace_back(at, 0xffff);
        return out;
    }
    static Ranges without(const Ranges& r, char32_t top)
    {
        Ranges out;
        char32_t at = 0;
        for (const auto& [lo, hi] : r) {
            if (lo > at)
                out.emplace_back(at, lo - 1);
            at = hi + 1;
        }
        if (at <= top)
            out.emplace_back(at, top);
        return out;
    }
    /// What is in `unit` is in the range: jumps to `to` (or, not `in`, when it is not). Uses `tmp`.
    void inRange(const std::pair<char32_t, char32_t>& r, bool in, Label& to, Reg unit = RAX, Reg tmp = RCX)
    {
        if (r.first == r.second) {
            a_.aluI32(7, unit, std::int32_t(r.first));
            a_.jcc(in ? CE : CNE, to);
            return;
        }
        if (r.first == 0) {
            a_.aluI32(7, unit, std::int32_t(r.second));
            a_.jcc(in ? CBE : CA, to);
            return;
        }
        a_.op32I(5, tmp, unit, std::int32_t(r.first));
        a_.aluI32(7, tmp, std::int32_t(r.second - r.first));
        a_.jcc(in ? CBE : CA, to);
    }
    /// The one or two comparisons that tell whether a unit up to `top` is in `r`, when they are enough. Jumps to `out` when
    /// it is not; false with nothing done when it takes more.
    bool fewTests(const Ranges& r, char32_t top, Label& out, Reg unit = RAX, Reg tmp = RCX)
    {
        if (r.empty()) {
            a_.jmp(out);
            return true;
        }
        if (r.size() == 1) {
            if (r[0].first != 0 || r[0].second < top)
                inRange(r[0], false, out, unit, tmp);
            return true;
        }
        const Ranges not_ = without(r, top);
        if (not_.size() <= 2) {
            for (const auto& x : not_)
                inRange(x, true, out, unit, tmp);
            return true;
        }
        if (r.size() == 2) {
            Label in;
            inRange(r[0], true, in, unit, tmp);
            inRange(r[1], false, out, unit, tmp);
            a_.bind(in);
            return true;
        }
        return false;
    }
    /// Whether `needIn` looks in a table, which a loop then finds in rdi (`hold`).
    static bool byTable(const CodeSet& set)
    {
        const Ranges r = rangesOf(set);
        return r.size() > 2 && without(r, 0xffff).size() > 2;
    }
    void hold(const CodeSet& set)
    {
        table(RDI, bytesOf(ofSet(set)));
    }
    /// Jumps to `out` when the unit in rax is not in the set. Uses rcx; keeps the rest. `held`: rdi has the table.
    void needIn(const CodeSet& set, Label& out, bool held = false)
    {
        const Ranges r = rangesOf(set);
        if (fewTests(r, 0xffff, out))
            return;
        auto in = std::make_shared<Label>();
        a_.aluI32(7, RAX, 256);
        if (set.high.empty()) {
            a_.jcc(CAE, out);
        } else {
            Later& l = later();
            a_.jcc(CAE, l.in);
            Label* o = &out;
            Ranges high;
            for (const auto& x : r)
                if (x.second >= 256)
                    high.push_back(x);
            l.emit = [this, in, o, high, held, &set] {
                if (high.size() <= 6) {
                    for (const auto& x : high)
                        inRange(x, true, *in);
                    a_.jmp(*o);
                    return;
                }
                callHas(set);
                a_.jcc(CE, *o);
                if (held)
                    hold(set);
                a_.jmp(*in);
            };
        }
        lookUp(bytesOf(ofSet(set)), out, held);
        a_.bind(*in);
    }
    /// To `out` when the table has 0 for the unit in rax, which is below 256.
    void lookUp(Bytes bytes, Label& out, bool held)
    {
        if (!held)
            table(RCX, std::move(bytes));
        a_.movzx8(RCX, mem(held ? RDI : RCX, RAX, 1));
        a_.test32(RCX, RCX);
        a_.jcc(CE, out);
    }
    /// The same for what can come first, which is not open.
    void needFirst(const First& f, Label& out)
    {
        Ranges r;
        for (std::uint32_t c = 0; c < 256; ++c) {
            if (!f.has(c))
                continue;
            if (!r.empty() && r.back().second + 1 == c)
                r.back().second = c;
            else
                r.emplace_back(c, c);
        }
        if (f.high) {
            if (!r.empty() && r.back().second == 255)
                r.back().second = 0xffff;
            else
                r.emplace_back(256, 0xffff);
        }
        if (fewTests(r, 0xffff, out))
            return;
        Label in;
        a_.aluI32(7, RAX, 256);
        a_.jcc(CAE, f.high ? in : out);
        lookUp(bytesOf(f), out, false);
        a_.bind(in);
    }
    /// Whether a set of a pattern read by code points is the same read by units: nothing in it is a pair or half of one.
    static bool plain(const CodeSet& set)
    {
        for (const auto& [lo, hi] : set.high)
            if (hi > 0xffff || (hi >= base::kFirstSurrogate && lo <= base::kLastSurrogate))
                return false;
        return true;
    }
    /// Past the code point at the position, whose first unit is in rax, if the set has it; else to `out`. Uses rcx and rdi
    /// (`held`: rdi has the table of the set, and has it after).
    void codePoint(const CodeSet& set, Label& out, bool held = false)
    {
        const First f = ofSet(set);
        const bool low = std::any_of(std::begin(f.low), std::end(f.low), [](std::uint32_t w) { return w != 0; });
        if (!low && f.astral()) {
            // Code points of one lead surrogate only: it, and one of their trails after it.
            a_.aluI32(7, RAX, std::int32_t(f.lead));
            a_.jcc(CNE, out);
            a_.op32I(0, RCX, pos_, 1);
            a_.alu32(7, RCX, kLen);
            a_.jcc(CAE, out);
            a_.movzx16(RCX, mem(kIn, RCX, 2));
            a_.op32I(5, RCX, RCX, 0xDC00);
            Ranges trails;
            for (std::uint32_t t = 0; t < 1024; ++t) {
                if (!f.hasTrail(t))
                    continue;
                if (!trails.empty() && trails.back().second + 1 == t)
                    trails.back().second = t;
                else
                    trails.emplace_back(t, t);
            }
            if (!fewTests(trails, 0xffffffffu, out, RCX, RAX)) {
                Bytes t(1024);
                for (std::uint32_t k = 0; k < 1024; ++k)
                    t[k] = f.hasTrail(k);
                a_.aluI32(7, RCX, 0x3FF);
                a_.jcc(CA, out);
                table(RAX, std::move(t));
                a_.movzx8(RCX, mem(RAX, RCX, 1));
                a_.test32(RCX, RCX);
                a_.jcc(CE, out);
            }
            step(2);
            return;
        }
        auto done = std::make_shared<Label>();
        a_.aluI32(7, RAX, 256);
        if (set.high.empty()) {
            a_.jcc(CAE, out);
        } else {
            Later& l = later();
            a_.jcc(CAE, l.in);
            Label* o = &out;
            l.emit = [this, done, o, held, &set] { codePointHigh(set, *o, *done, held); };
        }
        if (!low) {
            a_.jmp(out);
        } else {
            Ranges r;
            for (const auto& [lo, hi] : rangesOf(set))
                if (lo < 256)
                    r.emplace_back(lo, std::min<char32_t>(hi, 255));
            if (held || !fewTests(r, 255, out))
                lookUp(bytesOf(f), out, held);
            step(1);
        }
        a_.bind(*done);
    }
    void codePointHigh(const CodeSet& set, Label& out, Label& done, bool held)
    {
        Label single, two, one;
        const auto back = [&](std::int32_t n) {
            step(n);
            if (held)
                hold(set);
            a_.jmp(done);
        };
        a_.op32I(5, RCX, RAX, std::int32_t(base::kFirstSurrogate));
        a_.aluI32(7, RCX, 0x3ff);
        a_.jcc(CA, single);
        a_.op32I(0, RDI, pos_, 1);
        a_.alu32(7, RDI, kLen);
        a_.jcc(CAE, single);
        a_.movzx16(RDI, mem(kIn, RDI, 2));
        a_.op32I(5, RDI, RDI, 0xdc00);
        a_.aluI32(7, RDI, 0x3ff);
        a_.jcc(CA, single);
        a_.shiftI32(4, RCX, 10);
        a_.alu32(0, RCX, RDI);
        a_.op32I(0, RAX, RCX, 0x10000);
        Ranges below, above;
        for (const auto& [lo, hi] : set.high) {
            if (lo <= 0xffff)
                below.emplace_back(lo, std::min<char32_t>(hi, 0xffff));
            if (hi > 0xffff)
                above.emplace_back(std::max<char32_t>(lo, 0x10000), hi);
        }
        const auto among = [&](const Ranges& r, Label& in) {
            if (r.size() > 8) {
                callHas(set);
                a_.jcc(CNE, in);
            } else {
                for (const auto& x : r)
                    inRange(x, true, in);
            }
            a_.jmp(out);
        };
        among(above, two);
        a_.bind(two);
        back(2);
        a_.bind(single);
        among(below, one);
        a_.bind(one);
        back(1);
    }
    /// Whether the set has what is in rax, in the flags: not zero when it does. Keeps rsi and rdx.
    void callHas(const CodeSet& set)
    {
        a_.mov(ctx(offsetof(Ctx, spill)), RSI);
        a_.mov(ctx(offsetof(Ctx, spill) + 8), RDX);
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&set));
        a_.mov(RSI, RAX);
        callOut(reinterpret_cast<const void*>(&scriptRegexHas));
        a_.mov(RSI, ctx(offsetof(Ctx, spill)));
        a_.mov(RDX, ctx(offsetof(Ctx, spill) + 8));
        a_.aluI32(4, RAX, 0xFF);
    }
    void stepOut(std::uint32_t pc)
    {
        saveState();
        a_.mov(RDI, kCtx);
        a_.movImm(RSI, pc);
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&p_));
        callOut(reinterpret_cast<const void*>(&scriptRegexStep));
        loadState();
    }
    void callStep(std::uint32_t pc)
    {
        room();
        Label& no = fail();
        stepOut(pc);
        a_.aluI32(4, RAX, 0xFF);
        a_.jcc(CE, no);
    }

    void entry()
    {
#if defined(__x86_64__)
        a_.push(RBP);
        a_.push(RBX);
        a_.push(R12);
        a_.push(R13);
        a_.push(R14);
        a_.push(R15);
        a_.aluI(5, RSP, 24);
        a_.mov(mem(RSP, 0), RDI);
#endif
        a_.mov(kCtx, RDI);
        a_.mov(kIn, RSI);
        a_.mov32(kLen, RDX);
        a_.mov32(kPos, RCX);
        a_.mov(ctx(offsetof(Ctx, s)), kIn);
        a_.mov(ctx(offsetof(Ctx, length)), kLen);
        a_.mov(kRegs, ctx(offsetof(Ctx, regs)));
        a_.mov(kTop, ctx(offsetof(Ctx, base)));
        a_.mov(kLimit, ctx(offsetof(Ctx, limit)));
        if (pairs_) {
            // In the middle of a pair, the character there is the pair.
            Label fine;
            withinPair(fine);
            a_.aluI32(5, kPos, 1);
            a_.bind(fine);
        }
        if (p_.groups > 1) {
            a_.movImm(RAX, ~std::uint64_t(0));
            for (std::uint32_t g = 1; g < p_.groups; ++g)
                a_.mov(reg(2 * g), RAX);
        }
        a_.bind(begin_);
        if (!once_) {
            if (p_.shortest > 1) {
                a_.op32I(0, RAX, kPos, std::int32_t(p_.shortest));
                a_.alu32(7, RAX, kLen);
                a_.jcc(CA, none_);
            }
            search();
        }
        a_.mov32(kAt, kPos);
    }
    /// To `no` unless the position is between the halves of a pair.
    void withinPair(Label& no)
    {
        a_.test32(kPos, kPos);
        a_.jcc(CE, no);
        a_.alu32(7, kPos, kLen);
        a_.jcc(CAE, no);
        a_.movzx16(RAX, mem(kIn, kPos, 2));
        a_.op32I(5, RAX, RAX, std::int32_t(base::kFirstLowSurrogate));
        a_.aluI32(7, RAX, 0x3ff);
        a_.jcc(CA, no);
        a_.movzx16(RAX, mem(kIn, kPos, 2, -2));
        a_.op32I(5, RAX, RAX, std::int32_t(base::kFirstSurrogate));
        a_.aluI32(7, RAX, 0x3ff);
        a_.jcc(CA, no);
    }
    /// A helper that looks for the next place from the position on, with `rdx` its third argument; none left is no match,
    /// or the end of the input (`end`).
    void find(const void* fn, bool end = false)
    {
        a_.mov(RDI, kCtx);
        a_.mov(RSI, kPos);
        callOut(fn);
        a_.mov32(kPos, RAX);
        if (end)
            return;
        a_.alu32(7, kPos, kLen);
        a_.jcc(CAE, none_);
    }
    /// The next place at `ahead` units from the position or after it that has `text`, in rax; none left is no match.
    void findText(const std::u16string& text, std::uint32_t ahead)
    {
        Bytes b(4 + 2 * text.size());
        const std::uint32_t n = std::uint32_t(text.size());
        std::memcpy(b.data(), &n, 4);
        std::memcpy(b.data() + 4, text.data(), 2 * n);
        a_.mov(RDI, kCtx);
        a_.op32I(0, RSI, kPos, std::int32_t(ahead));
        table(RDX, std::move(b));
        callOut(reinterpret_cast<const void*>(&scriptRegexFindText));
        a_.alu32(7, RAX, kLen);
        a_.jcc(CAE, none_);
    }
    /// The next place from the position on where a match can begin.
    void search()
    {
        std::uint32_t lo = 0, hi = 0;
        std::u16string text;
        bool halves = pairs_;  // it may be between the halves of a pair
        if (textAhead(&lo, &hi, &text) && hi > 0 && (p_.firstUnit < 0 || text.size() > 2)) {
            // Text every match has at `lo` to `hi` units from its start: the first place from here on that has it says where
            // a match can begin at the earliest.
            Label here;
            findText(text, lo);
            a_.aluI32(5, RAX, std::int32_t(hi));
            if (lo != hi) {
                a_.alu32(7, RAX, kPos);
                a_.jcc(CLE, here);
            }
            a_.mov32(kPos, RAX);
            a_.bind(here);
        } else if (p_.firstSet >= 0 || p_.edges) {
            const CodeSet& first = p_.sets[std::size_t(p_.edges ? p_.edgeSet : p_.firstSet)];
            Label found;
            Label& end = p_.edges & 2 ? found : none_;  // (at the end of the input)
            if (p_.edges & 1) {
                a_.test32(kPos, kPos);
                a_.jcc(CE, found);
            }
            const Ranges lows = {{base::kFirstLowSurrogate, base::kLastSurrogate}};
            halves = pairs_ && std::any_of(first.high.begin(), first.high.end(), [&](const auto& r) {
                         return r.first <= lows[0].second && r.second >= lows[0].first;
                     });
            if (p_.firstUnit >= 0 && hi == 0 && text.size() >= 2 && text[0] == p_.firstUnit) {
                // The program begins with a string.
                findText(text, 0);
                a_.mov32(kPos, RAX);
            } else if (p_.firstUnit >= 0) {
                needUnit(none_);
                a_.aluI32(7, RAX, p_.firstUnit);
                a_.jcc(CE, found);
                a_.movImm(RDX, std::uint64_t(p_.firstUnit));
                find(reinterpret_cast<const void*>(&scriptRegexFind));
#if defined(__ARM_NEON)
            } else if (p_.lead.units) {
                // Several units of each way a match can begin: the next place that has those of one way.
                a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&p_.lead));
                find(reinterpret_cast<const void*>(&scriptRegexFindLead));
            } else {
                // The place here when it has a unit of the set, else the next that has, found sixteen units at a time.
                // (The first places one by one: after a match the next is often near.)
                for (int probe = 0; probe < 3; ++probe) {
                    Label& miss = newLabel();
                    needUnit(end);
                    needIn(first, miss);
                    a_.jmp(found);
                    a_.bind(miss);
                    a_.aluI32(0, kPos, 1);
                }
                table(RDX, scanOf(first));
                find(reinterpret_cast<const void*>(&scriptRegexFindInSet), (p_.edges & 2) != 0);
            }
#else
            } else {
                Label& next = newLabel();
                Label look;
                a_.jmp(look);
                a_.bind(next);
                a_.aluI32(0, kPos, 1);
                a_.bind(look);
                needUnit(end);
                needIn(first, next);
            }
#endif
            a_.bind(found);
        }
        if (halves) {
            Label fine;
            withinPair(fine);
            a_.aluI32(0, kPos, 1);
            a_.jmp(begin_);
            a_.bind(fine);
        }
    }

    // ---- choices ----
    /// Which ways of `c` the next unit lets begin, a bit for each, in rdx.
    void waysHere(const Chain& c)
    {
        const std::size_t n = c.alts.size();
        std::uint32_t atEnd = 0, high = 0, other = 0;
        for (std::size_t k = 0; k < n; ++k) {
            const First& f = c.firsts[k];
            const std::uint32_t bit = 1u << k;
            atEnd |= f.open || f.end ? bit : 0;
            high |= f.open || f.high ? bit : 0;
            other |= f.open || (f.high && !(c.apart & bit)) ? bit : 0;
        }
        auto have = std::make_shared<Label>();
        const auto constant = [&](std::uint32_t bits) -> Label& {
            Later& l = later();
            l.emit = [this, have, bits] {
                a_.movImm(RDX, bits);
                a_.jmp(*have);
            };
            return l.in;
        };
        a_.alu32(7, kPos, kLen);
        a_.jcc(CAE, constant(atEnd));
        a_.movzx16(RAX, mem(kIn, kPos, 2));
        a_.aluI32(7, RAX, 256);
        const unsigned width = n <= 8 ? 1 : n <= 16 ? 2 : 4;
        const auto look = [this, width](Bytes t, Reg index) {
            table(RCX, std::move(t));
            if (width == 1)
                a_.movzx8(RDX, mem(RCX, index, 1));
            else if (width == 2)
                a_.movzx16(RDX, mem(RCX, index, 2));
            else
                a_.mov32(RDX, mem(RCX, index, 4));
        };
        const auto put = [width](Bytes& t, std::size_t at, std::uint32_t bits) {
            for (unsigned b = 0; b < width; ++b)
                t[at * width + b] = std::uint8_t(bits >> (8 * b));
        };
        if (c.apart) {
            // Code points of one lead on several ways: the trail after it says which can begin, as the unit does below 256.
            Later& l = later();
            a_.jcc(CAE, l.in);
            Bytes t(1024 * width);
            for (std::uint32_t u = 0; u < 1024; ++u) {
                std::uint32_t bits = other;
                for (std::size_t k = 0; k < n; ++k)
                    bits |= (c.apart >> k & 1) && c.firsts[k].hasTrail(u) ? 1u << k : 0;
                put(t, u, bits);
            }
            l.emit = [this, have, look, other, t, lead = c.lead] {
                Label none;
                a_.aluI32(7, RAX, std::int32_t(lead));
                a_.jcc(CNE, none);
                a_.op32I(0, RAX, kPos, 1);
                a_.alu32(7, RAX, kLen);
                a_.jcc(CAE, none);
                a_.movzx16(RAX, mem(kIn, RAX, 2));
                a_.op32I(5, RAX, RAX, 0xDC00);
                a_.aluI32(7, RAX, 0x3FF);
                a_.jcc(CA, none);
                look(t, RAX);
                a_.jmp(*have);
                a_.bind(none);
                a_.movImm(RDX, other);
                a_.jmp(*have);
            };
        } else {
            a_.jcc(CAE, constant(high));
        }
        // (By the units each way can begin with, few for most: a pattern of hundreds of words has hundreds of these.)
        std::uint32_t ways[256] = {};
        for (std::size_t k = 0; k < n; ++k)
            for (std::uint32_t w = 0; w < 8; ++w)
                for (std::uint32_t units = c.firsts[k].open ? ~0u : c.firsts[k].low[w]; units; units &= units - 1)
                    ways[32 * w + std::uint32_t(__builtin_ctz(units))] |= 1u << k;
        Bytes t(256 * width);
        for (std::uint32_t u = 0; u < 256; ++u)
            put(t, u, ways[u]);
        look(std::move(t), RAX);
        a_.bind(*have);
        if (c.starts) {
            Label start;
            a_.test32(kPos, kPos);
            a_.jcc(CE, start);
            a_.aluI32(4, RDX, std::int32_t(~c.starts));
            a_.bind(start);
        }
    }
    /// Goes on at the first way that the next unit lets begin, with a choice left when a later one may be tried too.
    void choose(std::uint32_t pc)
    {
        const Chain& c = chains_.at(pc);
        const std::size_t n = c.alts.size();
        // Whether what follows this instruction in the code is the first way.
        std::uint32_t next = pc + size(pc);
        while ((code_[next] == OpSplit || code_[next] == OpSplitLazy) && !chains_.count(next))
            next += 2;
        const bool falls = next == c.alts[0];
        const auto go = [&](std::size_t k) { a_.jmp(at_[c.alts[k]]); };
        Label& no = fail();
        if (n == 1) {
            if (!falls)
                go(0);
            known_.clear();
            return;
        }
        const First &a = c.firsts[0], &b = c.firsts[1];
        const bool quiet = std::none_of(c.pushes.begin(), c.pushes.end(), [](std::uint8_t p) { return p != 0; });
        if ((quiet && n <= 3 && !c.apart && std::none_of(c.firsts.begin(), c.firsts.end() - 1, [](const First& f) { return f.open || f.end; })) ||
            (n == 2 && b.open && !a.open && !a.end)) {
            // Each way by its own test, the last one with none.
            Label& second = n == 2 ? at_[c.alts[1]] : newLabel();
            const auto test = [this, &c, n](std::size_t k, Label& out) {
                if (c.starts >> k & 1) {
                    a_.test32(kPos, kPos);
                    a_.jcc(CNE, out);
                }
                needUnit(k + 1 < n ? at_[c.alts[n - 1]] : out);  // (none left: only the last way may go on)
                needFirst(c.firsts[k], out);
            };
            test(0, second);
            if (!quiet)
                choice(c.alts[1]);
            if (!falls)
                go(0);
            if (n == 3) {
                Later& l = later();
                l.emit = [this, &c, &second, test] {
                    a_.bind(second);
                    test(1, at_[c.alts[2]]);
                    a_.jmp(at_[c.alts[1]]);
                };
            }
            known_.clear();
            return;
        }
        if (c.firsts[0].open && std::all_of(c.firsts.begin(), c.firsts.end(), [](const First& f) { return f.open; }) && !c.starts) {
            // The next unit says nothing of any way.
            if (n == 2) {
                choice(c.alts[1]);
                if (!falls)
                    go(0);
                known_.clear();
                return;
            }
        }
        waysHere(c);
        // tests[k]: goes on at way k or a later one, with the bits in rdx.
        auto tests = std::make_shared<std::deque<Label>>(n + 1);
        const auto bitsPast = [n](std::size_t k) { return std::int32_t((k + 1 < n ? ~0u << (k + 1) : 0u) & (n < 32 ? (1u << n) - 1 : ~0u)); };
        // The choice left when way k is taken: the last way itself, or the look at the unit again for those past k.
        const std::uint32_t looks = std::uint32_t(out_->table.size());
        out_->table.resize(looks + n);
        const auto tag = [&c, n, looks](std::size_t k) { return k == n - 1 ? c.alts[k] : looks + std::uint32_t(k); };
        a_.testI(RDX, 1);
        a_.jcc(CE, (*tests)[1]);
        if (c.pushes[0]) {
            Later& l = later();
            a_.testI(RDX, bitsPast(0));
            a_.jcc(CNE, l.in);
            l.emit = [this, &c, tag] {
                choice(tag(1));
                a_.jmp(at_[c.alts[0]]);
            };
        }
        if (!falls)
            go(0);
        Later& rest = later();
        rest.emit = [this, &c, &no, n, tests, bitsPast, tag] {
            for (std::size_t k = 1; k < n; ++k) {
                a_.bind((*tests)[k]);
                a_.testI(RDX, std::int32_t(1u << k));
                if (!c.pushes[k]) {
                    a_.jcc(CNE, at_[c.alts[k]]);
                    continue;
                }
                a_.jcc(CE, (*tests)[k + 1]);
                a_.testI(RDX, bitsPast(k));
                a_.jcc(CE, at_[c.alts[k]]);
                choice(tag(k + 1));
                a_.jmp(at_[c.alts[k]]);
            }
            a_.bind((*tests)[n]);
            a_.jmp(no);
            for (std::size_t k = 1; k + 1 < n; ++k) {
                if (!c.pushes[k - 1])
                    continue;
                offsets_.emplace_back(tag(k), a_.here());
                waysHere(c);
                a_.jmp((*tests)[k]);
            }
        };
        known_.clear();
    }

    /// A lookaround that only tests (`peekEnd`), by a position of its own.
    void peek(std::uint32_t pc, std::uint32_t end)
    {
        const bool no = code_[pc] == OpNegBegin;
        const std::uint32_t first = pc + size(pc), last = end - 2;
        Label& out = fail();
        Label& fine = newLabel();
        // (One test, which need not move: at the position itself.)
        if (first < last && first + size(first) == last && code_[first] != OpBackRef) {
            stays_ = true;
        } else {
            a_.mov32(kPeek, kPos);
            pos_ = kPeek;
        }
        peekFail_ = no ? &fine : &out;
        for (std::uint32_t at = first; at < last; at += size(at))
            emit(at);
        peekFail_ = nullptr;
        pos_ = kPos;
        stays_ = false;
        if (no) {
            a_.jmp(out);
            a_.bind(fine);
        }
    }
    /// What group `g` matched, again at the position; nothing when it has not matched.
    void backRef(std::uint32_t g)
    {
        Label& no = fail();
        Label again, done;
        a_.mov32(RSI, reg(2 * g));
        a_.mov32(RDX, reg(2 * g + 1));
        a_.test32(RSI, RSI);
        a_.jcc(CS, done);
        a_.test32(RDX, RDX);
        a_.jcc(CS, done);
        a_.alu32(5, RDX, RSI);
        a_.jcc(CE, done);
        a_.alu32(0, RDX, pos_);  // where it ends
        a_.alu32(7, RDX, kLen);
        a_.jcc(CA, no);
        a_.bind(again);
        a_.movzx16(RAX, mem(kIn, RSI, 2));
        a_.movzx16(RCX, mem(kIn, pos_, 2));
        a_.alu32(7, RAX, RCX);
        a_.jcc(CNE, no);
        a_.aluI32(0, RSI, 1);
        a_.aluI32(0, pos_, 1);
        a_.alu32(7, pos_, RDX);
        a_.jcc(CB, again);
        if (pairs_) {
            // A pair is one character: no match ends between its halves. (Something was matched, so there is a unit before.)
            a_.alu32(7, pos_, kLen);
            a_.jcc(CAE, done);
            a_.op32I(5, RAX, RAX, std::int32_t(base::kFirstSurrogate));
            a_.aluI32(7, RAX, 0x3ff);
            a_.jcc(CA, done);
            a_.movzx16(RAX, mem(kIn, pos_, 2));
            a_.op32I(5, RAX, RAX, std::int32_t(base::kFirstLowSurrogate));
            a_.aluI32(7, RAX, 0x3ff);
            a_.jcc(CBE, no);
        }
        a_.bind(done);
    }

    void emit(std::uint32_t pc)
    {
        if (const std::uint32_t end = peekEnd(pc)) {
            peek(pc, end);
            return;
        }
        switch (code_[pc]) {
            case OpMatch:
                a_.store32x2(kRegs, 0, kAt, kPos);
                a_.movImm(RAX, 1);
                leave();
                known_.clear();
                return;
            case OpLit: case OpLitBack: case OpLit2: case OpLit2Back: case OpSet: case OpSetBack: {
                const std::uint32_t op = code_[pc];
                const bool back = op == OpLitBack || op == OpLit2Back || op == OpSetBack;
                Label& no = fail();
                if (back) {
                    a_.test32(pos_, pos_);
                    a_.jcc(CE, no);
                    a_.movzx16(RAX, mem(kIn, pos_, 2, -2));
                } else {
                    needUnit(no);
                }
                if (op == OpSet || op == OpSetBack) {
                    needIn(p_.sets[code_[pc + 1]], no);
                } else {
                    Label yes;
                    a_.aluI32(7, RAX, std::int32_t(code_[pc + 1]));
                    if (op == OpLit2 || op == OpLit2Back) {
                        a_.jcc(CE, yes);
                        a_.aluI32(7, RAX, std::int32_t(code_[pc + 2]));
                    }
                    a_.jcc(CNE, no);
                    a_.bind(yes);
                }
                step(back ? -1 : 1);
                return;
            }
            case OpStr: {
                const std::uint32_t length = code_[pc + 2];
                const char16_t* text = p_.literals.data() + code_[pc + 1];
                Label& no = fail();
                a_.op32I(0, RAX, pos_, std::int32_t(length));
                a_.alu32(7, RAX, kLen);
                a_.jcc(CA, no);
                a_.lea(RDX, mem(kIn, pos_, 2));
                std::uint32_t k = 0;
                for (; k + 4 <= length; k += 4) {
                    std::uint64_t v;
                    std::memcpy(&v, text + k, 8);
                    a_.mov(RCX, mem(RDX, std::int32_t(2 * k)));
                    a_.movImm(RSI, v);
                    a_.cmp(RCX, RSI);
                    a_.jcc(CNE, no);
                }
                for (; k + 2 <= length; k += 2) {
                    std::uint32_t v;
                    std::memcpy(&v, text + k, 4);
                    a_.mov32(RCX, mem(RDX, std::int32_t(2 * k)));
                    a_.movImm(RSI, v);
                    a_.alu32(7, RCX, RSI);
                    a_.jcc(CNE, no);
                }
                if (k < length) {
                    a_.movzx16(RCX, mem(RDX, std::int32_t(2 * k)));
                    a_.aluI32(7, RCX, std::int32_t(text[k]));
                    a_.jcc(CNE, no);
                }
                if (!stays_)
                    a_.mov32(pos_, RAX);
                return;
            }
            case OpGreedy: greedy(pc); return;
            case OpSplit: case OpSplitLazy:
                if (chains_.count(pc))
                    choose(pc);
                return;
            case OpJump:
                a_.jmp(at_[code_[pc + 1]]);
                known_.clear();
                return;
            case OpSave: case OpMark: setRegister(code_[pc + 1], kPos); return;
            case OpClear:
                for (std::uint32_t r = code_[pc + 1]; r < code_[pc + 2]; ++r) {
                    if (clean_[pc]) {
                        a_.mov32(reg(r), -1);
                        continue;
                    }
                    Label unset;
                    room();
                    a_.mov32(RDX, reg(r));
                    a_.aluI32(7, RDX, -1);
                    a_.jcc(CE, unset);
                    push2(RDX, r | kUndo);
                    a_.mov32(reg(r), -1);
                    a_.bind(unset);
                    known_.clear();
                }
                return;
            case OpCheckProgress:
                a_.mov32(RAX, reg(code_[pc + 1]));
                a_.alu32(7, RAX, kPos);
                a_.jcc(CE, fail());
                return;
            case OpCheckCounted: {
                Label fine;
                a_.mov32(RAX, reg(code_[pc + 1]));
                a_.alu32(7, RAX, kPos);
                a_.jcc(CNE, fine);
                a_.mov32(RAX, reg(code_[pc + 2]));
                a_.movImm(RCX, code_[pc + 3]);
                a_.alu32(7, RAX, RCX);
                a_.jcc(CAE, fail());
                a_.bind(fine);
                return;
            }
            case OpLoopInit:
                a_.movImm(RAX, 0);
                setRegister(code_[pc + 1], RAX);
                return;
            case OpLoopEnter: {
                const std::uint32_t min = code_[pc + 2], max = code_[pc + 3];
                a_.mov32(RAX, reg(code_[pc + 1]));
                if (min > 0) {
                    a_.movImm(RCX, min);
                    a_.alu32(7, RAX, RCX);
                    a_.jcc(CB, at_[pc + 6]);
                }
                if (max != kUnbounded) {
                    a_.movImm(RCX, max);
                    a_.alu32(7, RAX, RCX);
                    a_.jcc(CAE, at_[code_[pc + 5]]);
                }
                choose(pc);
                return;
            }
            case OpLoopNext:
                a_.mov32(RAX, reg(code_[pc + 1]));
                a_.aluI32(0, RAX, 1);
                setRegister(code_[pc + 1], RAX);
                return;
            case OpLineStart:
                a_.test32(pos_, pos_);
                a_.jcc(CNE, fail());
                return;
            case OpLineEnd:
                a_.alu32(7, pos_, kLen);
                a_.jcc(CNE, fail());
                return;
            case OpLineStartM: case OpLineEndM: {
                Label fine;
                const bool start = code_[pc] == OpLineStartM;
                Label& no = fail();
                if (start)
                    a_.test32(pos_, pos_);
                else
                    a_.alu32(7, pos_, kLen);
                a_.jcc(CE, fine);
                a_.movzx16(RAX, mem(kIn, pos_, 2, start ? -2 : 0));
                a_.aluI32(7, RAX, 10);
                a_.jcc(CE, fine);
                a_.aluI32(7, RAX, 13);
                a_.jcc(CE, fine);
                a_.op32I(5, RCX, RAX, 0x2028);
                a_.aluI32(7, RCX, 1);
                a_.jcc(CA, no);
                a_.bind(fine);
                return;
            }
            case OpWord: {
                if (code_[pc + 2]) {
                    callStep(pc);
                    return;
                }
                First word;
                for (std::uint32_t c = '0'; c <= 'z'; ++c)
                    if (c <= '9' || (c >= 'A' && c <= 'Z') || c == '_' || c >= 'a')
                        word.add(c);
                Label& no = fail();
                table(RDX, bytesOf(word));
                for (int side = 0; side < 2; ++side) {
                    const Reg d = side ? RSI : RDI;
                    Label none;
                    a_.movImm(d, 0);
                    if (side) {
                        a_.alu32(7, pos_, kLen);
                        a_.jcc(CAE, none);
                        a_.movzx16(RAX, mem(kIn, pos_, 2));
                    } else {
                        a_.test32(pos_, pos_);
                        a_.jcc(CE, none);
                        a_.movzx16(RAX, mem(kIn, pos_, 2, -2));
                    }
                    a_.aluI32(7, RAX, 256);
                    a_.jcc(CAE, none);
                    a_.movzx8(d, mem(RDX, RAX, 1));
                    a_.bind(none);
                }
                a_.alu32(7, RDI, RSI);
                a_.jcc(code_[pc + 1] ? CNE : CE, no);
                return;
            }
            case OpBackRef: backRef(code_[pc + 1]); return;
            case OpLookBegin: {
                const std::uint32_t r = code_[pc + 1];
                setRegister(r + 1, kPos);
                height();
                setRegister(r, RAX);
                return;
            }
            case OpNegBegin: {
                const std::uint32_t r = code_[pc + 1];
                room();
                height();
                setRegister(r, RAX);
                choice(code_[pc + 2]);
                return;
            }
            case OpNegEnd:
                stepOut(pc);
                a_.jmp(fail_);
                known_.clear();
                return;
            case OpLookEnd:
                known_.clear();
                callStep(pc);
                known_.clear();
                return;
            case OpGreedyU: greedyCodes(pc); return;
            case OpSetU: {
                Label& no = fail();
                const CodeSet& set = p_.sets[code_[pc + 1]];
                needUnit(no);
                if (plain(set)) {
                    needIn(set, no);
                    step(1);
                } else {
                    codePoint(set, no);
                }
                return;
            }
            default:
                callStep(pc);
                return;
        }
    }
    /// The stack's height with what `setRegister` pushes for it, into rax: what `regex::step` takes an end of a lookaround
    /// back to.
    void height()
    {
        a_.mov(RAX, kTop);
        a_.alu(5, RAX, ctx(offsetof(Ctx, stack)));
        a_.shiftI(5, RAX, 2);
        if (!clean_[pc_])
            a_.aluI32(0, RAX, 2);
    }

    void greedy(std::uint32_t pc)
    {
        const CodeSet& set = p_.sets[code_[pc + 1]];
        std::uint32_t min = code_[pc + 2], max = code_[pc + 3];
        const bool gives = givesBack(pc);
        Label& no = fail();
        Label& end = newLabel();
        if (min <= 2)  // the first ones by themselves
            for (; min > 0; --min) {
                needUnit(no);
                needIn(set, no);
                a_.aluI32(0, kPos, 1);
                max -= max != kUnbounded;
            }
        if (max == 0)
            return;
        if (max == 1 && !gives) {
            needUnit(end);
            needIn(set, end);
            a_.aluI32(0, kPos, 1);
            a_.bind(end);
            known_.clear();
            return;
        }
        if (min > 0 || gives || max != kUnbounded)
            a_.mov32(RSI, kPos);  // where it began
        Reg limit = kLen;
        if (max != kUnbounded) {
            Label less;
            limit = RDX;
            a_.movImm(RCX, max);
            a_.mov32(RDX, kLen);
            a_.alu32(5, RDX, kPos);
            a_.alu32(7, RDX, RCX);
            a_.jcc(CBE, less);
            a_.mov32(RDX, RCX);
            a_.bind(less);
            a_.alu32(0, RDX, kPos);
        }
        const bool held = byTable(set);
        if (held)
            hold(set);
        a_.alu32(7, kPos, limit);
        a_.jcc(CAE, end);
        Label loop;
        a_.bind(loop);
        a_.movzx16(RAX, mem(kIn, kPos, 2));
        needIn(set, end, held);
        a_.aluI32(0, kPos, 1);
        a_.alu32(7, kPos, limit);
        a_.jcc(CB, loop);
        a_.bind(end);
        if (min > 0) {
            a_.op32I(0, RSI, RSI, std::int32_t(min));
            a_.alu32(7, kPos, RSI);
            a_.jcc(CB, no);
        }
        if (!gives) {
            known_.clear();
            return;
        }
        // rsi: as far back as it may give.
        Label nothing;
        a_.alu32(7, kPos, RSI);
        a_.jcc(CBE, nothing);
        room();
        pushSpan((n_ + 1 + pc) | kGreedy);
        a_.bind(nothing);
        known_.clear();
        // Give one back, and more while what is left cannot go on.
        const First next = firstOf(pc + 4);
        Later& l = later();
        l.emit = [this, pc, next] {
            offsets_.emplace_back(n_ + 1 + pc, a_.here());
            a_.mov32(kPos, mem(kTop, -8));
            a_.mov32(RSI, mem(kTop, -12));
            Label again, last;
            a_.bind(again);
            a_.aluI32(5, kPos, 1);
            a_.alu32(7, kPos, RSI);
            a_.jcc(CBE, last);
            if (!next.open) {
                a_.movzx16(RAX, mem(kIn, kPos, 2));
                needFirst(next, again);
            }
            a_.mov32(mem(kTop, -8), kPos);
            a_.jmp(at_[pc + 4]);
            a_.bind(last);
            a_.aluI(5, kTop, 12);
            a_.jmp(at_[pc + 4]);
        };
    }
    /// From rsi to the position: the entry of a loop that can give back.
    void pushSpan(std::uint32_t tag)
    {
        a_.store32x2(kTop, 0, RSI, kPos);
        a_.movImm(RCX, tag);
        a_.mov32(mem(kTop, 8), RCX);
        a_.aluI(0, kTop, 12);
    }
    /// A greedy loop by code points. Its entry is given back from by `fail_`.
    void greedyCodes(std::uint32_t pc)
    {
        const CodeSet& set = p_.sets[code_[pc + 1]];
        if (plain(set)) {
            greedy(pc);
            return;
        }
        const std::uint32_t min = code_[pc + 2], max = code_[pc + 3];
        const bool gives = givesBack(pc);
        Label& no = fail();
        Label loop, skip;
        Label& end = newLabel();
        const bool held = byTable(set);
        if (max == kUnbounded && min <= 1) {
            if (min) {
                needUnit(no);
                codePoint(set, no);
            }
            if (gives)
                a_.mov32(RSI, kPos);  // as far back as it may give
            if (held)
                hold(set);
            a_.bind(loop);
            needUnit(end);
            codePoint(set, end, held);
            a_.jmp(loop);
            a_.bind(end);
        } else {
            a_.mov32(RSI, kPos);   // as far back as it may give
            a_.movImm(RDX, 0);     // how many
            a_.bind(loop);
            if (max != kUnbounded) {
                a_.movImm(RCX, max);
                a_.alu32(7, RDX, RCX);
                a_.jcc(CAE, end);
            }
            needUnit(end);
            codePoint(set, end);
            a_.aluI32(0, RDX, 1);
            if (min > 0) {
                a_.movImm(RCX, min);
                a_.alu32(7, RDX, RCX);
                a_.jcc(CNE, loop);
                a_.mov32(RSI, kPos);
            }
            a_.jmp(loop);
            a_.bind(end);
            if (min > 0) {
                a_.movImm(RCX, min);
                a_.alu32(7, RDX, RCX);
                a_.jcc(CB, no);
            }
        }
        if (gives) {
            a_.alu32(7, kPos, RSI);
            a_.jcc(CBE, skip);
            room();
            pushSpan((pc + 4) | kGreedyCodes);
        }
        a_.bind(skip);
        known_.clear();
    }
    /// The instruction at `pc` is the end of the match, whatever came before.
    bool endsAt(std::uint32_t pc) const
    {
        for (int k = 0; k < 8; ++k) {
            if (code_[pc] == OpMatch)
                return true;
            if (code_[pc] == OpJump)
                pc = code_[pc + 1];
            else if (code_[pc] == OpSave)
                pc += 2;
            else
                return false;
        }
        return false;
    }
    void leave()
    {
#if defined(__aarch64__)
        a_.leafRet();
#else
        a_.jmp(leave_);
#endif
    }

    void tails()
    {
        for (std::size_t k = 0; k < laters_.size(); ++k) {
            pos_ = laters_[k].pos;
            stays_ = laters_[k].stays;
            a_.bind(laters_[k].in);
            laters_[k].emit();
        }
        pos_ = kPos;
        stays_ = false;
        for (Stub& s : stubs_) {
            a_.bind(s.in);
            std::int32_t down = 0;
            for (std::size_t k = s.entries.size(); k-- > 1;) {
                a_.mov32(RCX, mem(kTop, down - 8));
                a_.mov32(reg(s.entries[k].what), RCX);
                down -= 8;
            }
            if (s.entries[0].what == n_) {
                a_.aluI(5, kTop, -down);
                a_.jmp(retry());
                continue;
            }
            a_.mov32(kPos, mem(kTop, down - 8));
            a_.aluI(5, kTop, 8 - down);
            a_.jmp(at_[s.entries[0].what]);
        }
        if (!once_) {
            // Nothing from where it began: everything pushed since is off again, and every register as it was (those written
            // with nothing to undo, here).
            a_.bind(retry_);
            if (!noUndo_.empty()) {
                a_.movImm(RAX, 0xffffffffu);
                for (std::uint32_t r : noUndo_)
                    a_.mov32(reg(r), RAX);
            }
            a_.alu32(7, kAt, kLen);
            a_.jcc(CAE, none_);
            a_.op32I(0, kPos, kAt, 1);
            a_.jmp(begin_);
        }
        Label undo;
        a_.bind(fail_);
        a_.mov32(RAX, mem(kTop, -4));
        a_.test32(RAX, RAX);
        a_.jcc(CS, undo);
        a_.jcc(CE, retry());  // (the first entry, which stays)
        Label three, codes;
        a_.testI(RAX, std::int32_t(kGreedy | kGreedyCodes));
        a_.jcc(CNE, three);
        a_.mov32(kPos, mem(kTop, -8));
        a_.aluI(5, kTop, 8);
        goOn();
        a_.bind(three);
        a_.testI(RAX, std::int32_t(kGreedyCodes));
        a_.jcc(CNE, codes);
        a_.aluI32(4, RAX, std::int32_t(kIndexMask));
        goOn();
        a_.bind(codes);
        {
            // One code point back.
            Label whole, last;
            a_.aluI32(4, RAX, std::int32_t(kIndexMask));
            a_.mov32(RSI, mem(kTop, -12));
            a_.mov32(kPos, mem(kTop, -8));
            a_.aluI32(5, kPos, 1);
            a_.alu32(7, kPos, RSI);
            a_.jcc(CBE, whole);
            a_.movzx16(RCX, mem(kIn, kPos, 2));
            a_.op32I(5, RCX, RCX, 0xdc00);
            a_.aluI32(7, RCX, 0x3ff);
            a_.jcc(CA, whole);
            a_.movzx16(RCX, mem(kIn, kPos, 2, -2));
            a_.op32I(5, RCX, RCX, std::int32_t(base::kFirstSurrogate));
            a_.aluI32(7, RCX, 0x3ff);
            a_.jcc(CA, whole);
            a_.aluI32(5, kPos, 1);
            a_.bind(whole);
            a_.alu32(7, kPos, RSI);
            a_.jcc(CE, last);
            a_.mov32(mem(kTop, -8), kPos);
            goOn();
            a_.bind(last);
            a_.aluI(5, kTop, 12);
            goOn();
        }
        a_.bind(undo);
        a_.movImm(RCX, kIndexMask);
        a_.alu32(4, RAX, RCX);
        a_.mov32(RCX, mem(kTop, -8));
        a_.mov32(mem(kRegs, RAX, 4), RCX);
        a_.aluI(5, kTop, 8);
        a_.jmp(fail_);
        a_.bind(noMemory_);
        a_.movImm(RAX, 2);
        leave();
        a_.bind(none_);
        a_.movImm(RAX, 0);
#if defined(__aarch64__)
        leave();
#else
        a_.bind(leave_);
        a_.aluI(0, RSP, 24);
        a_.pop(R15);
        a_.pop(R14);
        a_.pop(R13);
        a_.pop(R12);
        a_.pop(RBX);
        a_.pop(RBP);
        a_.ret();
#endif
        codeEnd_ = a_.buf.size();
#if defined(__aarch64__)
        for (auto& [bytes, label] : tables_) {
            const std::size_t at = (a_.buf.size() + 7) & ~std::size_t(7);
            a_.buf.resize(at);
            a_.bind(label);
            a_.buf.resize((at + bytes.size() + 3) & ~std::size_t(3));
            std::memcpy(&a_.buf[at], bytes.data(), bytes.size());
        }
#endif
    }
    /// To the code for the index in rax (`Code::table`).
    void goOn()
    {
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(out_->table.data()));
        a_.mov(RAX, mem(RCX, RAX, 8));
        a_.jmp(RAX);
    }
    Label& newLabel()
    {
        labels_.emplace_back();
        return labels_.back();
    }

    const Program& p_;
    const std::vector<std::uint32_t>& code_;
    const std::uint32_t n_;
    const bool pairs_;  ///< a pattern read by code points
    const bool once_;   ///< a match begins where the search does, or there is none
    Asm a_;
    std::unique_ptr<Code> out_;
    std::vector<Label> at_;
    std::vector<std::uint8_t> target_;
    std::vector<std::uint8_t> entered_;  ///< something leads here that is no Split, or one that ends a chain
    std::map<std::uint32_t, Chain> chains_;
    std::vector<std::pair<std::uint32_t, std::int32_t>> offsets_;
    std::uint32_t pc_ = 0;      ///< the instruction code is being made for
    std::vector<Entry> known_;  ///< the top of the stack, as far as it is known: a choice, then what is to be undone
    std::vector<std::uint8_t> clean_;   ///< see `planClean`
    std::vector<std::uint32_t> noUndo_;
    Reg pos_ = kPos;             ///< the position tests go by: `kPeek` in a lookaround done in place
    bool stays_ = false;         ///< they do not move it (`peek`)
    Label* peekFail_ = nullptr;  ///< where they go when they fail there
    std::deque<Stub> stubs_;
    std::deque<Later> laters_;
    std::deque<Label> labels_;  ///< those that code emitted later jumps to
    std::deque<std::pair<Bytes, Label>> tables_;
    std::unordered_multimap<std::size_t, std::size_t> tableAt_;  ///< by the hash of the bytes: which of `tables_`
    std::size_t codeEnd_ = 0;
    Label begin_, retry_, fail_, none_, leave_, noMemory_;
};

/// Makes the matcher of `program`, unless there is one, and puts it into `to`. Null when there is none to be had now.
const Code* compileFor(const Program& program, std::atomic<NativeMatcher*>& to)
{
    static std::mutex locks[8];  // (a helper at one program does not hold up another)
    std::lock_guard<std::mutex> hold(locks[(reinterpret_cast<std::uintptr_t>(&program) >> 6) % std::size(locks)]);
    if (NativeMatcher* m = program.native.load(std::memory_order_acquire))
        return static_cast<const Code*>(m);
    if (NativeMatcher* m = program.made.load(std::memory_order_acquire))
        return static_cast<const Code*>(m);
    (void)codeRoomRefused();
    noteLead(program);
    Code* made = Compiler(program).compile();
    if (!made)  // No room now (the code limit): tried again after as much work again; anything else is for good.
        program.heat.store(codeRoomRefused() ? 0 : kNoNative, std::memory_order_relaxed);
    else
        to.store(made, std::memory_order_release);
    return made;
}

/// Work for a helper: the matcher of a program, which this keeps.
struct Job
{
    std::shared_ptr<const Program> program;
    std::size_t limit;

    static void run(void* job)
    {
        const std::unique_ptr<Job> j(static_cast<Job*>(job));
        const CodeLimit within(j->limit);
        try {
            compileFor(*j->program, j->program->made);
        } catch (const std::bad_alloc&) {
            j->program->heat.store(0, std::memory_order_relaxed);
        }
    }
    static bool give(const Program& program)
    {
        std::shared_ptr<const Program> kept = program.weak_from_this().lock();
        if (!kept || !helperTakes())
            return false;
        std::unique_ptr<Job> job(new Job{std::move(kept), codeLimit});
        program.heat.store(kGiven, std::memory_order_relaxed);  // (before the helper writes there)
        if (!giveHelper(&Job::run, job.get(), true))
            return false;
        job.release();
        return true;
    }
};

const Code* nativeOf(const Program& program, std::size_t ahead, bool helpers)
{
    if (NativeMatcher* m = program.native.load(std::memory_order_acquire))
        return static_cast<const Code*>(m);
    std::uint32_t heat = program.heat.load(std::memory_order_relaxed);
    if (heat >= kNoNative)
        return nullptr;
    const std::uint32_t hot = kHot + std::uint32_t(std::min<std::size_t>(program.code.size() / 2, kGiven / 8));
    const std::uint32_t runs = 1 + std::uint32_t(std::min<std::size_t>(ahead / kFar, hot));
    if (heat != kGiven) {
        heat += runs;
        program.heat.store(heat, std::memory_order_relaxed);
        if (heat < hot)
            return nullptr;
        // (Not for a long text, which would be gone through without it; and not when no helper took it for as long again.)
        if (helpers && runs < hot && heat < 2 * hot) {
            if (!Job::give(program))
                program.heat.store(heat, std::memory_order_relaxed);
            return nullptr;
        }
    } else if (runs < hot && !program.made.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const Code* const made = compileFor(program, program.native);
    if (made && made == program.made.load(std::memory_order_relaxed)) {
#if defined(__aarch64__)
        __asm__ volatile("isb" : : : "memory");  // (nothing fetched before the code was there)
#endif
        program.native.store(program.made.load(std::memory_order_relaxed), std::memory_order_release);
    }
    return made;
}

}  // namespace

bool regexExec(const Program& program, std::u16string_view input, std::size_t start, Matcher& matcher, bool helpers)
{
    const Code* native = matcher.poll ? nullptr : nativeOf(program, input.size() - std::min(start, input.size()), helpers);
    if (!native) {
        const bool found = exec(program, input, start, matcher);
        const std::uint32_t heat = program.heat.load(std::memory_order_relaxed);
        if (matcher.steps >= kSteps && heat < kGiven)
            program.heat.store(std::uint32_t(std::min<std::uint64_t>(heat + matcher.steps / kSteps, kGiven - 1)), std::memory_order_relaxed);
        return found;
    }
    if (!matcher.room || matcher.room < program.registers) {
        if (matcher.stack.size() > kStackKept) {
            matcher.stack.resize(kStackKept);  // what one hard match needed is not kept for good
            matcher.stack.shrink_to_fit();
        }
        matcher.stack.resize(std::max<std::size_t>(matcher.stack.size(), 256));
        matcher.registers.resize(std::max<std::size_t>(program.registers, kRegisters));
        setFrame(matcher);
        matcher.room = std::uint32_t(matcher.registers.size());
    }
    const std::uint32_t r = native->run(&matcher.frame, input.data(), std::uint32_t(input.size()), std::uint32_t(start));
    if (r > 1)
        throw std::bad_alloc();
    return r != 0;
}

#else

bool regexExec(const regex::Program& program, std::u16string_view input, std::size_t start, regex::Matcher& matcher, bool)
{
    return regex::exec(program, input, start, matcher);
}

#endif

}  // namespace jit
}  // namespace vm
}  // namespace internal
}  // namespace script
