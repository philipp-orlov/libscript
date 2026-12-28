// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The front of the graph tier (graph.hpp): which bytecode blocks the code from one root covers, their order, dominators
// and loops, the registers live, and one value per definition.
//
// Code rooted at a loop's head starts in that loop only. A loop around it is entered in the middle, and code made from
// that shape would have the outer loop's head inside the inner loop. So the rest of each outer turn is a copy of its own:
// the root's loop, the rest of the turn around it, then the whole outer loop from its head, and so on outward.

#include "graph.hpp"

#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/object.hpp"

#include <algorithm>
#include <cstdio>
#include <map>

namespace script {
namespace internal {
namespace vm {
namespace graph {

namespace {

bool terminates(Op op)
{
    return op == Op::Jmp || op == Op::Ret || op == Op::Throw || op == Op::ThrowError;
}

/// Blocks as the analysis below wants them, bytecode blocks or copies of them.
struct Shape
{
    std::uint32_t n = 0;
    const Facts::Ways* succs = nullptr;
    std::uint32_t* predAt = nullptr;    ///< per block: its predecessors in `pred` (the next one's place ends them)
    std::uint32_t* pred = nullptr;
    std::uint32_t* order = nullptr;     ///< reachable blocks, each after its dominator, a loop's together
    std::uint32_t reached = 0;          ///< how many
    std::uint32_t* placeOf = nullptr;   ///< per block: its place in `order` (kNo: not reached)
    std::uint32_t *idom = nullptr, *loop = nullptr, *depth = nullptr;  ///< per block; `loop`: the innermost loop's head
    std::uint32_t* outer = nullptr;     ///< per head: the head of the loop around it
    std::uint8_t* header = nullptr;
    bool reducible = true;

    Span<std::uint32_t> preds(std::uint32_t b) const { return {pred + predAt[b], predAt[b + 1] - predAt[b]}; }

    Shape(const Facts::Ways* ways, std::uint32_t count, std::uint32_t root, Arena& arena)
        : n(count), succs(ways)
    {
        placeOf = arena.make<std::uint32_t>(n, kNo);
        idom = arena.make<std::uint32_t>(n, kNo);
        loop = arena.make<std::uint32_t>(n, kNo);
        outer = arena.make<std::uint32_t>(n, kNo);
        depth = arena.make<std::uint32_t>(n, 0u);
        header = arena.make<std::uint8_t>(n, std::uint8_t(0));
        order = arena.make<std::uint32_t>(n);
        std::uint32_t* const rpo = arena.make<std::uint32_t>(n);
        struct Step { std::uint32_t b, k; };
        Step* const stack = arena.make<Step>(n + 1);
        std::uint32_t* const seen = arena.make<std::uint32_t>(n, 0u);
        std::uint32_t top = 0, first = n;
        stack[top++] = {root, 0};
        seen[root] = 1;
        while (top) {
            Step& s = stack[top - 1];
            // The jump's way first: it then comes after the way on.
            if (s.k < succs[s.b].n) {
                const std::uint32_t to = succs[s.b].to[succs[s.b].n - 1 - s.k++];
                if (!seen[to]) {
                    seen[to] = 1;
                    stack[top++] = {to, 0};
                }
            } else {
                rpo[--first] = s.b;
                --top;
            }
        }
        reached = n - first;
        const std::uint32_t *const from = rpo + first, *const end = rpo + n;
        for (std::uint32_t p = 0; p < reached; ++p)
            placeOf[from[p]] = p;
        predAt = arena.make<std::uint32_t>(n + 2, 0u);
        for (const std::uint32_t* b = from; b != end; ++b)
            for (std::uint32_t k = 0; k < succs[*b].n; ++k)
                ++predAt[succs[*b].to[k] + 2];
        for (std::uint32_t b = 2; b < n + 2; ++b)
            predAt[b] += predAt[b - 1];
        pred = arena.make<std::uint32_t>(predAt[n + 1] + 1);
        for (const std::uint32_t* b = from; b != end; ++b)
            for (std::uint32_t k = 0; k < succs[*b].n; ++k)
                pred[predAt[succs[*b].to[k] + 1]++] = *b;
        idom[root] = root;
        for (bool changed = true; changed;) {
            changed = false;
            for (const std::uint32_t* b = from; b != end; ++b) {
                if (*b == root)
                    continue;
                std::uint32_t d = kNo;
                for (std::uint32_t p : preds(*b)) {
                    if (idom[p] == kNo)
                        continue;
                    if (d == kNo) {
                        d = p;
                        continue;
                    }
                    std::uint32_t x = p;
                    while (x != d) {
                        while (placeOf[x] > placeOf[d])
                            x = idom[x];
                        while (placeOf[d] > placeOf[x])
                            d = idom[d];
                    }
                }
                if (d != idom[*b]) {
                    idom[*b] = d;
                    changed = true;
                }
            }
        }
        // Natural loops, the inner ones last (a head comes after the head of the loop around it).
        std::uint32_t* const work = arena.make<std::uint32_t>(n);
        std::fill(seen, seen + n, kNo);  // the head whose loop has the block already
        for (const std::uint32_t* h = from; h != end; ++h) {
            for (std::uint32_t p : preds(*h))
                if (placeOf[p] >= placeOf[*h]) {
                    std::uint32_t x = p;
                    while (placeOf[x] > placeOf[*h])
                        x = idom[x];
                    if (x != *h) {
                        reducible = false;
                        return;
                    }
                    header[*h] = 1;
                }
            if (!header[*h])
                continue;
            outer[*h] = loop[*h];  // (what an outer head, done before, has put there)
            std::uint32_t todo = 0;
            auto put = [&](std::uint32_t b) {
                if (seen[b] != *h) {
                    seen[b] = *h;
                    loop[b] = *h;
                    ++depth[b];
                    if (b != *h)
                        work[todo++] = b;
                }
            };
            put(*h);
            for (std::uint32_t p : preds(*h))
                if (placeOf[p] >= placeOf[*h])
                    put(p);
            while (todo)
                for (std::uint32_t p : preds(work[--todo]))
                    put(p);
        }
        // A loop's blocks together, where its head is: per head (`n`: none) its own blocks and inner heads.
        auto kidOf = [&](std::uint32_t b) {
            const std::uint32_t h = header[b] ? outer[b] : loop[b];
            return h == kNo ? n : h;
        };
        std::uint32_t* const kidAt = arena.make<std::uint32_t>(n + 3, 0u);
        std::uint32_t* const kid = arena.make<std::uint32_t>(n);
        for (const std::uint32_t* b = from; b != end; ++b)
            ++kidAt[kidOf(*b) + 2];
        for (std::uint32_t h = 2; h < n + 3; ++h)
            kidAt[h] += kidAt[h - 1];
        for (const std::uint32_t* b = from; b != end; ++b)
            kid[kidAt[kidOf(*b) + 1]++] = *b;
        std::uint32_t at = 0;
        stack[top++] = {n, kidAt[n]};
        while (top) {
            Step& s = stack[top - 1];
            if (s.k == kidAt[s.b + 1]) {
                --top;
                continue;
            }
            const std::uint32_t b = kid[s.k++];
            placeOf[b] = at;
            order[at++] = b;
            if (header[b])
                stack[top++] = {b, kidAt[b]};
        }
    }
};

/// An instruction that says it has never run: one that would have left a trace.
bool neverRan(const CodeBlock& code, std::uint32_t i)
{
    const Ins& in = code.code[i];
    const std::uint8_t prof = i < code.prof.size() ? code.prof[i] : 0;
    switch (in.opcode()) {
    case Op::GetElem: case Op::PutElem:
        return !prof && i < code.elemProf.size() && !code.elemProf[i];
    case Op::Call:
        return i < code.prof.size() && !prof;
    case Op::GetProp: case Op::PutProp: {
        const std::uint32_t c = i + 1 < code.code.size() && code.code[i + 1].opcode() == Op::Cache ? std::uint32_t(code.code[i + 1].a) : kNo;
        if (prof || c >= code.caches.size())
            return false;
        const InlineCache& ic = code.caches[c];
        // (The length of an array or a string is read before the cache is asked: an empty one says nothing.)
        const JSValue name = JSValue::cell(reinterpret_cast<CellPtr>(code.atoms[in.opcode() == Op::GetProp ? in.c : in.b]));
        return !ic.shape && !ic.pad && !ic.flags && in.opcode() == Op::GetProp && i < code.prof.size() &&
               !(isString(name) && asString(name)->text() == u"length");
    }
    default:
        return false;
    }
}

/// Per instruction that computes a number: what the code after it wants to know of the number (`want`), whichever way it goes on
/// from there, in this tier or in the baseline code. An instruction of `unknown` effects wants all there is.
std::uint8_t* wantsOf(const Facts& f, const std::uint32_t* target, const std::uint8_t* unknown, const std::uint8_t* guarded, bool any, Arena& arena)
{
    const CodeBlock& code = *f.code;
    const std::uint32_t n = f.n, nregs = f.nregs, nb = f.bbs.n;
    std::uint8_t* const out = arena.make<std::uint8_t>(n, std::uint8_t(want::All));
    if (!any)
        return out;
    // Which registers hold a whole number below 2^32, no minus zero, before each sum: 1: `b` is such a number, 2: `c`.
    std::uint8_t* const sums = arena.make<std::uint8_t>(n, std::uint8_t(0));
    std::uint8_t* const whole = arena.make<std::uint8_t>(nregs);
    for (const Facts::Block& bb : f.bbs) {
        std::fill(whole, whole + nregs, std::uint8_t(0));
        for (std::uint32_t i = bb.start; i < bb.end; i = opt::nextOf(code, i)) {
            const Ins& x = code.code[i];
            if (guarded && guarded[i] & 2)
                std::fill(whole, whole + nregs, std::uint8_t(0));
            std::uint8_t w = 0;
            switch (x.opcode()) {
            case Op::Mov: w = whole[x.b]; break;
            case Op::LoadInt: w = 1; break;
            case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr: case Op::BitAndI: case Op::BitOrI:
            case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::BitNot:
                // (Of a BigInt a BigInt.)
                w = !(i < code.prof.size() && (code.prof[i] & 8));
                break;
            case Op::Add: case Op::Sub:
                sums[i] = std::uint8_t((whole[x.b] ? 1 : 0) | (whole[x.c] ? 2 : 0));
                w = sums[i] == 3 && whole[x.b] + whole[x.c] < 16 ? std::uint8_t(whole[x.b] + whole[x.c]) : 0;
                break;
            default: break;
            }
            if (unknown[i])
                std::fill(whole, whole + nregs, std::uint8_t(0));
            else
                for (std::uint16_t r : f.eff[i].wr)
                    whole[r] = 0;
            if (w)
                whole[x.a] = w;
        }
    }
    // Per register: `want` bits, and above them through how many sums of the block the low half is wanted.
    constexpr std::uint8_t kStep = 4;
    std::uint8_t* const in = arena.make<std::uint8_t>(std::size_t(nb) * nregs, std::uint8_t(0));
    std::uint8_t* const at = whole;
    // A block is walked again when what is wanted where it goes has grown since.
    std::uint32_t* const grown = arena.make<std::uint32_t>(nb, 1u);
    std::uint32_t* const walked = arena.make<std::uint32_t>(nb, 0u);
    std::uint32_t* const ins = arena.make<std::uint32_t>(n);
    std::uint32_t now = 1;
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t b = nb; b-- > 0;) {
            const std::uint32_t last = f.bbs[b].last;
            std::uint32_t to[2], ways = 0;
            if (!terminates(code.code[last].opcode()))
                to[ways++] = f.bbOf[f.bbs[b].end];
            if (target[last] != kNo)
                to[ways++] = f.bbOf[target[last]];
            bool again = !walked[b];
            for (std::uint32_t k = 0; k < ways; ++k)
                again = again || grown[to[k]] > walked[b];
            if (!again)
                continue;
            walked[b] = now;
            std::fill(at, at + nregs, std::uint8_t(0));
            for (std::uint32_t k = 0; k < ways; ++k) {
                const std::uint8_t* const wanted = in + std::size_t(to[k]) * nregs;
                for (std::uint32_t r = 0; r < nregs; ++r)
                    at[r] |= wanted[r];
            }
            std::uint32_t count = 0;
            for (std::uint32_t i = f.bbs[b].start; i < f.bbs[b].end; i = opt::nextOf(code, i))
                ins[count++] = i;
            while (count) {
                const std::uint32_t i = ins[--count];
                const Ins& x = code.code[i];
                const Op op = x.opcode();
                if (unknown[i]) {
                    std::fill(at, at + nregs, std::uint8_t(want::All));
                    continue;
                }
                const Eff& e = f.eff[i];
                const std::uint8_t r = e.wr.empty() ? 0 : at[e.wr[0]];
                for (std::uint16_t w : e.wr)
                    at[w] = 0;
                // The bits of `r` as an operand of a sum has them, `other`: whether the other operand is such a whole number.
                auto sum = [&](unsigned reg, bool other) {
                    std::uint8_t w = other ? 0 : r & want::Zero;
                    if ((r & want::Exact) || !other || r / kStep >= 6)
                        w |= want::Exact;
                    else
                        w |= std::uint8_t(r / kStep * kStep + kStep);
                    at[reg] = std::uint8_t(std::max<unsigned>(at[reg] / kStep, w / kStep) * kStep | ((at[reg] | w) & want::All));
                };
                switch (op) {
                case Op::Mov: at[x.b] = std::uint8_t(std::max<unsigned>(at[x.b] / kStep, r / kStep) * kStep | ((at[x.b] | r) & want::All)); break;
                case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr: case Op::BitAndI: case Op::BitOrI:
                case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::BitNot:
                    out[i] = r & want::All;
                    break;
                case Op::Add:
                    out[i] = r & want::All;
                    sum(x.b, (sums[i] & 2) != 0);
                    sum(x.c, (sums[i] & 1) != 0);
                    break;
                case Op::Sub:
                    out[i] = r & want::All;
                    sum(x.b, (sums[i] & 2) != 0);
                    if (sums[i] & 2)
                        at[x.b] |= r & want::Zero;  // (minus zero less zero is minus zero)
                    sum(x.c, (sums[i] & 1) != 0);
                    break;
                case Op::AddI: case Op::SubI:
                    out[i] = r & want::All;
                    sum(x.b, true);
                    if (!std::int16_t(x.c))
                        at[x.b] |= r & want::Zero;
                    break;
                case Op::Mul: case Op::MulI:
                    out[i] = r & want::All;
                    at[x.b] |= want::Exact | (r & want::Zero);
                    if (op == Op::Mul)
                        at[x.c] |= want::Exact | (r & want::Zero);
                    break;
                case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe: case Op::Not:
                case Op::JTrue: case Op::JFalse: case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe:
                case Op::JNotGt: case Op::JNotGe: case Op::JStrictNe: case Op::JStrictEq: case Op::JEq: case Op::JNe: case Op::JLtI: case Op::JLeI:
                case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI: case Op::JNotGeI: case Op::JStrictNeI:
                case Op::JStrictEqI:
                    for (std::uint16_t w : e.rd)
                        at[w] |= want::Exact;
                    break;
                case Op::GetElem:
                    out[i] = r & want::All;
                    at[x.b] |= want::All;
                    at[x.c] |= want::Exact;
                    break;
                case Op::PutElem:
                    at[x.b] |= want::Exact;
                    at[x.a] |= want::All;
                    at[x.c] |= want::All;
                    break;
                default:
                    for (std::uint16_t w : e.rd)
                        at[w] |= want::All;
                    break;
                }
                if (guarded && guarded[i] & 1)
                    std::fill(at, at + nregs, std::uint8_t(want::All));  // (what a handler finds is wanted whole)
            }
            std::uint8_t* const had = in + std::size_t(b) * nregs;
            std::uint8_t fresh = 0;
            for (std::uint32_t r = 0; r < nregs; ++r) {
                const std::uint8_t v = std::uint8_t((at[r] & want::All) | (at[r] >= kStep ? want::Exact : 0));
                fresh |= std::uint8_t(v & ~had[r]);
                had[r] |= v;
            }
            if (fresh) {
                grown[b] = ++now;
                changed = true;
            }
        }
    }
    return out;
}

}  // namespace

std::uint16_t typeOf(JSValue v) noexcept
{
    if (v.isInt32())
        return ty::Int;
    if (v.isDouble())
        return ty::Dbl;
    if (v.isBool())
        return ty::Bool;
    if (v.isUndefined())
        return ty::Undef;
    if (v.isNull())
        return ty::Null;
    if (!v.isCell())
        return v.bits == JSValue::hole().bits ? ty::Hole : ty::Uninit;
    if (isString(v))
        return ty::Str;
    if (isObject(v))
        return ty::Obj;
    return isSymbol(v) ? ty::Sym : ty::Sym | ty::Big | ty::Box;
}

void Front::liveAfter(std::uint32_t b, List<std::uint64_t>& out) const
{
    const FBlock& bl = blocks[b];
    const std::uint32_t words = facts->words;
    std::uint32_t count = 0;
    for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code, i))
        ++count;
    out.resize(std::size_t(count) * words);
    // (Backward: what follows each instruction is found while the next one's place is known only on the way down.)
    std::uint32_t at = 0;
    for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code, i))
        out[std::size_t(at++) * words] = i;
    if (!count)
        return;
    std::copy(bl.liveOut, bl.liveOut + words, facts->scratch);
    while (at-- > 0) {
        std::uint64_t* const live = &out[std::size_t(at) * words];
        const std::uint32_t i = std::uint32_t(live[0]);
        std::copy(facts->scratch, facts->scratch + words, live);
        for (std::uint16_t r : eff[i].wr)
            ssa::bitClear(facts->scratch, r);
        for (std::uint16_t r : eff[i].rd)
            ssa::bitSet(facts->scratch, r);
        for (std::uint16_t r : held(i))
            ssa::bitSet(facts->scratch, r);
    }
}

Facts factsOf(const CodeBlock& code, const std::vector<std::uint8_t>& notes, Arena& arena)
{
    Facts f;
    f.code = &code;
    const std::uint32_t n = f.n = std::uint32_t(code.code.size());
    const std::uint32_t nregs = f.nregs = code.nregs;
    auto refuse = [&](const char* why, std::uint32_t at = kNo) {
        f.why = why;
        f.whyAt = at;
        return f;
    };
    if (n == 0 || n > 12000 || nregs == 0 || nregs > 1000)
        return refuse("size");
    const std::uint32_t words = f.words = (nregs + 63) / 64;
    f.scratch = arena.make<std::uint64_t>(words);

    // ---- blocks ----
    std::uint8_t* const leader = arena.make<std::uint8_t>(n + 1, std::uint8_t(0));
    std::uint32_t* const target = arena.make<std::uint32_t>(n);  // per instruction: where it jumps
    leader[0] = 1;
    std::uint32_t nb = 1;
    bool sums = false;
    auto lead = [&](std::uint32_t i) {
        nb += !leader[i];
        leader[i] = 1;
    };
    for (std::uint32_t i = 0; i < n;) {
        const std::uint32_t nx = opt::nextOf(code, i);
        const Op op = code.code[i].opcode();
        const std::int64_t t = opt::jumpTarget(code, i);
        if (ssa::stops(op))
            lead(i);
        sums = sums || op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::MulI || op == Op::AddI || op == Op::SubI || op == Op::UShr || op == Op::UShrI;
        target[i] = kNo;
        if (t >= 0) {
            if (t >= std::int64_t(n))
                return refuse("jump", i);
            target[i] = std::uint32_t(t);
            lead(std::uint32_t(t));
            lead(nx);
        } else if (terminates(op)) {
            lead(nx);
        }
        i = nx;
    }
    f.bbs.data = arena.make<Facts::Block>(nb);
    f.bbOf = arena.make<std::uint32_t>(n, kNo);
    for (std::uint32_t i = 0; i < n;) {
        const std::uint32_t nx = opt::nextOf(code, i);
        if (leader[i])
            f.bbs.add({i, i, i});
        f.bbOf[i] = f.bbs.n - 1;
        f.bbs[f.bbs.n - 1].last = i;
        f.bbs[f.bbs.n - 1].end = nx;
        i = nx;
    }
    nb = f.bbs.n;  // (a jump into the middle of an instruction and the end lead none)
    f.succs = arena.make<Facts::Ways>(nb);
    for (std::uint32_t b = 0; b < nb; ++b) {
        const std::uint32_t i = f.bbs[b].last;
        Facts::Ways& w = f.succs[b] = {0, {0, 0}};
        if (target[i] != kNo && f.bbOf[target[i]] == kNo)
            return refuse("jump", i);
        if (!terminates(code.code[i].opcode())) {
            if (f.bbs[b].end >= n)
                return refuse("falls off", i);
            w.to[w.n++] = f.bbOf[f.bbs[b].end];
        }
        if (target[i] != kNo && !ssa::guardExits(code, i))
            w.to[w.n++] = f.bbOf[target[i]];
    }
    const Shape whole(f.succs, nb, 0, arena);
    if (!whole.reducible)
        return refuse("irreducible");
    f.header = whole.header;
    f.loop = whole.loop;
    f.outer = whole.outer;
    f.reached = whole.placeOf;
    f.never = arena.make<std::uint8_t>(nb, std::uint8_t(0));
    f.stops = arena.make<std::uint8_t>(nb, std::uint8_t(0));
    for (std::uint32_t b = 0; b < nb; ++b)
        // A generator stops in its baseline code: the graph leaves there.
        if (ssa::stops(code.code[f.bbs[b].start].opcode())) {
            f.never[b] = 1;
            for (std::uint32_t h = f.loop[b]; h != kNo; h = f.outer[h])
                f.stops[h] = 1;
        }
    for (std::uint32_t b = 0; b < nb; ++b)
        // (The way out that takes the place of such a block notes it at its first instruction.)
        if (f.reached[b] != kNo && !(f.bbs[b].start < notes.size() && (notes[f.bbs[b].start] & note::Ran)))
            for (std::uint32_t i = f.bbs[b].start; i < f.bbs[b].end && !f.never[b]; i = opt::nextOf(code, i))
                f.never[b] = neverRan(code, i);

    // ---- effects, liveness (of the bytecode, whatever is compiled of it) ----
    Eff* const eff = arena.make<Eff>(n);
    std::uint8_t* const unknown = arena.make<std::uint8_t>(n, std::uint8_t(0));
    f.eff = eff;
    for (std::uint32_t b = 0; b < nb; ++b) {
        const bool reached = f.reached[b] != kNo;
        for (std::uint32_t i = f.bbs[b].start; i < f.bbs[b].end; i = opt::nextOf(code, i)) {
            const Op op = code.code[i].opcode();
            if (const std::uint16_t set = opt::opRegsOf(code, i); !(set & (opt::kListed | opt::kGuards)) && op != Op::EnvGet && op != Op::EnvHas) {
                std::uint16_t* const regs = arena.make<std::uint16_t>(5);
                std::uint32_t reads = 0, all = 0;
                opt::eachReg(code.code[i], set, [&](std::uint16_t r) { regs[all++] = r; reads = all; }, [&](std::uint16_t r) { regs[all++] = r; });
                eff[i] = {{regs, reads}, {regs + reads, all - reads}};
                for (std::uint32_t k = 0; k < all; ++k)
                    if (regs[k] >= nregs) {
                        if (reached)
                            return refuse("register", i);
                        unknown[i] = 1;
                    }
                continue;
            }
            const opt::Effects e = ssa::effects(code, i);
            unknown[i] = !e.ok;
            if (reached && (!e.ok || ((op == Op::EnvGet || op == Op::EnvHas) && !code.evalScopes.empty())))
                return refuse("op", i);
            std::uint16_t* const regs = arena.make<std::uint16_t>(e.rd.size() + e.wr.size());
            const std::uint32_t reads = std::uint32_t(e.rd.size()), writes = std::uint32_t(e.wr.size());
            std::copy(e.rd.begin(), e.rd.end(), regs);
            std::copy(e.wr.begin(), e.wr.end(), regs + reads);
            eff[i] = {{regs, reads}, {regs + reads, writes}};
            for (std::uint32_t k = 0; k < reads + writes; ++k)
                if (regs[k] >= nregs) {
                    if (reached)
                        return refuse("register", i);
                    unknown[i] = 1;
                }
        }
    }
    f.heldSets.emplace_back();
    std::uint8_t* guarded = nullptr;  // per instruction: 1: a handler covers it, 2: one starts there
    if (!code.handlers.empty()) {
        guarded = arena.make<std::uint8_t>(n + 1, std::uint8_t(0));
        for (const Handler& h : code.handlers) {
            for (std::uint32_t i = h.start; i < h.end && i < n; ++i)
                guarded[i] |= 1;
            guarded[std::min(h.target, n)] |= 2;
        }
        std::vector<std::uint64_t> live;
        std::size_t w = 0;
        if (!opt::liveBefore(code, ssa::effects, live, w))
            return refuse("handlers");
        f.heldAt.assign(n, 0);
        std::map<std::vector<std::uint16_t>, std::uint32_t> sets;
        std::vector<std::uint32_t> over, before;
        std::uint32_t same = 0;
        for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
            if (!(guarded[i] & 1))
                continue;
            over.clear();
            for (std::uint32_t h = 0; h < code.handlers.size(); ++h)
                if (i >= code.handlers[h].start && i < code.handlers[h].end)
                    over.push_back(h);
            if (over != before) {
                std::vector<std::uint16_t> regs;
                for (std::uint32_t r = 0; r < nregs; ++r)
                    for (std::uint32_t k : over)
                        if (const Handler& h = code.handlers[k]; r != h.reg && (live[w * h.target + r / 64] >> (r % 64) & 1)) {
                            regs.push_back(std::uint16_t(r));
                            break;
                        }
                same = 0;
                if (!regs.empty()) {
                    auto [it, fresh] = sets.emplace(regs, std::uint32_t(f.heldSets.size()));
                    if (fresh)
                        f.heldSets.push_back(regs);
                    same = it->second;
                }
                before = over;
            }
            f.heldAt[i] = same;
        }
    }
    // Where the ways out at tests for a callee go on (`guardExits`): not compiled, and what is read from there on is live at
    // the test, which the callee run in place need not say (one that only throws).
    std::uint32_t* const beside = arena.make<std::uint32_t>(nb);
    std::uint8_t* const taken = arena.make<std::uint8_t>(nb, std::uint8_t(0));
    std::uint32_t besides = 0;
    auto exitOf = [&](std::uint32_t b) {
        const std::uint32_t i = f.bbs[b].last;
        return target[i] != kNo && ssa::guardExits(code, i) ? f.bbOf[target[i]] : kNo;
    };
    auto take = [&](std::uint32_t b) {
        if (b != kNo && f.reached[b] == kNo && !taken[b]) {
            taken[b] = 1;
            beside[besides++] = b;
        }
    };
    for (std::uint32_t b = 0; b < nb; ++b)
        if (f.reached[b] != kNo)
            take(exitOf(b));
    for (std::uint32_t k = 0; k < besides; ++k) {
        const std::uint32_t b = beside[k];
        for (std::uint32_t s = 0; s < f.succs[b].n; ++s)
            take(f.succs[b].to[s]);
        take(exitOf(b));
        for (std::uint32_t i = f.bbs[b].start; i < f.bbs[b].end; i = opt::nextOf(code, i))
            if (unknown[i])
                return refuse("op", i);
    }
    f.wants = wantsOf(f, target, unknown, guarded, sums, arena);
    f.in = arena.make<std::uint64_t>(std::size_t(nb) * words, std::uint64_t(0));
    f.out = arena.make<std::uint64_t>(std::size_t(nb) * words, std::uint64_t(0));
    f.def = arena.make<std::uint64_t>(std::size_t(nb) * words, std::uint64_t(0));
    std::uint64_t* const use = arena.make<std::uint64_t>(std::size_t(nb) * words, std::uint64_t(0));
    for (std::uint32_t b = 0; b < nb; ++b) {
        if (f.reached[b] == kNo && !taken[b])
            continue;
        std::uint64_t *const u = use + std::size_t(b) * words, *const d = f.def + std::size_t(b) * words;
        for (std::uint32_t i = f.bbs[b].start; i < f.bbs[b].end; i = opt::nextOf(code, i)) {
            for (std::uint16_t r : eff[i].rd)
                if (!ssa::bitTest(d, r))
                    ssa::bitSet(u, r);
            for (std::uint16_t r : f.held(i))
                if (!ssa::bitTest(d, r))
                    ssa::bitSet(u, r);
            for (std::uint16_t r : eff[i].wr)
                ssa::bitSet(d, r);
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t p = whole.reached + besides; p-- > 0;) {
            const std::size_t b = p < whole.reached ? whole.order[p] : beside[p - whole.reached], at = b * words;
            const std::uint32_t exit = exitOf(std::uint32_t(b));
            for (std::uint32_t k = 0; k < words; ++k) {
                std::uint64_t out = exit == kNo ? 0 : f.in[std::size_t(exit) * words + k];
                for (std::uint32_t s = 0; s < f.succs[b].n; ++s)
                    out |= f.in[std::size_t(f.succs[b].to[s]) * words + k];
                const std::uint64_t in = use[at + k] | (out & ~f.def[at + k]);
                f.out[at + k] = out;
                changed = changed || in != f.in[at + k];
                f.in[at + k] = in;
            }
        }
    }
    return f;
}

Front buildFront(const Facts& facts, std::uint32_t root, Arena& arena)
{
    const CodeBlock& code = *facts.code;
    const std::uint32_t nregs = facts.nregs, words = facts.words, nb = facts.bbs.n;
    Front f;
    f.code = &code;
    f.root = root;
    f.eff = facts.eff;
    f.wants = facts.wants;
    f.facts = &facts;
    auto refuse = [&](const char* why, std::uint32_t at = kNo) {
        f.why = why;
        f.whyAt = at;
        return f;
    };
    const std::uint32_t rootBb = facts.bbOf[root];
    if (rootBb == kNo || facts.bbs[rootBb].start != root || facts.reached[rootBb] == kNo)
        return refuse("root");
    if (root != 0 && !facts.header[rootBb])
        return refuse("root is no loop");
    if (code.flags & CodeBlock::kGenerator)
        for (std::uint32_t h = rootBb; h != kNo; h = facts.outer[h])
            if (facts.stops[h])
                return refuse("a loop that stops");

    // ---- copies: (block, which): 2k the whole of loop k of the chain outward, 2k - 1 the rest of its turn ----
    std::vector<std::uint32_t> chain;
    if (root != 0)
        for (std::uint32_t h = rootBb; h != kNo; h = facts.outer[h])
            chain.push_back(h);
    const std::uint32_t nk = std::uint32_t(chain.size());  // (nk itself: the function around all loops)
    const std::size_t rows = 2 * std::size_t(nk) + 1;
    struct Copy { std::uint32_t b, which; };
    std::uint32_t* const made = arena.make<std::uint32_t>(rows * nb, kNo);
    Copy* const copies = arena.make<Copy>(rows * nb);
    std::uint32_t nc = 0;
    auto copyOf = [&](std::uint32_t b, std::uint32_t which) {
        std::uint32_t& at = made[std::size_t(which) * nb + b];
        if (at == kNo) {
            at = nc;
            copies[nc++] = {b, which};
        }
        return at;
    };
    auto within = [&](std::uint32_t b, std::uint32_t k) {
        if (k >= nk)
            return true;
        for (std::uint32_t h = facts.loop[b]; h != kNo; h = facts.outer[h])
            if (h == chain[k])
                return true;
        return false;
    };
    auto goes = [&](std::uint32_t which, std::uint32_t to) {
        std::uint32_t k = (which + 1) / 2;
        const bool full = (which & 1) == 0;
        if (root == 0)
            return copyOf(to, 0);
        if (full && k < nk && within(to, k))
            return copyOf(to, which);
        if (full && k >= nk)
            return copyOf(to, which);
        if (full)
            ++k;
        while (!within(to, k))
            ++k;
        if (k < nk && to == chain[k])
            return copyOf(to, 2 * k);
        return copyOf(to, 2 * k - 1);
    };
    copyOf(rootBb, 0);
    std::size_t total = 0;
    Facts::Ways* const ways = arena.make<Facts::Ways>(rows * nb);
    auto cold = [&](std::uint32_t c) { return facts.never[copies[c].b] && copies[c].b != rootBb; };
    for (std::uint32_t c = 0; c < nc; ++c) {
        const Copy k = copies[c];
        total += facts.bbs[k.b].end - facts.bbs[k.b].start;
        if (total > 16000)
            return refuse("size");
        ways[c] = {0, {0, 0}};
        if (!cold(c))
            for (std::uint32_t s = 0; s < facts.succs[k.b].n; ++s)
                ways[c].to[ways[c].n++] = goes(k.which, facts.succs[k.b].to[s]);
    }

    // ---- the blocks of the code: the copies, one before all, one before each loop, one on each edge that needs its own ----
    const Shape part(ways, nc, 0, arena);
    if (!part.reducible)
        return refuse("irreducible");
    struct New { std::uint32_t start, end, last; bool cold; };
    const std::uint32_t np = part.reached, room = 1 + 4 * np;
    New* const bl = arena.make<New>(room);
    Facts::Ways* const to = arena.make<Facts::Ways>(room, Facts::Ways{0, {0, 0}});
    std::uint32_t count = 0;
    auto add = [&](New b) {
        bl[count] = b;
        return count++;
    };
    std::uint32_t* const newOf = arena.make<std::uint32_t>(nc, kNo);
    std::uint32_t* const preOf = arena.make<std::uint32_t>(nc, kNo);
    std::uint32_t* const midOf = arena.make<std::uint32_t>(2 * std::size_t(nc), kNo);
    // Placed in order, with the blocks of edges before their target (a loop's) or after their source.
    add({root, root, kNo, false});  // the root's own: what the frame or the caller hands over
    for (std::uint32_t p = 0; p < np; ++p) {
        const std::uint32_t c = part.order[p];
        const Facts::Block s = facts.bbs[copies[c].b];
        if (part.header[c])
            preOf[c] = add({s.start, s.start, kNo, false});
        newOf[c] = add({s.start, s.end, s.last, cold(c)});
        if (ways[c].n > 1)
            for (std::uint32_t k = 0; k < ways[c].n; ++k) {
                const std::uint32_t t = ways[c].to[k];
                if (part.placeOf[t] <= p || part.preds(t).n > 1) {
                    const std::uint32_t at = facts.bbs[copies[t].b].start;
                    midOf[2 * c + k] = add({at, at, kNo, false});
                }
            }
    }
    struct Link { std::uint32_t from, to; };
    Link* const links = arena.make<Link>(2 * std::size_t(room));
    std::uint32_t nl = 0;
    auto link = [&](std::uint32_t a, std::uint32_t b) {
        to[a].to[to[a].n++] = b;
        links[nl++] = {a, b};
    };
    link(0, preOf[0] != kNo ? preOf[0] : newOf[0]);
    for (std::uint32_t p = 0; p < np; ++p) {
        const std::uint32_t c = part.order[p];
        if (preOf[c] != kNo)
            link(preOf[c], newOf[c]);
        for (std::uint32_t k = 0; k < ways[c].n; ++k) {
            const std::uint32_t t = ways[c].to[k];
            const std::uint32_t next = part.header[t] && part.placeOf[t] > p ? preOf[t] : newOf[t];
            const std::uint32_t mid = midOf[2 * c + k];
            link(newOf[c], mid == kNo ? next : mid);
            if (mid != kNo)
                link(mid, next);
        }
    }
    // Dominators, loops and depths of these, and their order as the analysis gives it.
    {
        const Shape s(to, count, 0, arena);
        if (!s.reducible || s.reached != count)
            return refuse("shape");
        std::uint32_t* const lists = arena.make<std::uint32_t>(2 * std::size_t(nl));
        std::uint32_t at = 0;
        f.blocks.resize(count);
        for (std::uint32_t b = 0; b < count; ++b) {
            FBlock& t = f.blocks[s.placeOf[b]];
            t.start = bl[b].start;
            t.end = bl[b].end;
            t.last = bl[b].last;
            t.cold = bl[b].cold;
            t.header = s.header[b] != 0;
            t.idom = b == 0 ? kNo : s.placeOf[s.idom[b]];
            t.loop = s.loop[b] == kNo ? kNo : s.placeOf[s.loop[b]];
            t.depth = s.depth[b];
            t.succs.data = lists + at;
            for (std::uint32_t k = 0; k < to[b].n; ++k)
                t.succs.add(s.placeOf[to[b].to[k]]);
            at += to[b].n;
            t.preds.data = lists + at;
            at += s.preds(b).n;
            const std::uint32_t bb = facts.bbOf[t.start];
            t.liveIn = facts.in + std::size_t(bb) * words;
            t.liveOut = t.last == kNo ? t.liveIn : facts.out + std::size_t(bb) * words;
        }
        for (std::uint32_t k = 0; k < nl; ++k)
            f.blocks[s.placeOf[links[k].to]].preds.add(s.placeOf[links[k].from]);
    }
    std::vector<FBlock>& blocks = f.blocks;

    // ---- values ----
    std::uint64_t* const writes = arena.make<std::uint64_t>(std::size_t(count) * words, std::uint64_t(0));  // per head: what its loop writes
    std::size_t values = nregs;
    for (const FBlock& b : blocks) {
        if (b.cold || b.last == kNo)
            continue;
        const std::uint64_t* const d = facts.def + std::size_t(facts.bbOf[b.start]) * words;
        // (The loop around: that of the block before the head.)
        for (std::uint32_t h = b.loop; h != kNo; h = blocks[blocks[h].idom].loop)
            for (std::uint32_t k = 0; k < words; ++k)
                writes[std::size_t(h) * words + k] |= d[k];
        values += b.end - b.start;
    }
    f.vals.reserve(values + values / 4);
    const std::uint32_t firstLocal = 1u + code.nparams + ((code.flags & CodeBlock::kNeedsArgs) ? 1u : 0u);
    for (std::uint32_t r = 0; r < nregs; ++r)
        f.vals.push_back({root == 0 && r >= firstLocal ? FVal::Undef : FVal::Entry, std::uint16_t(r), 0, kNo, nullptr});
    for (std::uint32_t b = 0; b < count; ++b) {
        FBlock& k = blocks[b];
        k.nameIn = k.nameOut = arena.make<Id>(nregs, kNo);
        k.phis = {Id(f.vals.size()), Id(f.vals.size())};
        for (std::uint32_t w = 0; w < words; ++w)
            for (std::uint64_t bits = k.liveIn[w]; bits; bits &= bits - 1) {
                const std::uint32_t r = w * 64 + std::uint32_t(__builtin_ctzll(bits));
                if (b == 0) {
                    k.nameIn[r] = r;
                    continue;
                }
                Id one = kNo;
                bool many = k.header && ssa::bitTest(writes + std::size_t(b) * words, r);
                if (!many)
                    for (std::uint32_t p : k.preds) {
                        if (p >= b)
                            continue;
                        const Id v = blocks[p].nameOut[r];
                        if (v == kNo) {
                            static thread_local char why[120];
                            std::snprintf(why, sizeof why, "no value: r%u at B%u @%u from B%u @%u last %d cold %d %d", r, b, k.start, p, blocks[p].start, int(blocks[p].last), int(blocks[p].cold), int(k.cold));
                            return refuse(why, k.start);
                        }
                        many = many || (one != kNo && v != one);
                        one = one == kNo ? v : one;
                    }
                if (many) {
                    one = Id(f.vals.size());
                    f.vals.push_back({FVal::Phi, std::uint16_t(r), b, kNo, arena.make<Id>(k.preds.n)});
                }
                k.nameIn[r] = one;
            }
        k.phis.to = Id(f.vals.size());
        if (b == 0 || k.cold || k.last == kNo)
            continue;
        k.nameOut = arena.make<Id>(nregs);
        std::copy(k.nameIn, k.nameIn + nregs, k.nameOut);
        k.defs = Id(f.vals.size());
        for (std::uint32_t i = k.start; i < k.end; i = opt::nextOf(code, i)) {
            const Ins& in = code.code[i];
            if (in.opcode() == Op::Mov) {
                k.nameOut[in.a] = k.nameOut[in.b];
                continue;
            }
            for (std::uint16_t r : f.eff[i].wr) {
                k.nameOut[r] = Id(f.vals.size());
                f.vals.push_back({FVal::Def, r, i, kNo, nullptr});
            }
        }
    }
    for (const FBlock& b : blocks)
        for (Id v : b.phis)
            for (std::uint32_t p = 0; p < b.preds.n; ++p) {
                f.vals[v].in[p] = blocks[b.preds[p]].nameOut[f.vals[v].reg];
                if (f.vals[v].in[p] == kNo)
                    return refuse("no phi input", b.start);
            }
    for (bool changed = true; changed;) {
        changed = false;
        for (const FBlock& b : blocks)
            for (Id v : b.phis) {
                if (f.vals[v].alias != kNo)
                    continue;
                Id one = kNo;
                bool many = false;
                for (Id in : f.in(v)) {
                    const Id u = f.real(in);
                    if (u == v)
                        continue;
                    many = many || (one != kNo && u != one);
                    one = one == kNo ? u : one;
                }
                if (!many && one != kNo) {
                    f.vals[v].alias = one;
                    changed = true;
                }
            }
    }
    return f;
}

}  // namespace graph
}  // namespace vm
}  // namespace internal
}  // namespace script
