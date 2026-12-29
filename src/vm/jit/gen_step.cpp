// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// One step of a generator as an ordinary function (`GenPlan::step`). The block takes the generator and the value it is
// resumed with, goes to where the generator stopped, runs to the next `yield` or to the end, and returns what that gives:
// no frame of the generator's own is kept, only the registers that are live at the stops, in the generator's cell
// (`GenPlan`). So the interpreter, the baseline code and the optimizing tiers see calls and loops as in any function, and
// a `for...of` can take the step's code in place (`mergeInline`). A generator stops in the same state either way: a step
// that throws into it or ends it (`throw`, `return`) runs its own block.
//
// Registers: 0 the generator, 1 what it was sent, 2 a scratch register, then the generator's own.
//
// Layout: the jump to the stop (`GenAt`, comparisons), for each stop the loads of its registers, then the code. A stop in a
// loop would be a second way into that loop. So the way from each stop to the loop's next round is a copy of its own, for
// each loop around it, inner ones first; the code of the outermost loop is entered at its head only. A jump into any of
// these goes forward, as the SSA tier wants.

#include "opt_analysis.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/vm.hpp"
#include "ssa.hpp"

#include <algorithm>
#include <memory>
#include <vector>

namespace script {
namespace internal {
namespace vm {

namespace {

constexpr std::uint16_t kGen = 0, kSent = 1, kScratch = 2, kOwn = 3;
constexpr std::uint32_t kStepMaxCode = 4000;   ///< a larger generator keeps its own frame
constexpr std::uint32_t kStepMaxTotal = 8000;  ///< (and one whose step would be larger)

/// What names a register that its operand kinds do not, or the generator's own frame.
bool stepOp(Op op)
{
    switch (op) {
    case Op::NewClass: case Op::InitFields: case Op::InitFieldsOf: case Op::SuperCall: case Op::SuperSpread: case Op::SetEvalScope:
    case Op::SetNewTarget: case Op::NewEnv: case Op::DeclEnv: case Op::DefEnv: case Op::EnvSet: case Op::EnvGet: case Op::EnvHas:
    case Op::DelegateCallAsync: case Op::ArgCount: case Op::NewTarget: case Op::CheckDerivedRet:
        return false;
    default:
        return true;
    }
}

/// A new block with no code yet for a function that runs instructions of the generator or async function `c`.
CodeBlock* functionOf(VM& vm, CodeBlock* c)
{
    CodeBlock* d = vm.newCodeBlock(c->name, c->length, false);
    d->flags = c->flags & ~(CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kNeedsArgs |
                            CodeBlock::kSmall | CodeBlock::kLazy | CodeBlock::kArgCount | CodeBlock::kRestOnly | CodeBlock::kOrphan);
    for (JSValue v : c->consts) {
        retain(v);
        d->consts.push_back(v);
    }
    for (Key k : c->atoms) {
        detail::incRef(k);
        d->atoms.push_back(k);
    }
    for (std::size_t i = 0; i < c->children.size(); ++i) {
        CodeBlock* child = vm.fullCode(c->children[i]);  // two blocks name it from here on: no stub, which has one place
        ++child->refs;
        d->children.push_back(child);
    }
    d->upvals = c->upvals;
    d->evalHome = c->evalHome;
    d->file = c->file;
    d->source = c->source;
    d->srcStart = c->srcStart;
    d->srcEnd = c->srcEnd;
    return d;
}

/// The functions run in place in the first `end` instructions of `c` are run in place in `d` too, whose code `moved` tells where
/// each instruction is: the frames of a stack, and what is strict, come from there.
void copySites(const CodeBlock& c, std::uint32_t end, const std::vector<std::uint32_t>& moved, CodeBlock& d)
{
    for (const InlineSite& s : c.inlineSites) {
        if (s.end > end || moved[s.start] >= moved[s.end])
            continue;
        d.inlineSites.push_back(InlineSite{moved[s.start], moved[s.end], moved[s.site], s.callee});
        if (s.callee)
            ++s.callee->refs;
    }
    d.tries.mixedStrict = c.tries.mixedStrict;
}

/// Sets the jump at `from` to `to`; false when that is too far.
bool setTarget(CodeBlock& d, std::uint32_t from, std::uint32_t to)
{
    Ins& in = d.code[from];
    const std::int32_t delta = std::int32_t(to) - std::int32_t(from) - 1;
    const char* kinds = opKinds(in.opcode());
    if (kinds[1] != '-' && kinds[1] != 'J' && kinds[2] == 'J') {  // two operands: 16 bits in c
        in.c = std::uint16_t(std::int16_t(delta));
        return delta >= -32768 && delta <= 32767;
    }
    in.setJump(delta);
    return true;
}

struct Loop
{
    std::uint32_t head, end;  ///< its head and the end of its last back edge
    int parent = -1;
    unsigned depth = 0;
};

/// A place in the step's code: instruction `pc` of the generator's block in copy `copy` (0 the code itself, else one more
/// than the index of the loop whose copy it is).
struct Place
{
    std::uint32_t copy, pc;
};

class StepMaker
{
public:
    StepMaker(VM& vm, CodeBlock* c) : vm_(vm), c_(c), n_(std::uint32_t(c->code.size())) {}

    CodeBlock* make()
    {
        // (Its generators must all have their state in their cells: `jitGenOp`'s templates find it there.)
        if (!n_ || n_ > kStepMaxCode || !generatorInCell(c_) || c_->lines.size() != n_ || !c_->evalScopes.empty() || c_->nregs > 0x7FF0 - kOwn ||
            !c_->gen || !findStops() || !findLoops())
            return nullptr;
        layOut();
        flow();
        return tooLarge_ ? nullptr : write();
    }

private:
    struct Stop
    {
        std::uint32_t pc;  ///< where the generator goes on
        std::uint16_t dst = 0;
        bool start = false, delegating = false;
    };
    struct Item
    {
        std::uint32_t pc, copy;
    };

    bool isStop(std::uint32_t i) const
    {
        const Op op = c_->code[i].opcode();
        return op == Op::Yield || op == Op::YieldDelegate || op == Op::Await;
    }
    bool ends(std::uint32_t i) const
    {
        const Op op = c_->code[i].opcode();
        return op == Op::Jmp || op == Op::Ret || op == Op::Throw || op == Op::ThrowError || (isStop(i) && op != Op::Await);
    }

    /// Whether `i` is the jump of a `yield*` that ends in a `return`: a step takes a `next` only.
    bool neverJumps(std::uint32_t i) const { return i > 1 && std::binary_search(delegates_.begin(), delegates_.end(), i - 2); }

    /// Where the jump at `i` goes, or -1.
    std::int64_t jumpOf(std::uint32_t i) const { return neverJumps(i) ? -1 : opt::jumpTarget(*c_, i); }

    bool findStops()
    {
        for (std::uint32_t i = 0; i < n_; i = opt::nextOf(*c_, i)) {
            const Ins& in = c_->code[i];
            const Op op = in.opcode();
            if (!stepOp(op))
                return false;
            if (op == Op::GenStart) {
                if (!stops_.empty() || i + 1 >= n_)
                    return false;
                stops_.push_back(Stop{i + 1, 0, true, false});
            } else if (isStop(i)) {
                if (i + 1 >= n_ || (op == Op::YieldDelegate && in.c != 0))
                    return false;
                stops_.push_back(Stop{i + 1, in.a, false, op == Op::YieldDelegate});
            } else if (op == Op::DelegateCall) {
                // `yield*` as the compiler writes it: the call, the tests for the last value and for a `return`'s.
                auto tests = [&](std::uint32_t at, std::uint16_t what) {
                    const Ins& t = c_->code[at];
                    return t.opcode() == Op::JStrictEqI && t.a == in.c + 1 && t.b == what;
                };
                if (i + 4 >= n_ || !tests(i + 1, 1) || !tests(i + 2, 3) || c_->code[i + 3].opcode() != Op::YieldDelegate)
                    return false;
                delegates_.push_back(i);
            }
        }
        // (An async function has no `GenStart`: a step goes on after an `await` only.)
        first_ = !stops_.empty() && stops_[0].start ? stops_[0].pc : 0;
        return !stops_.empty() && (first_ || (c_->flags & CodeBlock::kAsync));
    }

    bool findLoops()
    {
        for (std::uint32_t i = first_; i < n_; i = opt::nextOf(*c_, i)) {
            const std::int64_t t = opt::jumpTarget(*c_, i);
            if (t > std::int64_t(n_) - 1 || (t >= 0 && t < std::int64_t(first_)))
                return false;
            if (t < 0 || t > std::int64_t(i))
                continue;
            const std::uint32_t end = opt::nextOf(*c_, i);
            auto it = std::find_if(loops_.begin(), loops_.end(), [&](const Loop& l) { return l.head == std::uint32_t(t); });
            if (it == loops_.end())
                loops_.push_back(Loop{std::uint32_t(t), end});
            else
                it->end = std::max(it->end, end);
        }
        std::sort(loops_.begin(), loops_.end(), [](const Loop& a, const Loop& b) { return a.head < b.head; });
        for (std::size_t k = 0; k < loops_.size(); ++k)
            for (std::size_t j = k; j-- > 0;)
                if (loops_[j].end > loops_[k].head) {
                    if (loops_[j].end < loops_[k].end)
                        return false;  // (loops that overlap)
                    loops_[k].parent = int(j);
                    loops_[k].depth = loops_[j].depth + 1;
                    break;
                }
        return true;
    }

    /// The innermost loop that has `pc` past its head, or -1.
    int loopOf(std::uint32_t pc) const
    {
        int found = -1;
        for (std::size_t k = 0; k < loops_.size() && loops_[k].head < pc; ++k)
            if (pc < loops_[k].end)
                found = int(k);
        return found;
    }

    /// Where a way that leads to `pc` from outside any loop's code goes: the copy of the innermost loop it would enter past
    /// the head, else the code itself.
    Place placeOf(std::uint32_t pc) const { return Place{std::uint32_t(loopOf(pc) + 1), pc}; }

    /// Every instruction of the generator that some way from `roots` runs, in copy `copy`: the loop's body without its head for
    /// a loop, else everything. Where it leaves the copy goes to `out`.
    void reach(std::uint32_t copy, const std::vector<std::uint32_t>& roots, std::vector<std::uint8_t>& in, std::vector<std::uint32_t>& out)
    {
        std::vector<std::uint32_t> work;
        auto go = [&](std::uint32_t pc) {
            if (copy) {
                const Loop& l = loops_[copy - 1];
                if (pc <= l.head || pc >= l.end) {
                    out.push_back(pc);
                    return;
                }
            }
            if (!in[pc]) {
                in[pc] = 1;
                work.push_back(pc);
            }
        };
        for (std::uint32_t r : roots)
            go(r);
        while (!work.empty()) {
            const std::uint32_t i = work.back();
            work.pop_back();
            if (const std::int64_t t = jumpOf(i); t >= 0)
                go(std::uint32_t(t));
            if (!ends(i))
                go(opt::nextOf(*c_, i));
            if (!copy)
                for (const Handler& h : c_->handlers)
                    if (i >= h.start && i < h.end)
                        go(h.target);
        }
    }

    void layOut()
    {
        const std::size_t copies = loops_.size() + 1;
        std::vector<std::vector<std::uint32_t>> roots(copies);
        in_.assign(copies, {});
        for (const Stop& s : stops_)
            roots[placeOf(s.pc).copy].push_back(s.pc);
        std::vector<std::uint32_t> order(loops_.size());
        for (std::size_t k = 0; k < order.size(); ++k)
            order[k] = std::uint32_t(k);
        std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
            return loops_[a].depth != loops_[b].depth ? loops_[a].depth > loops_[b].depth : a < b;
        });
        for (std::uint32_t k : order) {
            const std::uint32_t copy = k + 1;
            if (roots[copy].empty())
                continue;
            in_[copy].assign(n_, 0);
            std::vector<std::uint32_t> out;
            reach(copy, roots[copy], in_[copy], out);
            for (std::uint32_t t : out)
                roots[placeOf(t).copy].push_back(t);
            put(copy);
            // (A handler's code is the code's own: only what the baseline code runs leads there.)
            for (const Handler& h : c_->handlers)
                for (std::uint32_t i = h.start; i < h.end; ++i)
                    if (i < n_ && in_[copy][i]) {
                        roots[0].push_back(h.target);
                        break;
                    }
        }
        in_[0].assign(n_, 0);
        std::vector<std::uint32_t> none;
        reach(0, roots[0], in_[0], none);
        put(0);
    }

    void put(std::uint32_t copy)
    {
        for (std::uint32_t i = 0; i < n_; i = opt::nextOf(*c_, i))
            if (in_[copy][i])
                items_.push_back(Item{i, copy});
        order_.push_back(copy);
        tooLarge_ = tooLarge_ || items_.size() > kStepMaxTotal;
    }

    /// The place a jump of copy `copy` to `t` goes: in the copy when it has it, else as from outside.
    Place target(std::uint32_t copy, std::uint32_t t) const
    {
        if (!copy || in_[copy][t])
            return Place{copy, t};
        return placeOf(t);
    }

    // What each register and slot holds on every way to an instruction: `dirty`, a register written since the generator went on, so that
    // its slot may hold something else; `held`, a slot that may hold a value.
    struct State
    {
        std::vector<std::uint64_t> dirty, held;
        bool seen = false;
    };
    bool merge(State& to, const State& from)
    {
        if (!to.seen) {
            to = from;
            to.seen = true;
            return true;
        }
        bool changed = false;
        for (std::size_t k = 0; k < to.dirty.size(); ++k) {
            const std::uint64_t d = to.dirty[k] | from.dirty[k];
            changed |= d != to.dirty[k];
            to.dirty[k] = d;
        }
        for (std::size_t k = 0; k < to.held.size(); ++k) {
            const std::uint64_t h = to.held[k] | from.held[k];
            changed |= h != to.held[k];
            to.held[k] = h;
        }
        return changed;
    }

    void flow()
    {
        if (tooLarge_)
            return;
        const std::size_t regs = (c_->nregs + 63) / 64, slots = (c_->suspendMax + 63) / 64;
        at_.assign(in_.size(), {});
        for (std::size_t k = 0; k < items_.size(); ++k) {
            auto& of = at_[items_[k].copy];
            if (of.empty())
                of.assign(n_, ~0u);
            of[items_[k].pc] = std::uint32_t(k);
        }
        states_.assign(items_.size(), {});
        std::vector<std::uint32_t> work;
        auto to = [&](Place p, const State& s) {
            const std::uint32_t k = at_[p.copy][p.pc];
            if (merge(states_[k], s))
                work.push_back(k);
        };
        for (const Stop& st : stops_) {
            State s;
            s.dirty.assign(regs, 0);
            s.held.assign(slots, 0);
            const std::uint16_t* live = c_->gen->liveAt(st.pc);
            for (std::uint32_t k = 0; k < c_->suspendMax; ++k)
                if (live[k] != GenPlan::kDead)
                    s.held[k / 64] |= std::uint64_t(1) << (k % 64);
            auto write = [&](unsigned r) { s.dirty[r / 64] |= std::uint64_t(1) << (r % 64); };
            // (What is not live there is no slot's: written before it is kept.)
            for (unsigned r = 0; r < c_->nregs; ++r)
                if (std::find(live, live + c_->suspendMax, std::uint16_t(r)) == live + c_->suspendMax)
                    write(r);
            to(placeOf(st.pc), s);
        }
        while (!work.empty()) {
            const std::uint32_t k = work.back();
            work.pop_back();
            const Item& it = items_[k];
            State s = states_[k];
            const auto handlers = [&] {
                for (const Handler& h : c_->handlers)
                    if (it.pc >= h.start && it.pc < h.end) {
                        State e = s;
                        e.dirty[h.reg / 64] |= std::uint64_t(1) << (h.reg % 64);
                        to(Place{0, h.target}, e);
                    }
            };
            handlers();
            const opt::Effects e = opt::suspendEffects(*c_, it.pc);
            if (e.ok)
                for (std::uint16_t r : e.wr)
                    s.dirty[r / 64] |= std::uint64_t(1) << (r % 64);
            else
                std::fill(s.dirty.begin(), s.dirty.end(), ~std::uint64_t(0));
            handlers();
            if (const std::int64_t t = jumpOf(it.pc); t >= 0)
                to(target(it.copy, std::uint32_t(t)), s);
            if (!ends(it.pc))
                to(target(it.copy, opt::nextOf(*c_, it.pc)), s);
        }
    }

    CodeBlock* write()
    {
        CodeBlock* d = d_ = functionOf(vm_, c_);
        d->nparams = 1;
        d->nregs = c_->nregs + kOwn;

        // The way to each stop.
        emit(Ins::make(Op::GenAt, kScratch, kGen), c_->lines[0]);
        std::sort(stops_.begin(), stops_.end(), [](const Stop& a, const Stop& b) { return a.pc < b.pc; });
        entries(0, stops_.size());
        // The code.
        std::vector<std::uint32_t> moved(items_.size() + 1, 0);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> starts;  // (of each copy: its first item, its first instruction)
        std::vector<VM::KeyPair> keyPairs;
        std::size_t next = 0;
        for (std::uint32_t copy : order_) {
            std::vector<std::uint32_t> where(n_ + 1, 0);
            std::uint32_t pc = 0;
            for (; next < items_.size() && items_[next].copy == copy; ++next) {
                for (; pc <= items_[next].pc; ++pc)
                    where[pc] = here();
                moved[next] = here();
                item(items_[next], states_[next]);
                // What comes next in the generator, when it does not come next here.
                const std::uint32_t i = items_[next].pc, after = opt::nextOf(*c_, i);
                if (!ends(i) && !(next + 1 < items_.size() && items_[next + 1].copy == copy && items_[next + 1].pc == after))
                    jump(emit(Ins::make(Op::Jmp), c_->lines[i]), target(copy, after));
            }
            for (; pc <= n_; ++pc)
                where[pc] = here();
            vm_.copyKeyPairs(c_, where, keyPairs);
            copySites(*c_, n_, where, *d);
            for (const Handler& h : c_->handlers)
                if (where[h.start] < where[h.end])
                    handlers_.push_back({Handler{where[h.start], where[h.end], 0, std::uint16_t(h.reg + kOwn), h.isCatch}, h.target});
        }
        for (const auto& [from, to] : jumps_)
            jumpTo(from, moved[at_[to.copy][to.pc]]);
        for (auto& [h, t] : handlers_) {
            h.target = moved[at_[0][t]];
            d->handlers.push_back(h);
        }
        d->prof.assign(d->code.size() + d->nparams + 2, 0);
        if (tooLarge_ || d->code.size() > kStepMaxTotal) {
            vm_.releaseCode(d);
            return nullptr;
        }
        if (!keyPairs.empty())
            vm_.keyPairs[d] = std::move(keyPairs);
        return d;
    }

    std::uint32_t here() const { return std::uint32_t(d_->code.size()); }
    std::uint32_t emit(Ins in, std::uint32_t line)
    {
        d_->code.push_back(in);
        d_->lines.push_back(line);
        return here() - 1;
    }
    void jumpTo(std::uint32_t from, std::uint32_t to) { tooLarge_ = !setTarget(*d_, from, to) || tooLarge_; }
    void jump(std::uint32_t from, Place to) { jumps_.emplace_back(from, to); }

    /// The jump to stops `lo` to `hi`, by the place in `kScratch`, and what each loads.
    void entries(std::size_t lo, std::size_t hi)
    {
        if (hi - lo > 1) {
            const std::size_t mid = (lo + hi) / 2;
            const std::uint32_t test = emit(Ins::make(Op::JGeI, kScratch, std::uint16_t(stops_[mid].pc)), c_->lines[0]);
            entries(lo, mid);
            jumpTo(test, here());
            entries(mid, hi);
            return;
        }
        const Stop& s = stops_[lo];
        const std::uint32_t line = c_->lines[s.pc - 1];
        const std::uint16_t* live = c_->gen->liveAt(s.pc);
        for (std::uint32_t k = 0; k < c_->suspendMax; ++k)
            if (live[k] != GenPlan::kDead)
                emit(Ins::make(Op::GenGet, std::uint16_t(live[k] + kOwn), kGen, std::uint16_t(k)), line);
        emit(Ins::make(Op::GenRun, kGen), line);
        if (!s.start)
            emit(Ins::make(Op::Mov, std::uint16_t(s.dst + kOwn), kSent), line);
        if (s.delegating)
            emit(Ins::make(Op::LoadInt, std::uint16_t(s.dst + 1 + kOwn), 0), line);
        jump(emit(Ins::make(Op::Jmp), line), placeOf(s.pc));
    }

    void item(const Item& it, const State& s)
    {
        const std::uint32_t i = it.pc, line = c_->lines[i];
        Ins in = c_->code[i];
        const Op op = in.opcode();
        if (isStop(i)) {
            if (op == Op::Await) {
                // (The test is next to the call whose result is awaited: `awaitsResult`.)
                const std::uint32_t test = emit(Ins::make(Op::JNotAwaited, std::uint16_t(in.b + kOwn), in.c || in.a == in.b), line);
                emit(Ins::make(Op::AwaitVal, std::uint16_t(in.a + kOwn), std::uint16_t(in.b + kOwn)), line);
                jump(emit(Ins::make(Op::Jmp), line), target(it.copy, i + 1));
                jumpTo(test, here());
            }
            const std::uint16_t* live = c_->gen->liveAt(i + 1);
            bool cleared = false;
            for (std::uint32_t k = 0; k < c_->suspendMax; ++k) {
                if (live[k] != GenPlan::kDead) {
                    if (s.dirty[live[k] / 64] >> (live[k] % 64) & 1)
                        emit(Ins::make(Op::GenPut, kGen, std::uint16_t(k), std::uint16_t(live[k] + kOwn)), line);
                } else if (s.held[k / 64] >> (k % 64) & 1) {
                    if (!cleared)
                        emit(Ins::make(Op::LoadUndef, kScratch), line);
                    cleared = true;
                    emit(Ins::make(Op::GenPut, kGen, std::uint16_t(k), kScratch), line);
                }
            }
            if (op == Op::YieldDelegate)
                emit(Ins::make(Op::GenRaw, kGen, std::uint16_t(in.a + 1 + kOwn)), line);
            emit(Ins::make(Op::GenStop, kGen, std::uint16_t(i + 1), std::uint16_t(in.a | (op == Op::YieldDelegate ? 0x8000 : 0))), line);
            emit(Ins::make(Op::Ret, std::uint16_t(in.b + kOwn)), line);
            return;
        }
        if (op == Op::Ret) {
            emit(Ins::make(Op::GenEnd, kGen, std::uint16_t(c_->suspendMax)), line);
            emit(Ins::make(Op::Ret, std::uint16_t(in.a + kOwn)), line);
            return;
        }
        if (op == Op::DelegateCall) {
            emit(Ins::make(Op::GenStep, std::uint16_t(in.a + kOwn), std::uint16_t(in.b + kOwn), std::uint16_t(in.c + kOwn)), line);
            return;
        }
        if (neverJumps(i)) {
            emit(Ins::make(Op::Nop), line);
            return;
        }
        const char* kinds = opKinds(op);
        std::uint16_t* fields[3] = {&in.a, &in.b, &in.c};
        for (int f = 0; f < 3 && kinds[f]; ++f)
            if (kinds[f] == 'R')
                *fields[f] = std::uint16_t(*fields[f] + kOwn);
        if (op == Op::Closure)
            in.c = std::uint16_t(in.c + kOwn);  // (where the registers it names start)
        const std::uint32_t at = emit(in, line);
        if (const std::int64_t t = jumpOf(i); t >= 0)
            jump(at, target(it.copy, std::uint32_t(t)));
        if (op == Op::KeysOf)  // (no shape id outlives a stop: `forInMark`)
            emit(Ins::make(Op::LoadUndef, std::uint16_t(in.c + 1)), line);
        if (opt::nextOf(*c_, i) == i + 2) {
            Ins word = c_->code[i + 1];
            if (word.a != kNoCache) {
                word.a = std::uint16_t(d_->caches.size());
                d_->caches.emplace_back();
                tooLarge_ = tooLarge_ || d_->caches.size() >= kNoCache;
            }
            emit(word, c_->lines[i + 1]);
        }
    }

    VM& vm_;
    CodeBlock* const c_;
    CodeBlock* d_ = nullptr;
    const std::uint32_t n_;
    std::vector<Stop> stops_;
    std::uint32_t first_ = 0;  ///< where its body begins
    std::vector<Loop> loops_;
    std::vector<std::uint32_t> delegates_;  ///< the calls of `yield*`
    std::vector<std::vector<std::uint8_t>> in_;      ///< for each copy, the instructions it has
    std::vector<std::uint32_t> order_;               ///< the copies, as they are laid out
    std::vector<Item> items_;
    std::vector<std::vector<std::uint32_t>> at_;     ///< for each copy, the item of each instruction
    std::vector<State> states_;
    std::vector<std::pair<std::uint32_t, Place>> jumps_;
    std::vector<std::pair<Handler, std::uint32_t>> handlers_;
    bool tooLarge_ = false;
};

/// What a call of a generator or an async function runs (`GenPlan::start`): an ordinary function, which is called and taken in
/// (`mergeInline`) as any other. A generator's runs its parameters, up to `GenStart`, and makes the generator. An async
/// function's runs its body in its own frame until the first `await` that does not go on at once; there it makes the
/// generator that waits, which the steps take from there, and gives the promise. All three of its ways out give one.
///
/// Registers: the function's own, then the window of `GenNew` and `AsyncStop`: the function, what is awaited, what is kept.
class StartMaker
{
public:
    StartMaker(VM& vm, CodeBlock* c) : vm_(vm), c_(c), n_(std::uint32_t(c->code.size())), async_(!(c->flags & CodeBlock::kAsyncGen) && (c->flags & CodeBlock::kAsync)) {}

    CodeBlock* make()
    {
        if (!n_ || n_ > kStepMaxCode || !generatorInCell(c_) || c_->lines.size() != n_ || !c_->evalScopes.empty() || c_->uid > 0x7fffffffu ||
            c_->nregs + c_->suspendMax > 0x7FF0)
            return nullptr;
        end_ = n_;
        if (!async_)
            for (end_ = 0; end_ < n_ && c_->code[end_].opcode() != Op::GenStart;)
                end_ = opt::nextOf(*c_, end_);
        if (end_ + 1 > n_ + (async_ ? 1 : 0))
            return nullptr;
        for (std::uint32_t i = 0; i < end_; i = opt::nextOf(*c_, i))
            if (opt::jumpTarget(*c_, i) > std::int64_t(end_))
                return nullptr;
        window_ = c_->nregs;
        d_ = functionOf(vm_, c_);
        d_->flags |= c_->flags & (CodeBlock::kNeedsArgs | CodeBlock::kArgCount | CodeBlock::kRestOnly);
        d_->nparams = c_->nparams;
        d_->nregs = c_->nregs + c_->suspendMax + 2;
        body();
        if (async_)
            ends();
        else
            generator();
        for (const Handler& h : c_->handlers)
            if (h.start < end_ && moved_[h.start] < moved_[std::min(h.end, end_)])
                d_->handlers.push_back(Handler{moved_[h.start], moved_[std::min(h.end, end_)], moved_[h.target], h.reg, h.isCatch});
        if (async_)
            d_->handlers.push_back(Handler{0, moved_[n_], fail_, window_, false});
        copySites(*c_, end_, moved_, *d_);
        d_->prof.assign(d_->code.size() + d_->nparams + 2, 0);
        if (failed_ || d_->consts.size() > 0xFFFF) {
            vm_.releaseCode(d_);
            return nullptr;
        }
        return d_;
    }

private:
    std::uint32_t here() const { return std::uint32_t(d_->code.size()); }
    std::uint32_t emit(Ins in, std::uint32_t line)
    {
        d_->code.push_back(in);
        d_->lines.push_back(line);
        return here() - 1;
    }

    void body()
    {
        if (async_)
            emit(Ins::make(Op::AsyncEnter), c_->lines[0]);
        moved_.assign(n_ + 1, 0);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> jumps;
        for (std::uint32_t i = 0; i < end_; ++i) {
            moved_[i] = here();
            Ins in = c_->code[i];
            const std::uint32_t line = c_->lines[i];
            switch (in.opcode()) {
            case Op::Await:
                stops_.emplace_back(emit(Ins::make(Op::JNotAwaited, in.b, in.c || in.a == in.b), line), i);
                emit(Ins::make(Op::AwaitVal, in.a, in.b), line);
                continue;
            case Op::Ret:
                if (async_)
                    leave(Ins::make(Op::AsyncRet, window_, in.a, 2), line);
                else
                    emit(in, line);
                continue;
            case Op::Cache:
                if (in.a != kNoCache) {
                    in.a = std::uint16_t(d_->caches.size());
                    d_->caches.emplace_back();
                    failed_ = failed_ || d_->caches.size() >= kNoCache;
                }
                emit(in, line);
                continue;
            default:
                break;
            }
            const std::uint32_t at = emit(in, line);
            if (const std::int64_t t = opt::jumpTarget(*c_, i); t >= 0)
                jumps.emplace_back(at, std::uint32_t(t));
            if (in.opcode() == Op::KeysOf)  // (no shape id outlives a stop: `forInMark`)
                emit(Ins::make(Op::LoadUndef, std::uint16_t(in.c + 1)), line);
        }
        for (std::uint32_t i = end_; i <= n_; ++i)
            moved_[i] = here();
        for (const auto& [at, to] : jumps)
            jumpTo(at, moved_[to]);
    }

    void jumpTo(std::uint32_t from, std::uint32_t to) { failed_ = !setTarget(*d_, from, to) || failed_; }

    /// One of the ways out of an async function: `in` puts its promise into the window's first register.
    void leave(Ins in, std::uint32_t line)
    {
        emit(in, line);
        emit(Ins::make(Op::AsyncLeave), line);
        emit(Ins::make(Op::Ret, window_), line);
    }

    /// The window of `op` for a generator that goes on at `pc`, and `op`.
    Ins windowOf(Op op, std::uint32_t pc, std::uint32_t line)
    {
        emit(Ins::make(Op::LoadCallee, window_), line);
        const std::uint16_t* live = c_->gen->liveAt(pc);
        for (std::uint32_t k = 0; k < c_->suspendMax; ++k)
            emit(live[k] == GenPlan::kDead ? Ins::make(Op::LoadUndef, std::uint16_t(window_ + 2 + k)) : Ins::make(Op::Mov, std::uint16_t(window_ + 2 + k), live[k]), line);
        d_->consts.push_back(startKey(c_->uid, pc));
        return Ins::make(op, window_, std::uint16_t(2 + c_->suspendMax), std::uint16_t(d_->consts.size() - 1));
    }

    void generator()
    {
        const std::uint32_t line = c_->lines[end_];
        emit(Ins::make(Op::LoadUndef, std::uint16_t(window_ + 1)), line);
        emit(windowOf(Op::GenNew, end_ + 1, line), line);
        emit(Ins::make(Op::Ret, window_), line);
    }

    void ends()
    {
        for (const auto& [test, i] : stops_) {
            const std::uint32_t line = c_->lines[i];
            jumpTo(test, here());
            emit(Ins::make(Op::Mov, std::uint16_t(window_ + 1), c_->code[i].b), line);
            leave(windowOf(Op::AsyncStop, i + 1, line), line);
        }
        fail_ = here();
        leave(Ins::make(Op::AsyncFail, window_, window_), c_->lines[0]);
    }

    VM& vm_;
    CodeBlock* const c_;
    CodeBlock* d_ = nullptr;
    const std::uint32_t n_;
    const bool async_;
    std::uint32_t end_ = 0;   ///< the end of what it runs of the code
    std::uint32_t fail_ = 0;  ///< where what an async function throws goes
    std::uint16_t window_ = 0;
    std::vector<std::uint32_t> moved_;  ///< where each instruction is
    std::vector<std::pair<std::uint32_t, std::uint32_t>> stops_;  ///< the test of each `await`, and that `await`
    bool failed_ = false;
};

}  // namespace

CodeBlock* startBlock(VM& vm, CodeBlock* c)
{
    if (!c->suspendMax)
        opt::planSuspends(*c);
    GenPlan& plan = *c->gen;
    if (plan.start || plan.startTried)
        return plan.start;
    plan.startTried = true;
    const VM::NoCollect noCollect(vm.ctx);
    CodeBlock* d = StartMaker(vm, c).make();
    if (!d)
        return nullptr;
    d->gen = new GenPlan;
    d->gen->starts = c;
    ++c->refs;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* e = std::getenv("GENSTEP"); e && *e == '2')
        std::fputs(dump(*d).c_str(), stderr);
#endif
    if (writeCopy(vm, d)) {
        d->hotness = vm.tier1Threshold - vm.tier1Threshold / 8;  // (runs without its code until a helper has written it)
    } else {
        compileTier1(vm, d);
        if (!d->tier1) {
            vm.releaseCode(d);
            return nullptr;
        }
    }
    vm.releaseCode(d);  // (no count of its own: `c` and the functions that take it keep it)
    return plan.start = d;
}

CodeBlock* stepBlock(VM& vm, CodeBlock* c)
{
    if (!c->suspendMax)
        opt::planSuspends(*c);
    GenPlan& plan = *c->gen;
    if (plan.step || plan.stepTried || !vm.deferred)
        return plan.step;
    plan.stepTried = true;
    const VM::NoCollect noCollect(vm.ctx);
    CodeBlock* d = StepMaker(vm, c).make();
    if (!d)
        return nullptr;
    d->gen = new GenPlan;
    d->gen->of = c;
    ++c->refs;
    vm.releaseCode(d);  // (no count of its own: the generator's block and its frames keep it)
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* e = std::getenv("GENSTEP"); e && *e == '2')
        std::fputs(dump(*d).c_str(), stderr);
#endif
    return plan.step = d;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
