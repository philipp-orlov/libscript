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
#include <tuple>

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
    std::vector<std::vector<std::uint32_t>> succs, preds;
    std::vector<std::uint32_t> order;   ///< reachable blocks, each after its dominator, a loop's together
    std::vector<std::uint32_t> placeOf; ///< per block: its place in `order` (kNo: not reached)
    std::vector<std::uint32_t> idom, loop, depth;  ///< per block; `loop`: the innermost loop's head
    std::vector<std::uint8_t> header;
    bool reducible = true;

    std::uint32_t outerOf(std::uint32_t head) const { return outer[head]; }
    std::vector<std::uint32_t> outer;   ///< per head: the head of the loop around it
    bool inLoop(std::uint32_t b, std::uint32_t head) const
    {
        for (std::uint32_t h = loop[b]; h != kNo; h = outer[h])
            if (h == head)
                return true;
        return false;
    }

    void analyze(std::uint32_t root)
    {
        const std::uint32_t n = std::uint32_t(succs.size());
        preds.assign(n, {});
        placeOf.assign(n, kNo);
        idom.assign(n, kNo);
        loop.assign(n, kNo);
        depth.assign(n, 0);
        outer.assign(n, kNo);
        header.assign(n, 0);
        std::vector<std::uint32_t> post;
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root, 0}};
        std::vector<std::uint8_t> seen(n, 0);
        seen[root] = 1;
        while (!stack.empty()) {
            auto& [b, k] = stack.back();
            // The jump's way first: it then comes after the way on.
            if (k < succs[b].size()) {
                const std::uint32_t s = succs[b][succs[b].size() - 1 - k++];
                if (!seen[s]) {
                    seen[s] = 1;
                    stack.emplace_back(s, 0);
                }
            } else {
                post.push_back(b);
                stack.pop_back();
            }
        }
        std::vector<std::uint32_t> rpo(post.rbegin(), post.rend());
        for (std::uint32_t p = 0; p < rpo.size(); ++p)
            placeOf[rpo[p]] = p;
        for (std::uint32_t b : rpo)
            for (std::uint32_t s : succs[b])
                preds[s].push_back(b);
        idom[root] = root;
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t b : rpo) {
                if (b == root)
                    continue;
                std::uint32_t d = kNo;
                for (std::uint32_t p : preds[b]) {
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
                if (d != idom[b]) {
                    idom[b] = d;
                    changed = true;
                }
            }
        }
        // Natural loops, the inner ones last in `heads` (a head comes after the head of the loop around it).
        std::vector<std::uint32_t> heads;
        for (std::uint32_t b : rpo)
            for (std::uint32_t p : preds[b])
                if (placeOf[p] >= placeOf[b]) {
                    std::uint32_t x = p;
                    while (placeOf[x] > placeOf[b])
                        x = idom[x];
                    if (x != b) {
                        reducible = false;
                        return;
                    }
                    if (!header[b]) {
                        header[b] = 1;
                        heads.push_back(b);
                    }
                }
        for (std::uint32_t h : heads) {
            outer[h] = loop[h];  // (what an outer head, done before, has put there)
            std::vector<std::uint32_t> work;
            std::vector<std::uint8_t> in(n, 0);
            in[h] = 1;
            for (std::uint32_t p : preds[h])
                if (placeOf[p] >= placeOf[h] && !in[p]) {
                    in[p] = 1;
                    work.push_back(p);
                }
            while (!work.empty()) {
                const std::uint32_t b = work.back();
                work.pop_back();
                for (std::uint32_t p : preds[b])
                    if (!in[p]) {
                        in[p] = 1;
                        work.push_back(p);
                    }
            }
            for (std::uint32_t b : rpo)
                if (in[b]) {
                    loop[b] = h;
                    ++depth[b];
                }
        }
        // A loop's blocks together, where its head is.
        std::map<std::uint32_t, std::vector<std::uint32_t>> kids;  // per head (kNo: none): its own blocks and inner heads
        for (std::uint32_t b : rpo)
            kids[header[b] ? outer[b] : loop[b]].push_back(b);
        order.clear();
        std::vector<std::pair<std::uint32_t, std::size_t>> walk{{kNo, 0}};
        while (!walk.empty()) {
            auto& [h, k] = walk.back();
            auto& list = kids[h];
            if (k == list.size()) {
                walk.pop_back();
                continue;
            }
            const std::uint32_t b = list[k++];
            order.push_back(b);
            if (header[b])
                walk.emplace_back(b, 0);
        }
        for (std::uint32_t p = 0; p < order.size(); ++p)
            placeOf[order[p]] = p;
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
/// from there, in this tier or in the baseline code. An instruction the walk does not know wants all of what it reads.
std::vector<std::uint8_t> wantsOf(const CodeBlock& code, const std::vector<opt::Effects>& known)
{
    const std::uint32_t n = std::uint32_t(code.code.size()), nregs = code.nregs;
    std::vector<std::uint8_t> out(n, want::All);
    std::vector<std::uint32_t> starts;
    std::vector<std::uint8_t> leader(n + 1, 0);
    leader[0] = 1;
    bool any = false;
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        const std::int64_t t = opt::jumpTarget(code, i);
        const Op op = code.code[i].opcode();
        any = any || op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::MulI || op == Op::AddI || op == Op::SubI || op == Op::UShr || op == Op::UShrI;
        if (t >= 0)
            leader[std::size_t(t)] = 1;
        if (t >= 0 || terminates(op))
            leader[opt::nextOf(code, i)] = 1;
    }
    for (const Handler& h : code.handlers)
        leader[h.target] = leader[h.start] = leader[h.end] = 1;
    if (!any)
        return out;
    std::vector<std::uint32_t> blockOf(n, kNo);
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i))
        if (leader[i]) {
            blockOf[i] = std::uint32_t(starts.size());
            starts.push_back(i);
        }
    const std::uint32_t nb = std::uint32_t(starts.size());
    starts.push_back(n);
    // Per register: `want` bits, and above them through how many sums of the block the low half is wanted.
    constexpr std::uint8_t kStep = 4;
    std::vector<std::uint8_t> in(std::size_t(nb) * nregs, 0), at(nregs), whole(nregs);
    std::vector<std::uint32_t> ins;
    // What handlers find is wanted whole: the code of a `try` is left as it is.
    auto guarded = [&](std::uint32_t i) {
        for (const Handler& h : code.handlers)
            if (i >= h.start && i < h.end)
                return true;
        return false;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t b = nb; b-- > 0;) {
            ins.clear();
            for (std::uint32_t i = starts[b]; i < starts[b + 1]; i = opt::nextOf(code, i))
                ins.push_back(i);
            std::fill(at.begin(), at.end(), 0);
            const std::uint32_t last = ins.back();
            auto from = [&](std::uint32_t t) {
                if (t < n)
                    for (std::uint32_t r = 0; r < nregs; ++r)
                        at[r] |= in[std::size_t(blockOf[t]) * nregs + r];
            };
            if (!terminates(code.code[last].opcode()))
                from(opt::nextOf(code, last));
            if (const std::int64_t t = opt::jumpTarget(code, last); t >= 0)
                from(std::uint32_t(t));
            const bool held = !code.handlers.empty() && guarded(starts[b]);
            // (Which registers hold a whole number below 2^32, no minus zero, before each instruction: made on the way down.)
            std::vector<std::uint8_t> sums(ins.size(), 0);  // 1: `b` is such a number, 2: `c`
            std::fill(whole.begin(), whole.end(), 0);
            for (std::size_t k = 0; k < ins.size(); ++k) {
                const Ins& x = code.code[ins[k]];
                const Op op = x.opcode();
                std::uint8_t w = 0;
                switch (op) {
                case Op::Mov: w = whole[x.b]; break;
                case Op::LoadInt: w = 1; break;
                case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr: case Op::BitAndI: case Op::BitOrI:
                case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::BitNot:
                    // (Of a BigInt a BigInt.)
                    w = !(ins[k] < code.prof.size() && (code.prof[ins[k]] & 8));
                    break;
                case Op::Add: case Op::Sub:
                    sums[k] = std::uint8_t((whole[x.b] ? 1 : 0) | (whole[x.c] ? 2 : 0));
                    w = sums[k] == 3 && whole[x.b] + whole[x.c] < 16 ? std::uint8_t(whole[x.b] + whole[x.c]) : 0;
                    break;
                default: break;
                }
                if (op == Op::Cache)
                    continue;
                if (known[ins[k]].ok)
                    for (std::uint16_t r : known[ins[k]].wr)
                        whole[r] = 0;
                else
                    std::fill(whole.begin(), whole.end(), 0);
                if (w)
                    whole[x.a] = w;
            }
            for (std::size_t k = ins.size(); k-- > 0;) {
                const std::uint32_t i = ins[k];
                const Ins& x = code.code[i];
                const Op op = x.opcode();
                const opt::Effects& e = known[i];
                if (!e.ok) {
                    std::fill(at.begin(), at.end(), std::uint8_t(want::All));
                    continue;
                }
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
                    sum(x.b, (sums[k] & 2) != 0);
                    sum(x.c, (sums[k] & 1) != 0);
                    break;
                case Op::Sub:
                    out[i] = r & want::All;
                    sum(x.b, (sums[k] & 2) != 0);
                    if (sums[k] & 2)
                        at[x.b] |= r & want::Zero;  // (minus zero less zero is minus zero)
                    sum(x.c, (sums[k] & 1) != 0);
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
                if (held)
                    std::fill(at.begin(), at.end(), std::uint8_t(want::All));
            }
            for (std::uint32_t r = 0; r < nregs; ++r) {
                const std::uint8_t v = std::uint8_t((at[r] & want::All) | (at[r] / kStep ? want::Exact : 0));
                std::uint8_t& had = in[std::size_t(b) * nregs + r];
                if ((v | had) != had) {
                    had |= v;
                    changed = true;
                }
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

std::vector<ssa::Bits> Front::liveAfter(std::uint32_t b) const
{
    const FBlock& bl = blocks[b];
    std::vector<ssa::Bits> out;
    std::vector<std::uint32_t> ins;
    for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code, i))
        ins.push_back(i);
    out.resize(ins.size());
    ssa::Bits live = bl.liveOut;
    for (std::size_t k = ins.size(); k-- > 0;) {
        out[k] = live;
        for (std::uint16_t r : eff[ins[k]].wr)
            ssa::bitClear(live, r);
        for (std::uint16_t r : eff[ins[k]].rd)
            ssa::bitSet(live, r);
        for (std::uint16_t r : held(ins[k]))
            ssa::bitSet(live, r);
    }
    return out;
}

Front buildFront(const CodeBlock& code, std::uint32_t root, const std::vector<std::uint8_t>& notes)
{
    Front f;
    f.code = &code;
    f.root = root;
    const std::uint32_t n = std::uint32_t(code.code.size());
    const std::uint32_t nregs = code.nregs;
    auto refuse = [&](const char* why, std::uint32_t at = kNo) {
        f.why = why;
        f.whyAt = at;
        return f;
    };
    if (n == 0 || n > 12000 || nregs == 0 || nregs > 1000)
        return refuse("size");
    if (code.flags & CodeBlock::kGenerator)
        return refuse("generator");
    const std::size_t words = (nregs + 63) / 64;

    // ---- bytecode blocks ----
    std::vector<std::uint8_t> leader(n + 1, 0), isIns(n + 1, 0);
    f.eff.resize(n);
    leader[0] = 1;
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        isIns[i] = 1;
        const std::uint32_t nx = opt::nextOf(code, i);
        const std::int64_t t = opt::jumpTarget(code, i);
        if (t >= 0) {
            if (t >= std::int64_t(n))
                return refuse("jump", i);
            leader[std::size_t(t)] = 1;
            leader[nx] = 1;
        } else if (terminates(code.code[i].opcode())) {
            leader[nx] = 1;
        }
    }
    struct BB { std::uint32_t start, end, last; };
    std::vector<BB> bbs;
    std::vector<std::uint32_t> bbOf(n, kNo);
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        if (leader[i])
            bbs.push_back({i, i, i});
        bbOf[i] = std::uint32_t(bbs.size() - 1);
        bbs.back().last = i;
        bbs.back().end = opt::nextOf(code, i);
    }
    Shape whole;
    whole.succs.resize(bbs.size());
    for (std::uint32_t b = 0; b < bbs.size(); ++b) {
        const std::uint32_t i = bbs[b].last;
        const Op op = code.code[i].opcode();
        const std::int64_t t = opt::jumpTarget(code, i);
        if (t >= 0 && !isIns[std::size_t(t)])
            return refuse("jump", i);
        if (!terminates(op)) {
            if (bbs[b].end >= n)
                return refuse("falls off", i);
            whole.succs[b].push_back(bbOf[bbs[b].end]);
        }
        if (t >= 0 && !ssa::guardExits(code, i))
            whole.succs[b].push_back(bbOf[std::size_t(t)]);
    }
    whole.analyze(0);
    if (!whole.reducible)
        return refuse("irreducible");
    const std::uint32_t rootBb = bbOf[root];
    if (rootBb == kNo || bbs[rootBb].start != root || whole.placeOf[rootBb] == kNo)
        return refuse("root");
    if (root != 0 && !whole.header[rootBb])
        return refuse("root is no loop");

    // ---- copies: (block, which): 2k the whole of loop k of the chain outward, 2k - 1 the rest of its turn ----
    std::vector<std::uint32_t> chain;
    if (root != 0)
        for (std::uint32_t h = rootBb; h != kNo; h = whole.outer[h])
            chain.push_back(h);
    const std::uint32_t nk = std::uint32_t(chain.size());  // (nk itself: the function around all loops)
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> made;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> copies;
    auto copyOf = [&](std::uint32_t b, std::uint32_t which) {
        auto [it, fresh] = made.emplace(std::make_pair(b, which), std::uint32_t(copies.size()));
        if (fresh)
            copies.emplace_back(b, which);
        return it->second;
    };
    auto within = [&](std::uint32_t b, std::uint32_t k) { return k >= nk || whole.inLoop(b, chain[k]); };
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
    Shape part;
    copyOf(rootBb, 0);
    std::size_t total = 0;
    std::vector<std::uint8_t> cold;
    std::vector<std::vector<std::uint32_t>> allSuccs;
    for (std::uint32_t c = 0; c < copies.size(); ++c) {
        const auto [b, which] = copies[c];
        total += bbs[b].end - bbs[b].start;
        if (total > 16000)
            return refuse("size");
        bool never = false;
        // (The way out that takes the place of such a block notes it at its first instruction.)
        if (!(bbs[b].start < notes.size() && (notes[bbs[b].start] & note::Ran)))
            for (std::uint32_t i = bbs[b].start; i < bbs[b].end && !never; i = opt::nextOf(code, i))
                never = neverRan(code, i);
        cold.push_back(never && b != rootBb);
        part.succs.emplace_back();
        if (!cold[c])
            for (std::uint32_t s : whole.succs[b])
                part.succs[c].push_back(goes(which, s));
    }

    // ---- effects, liveness (of the bytecode, whatever is compiled of it) ----
    for (std::uint32_t b = 0; b < bbs.size(); ++b) {
        if (whole.placeOf[b] == kNo)
            continue;
        for (std::uint32_t i = bbs[b].start; i < bbs[b].end; i = opt::nextOf(code, i)) {
            f.eff[i] = ssa::effects(code, i);
            const Op op = code.code[i].opcode();
            if (!f.eff[i].ok || ssa::stops(op) || ((op == Op::EnvGet || op == Op::EnvHas) && !code.evalScopes.empty()))
                return refuse("op", i);
            for (std::uint16_t r : f.eff[i].rd)
                if (r >= nregs)
                    return refuse("register", i);
            for (std::uint16_t r : f.eff[i].wr)
                if (r >= nregs)
                    return refuse("register", i);
        }
    }
    f.heldSets.emplace_back();
    if (!code.handlers.empty()) {
        std::vector<std::uint64_t> live;
        std::size_t w = 0;
        if (!opt::liveBefore(code, ssa::effects, live, w))
            return refuse("handlers");
        f.heldAt.assign(n, 0);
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
            auto [it, fresh] = sets.emplace(regs, std::uint32_t(f.heldSets.size()));
            if (fresh)
                f.heldSets.push_back(regs);
            f.heldAt[i] = it->second;
        }
    }
    // (The blocks no way here leads to run after a way out.)
    for (std::uint32_t b = 0; b < bbs.size(); ++b)
        if (whole.placeOf[b] == kNo)
            for (std::uint32_t i = bbs[b].start; i < bbs[b].end; i = opt::nextOf(code, i))
                f.eff[i] = ssa::effects(code, i);
    f.wants = wantsOf(code, f.eff);
    std::vector<ssa::Bits> bbIn(bbs.size(), ssa::Bits(words, 0)), bbOut = bbIn;
    {
        std::vector<ssa::Bits> use = bbIn, def = bbIn;
        for (std::uint32_t b = 0; b < bbs.size(); ++b)
            if (whole.placeOf[b] != kNo)
                for (std::uint32_t i = bbs[b].start; i < bbs[b].end; i = opt::nextOf(code, i)) {
                    for (std::uint16_t r : f.eff[i].rd)
                        if (!ssa::bitTest(def[b], r))
                            ssa::bitSet(use[b], r);
                    for (std::uint16_t r : f.held(i))
                        if (!ssa::bitTest(def[b], r))
                            ssa::bitSet(use[b], r);
                    for (std::uint16_t r : f.eff[i].wr)
                        ssa::bitSet(def[b], r);
                }
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t p = whole.order.size(); p-- > 0;) {
                const std::uint32_t b = whole.order[p];
                ssa::Bits out(words, 0), in(words, 0);
                for (std::uint32_t s : whole.succs[b])
                    for (std::size_t k = 0; k < words; ++k)
                        out[k] |= bbIn[s][k];
                for (std::size_t k = 0; k < words; ++k)
                    in[k] = use[b][k] | (out[k] & ~def[b][k]);
                if (in != bbIn[b] || out != bbOut[b]) {
                    bbIn[b] = std::move(in);
                    bbOut[b] = std::move(out);
                    changed = true;
                }
            }
        }
    }

    // ---- the blocks of the code: the copies, one before all, one before each loop, one on each edge that needs its own ----
    part.analyze(0);
    if (!part.reducible)
        return refuse("irreducible");
    struct Mid { std::uint32_t from, slot, to; };  // a block on an edge
    std::vector<FBlock>& bl = f.blocks;
    const std::uint32_t np = std::uint32_t(part.order.size());
    std::vector<std::uint32_t> newOf(copies.size(), kNo), preOf(copies.size(), kNo);
    // Placed in order, with the blocks of edges before their target (a loop's) or after their source.
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> midOf;  // (from, slot) -> block
    auto add = [&]() {
        bl.emplace_back();
        return std::uint32_t(bl.size() - 1);
    };
    add();  // the root's own: what the frame or the caller hands over
    for (std::uint32_t p = 0; p < np; ++p) {
        const std::uint32_t c = part.order[p];
        if (part.header[c])
            preOf[c] = add();
        newOf[c] = add();
        FBlock& b = bl.back();
        const BB& s = bbs[copies[c].first];
        b.start = s.start;
        b.end = s.end;
        b.last = s.last;
        b.cold = cold[c] != 0;
        b.header = part.header[c] != 0;
        for (std::uint32_t k = 0; k < part.succs[c].size() && part.succs[c].size() > 1; ++k) {
            const std::uint32_t t = part.succs[c][k];
            const bool back = part.placeOf[t] <= p;
            if (back || part.preds[t].size() > 1)
                midOf[{c, k}] = add();
        }
    }
    auto link = [&](std::uint32_t a, std::uint32_t b) {
        bl[a].succs.push_back(b);
        bl[b].preds.push_back(a);
    };
    link(0, preOf[0] != kNo ? preOf[0] : newOf[0]);
    for (std::uint32_t p = 0; p < np; ++p) {
        const std::uint32_t c = part.order[p];
        if (preOf[c] != kNo) {
            link(preOf[c], newOf[c]);
            bl[preOf[c]].start = bl[preOf[c]].end = bl[newOf[c]].start;
        }
        for (std::uint32_t k = 0; k < part.succs[c].size(); ++k) {
            const std::uint32_t t = part.succs[c][k];
            const bool back = part.placeOf[t] <= p;
            const std::uint32_t to = part.header[t] && !back ? preOf[t] : newOf[t];
            const auto m = midOf.find({c, k});
            if (m == midOf.end()) {
                link(newOf[c], to);
            } else {
                bl[m->second].start = bl[m->second].end = bl[newOf[t]].start;  // (`to` may be a block before a loop, not placed yet)
                link(newOf[c], m->second);
                link(m->second, to);
            }
        }
    }
    bl[0].start = bl[0].end = root;
    // Dominators, loops and depths of these.
    {
        Shape s;
        for (const FBlock& b : bl)
            s.succs.push_back(b.succs);
        s.analyze(0);
        if (!s.reducible || s.order.size() != bl.size())
            return refuse("shape");
        // Their order as the analysis gives it.
        std::vector<FBlock> sorted(bl.size());
        for (std::uint32_t b = 0; b < bl.size(); ++b) {
            FBlock& t = sorted[s.placeOf[b]];
            t = std::move(bl[b]);
            for (std::uint32_t& x : t.preds)
                x = s.placeOf[x];
            for (std::uint32_t& x : t.succs)
                x = s.placeOf[x];
            t.idom = b == 0 ? kNo : s.placeOf[s.idom[b]];
            t.loop = s.loop[b] == kNo ? kNo : s.placeOf[s.loop[b]];
            t.depth = s.depth[b];
            t.header = s.header[b] != 0;
        }
        bl = std::move(sorted);
    }
    for (FBlock& b : bl) {
        const std::uint32_t s = bbOf[b.start];
        b.liveIn = bbIn[s];
        b.liveOut = b.last == kNo ? bbIn[s] : bbOut[s];
    }

    // ---- values ----
    std::vector<ssa::Bits> writes(bl.size(), ssa::Bits(words, 0));  // per head: what its loop writes
    for (const FBlock& b : bl)
        if (!b.cold)
            for (std::uint32_t h = b.loop; h != kNo;) {
                for (std::uint32_t i = b.start; i < b.end; i = opt::nextOf(code, i))
                    for (std::uint16_t r : f.eff[i].wr)
                        ssa::bitSet(writes[h], r);
                // (the loop around: that of the block before the head)
                h = bl[bl[h].idom].loop;
            }
    for (std::uint32_t r = 0; r < nregs; ++r) {
        FVal v;
        v.kind = FVal::Entry;
        v.reg = std::uint16_t(r);
        f.vals.push_back(v);
    }
    const std::uint32_t firstLocal = 1u + code.nparams + ((code.flags & CodeBlock::kNeedsArgs) ? 1u : 0u);
    if (root == 0)
        for (std::uint32_t r = firstLocal; r < nregs; ++r)
            f.vals[r].kind = FVal::Undef;
    // An instruction in several copies has a value in each: `defOf` names the first of the block being walked.
    auto newPhi = [&](std::uint32_t b, std::uint32_t r) {
        FVal v;
        v.kind = FVal::Phi;
        v.reg = std::uint16_t(r);
        v.at = b;
        f.vals.push_back(v);
        bl[b].phis.push_back(Id(f.vals.size() - 1));
        return Id(f.vals.size() - 1);
    };
    f.defOf.assign(n, kNo);
    for (std::uint32_t b = 0; b < bl.size(); ++b) {
        FBlock& k = bl[b];
        k.nameIn.assign(nregs, kNo);
        if (b == 0) {
            for (std::uint32_t r = 0; r < nregs; ++r)
                if (ssa::bitTest(k.liveIn, r))
                    k.nameIn[r] = r;
            k.nameOut = k.nameIn;
            continue;
        }
        for (std::uint32_t r = 0; r < nregs; ++r) {
            if (!ssa::bitTest(k.liveIn, r))
                continue;
            if (k.header && ssa::bitTest(writes[b], r)) {
                k.nameIn[r] = newPhi(b, r);
                continue;
            }
            Id one = kNo;
            bool many = false;
            for (std::uint32_t p : k.preds) {
                if (p >= b)
                    continue;
                const Id v = bl[p].nameOut[r];
                if (v == kNo) {
                    static thread_local char why[120];
                    std::snprintf(why, sizeof why, "no value: r%u at B%u @%u from B%u @%u last %d cold %d %d", r, b, k.start, p, bl[p].start, int(bl[p].last), int(bl[p].cold), int(k.cold));
                    return refuse(why, k.start);
                }
                if (one == kNo)
                    one = v;
                else if (v != one)
                    many = true;
            }
            k.nameIn[r] = many ? newPhi(b, r) : one;
        }
        k.nameOut = k.nameIn;
        if (k.cold)
            continue;
        k.defs = Id(f.vals.size());
        for (std::uint32_t i = k.start; i < k.end; i = opt::nextOf(code, i)) {
            if (code.code[i].opcode() == Op::Mov) {
                k.nameOut[code.code[i].a] = k.nameOut[code.code[i].b];
                continue;
            }
            for (std::uint16_t r : f.eff[i].wr) {
                FVal v;
                v.kind = FVal::Def;
                v.reg = r;
                v.at = i;
                f.vals.push_back(v);
                k.nameOut[r] = Id(f.vals.size() - 1);
            }
        }
    }
    for (std::uint32_t b = 0; b < bl.size(); ++b)
        for (Id v : bl[b].phis)
            for (std::uint32_t p : bl[b].preds) {
                const Id in = bl[p].nameOut[f.vals[v].reg];
                if (in == kNo)
                    return refuse("no phi input", bl[b].start);
                f.vals[v].in.push_back(in);
            }
    for (bool changed = true; changed;) {
        changed = false;
        for (FBlock& b : bl)
            for (Id v : b.phis) {
                if (f.vals[v].alias != kNo)
                    continue;
                Id one = kNo;
                bool many = false;
                for (Id in : f.vals[v].in) {
                    const Id u = f.real(in);
                    if (u == v)
                        continue;
                    if (one == kNo)
                        one = u;
                    else if (u != one)
                        many = true;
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
