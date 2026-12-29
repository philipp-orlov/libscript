// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "ssa.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstdio>

#include "opt_analysis.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {
namespace ssa {

namespace {

bool isTerminator(Op op)
{
    return op == Op::Ret || op == Op::Throw || op == Op::ThrowError;
}

/// The first register a call's frame covers in the caller: the callee's frame starts at the call's `this`.
std::int32_t windowBase(const Ins& in)
{
    if (in.opcode() == Op::Call || in.opcode() == Op::New)
        return std::int32_t(in.b) + 1;
    return -1;
}

}  // namespace

namespace {

/// Where the way a guard at `i` takes leads to the call: past the stub that makes an array the copy did not make
/// (`NewArray`, its `ArrayPush`es, copies of it and a `Jmp`: `mergeInline`'s `forwardFreshArrays`), and past a RegExp
/// literal the call makes for itself. -1 when it is not that.
std::int64_t guardCall(const CodeBlock& code, std::uint32_t i, std::uint32_t* stub = nullptr, bool* regexp = nullptr)
{
    std::int64_t t = opt::jumpTarget(code, i);
    if (stub)
        *stub = ~0u;
    if (regexp)
        *regexp = false;
    if (t >= 0 && code.code[std::size_t(t)].opcode() == Op::NewArray) {
        const Ins made = code.code[std::size_t(t)];
        std::uint32_t k = std::uint32_t(t) + 1;
        while (k < code.code.size() && code.code[k].opcode() == Op::ArrayPush && code.code[k].a == made.a)
            ++k;
        while (k < code.code.size() && code.code[k].opcode() == Op::Mov && code.code[k].b == made.a)
            ++k;
        if (k >= code.code.size() || code.code[k].opcode() != Op::Jmp)
            return -1;
        if (stub)
            *stub = std::uint32_t(t);
        t = opt::jumpTarget(code, k);
    }
    if (t >= 0 && code.code[std::size_t(t)].opcode() == Op::NewRegExp) {
        ++t;
        if (regexp)
            *regexp = true;
    }
    return t >= 0 && code.code[std::size_t(t)].opcode() == Op::Call ? t : -1;
}

}  // namespace

bool stops(Op op) noexcept
{
    return op == Op::GenStart || op == Op::Yield || op == Op::Await || op == Op::YieldDelegate;
}

/// The failures of a callee test in the baseline code that say it fails for good: a site that settles has fewer.
constexpr std::uint64_t kGuardMisses = 400;
/// In a longer function one is enough: to make that code again costs more than the way it keeps.
constexpr std::size_t kLargeCode = 1500;

bool guardExits(const CodeBlock& code, std::uint32_t i)
{
    if (code.code[i].opcode() == Op::JNotGen) {
        const Op slow = code.code[std::size_t(opt::jumpTarget(code, i))].opcode();
        return (slow == Op::IterNext || slow == Op::GenStep) && !(i < code.prof.size() && (code.prof[i] & opt::kProfFailed));
    }
    return code.code[i].opcode() == Op::JNotCode && guardCall(code, i) >= 0 &&
           !(i < code.prof.size() && (code.prof[i] & opt::kProfFailed)) && !(i < code.callProf.size() && code.callProf[i] >= (code.code.size() > kLargeCode ? 1 : kGuardMisses));
}

bool constructs(const CodeBlock& code)
{
    return (code.flags & CodeBlock::kClassConstructor) || (code.constructed && code.constructor);
}

opt::Effects effects(const CodeBlock& code, std::uint32_t i)
{
    opt::Effects e = opt::effectsOf(code, i);
    if (!(opt::opRegsOf(code, i) & (opt::kListed | opt::kGuards)))
        return e;
    const Ins& in = code.code[i];
    const Op op = in.opcode();
    if (op == Op::JNotGen && guardExits(code, i))
        for (std::uint16_t r : opt::effectsOf(code, std::uint32_t(opt::jumpTarget(code, i))).rd)
            if (std::find(e.rd.begin(), e.rd.end(), r) == e.rd.end())
                e.rd.push_back(r);
    if (op == Op::JNotCode) {
        e.rd.push_back(std::uint16_t(in.a + 1u));
        // One that leaves goes on in the baseline code at the call it guards: what that call reads is live here.
        if (guardExits(code, i)) {
            std::uint32_t stub = ~0u;
            bool regexp = false;
            std::uint32_t t = std::uint32_t(guardCall(code, i, &stub, &regexp));
            // (A stub first: what it reads, and the call's but for the registers the stub sets.)
            std::vector<std::uint16_t> set;
            if (stub != ~0u)
                for (std::uint32_t k = stub; code.code[k].opcode() != Op::Jmp; ++k) {
                    const Ins& s = code.code[k];
                    if (s.opcode() == Op::ArrayPush && std::find(e.rd.begin(), e.rd.end(), s.b) == e.rd.end())
                        e.rd.push_back(s.b);
                    set.push_back(s.a);
                }
            if (regexp)
                --t;  // (guardCall went past it)
            const bool makes = code.code[t].opcode() == Op::NewRegExp;
            const std::uint16_t made = code.code[t].a;
            for (std::uint16_t r : opt::effectsOf(code, makes ? t + 1 : t).rd)
                if (!(makes && r == made) && std::find(set.begin(), set.end(), r) == set.end() &&
                    std::find(e.rd.begin(), e.rd.end(), r) == e.rd.end())
                    e.rd.push_back(r);
        }
    }
    if (op == Op::Ret && in.a != 0 && constructs(code))
        e.rd.push_back(0);
    if (e.ok)
        return e;
    // What only this tier takes, each done as the baseline code does it.
    e.rd.clear();
    e.wr.clear();
    e.ok = true;
    if (stops(op) && code.gen) {
        // A generator (an async function is one) stops here, in the baseline code: it reads every register the suspended frame keeps.
        if (op != Op::GenStart) {
            e.rd.push_back(in.b);
            e.wr.push_back(in.a);
            if (op == Op::YieldDelegate) {
                e.wr.push_back(std::uint16_t(in.a + 1u));  // how it was resumed
                if (in.c == 0)
                    e.rd.push_back(std::uint16_t(in.a + 1u));  // what it gives out
            }
        }
        const std::uint16_t* live = code.gen->liveAt(i + 1);
        for (std::uint32_t k = 0; k < code.suspendMax; ++k)
            if (live[k] != GenPlan::kDead && std::find(e.rd.begin(), e.rd.end(), live[k]) == e.rd.end())
                e.rd.push_back(live[k]);
        return e;
    }
    switch (op) {
    case Op::GetSuperCtor: case Op::GetHome: case Op::NewTarget: e.wr = {in.a}; break;
    case Op::GetSuperCtorOf: e.rd = {in.b}; e.wr = {in.a}; break;
    case Op::CheckBound: case Op::CheckUnbound: case Op::CheckObject: case Op::SetNewTarget: e.rd = {in.a}; break;
    case Op::CheckDerivedRet: case Op::SetFnName: e.rd = {in.a, in.b}; break;
    case Op::FreshThisIfBound: e.rd = {in.a, in.b}; e.wr = {in.a}; break;
    case Op::InitFields: e.rd = {0}; break;
    case Op::InitFieldsOf: e.rd = {in.a, in.b}; break;
    case Op::GetSuperElem: e.rd = {in.b, in.c}; e.wr = {in.a}; break;
    case Op::PutSuperElem: e.rd = {in.a, in.b, in.c}; break;
    case Op::RestList:  // (the rest parameter's registers, those of the arguments before it, and the array of it)
        for (std::uint32_t r = in.a - CodeBlock::kRestRoom; r <= in.a; ++r)
            e.rd.push_back(std::uint16_t(r));
        for (std::uint32_t r = in.b; in.c != CodeBlock::kRestItself && r < std::uint32_t(in.b) + in.c; ++r)
            e.rd.push_back(std::uint16_t(r));
        e.wr = {in.a, in.b};
        break;
    case Op::RestSlice: e.rd = {in.b}; e.wr = {in.a}; break;  // (the arguments array: allocates, calls nothing)
    // Run as the baseline code runs them, with everything synced around: `{...o}` into an object, `[...a]` of an array, an object's rest, `[...rest]`
    // of an iterator (whose position it writes), and `for (x of o)` of anything but an array.
    case Op::SpreadObj: e.rd = {in.a, in.b}; break;
    case Op::SpreadArr: e.rd = {in.b, in.c}; e.wr = {in.a}; break;
    case Op::ObjRest: e.rd = {in.b, in.c}; e.wr = {in.a}; break;
    case Op::IterRest: e.rd = {in.b, std::uint16_t(in.b + 1u)}; e.wr = {in.a, std::uint16_t(in.b + 1u)}; break;
    case Op::GetIteratorObj: e.rd = {in.b}; e.wr = {in.a, std::uint16_t(in.a + 1u)}; break;
    case Op::IterBegin: e.rd = {in.b, std::uint16_t(in.b + 1u)}; e.wr = {in.a, std::uint16_t(in.a + 1u)}; break;
    // A step of `yield*`.
    case Op::DelegateCall: case Op::DelegateCallAsync:
        e.rd = {in.b, std::uint16_t(in.b + 1u), in.c, std::uint16_t(in.c + 1u)};
        e.wr = {in.a, std::uint16_t(in.c + 1u)};
        break;
    case Op::DelegateDone: e.rd = {in.b}; e.wr = {in.a}; break;
    // A class made in a function that runs often (a factory, a module's body run again): the constructor with its captured
    // variables (as `Closure`), its superclass, then its methods and accessors on the prototype or the class.
    case Op::NewClass: {
        if (in.c)
            e.rd.push_back(std::uint16_t(in.c - 1u));
        for (const UpvalDesc& d : code.children[in.b]->upvals)
            if (d.fromParentLocal)
                e.rd.push_back(std::uint16_t(d.index));
        e.wr = {in.a};
        break;
    }
    case Op::DefMethod: case Op::DefGetter: case Op::DefSetter: e.rd = {in.a, in.c}; break;
    case Op::DefMethodElem: case Op::DefGetterElem: case Op::DefSetterElem: e.rd = {in.a, in.b, in.c}; break;
    case Op::SetHome: case Op::SetFieldInit: e.rd = {in.a, in.b}; break;
    case Op::NewPrivateName: e.wr = {in.a}; break;
    case Op::DefPrivMethod: case Op::DefPrivGetter: case Op::DefPrivSetter: e.rd = {in.a, in.b, in.c}; break;
    case Op::SuperCall:
        for (unsigned r = in.b; r < in.b + 2u + in.c; ++r)
            e.rd.push_back(std::uint16_t(r));
        e.wr = {in.a};
        if (in.a != in.b + 1u)
            e.wr.push_back(std::uint16_t(in.b + 1u));
        break;
    case Op::CallSpread: case Op::NewSpread: case Op::SuperSpread:
        // (The list comes after the arguments before it: half of the count.)
        for (unsigned r = in.b; r <= in.b + 2u + (in.c >> 1); ++r)
            e.rd.push_back(std::uint16_t(r));
        e.wr = {in.a};
        if (in.a != in.b + 1u)
            e.wr.push_back(std::uint16_t(in.b + 1u));
        break;
    default: e.ok = false; break;
    }
    return e;
}

std::vector<Bits> Graph::liveAfter(const CodeBlock& code, std::uint32_t b) const
{
    const Block& bl = blocks[b];
    std::vector<std::uint32_t> ins;
    for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(code, i))
        ins.push_back(i);
    std::vector<Bits> out(ins.size());
    Bits live = bl.liveOut;
    for (std::size_t k = ins.size(); k-- > 0;) {
        out[k] = live;
        const opt::Effects& e = eff[ins[k]];
        for (std::uint16_t r : e.wr)
            bitClear(live, r);
        for (std::uint16_t r : e.rd)
            bitSet(live, r);
        for (std::uint16_t r : held(ins[k]))
            bitSet(live, r);
    }
    return out;
}

Graph build(const CodeBlock& code, const std::vector<std::int8_t>* known, const std::vector<std::uint8_t>* guessed)
{
    Graph g;
    const std::uint32_t n = std::uint32_t(code.code.size());
    const std::uint32_t nregs = code.nregs;
    g.n = n;
    g.nregs = nregs;
    if (n == 0 || n > 8000 || nregs == 0 || nregs > 600) {
        g.why = "size";
        return g;
    }
    if ((code.flags & CodeBlock::kGenerator) && !code.suspendMax) {
        g.why = "kind";
        return g;
    }
    g.heldSets.emplace_back();
    const std::size_t words = (nregs + 63) / 64;

    // ---- instructions and their effects ----
    g.isIns.assign(n, 0);
    g.eff.resize(n);
    std::vector<opt::Effects>& eff = g.eff;
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        g.isIns[i] = 1;
        eff[i] = effects(code, i);
        const Op op = code.code[i].opcode();
        // (Names of a direct eval's scope: the frame is read by name.)
        if (!eff[i].ok || ((op == Op::EnvGet || op == Op::EnvHas) && !code.evalScopes.empty())) {
            g.why = "op";
            g.whyAt = i;
            return g;
        }
        for (std::uint16_t r : eff[i].rd)
            if (r >= nregs) {
                g.why = "reg";
                return g;
            }
        for (std::uint16_t r : eff[i].wr)
            if (r >= nregs) {
                g.why = "reg";
                return g;
            }
    }

    if (!code.handlers.empty()) {
        std::vector<std::uint64_t> live;
        std::size_t w = 0;
        if (!opt::liveBefore(code, effects, live, w)) {
            g.why = "handlers";
            return g;
        }
        g.heldAt.assign(n, 0);
        std::map<std::vector<std::uint16_t>, std::uint32_t> sets;
        for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
            std::vector<std::uint16_t> regs;
            for (std::uint32_t r = 0; r < nregs; ++r)
                for (const Handler& h : code.handlers)
                    if (i >= h.start && i < h.end && r != h.reg && (live[w * h.target + r / 64] >> (r % 64) & 1)) {
                        regs.push_back(std::uint16_t(r));
                        break;
                    }
            if (regs.empty())
                continue;
            auto [it, fresh] = sets.emplace(regs, std::uint32_t(g.heldSets.size()));
            if (fresh)
                g.heldSets.push_back(regs);
            g.heldAt[i] = it->second;
        }
    }

    // ---- blocks ----
    std::vector<std::uint8_t> leader(n + 1, 0);
    leader[0] = 1;
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        const std::uint32_t nx = opt::nextOf(code, i);
        const std::int64_t t = opt::jumpTarget(code, i);
        if (t >= 0) {
            if (t >= std::int64_t(n) || !g.isIns[std::size_t(t)]) {
                g.why = "jump";
                return g;
            }
            leader[std::size_t(t)] = 1;
            if (nx <= n)
                leader[nx] = 1;
        } else if ((isTerminator(code.code[i].opcode()) || stops(code.code[i].opcode())) && nx <= n) {
            leader[nx] = 1;
        }
    }
    g.blockOf.assign(n, kNone);
    // Block 0 has no instructions: the way in, so that the first instruction may be a loop's head.
    g.blocks.emplace_back();
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        if (leader[i]) {
            Block b;
            b.start = i;
            g.blocks.push_back(std::move(b));
        }
        g.blockOf[i] = std::uint32_t(g.blocks.size() - 1);
        g.blocks.back().last = i;
        g.blocks.back().end = opt::nextOf(code, i);
    }
    const std::uint32_t nb = std::uint32_t(g.blocks.size());
    g.blocks[0].succs.push_back(1);
    for (std::uint32_t b = 1; b < nb; ++b) {
        Block& bl = g.blocks[b];
        const std::uint32_t i = bl.last;
        const Op op = code.code[i].opcode();
        const std::int64_t t = opt::jumpTarget(code, i);
        auto edge = [&](std::uint32_t to) {
            bl.succs.push_back(to);
        };
        if (t >= 0) {
            const std::int8_t way = known && b < known->size() ? (*known)[b] : std::int8_t(-1);
            if (opt::isConditionalJump(op)) {
                if (bl.end >= n) {
                    g.why = "falls off";
                    return g;
                }
                if (way != 1)
                    edge(g.blockOf[bl.end]);
                if (way >= 0 && guessed && (*guessed)[b])
                    bl.guessedAway = g.blockOf[way == 1 ? std::size_t(bl.end) : std::size_t(t)];
            }
            if (guardExits(code, i))
                bl.guessedAway = g.blockOf[std::size_t(t)];
            else if (way != 0)
                edge(g.blockOf[std::size_t(t)]);
        } else if (!isTerminator(op)) {
            if (bl.end >= n) {
                g.why = "falls off";
                return g;
            }
            edge(g.blockOf[bl.end]);
        }
    }
    // Reached from the entry; only edges from reached blocks count.
    {
        std::vector<std::uint32_t> work{0};
        g.blocks[0].reached = true;
        while (!work.empty()) {
            const std::uint32_t b = work.back();
            work.pop_back();
            for (std::uint32_t s : g.blocks[b].succs)
                if (!g.blocks[s].reached) {
                    g.blocks[s].reached = true;
                    work.push_back(s);
                }
        }
    }
    for (std::uint32_t b = 0; b < nb; ++b) {
        if (!g.blocks[b].reached)
            continue;
        for (std::uint32_t s : g.blocks[b].succs) {
            Block& sb = g.blocks[s];
            sb.preds.push_back(b);
            if (s <= b) {
                sb.loopHeader = true;
                sb.loopEnd = std::max(sb.loopEnd, g.blocks[b].end);
            }
        }
    }
    if (code.flags & CodeBlock::kGenerator) {
        // A stop leaves for the baseline code, and the generator goes on at the block after it. A loop that stops is not
        // entered at its head besides.
        for (Block& bl : g.blocks)
            if (bl.reached && bl.end > bl.start && stops(code.code[bl.last].opcode()))
                g.blocks[g.blockOf[bl.end]].resume = true;
        for (Block& hb : g.blocks) {
            if (!hb.reached || !hb.loopHeader)
                continue;
            for (std::uint32_t i = hb.start; i < hb.loopEnd && !hb.noEntry; i = opt::nextOf(code, i))
                hb.noEntry = stops(code.code[i].opcode());
        }
    }

    // ---- liveness ----
    for (Block& bl : g.blocks) {
        bl.liveIn.assign(words, 0);
        bl.liveOut.assign(words, 0);
    }
    std::vector<Bits> use(nb, Bits(words, 0)), def(nb, Bits(words, 0));
    for (std::uint32_t b = 0; b < nb; ++b) {
        for (std::uint32_t i = g.blocks[b].start; i < g.blocks[b].end; i = opt::nextOf(code, i)) {
            for (std::uint16_t r : eff[i].rd)
                if (!bitTest(def[b], r))
                    bitSet(use[b], r);
            for (std::uint16_t r : g.held(i))
                if (!bitTest(def[b], r))
                    bitSet(use[b], r);
            for (std::uint16_t r : eff[i].wr)
                bitSet(def[b], r);
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t b = nb; b-- > 0;) {
            Block& bl = g.blocks[b];
            // (A block that is not reached too: a way guessed away may lead to it.)
            Bits out(words, 0);
            for (std::uint32_t s : bl.succs)
                for (std::size_t k = 0; k < words; ++k)
                    out[k] |= g.blocks[s].liveIn[k];
            if (bl.guessedAway != kNone)
                for (std::size_t k = 0; k < words; ++k)
                    out[k] |= g.blocks[bl.guessedAway].liveIn[k];
            Bits in(words, 0);
            for (std::size_t k = 0; k < words; ++k)
                in[k] = use[b][k] | (out[k] & ~def[b][k]);
            if (in != bl.liveIn || out != bl.liveOut) {
                bl.liveIn = std::move(in);
                bl.liveOut = std::move(out);
                changed = true;
            }
        }
    }

    // What a resumed frame holds is what the stop kept (`opt::planSuspends`): nothing else may be read there.
    for (std::uint32_t b = 1; b < nb; ++b) {
        const Block& bl = g.blocks[b];
        if (!bl.reached || bl.end == bl.start || !stops(code.code[bl.last].opcode()))
            continue;
        Bits kept(words, 0);
        for (std::uint16_t r : eff[bl.last].rd)
            bitSet(kept, r);
        for (std::uint16_t r : eff[bl.last].wr)
            bitSet(kept, r);
        for (std::size_t k = 0; k < words; ++k)
            if (g.blocks[g.blockOf[bl.end]].liveIn[k] & ~kept[k]) {
                g.why = "kept";
                return g;
            }
    }

    // ---- what each loop writes ----
    g.loopWrites.assign(nb, Bits());
    for (std::uint32_t h = 0; h < nb; ++h) {
        Block& hb = g.blocks[h];
        if (!hb.loopHeader)
            continue;
        Bits w(words, 0);
        for (std::uint32_t i = hb.start; i < hb.loopEnd; i = opt::nextOf(code, i)) {
            for (std::uint16_t r : eff[i].wr)
                bitSet(w, r);
            const std::int32_t base = windowBase(code.code[i]);
            for (std::int32_t r = base; base >= 0 && r < std::int32_t(nregs); ++r)
                bitSet(w, std::size_t(r));
        }
        g.loopWrites[h] = std::move(w);
    }
    Bits outside(words, 0);
    if (!code.handlers.empty()) {
        // What the handlers write, and the code only they lead to: the baseline code has run it when it comes in at a loop's
        // head.
        // (Where such code goes back to a loop's head, a turn that ends in the handler is one, and all that the loop writes
        // before it: a count before the `try`.)
        Bits& w = outside;
        std::vector<std::uint8_t> around(nb, 0);
        for (std::uint32_t b = 0; b < nb; ++b) {
            around[b] = around[b] || !g.blocks[b].reached;
            if (!g.blocks[b].reached)
                for (std::uint32_t s : g.blocks[b].succs)
                    for (std::uint32_t k = s; k < b; ++k)
                        around[k] = 1;
        }
        for (std::uint32_t b = 0; b < nb; ++b)
            if (const Block& bl = g.blocks[b]; around[b])
                for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(code, i)) {
                    for (std::uint16_t r : eff[i].wr)
                        bitSet(w, r);
                    const std::int32_t base = windowBase(code.code[i]);
                    for (std::int32_t r = base; base >= 0 && r < std::int32_t(nregs); ++r)
                        bitSet(w, std::size_t(r));
                }
        for (const Handler& h : code.handlers)
            bitSet(w, h.reg);
        // (And what a handler finds written before a throw: `try { a = 1; throw 0; } catch { }`.)
        for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
            const std::int32_t base = windowBase(code.code[i]);
            for (std::uint16_t r : g.heldSets[g.heldAt[i]])
                if (std::find(eff[i].wr.begin(), eff[i].wr.end(), r) != eff[i].wr.end() || (base >= 0 && std::int32_t(r) >= base))
                    bitSet(w, r);
        }
        for (std::uint32_t h = 0; h < nb; ++h)
            if (g.blocks[h].loopHeader)
                for (std::size_t k = 0; k < words; ++k)
                    g.loopWrites[h][k] |= w[k];
    }

    // ---- values ----
    for (std::uint32_t r = 0; r < nregs; ++r) {
        Value v;
        v.kind = Value::Entry;
        v.reg = std::uint16_t(r);
        g.values.push_back(v);
    }
    g.defBase.assign(n, kNone);
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        if (eff[i].wr.empty())
            continue;
        g.defBase[i] = std::uint32_t(g.values.size());
        for (std::uint16_t r : eff[i].wr) {
            Value v;
            v.kind = Value::Def;
            v.reg = r;
            v.at = i;
            g.values.push_back(v);
        }
    }
    auto newPhi = [&](std::uint32_t b, unsigned r) {
        Value v;
        v.kind = Value::Phi;
        v.reg = std::uint16_t(r);
        v.at = b;
        g.values.push_back(v);
        const std::uint32_t id = std::uint32_t(g.values.size() - 1);
        g.blocks[b].phis.push_back(id);
        return id;
    };
    for (std::uint32_t b = 0; b < nb; ++b) {
        Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        bl.nameIn.assign(nregs, kNone);
        if (b == 0) {
            for (std::uint32_t r = 0; r < nregs; ++r)
                bl.nameIn[r] = r;
            bl.nameOut = bl.nameIn;
            continue;
        } else {
            for (std::uint32_t r = 0; r < nregs; ++r) {
                if (!bitTest(bl.liveIn, r))
                    continue;
                if ((bl.loopHeader && bitTest(g.loopWrites[b], r)) || (bl.resume && bitTest(outside, r))) {
                    bl.nameIn[r] = newPhi(b, r);
                    continue;
                }
                std::uint32_t one = kNone;
                bool many = false;
                for (std::uint32_t p : bl.preds) {
                    if (p >= b)
                        continue;  // a back edge: the loop does not write r, so it brings what the header has
                    const std::uint32_t v = g.blocks[p].nameOut[r];
                    if (one == kNone)
                        one = v;
                    else if (v != one)
                        many = true;
                }
                if (one == kNone) {
                    g.why = "no value";
                    return g;
                }
                bl.nameIn[r] = many ? newPhi(b, r) : one;
                // (A name that the head makes is not from before the loop, for what is tested on the way in.)
                if (many && bl.loopHeader)
                    bitSet(g.loopWrites[b], r);
            }
        }
        bl.nameOut = bl.nameIn;
        for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(code, i)) {
            if (code.code[i].opcode() == Op::Mov) {
                // A copy is a second name for the value, not a value of its own.
                bl.nameOut[code.code[i].a] = bl.nameOut[code.code[i].b];
                continue;
            }
            for (std::size_t k = 0; k < eff[i].wr.size(); ++k)
                bl.nameOut[eff[i].wr[k]] = g.defBase[i] + std::uint32_t(k);
        }
    }
    // Phi inputs, now that every block's end is known.
    for (std::uint32_t b = 0; b < nb; ++b) {
        Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        for (std::uint32_t v : bl.phis) {
            Value& pv = g.values[v];
            for (std::uint32_t p : bl.preds) {
                const std::uint32_t in = g.blocks[p].nameOut[pv.reg];
                if (in == kNone) {
                    g.why = "no phi input";
                    return g;
                }
                pv.in.push_back(in);
            }
        }
    }
    // Phis of one value only (besides themselves) are that value.
    std::vector<std::uint32_t> repl(g.values.size());
    for (std::uint32_t v = 0; v < repl.size(); ++v)
        repl[v] = v;
    auto find = [&](std::uint32_t v) {
        while (v != kNone && repl[v] != v)
            v = repl[v];
        return v;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t b = 0; b < nb; ++b)
            for (std::uint32_t v : g.blocks[b].phis) {
                // (One the code outside the graph may have changed stays.)
                if (repl[v] != v || ((g.blocks[b].loopHeader || g.blocks[b].resume) && bitTest(outside, g.values[v].reg)))
                    continue;
                std::uint32_t one = kNone;
                bool many = false;
                for (std::uint32_t in : g.values[v].in) {
                    const std::uint32_t u = find(in);
                    if (u == v)
                        continue;
                    if (one == kNone)
                        one = u;
                    else if (u != one)
                        many = true;
                }
                if (!many && one != kNone) {
                    repl[v] = one;
                    changed = true;
                }
            }
    }
    for (Block& bl : g.blocks) {
        if (!bl.reached)
            continue;
        for (std::uint32_t& v : bl.nameIn)
            v = find(v);
        for (std::uint32_t& v : bl.nameOut)
            v = find(v);
        std::vector<std::uint32_t> kept;
        for (std::uint32_t v : bl.phis)
            if (repl[v] == v) {
                for (std::uint32_t& in : g.values[v].in)
                    in = find(in);
                kept.push_back(v);
            }
        bl.phis = std::move(kept);
    }
    g.ok = true;
    return g;
}


namespace {
bool writesUpvalues(const CodeBlock& c)
{
    for (const Ins& in : c.code)
        if (in.opcode() == Op::PutUpval || in.opcode() == Op::PutBox)  // a closure that keeps state
            return true;
    return false;
}

/// Whether a function has a `throw` of its own.
bool throws(const CodeBlock& code)
{
    for (std::uint32_t i = 0; i < code.code.size(); i = opt::nextOf(code, i))
        if (code.code[i].opcode() == Op::Throw)
            return true;
    return false;
}
}  // namespace

bool preferTier2(const CodeBlock& code, const VM& vm, const char** why)
{
    // A call the SSA code makes costs more on x86-64, which has fewer registers to keep values in across it: there, every
    // tiny callee in a loop that does not throw goes to tier 2, which runs it in place (method calls: 5.2 ns a call in the
    // SSA code, 2.4 in tier 2; a throw is slower there, 32 ms against 77 for throw_catch), and so does recursion run in
    // place (fib_calls: 108 ms against 74). On arm64 only a callee that keeps state does.
#if defined(__x86_64__)
    constexpr bool kCallsCostMore = true;
#else
    constexpr bool kCallsCostMore = false;
#endif
    // Which rules apply (a debug mask: 1 recursion, 2 tiny callees, 4 fields). On arm64, recursion run in place by
    // `selfInline` is the SSA tier's too: tier 2 took it with borrowed frames, earley-boyer +2.6% over the SSA code.
    static const int rules = [] {
        const char* e = std::getenv("SSA_PREFER");
        return e ? std::atoi(e) : kCallsCostMore ? 7 : 6;
    }();
    if (code.flags & CodeBlock::kBuiltin)
        return false;  // (its callee is whatever the program gives it: nothing to run in place)
    const std::uint32_t n = std::uint32_t(code.code.size());
    // The loops: header .. last back edge.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> loops;
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        const Op op = code.code[i].opcode();
        if (op == Op::JNotCallee && (rules & 1)) {
            *why = "self-inlined recursion";
            return true;
        }
        const std::int64_t t = opt::jumpTarget(code, i);
        if (t >= 0 && t <= std::int64_t(i))
            loops.emplace_back(std::uint32_t(t), i);
    }
    for (const auto& [h, e] : loops) {
        std::vector<std::uint8_t> written(code.nregs, 0);
        bool calls = false;
        for (std::uint32_t i = h; i <= e && i < n; i = opt::nextOf(code, i)) {
            const Ins& in = code.code[i];
            const Op op = in.opcode();
            if (op == Op::Call || op == Op::New || op == Op::CallSpread || op == Op::NewSpread || op == Op::SuperCall) {
                // A call of a native (`Math.sqrt`) leaves no callee in the profile: not taken as one that may change fields.
                const bool script = op != Op::Call || (i < code.callProf.size() && code.callProf[i]);
                calls = calls || script;
                // (The long way of a call run in place, `mergeInline`'s copy, runs only when its guard fails.)
                bool longWay = false;
                for (const InlineSite& s : code.inlineSites)
                    longWay = longWay || code.leftBehind(s) == i;
                if (op == Op::Call && !longWay && i < code.callProf.size() && code.callProf[i] &&
                    !(code.tier1 && code.tier1->inlineRefused(i)))
                    if (const CodeBlock* C = vm.codeByUid(code.callProf[i]);
                        (rules & 2) && C && C != &code &&
                        C->code.size() <= 20 && (writesUpvalues(*C) || (kCallsCostMore && !throws(*C)))) {
                        *why = "tiny callee in a loop";
                        return true;
                    }
            }
            const opt::Effects ef = opt::effectsOf(code, i);
            for (std::uint16_t w : ef.wr)
                if (w < code.nregs)
                    written[w] = 1;
        }
        // A small loop only: in a large one, the fields are a small part of the work (Box2D's constraint solver).
        if (calls || !(rules & 4) || e - h > 200)
            continue;
        // Properties read and written through a register the loop does not write: three or more.
        std::vector<std::pair<std::uint16_t, std::uint16_t>> fields;
        for (std::uint32_t i = h; i <= e && i < n; i = opt::nextOf(code, i)) {
            const Ins& p = code.code[i];
            if (p.opcode() != Op::PutProp || p.a >= code.nregs || written[p.a])
                continue;
            for (std::uint32_t j = h; j <= e && j < n; j = opt::nextOf(code, j)) {
                const Ins& g = code.code[j];
                if (g.opcode() == Op::GetProp && g.b == p.a && g.c == p.b &&
                    std::find(fields.begin(), fields.end(), std::make_pair(p.a, p.b)) == fields.end()) {
                    fields.emplace_back(p.a, p.b);
                    break;
                }
            }
        }
        if (fields.size() >= 3) {
            *why = "fields a loop reads and writes";
            return true;
        }
    }
    return false;
}

}  // namespace ssa
}  // namespace vm
}  // namespace internal
}  // namespace script
