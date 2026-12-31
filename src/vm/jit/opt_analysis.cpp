// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "opt_analysis.hpp"

#include <algorithm>
#include <cstdlib>
#include <numeric>

namespace script {
namespace internal {
namespace vm {
namespace opt {

bool isConditionalJump(Op op)
{
    switch (op) {
    case Op::JTrue: case Op::JFalse: case Op::JNullish: case Op::JNotNullish: case Op::JUndefined: case Op::JNotUndefined:
    case Op::JHole: case Op::JNotCallee: case Op::JNotCode: case Op::JNotArrayIter: case Op::JNotRest: case Op::JNotScriptFn: case Op::JNotPlainIter: case Op::JNotPromise: case Op::JNotBuiltin: case Op::JNotArgs: case Op::JNotGetter: case Op::JNotSetter: case Op::JNotPairs: case Op::JNotAwaited: case Op::ForInHas: case Op::JNotGen: case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe: case Op::JNotGt:
    case Op::JNotGe: case Op::JStrictNe: case Op::JStrictEq: case Op::JEq: case Op::JNe: case Op::JLtI: case Op::JLeI: case Op::JGtI: case Op::JGeI:
    case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI: case Op::JNotGeI: case Op::JStrictNeI: case Op::JStrictEqI:
        return true;
    default:
        return false;
    }
}

Effects effectsOf(const CodeBlock& code, std::uint32_t i)
{
    const Ins& in = code.code[i];
    Effects e;
    auto rd = [&](unsigned r) { e.rd.push_back(std::uint16_t(r)); };
    auto wr = [&](unsigned r) { e.wr.push_back(std::uint16_t(r)); };
    if (const std::uint16_t regs = opRegsOf(code, i); !(regs & kListed)) {
        eachReg(in, regs, rd, wr);
        return e;
    }
    switch (in.opcode()) {
    case Op::NewRegExp:
        // The first argument of the call that follows: it looks at the callee and at `this` (`regExpArgument`).
        if (i + 1 < code.code.size() && regExpArgument(&in)) {
            rd(std::uint16_t(in.a - 2u));
            rd(std::uint16_t(in.a - 1u));
        }
        wr(in.a);
        break;
    case Op::GenNew: case Op::AsyncStop:
        for (unsigned r = in.a; r < in.a + unsigned(in.b); ++r)
            rd(r);
        wr(in.a);
        break;
    case Op::StrCat:
        for (unsigned r = in.b; r < unsigned(in.b) + in.c; ++r)
            rd(r);
        wr(in.a);
        break;
    case Op::AppendAll:
        rd(in.a);
        for (unsigned r = in.b; r < unsigned(in.b) + in.c; ++r)
            rd(r);
        wr(in.a);
        break;
    case Op::Closure: {
        wr(in.a);
        const CodeBlock* child = code.children[in.b];
        for (const UpvalDesc& d : child->upvals)
            if (d.fromParentLocal)
                rd(d.index + closureBase(in));
        if (closureFn(in) >= 0)
            rd(unsigned(closureFn(in)));
        break;
    }
    case Op::Call: case Op::New:
        for (unsigned r = in.b; r < in.b + 2u + in.c; ++r)
            rd(r);
        wr(in.a);
        if (in.opcode() == Op::New)
            wr(in.b + 1u);
        break;
    case Op::AsyncIterInit:
        rd(in.b); wr(in.a); wr(in.a + 1u);
        if (in.c)
            rd(in.c);
        break;
    default:
        e.ok = false;
        break;
    }
    return e;
}

namespace {

using Bits = std::vector<std::uint64_t>;

inline bool bitTest(const Bits& b, std::size_t i) { return (b[i >> 6] >> (i & 63)) & 1; }
inline void bitSet(Bits& b, std::size_t i) { b[i >> 6] |= std::uint64_t(1) << (i & 63); }
inline void bitClear(Bits& b, std::size_t i) { b[i >> 6] &= ~(std::uint64_t(1) << (i & 63)); }
inline bool orInto(Bits& dst, const Bits& src)
{
    bool changed = false;
    for (std::size_t k = 0; k < dst.size(); ++k) {
        const std::uint64_t v = dst[k] | src[k];
        if (v != dst[k]) {
            dst[k] = v;
            changed = true;
        }
    }
    return changed;
}

}  // namespace

bool liveBefore(const CodeBlock& c, Effects (*effects)(const CodeBlock&, std::uint32_t), std::vector<std::uint64_t>& live,
                std::size_t& words)
{
    const std::uint32_t n = std::uint32_t(c.code.size());
    words = (c.nregs + 63) / 64;
    live.assign(words * n, 0);
    std::vector<std::uint64_t> use(words * n, 0), keep(words * n, ~std::uint64_t(0)), w(words);
    std::vector<std::uint32_t> at;
    std::vector<std::uint8_t> back(n, 0);  // one after it goes there: what changes here asks for another pass
    for (const Handler& h : c.handlers)
        if (h.target < h.end)
            back[h.target] = 1;
    for (std::uint32_t j = 0; j < n; j = nextOf(c, j)) {
        at.push_back(j);
        if (const std::int64_t t = jumpTarget(c, j); t >= 0 && t <= std::int64_t(j))
            back[std::size_t(t)] = 1;
        const auto rd = [&](std::uint16_t r) {
            if (r < c.nregs)
                use[words * j + r / 64] |= std::uint64_t(1) << (r % 64);
        };
        const auto wr = [&](std::uint16_t r) {
            if (r < c.nregs)
                keep[words * j + r / 64] &= ~(std::uint64_t(1) << (r % 64));
        };
        if (const std::uint16_t regs = opRegsOf(c, j); !(regs & (kListed | kGuards))) {
            eachReg(c.code[j], regs, rd, wr);
            continue;
        }
        const Effects e = effects(c, j);
        if (!e.ok)
            return false;
        for (std::uint16_t r : e.rd)
            rd(r);
        for (std::uint16_t r : e.wr)
            wr(r);
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t k = at.size(); k-- > 0;) {
            const std::uint32_t j = at[k];
            const Op op = c.code[j].opcode();
            std::fill(w.begin(), w.end(), 0);
            auto from = [&](std::uint32_t to) {
                for (std::size_t x = 0; to < n && x < words; ++x)
                    w[x] |= live[words * to + x];
            };
            if (op != Op::Jmp && op != Op::Ret && op != Op::Throw && op != Op::ThrowError)
                from(nextOf(c, j));
            if (const std::int64_t t = jumpTarget(c, j); t >= 0)
                from(std::uint32_t(t));
            for (std::size_t x = 0; x < words; ++x)
                w[x] = use[words * j + x] | (w[x] & keep[words * j + x]);
            // (A handler's own register is written on the way there.)
            for (const Handler& h : c.handlers)
                if (j >= h.start && j < h.end)
                    for (std::size_t x = 0; h.target < n && x < words; ++x)
                        w[x] |= live[words * h.target + x] & ~(x == h.reg / 64u ? std::uint64_t(1) << (h.reg % 64) : 0);
            for (std::size_t x = 0; x < words; ++x)
                if (live[words * j + x] != w[x]) {
                    live[words * j + x] = w[x];
                    changed = changed || back[j];
                }
        }
    }
    return true;
}

/// What `effectsOf` says, and for the instructions of `for await` and `yield*` it does not model, the registers they read
/// and write as the interpreter runs them: for the registers a suspension keeps only (the compilers do not take these).
Effects suspendEffects(const CodeBlock& code, std::uint32_t i)
{
    Effects e = effectsOf(code, i);
    if (e.ok)
        return e;
    const Ins& in = code.code[i];
    e = Effects{};
    switch (in.opcode()) {
    case Op::IterBegin:
        e.rd = {in.b, std::uint16_t(in.b + 1u)};
        e.wr = {in.a, std::uint16_t(in.a + 1u)};
        break;
    case Op::GetIteratorObj:
        e.rd = {in.b};
        e.wr = {in.a, std::uint16_t(in.a + 1u)};
        break;
    case Op::CheckObject:
        e.rd = {in.a};
        break;
    case Op::Await: case Op::DelegateDone:
        e.rd = {in.b};
        e.wr = {in.a};
        break;
    case Op::DelegateCall: case Op::DelegateCallAsync:
        e.rd = {in.b, std::uint16_t(in.b + 1u), in.c, std::uint16_t(in.c + 1u)};
        e.wr = {in.a, std::uint16_t(in.c + 1u)};
        break;
    default:
        e.ok = false;
        break;
    }
    return e;
}

void planSuspends(CodeBlock& code)
{
    const std::uint32_t n = std::uint32_t(code.code.size());
    const std::uint32_t nregs = code.nregs;
    const std::size_t words = (nregs + 63) / 64;
    // The registers live before each instruction, and those a handler that covers it finds live.
    std::vector<Bits> live(n + 1, Bits(words, 0));
    std::vector<std::vector<std::uint32_t>> handlersOf(n);
    for (std::uint32_t h = 0; h < code.handlers.size(); ++h)
        for (std::uint32_t i = code.handlers[h].start; i < code.handlers[h].end && i < n; ++i)
            handlersOf[i].push_back(h);
    auto intoHandlers = [&](std::uint32_t i, Bits& out) {
        for (std::uint32_t h : handlersOf[i]) {
            Bits in = live[code.handlers[h].target];
            bitClear(in, code.handlers[h].reg);
            orInto(out, in);
        }
    };
    auto after = [&](std::uint32_t i) {
        const Op op = code.code[i].opcode();
        Bits out(words, 0);
        if (op != Op::Jmp && op != Op::Ret && op != Op::Throw && op != Op::ThrowError)
            out = live[std::min(nextOf(code, i), n)];
        if (const std::int64_t t = jumpTarget(code, i); t >= 0 && t <= std::int64_t(n))
            orInto(out, live[std::size_t(t)]);
        return out;
    };
    std::vector<Effects> effects(n);
    for (std::uint32_t i = 0; i < n; ++i)
        effects[i] = suspendEffects(code, i);
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t i = n; i-- > 0;) {
            const Ins& in = code.code[i];
            const Op op = in.opcode();
            if (op == Op::Cache)
                continue;
            Bits b = after(i);
            if (op == Op::Yield || op == Op::Await) {
                bitClear(b, in.a);
                bitSet(b, in.b);
            } else if (op == Op::YieldDelegate) {
                bitClear(b, in.a);
                bitClear(b, in.a + 1u);
                bitSet(b, in.b);
                if (in.c == 0)
                    bitSet(b, in.a + 1u);  // what it gives out
            } else if (op != Op::GenStart) {
                const Effects& e = effects[i];
                if (e.ok) {
                    for (std::uint16_t r : e.wr)
                        bitClear(b, r);
                    for (std::uint16_t r : e.rd)
                        bitSet(b, r);
                } else {
                    std::fill(b.begin(), b.end(), ~std::uint64_t(0));  // not modeled: it may look at any register
                }
            }
            intoHandlers(i, b);
            changed |= orInto(live[i], b);
        }
    }
    // What each stop keeps, and a slot for each register that one of them keeps.
    std::vector<std::pair<std::uint32_t, Bits>> stops;
    Bits any(words, 0);
    for (std::uint32_t i = 0; i < n; ++i) {
        const Ins& in = code.code[i];
        const Op op = in.opcode();
        if (op != Op::Yield && op != Op::Await && op != Op::YieldDelegate && op != Op::GenStart)
            continue;
        Bits b = after(i);
        if (op != Op::GenStart)
            bitClear(b, in.a);
        if (op == Op::YieldDelegate)
            bitClear(b, in.a + 1u);
        intoHandlers(i, b);
        orInto(any, b);
        stops.emplace_back(i + 1, std::move(b));
    }
    auto plan = std::make_unique<GenPlan>();
    plan->at.assign(n + 1, 0);
    std::uint32_t most = 1u + code.nparams + (code.flags & CodeBlock::kNeedsArgs ? 1 : 0);  // (before `GenStart` it keeps these)
    std::uint32_t slots = 0;
    for (std::uint32_t r = 0; r < nregs; ++r)
        slots += bitTest(any, r);
    most = std::max(most, slots);
    for (const auto& [at, b] : stops) {
        plan->at[at] = std::uint32_t(plan->regs.size());
        for (std::uint32_t r = 0; r < nregs; ++r)
            if (bitTest(any, r))
                plan->regs.push_back(bitTest(b, r) ? std::uint16_t(r) : GenPlan::kDead);
        for (std::uint32_t k = slots; k < most; ++k)
            plan->regs.push_back(GenPlan::kDead);
    }
    delete code.gen;
    code.gen = plan.release();
    code.suspendMax = most;
}

}  // namespace opt
}  // namespace vm
}  // namespace internal
}  // namespace script
