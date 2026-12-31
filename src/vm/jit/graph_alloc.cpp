// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Registers for the graph tier (graph.hpp): a linear scan over the live ranges of its values (C. Wimmer and M. Franz, "Linear
// Scan Register Allocation on SSA Form"). A range is split where its register is wanted for something nearer; a value that
// is ever out of a register is stored once, where it is made, so giving up its register costs nothing. A constant is made
// again instead, and a value a frame register holds for as long as it lives is read from there.
//
// Four positions to a node: 0 before it (moves), 1 its inputs are read, 2 its result is written (3 for one that calls), and
// a register it writes besides is taken from 0 (`Wants::early`) or from 2 (`Wants::late`).

#include "graph.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <queue>

#include "sys/vm.hpp"

namespace script {
namespace internal {
namespace vm {
namespace graph {

/// Pieces that no job has, for all threads. They come from blocks of one huge page each: a compile writes to a megabyte or
/// two that it has only just taken, and the faults of that many small pages cost as much as a pass does.
struct Arena::Pool
{
    static constexpr std::size_t kBlock = std::size_t(2) << 20;
    static constexpr std::size_t kKept = 1;  ///< blocks that stay when nothing is compiled
    static constexpr std::size_t kPieces = kBlock / kPiece;
    struct Block
    {
        char* base;
        Piece* free;
        std::size_t idle;  ///< pieces on `free`
    };
    std::mutex lock;
    std::vector<Block> blocks;

    Piece* take()
    {
        std::lock_guard<std::mutex> guard(lock);
        // The first block that has a piece, so that the last ones come to be idle.
        auto b = std::find_if(blocks.begin(), blocks.end(), [](const Block& x) { return x.free; });
        if (b == blocks.end()) {
            blocks.reserve(blocks.size() + 1);
            char* const base = static_cast<char*>(sys::vmMapAligned(kBlock, kBlock).base);
            sys::vmAdviseHuge(base, kBlock);
            Block made{base, nullptr, kPieces};
            for (std::size_t at = kBlock; at; at -= kPiece)
                made.free = ::new (base + at - kPiece) Piece{made.free};
            blocks.push_back(made);
            b = blocks.end() - 1;
        }
        --b->idle;
        return std::exchange(b->free, b->free->next);
    }
    void give(Piece* list) noexcept
    {
        std::lock_guard<std::mutex> guard(lock);
        while (list) {
            Piece* const p = std::exchange(list, list->next);
            char* const base = reinterpret_cast<char*>(reinterpret_cast<std::uintptr_t>(p) & ~std::uintptr_t(kBlock - 1));
            const auto b = std::find_if(blocks.begin(), blocks.end(), [base](const Block& x) { return x.base == base; });
            p->next = std::exchange(b->free, p);
            if (++b->idle == kPieces && blocks.size() > kKept) {
                sys::vmUnmap(base, kBlock);
                blocks.erase(b);
            }
        }
    }
};

Arena::Pool& Arena::pool()
{
    static Pool* const p = new Pool;  // never destroyed: a helper may still be at a job
    return *p;
}

Arena::~Arena()
{
    if (taken_)
        pool().give(taken_);
}

void Arena::more(std::size_t bytes)
{
#if defined(__SANITIZE_ADDRESS__)
    constexpr bool own = true;  // (for the sanitizer to watch)
#else
    const bool own = bytes > kPiece - sizeof(Piece);
#endif
    if (own) {
        const std::size_t size = std::max(bytes, kPiece);
        large_.emplace_back(new char[size]);
        at_ = large_.back().get();
        end_ = at_ + size;
        return;
    }
    Piece* const p = pool().take();
    p->next = std::exchange(taken_, p);
    at_ = reinterpret_cast<char*>(p + 1);
    end_ = reinterpret_cast<char*>(p) + kPiece;
}

namespace {

bool isConst(NOp op) { return op == NOp::KTag || op == NOp::KI32 || op == NOp::KF64 || op == NOp::KPtr; }

struct Range { std::uint32_t from, to; };
struct Use { std::uint32_t pos; bool reg; bool again = false; };  // `again`: a loop wants it in its next round

struct Interval
{
    Id v = kNo;
    List<Range> ranges;  // in order
    List<Use> uses;      // in order
    Loc loc = kNowhere;
    bool first = false;         // starts where the value is made
    std::uint32_t from() const { return ranges.front().from; }
    std::uint32_t to() const { return ranges.back().to; }
    std::uint32_t asked = 0, next = 0;  // of `covers`: the last place, and the first range that ends after it
    bool covers(std::uint32_t p)
    {
        if (p < asked)  // (the places come in order, almost always)
            next = 0;
        asked = p;
        while (next < ranges.size() && ranges[next].to <= p)
            ++next;
        return next < ranges.size() && ranges[next].from <= p;
    }
    std::uint32_t nextReg(std::uint32_t p) const
    {
        for (const Use& u : uses)
            if (u.reg && u.pos >= p)
                return u.pos;
        return kNo;
    }
    /// The same, the end of a loop that goes on with it counted.
    std::uint32_t nextWant(std::uint32_t p) const
    {
        for (const Use& u : uses)
            if ((u.reg || u.again) && u.pos >= p)
                return u.pos;
        return kNo;
    }
};

std::uint32_t meets(const List<Range>& a, const List<Range>& b)
{
    std::size_t i = 0, k = 0;
    if (!a.empty() && b.size() > 16) {  // (a machine register's: one per call)
        k = std::size_t(std::upper_bound(b.begin(), b.end(), a.front().from, [](std::uint32_t p, const Range& r) { return p < r.to; }) - b.begin());
    }
    while (i < a.size() && k < b.size()) {
        const std::uint32_t f = std::max(a[i].from, b[k].from);
        if (f < std::min(a[i].to, b[k].to))
            return f;
        if (a[i].to <= b[k].to)
            ++i;
        else
            ++k;
    }
    return kNo;
}

struct Scan
{
    Graph& g;
    WantsFn wantsOf;
    std::uint64_t registers;
    Allocation out;
    List<std::uint32_t> blockFrom, blockTo, live;  // positions; `live`: the blocks that are there, in order
    List<List<Id>> liveIn;
    /// Where the nodes themselves take registers, for each set of registers that are taken at the same places (most: at calls).
    struct Fixed
    {
        std::uint64_t regs;
        List<Range> ranges;
    };
    List<Fixed> fixed;
    List<Interval> all;
    List<Loc> home;     // per value: where it is stored when it has no register
    List<std::uint8_t> stored;  // per value: it needs that
    List<Wants> wants;

    bool constant(Id v) const { return isConst(g.nodes[v].op); }
    bool dbl(Id v) const { return inFloats(g.nodes[v].rep); }
    std::uint64_t classOf(Id v) const { return registers & (dbl(v) ? 0xFFFFFFFF00000000ull : 0xFFFFFFFFull); }

    /// A constant that some node wants in a register is made before the outermost loop around its uses that calls nothing.
    void placeConstants()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        auto dom = [&](std::uint32_t a, std::uint32_t b) {
            while (a != b) {
                if (a > b)
                    a = g.blocks[a].idom;
                else
                    b = g.blocks[b].idom;
            }
            return a;
        };
        List<std::uint8_t> calls(nb, 0);  // per head: the loop runs something
        for (std::uint32_t b = 0; b < nb; ++b)
            for (Id v : g.blocks[b].code)
                if (g.flags(v) & nf::Call)
                    for (std::uint32_t h = g.blocks[b].loop; h != kNo; h = g.blocks[g.blocks[h].idom].loop)
                        calls[h] = 1;
        Map<std::pair<std::uint8_t, std::uint64_t>, Id> one;
        List<Id> same(g.nodes.size(), kNo);  // per constant: the one of `one`
        struct Use { Id node; int k; std::uint32_t block; };
        List<std::uint32_t> at(g.nodes.size(), kNo);  // per constant: its place in `uses`
        List<std::pair<Id, List<Use>>> uses;
        for (std::uint32_t b = 0; b < nb; ++b) {
            for (Id v : g.blocks[b].code) {
                Node& n = g.nodes[v];
                if (n.op == NOp::Phi || isConst(n.op))
                    continue;
                std::uint32_t regIn = 0, some = 0;
                for (int k = 0; k < 4; ++k)
                    some |= std::uint32_t(n.in[k] != kNo && constant(n.in[k])) << k;
                if (some)
                    regIn = wantsOf(g, n).regIn;
                for (int k = 0; k < 4; ++k) {
                    if (!(some >> k & 1))
                        continue;
                    Id& v1 = same[n.in[k]];
                    if (v1 == kNo)
                        v1 = one.emplace(std::make_pair(std::uint8_t(g.nodes[n.in[k]].op), g.nodes[n.in[k]].imm), n.in[k]).first->second;
                    n.in[k] = v1;
                    if (!(regIn >> k & 1))
                        continue;
                    if (at[v1] == kNo) {
                        at[v1] = std::uint32_t(uses.size());
                        uses.push_back({v1, {}});
                    }
                    uses[at[v1]].second.push_back({v, k, b});
                }
            }
        }
        for (GBlock& b : g.blocks)
            b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) { return constant(v); }), b.code.end());
        List<List<Id>> put(nb);
        for (std::size_t i = 0; i < uses.size(); ++i) {
            const Id v = uses[i].first;
            List<Use> of = std::move(uses[i].second);
            std::uint32_t b = of[0].block;
            for (const Use& u : of)
                b = dom(b, u.block);
            const auto hoists = [&] { return g.blocks[b].loop != kNo && !calls[g.blocks[b].loop]; };
            if (!hoists() && std::none_of(of.begin(), of.end(), [&](const Use& u) { return u.block == b; })) {
                // (Several ways on from there want it, perhaps none of those that run: each makes its own.)
                const auto way = [&](std::uint32_t x) {
                    while (g.blocks[x].idom != b)
                        x = g.blocks[x].idom;
                    return x;
                };
                const std::uint32_t first = way(of[0].block);
                const auto rest = std::stable_partition(of.begin(), of.end(), [&](const Use& u) { return way(u.block) == first; });
                const Id copy = Id(g.nodes.size());
                g.nodes.push_back(Node(g.nodes[v]));
                for (auto u = rest; u != of.end(); ++u)
                    g.nodes[u->node].in[u->k] = copy;
                uses.push_back({copy, List<Use>(rest, of.end())});
                of.erase(rest, of.end());
                uses[i--].second = std::move(of);
                continue;
            }
            bool moved = false;
            for (; hoists(); moved = true)
                b = g.blocks[g.blocks[b].loop].idom;
            g.nodes[v].block = b;
            g.nodes[v].uses = moved;
            put[b].push_back(v);
        }
        for (std::uint32_t b = 0; b < nb; ++b) {
            List<Id>& code = g.blocks[b].code;
            for (Id v : put[b]) {
                std::size_t place = code.size() - 1;
                if (!g.nodes[v].uses) {  // right before its first use here, when there is one
                    place = 0;
                    while (place + 1 < code.size()) {
                        const Node& n = g.nodes[code[place]];
                        if (n.op != NOp::Phi && (n.in[0] == v || n.in[1] == v || n.in[2] == v || n.in[3] == v))
                            break;
                        ++place;
                    }
                }
                code.insert(code.begin() + std::ptrdiff_t(place), v);
            }
        }
    }

    /// The frame register that holds a value for as long as anything runs here, if one does.
    void homes()
    {
        const std::uint32_t nr = g.code->nregs;
        List<Id> holds(nr, kNo);  // kNo: nothing yet; else the one value stored there
        List<std::uint8_t> bad(nr, 0);
        std::uint32_t wipes = nr;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                const Node& n = g.nodes[v];
                if (n.op == NOp::Param) {
                    if (holds[n.aux] != kNo && holds[n.aux] != v)
                        bad[n.aux] = 1;
                    holds[n.aux] = v;
                } else if (n.op == NOp::StFrame) {
                    // (A store after the value is made is not where it is read from on every way: a parameter's place only.)
                    if (holds[n.aux] != n.in[0])
                        bad[n.aux] = 1;
                } else if (n.op == NOp::LdFrame) {
                    bad[n.aux] = 1;
                } else if (runsCode(n.op)) {
                    const CallFrame& c = g.calls[n.aux];
                    wipes = std::min(wipes, c.wipes);
                    for (std::uint16_t r : c.writes)
                        bad[r] = 1;
                } else if (writesFrame(n.op)) {
                    g.eachState(n, [&](std::uint16_t r, Id x) {
                        if (r != kSlotReg && holds[r] != x)
                            bad[r] = 1;
                    });
                }
            }
        for (std::uint32_t r = 0; r < nr && r < wipes; ++r)
            if (!bad[r] && holds[r] != kNo && g.nodes[holds[r]].op == NOp::Param)
                home[holds[r]] = kFrameLoc - Loc(r);
    }

    void number()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        blockFrom.assign(nb, 0);
        blockTo.assign(nb, 0);
        out.placeOf.assign(g.nodes.size(), kNo);
        for (std::uint32_t b = 0; b < nb; ++b) {
            if (g.blocks[b].gone)
                continue;
            live.push_back(b);
            blockFrom[b] = std::uint32_t(4 * out.order.size());
            for (Id v : g.blocks[b].code) {
                out.placeOf[v] = std::uint32_t(out.order.size());
                out.order.push_back(v);
            }
            blockTo[b] = std::uint32_t(4 * out.order.size());
        }
    }

    // Ranges, last first while they are made.
    List<List<Range>> back;
    List<List<Use>> backUses;
    void addRange(Id v, std::uint32_t from, std::uint32_t to)
    {
        List<Range>& r = back[v];
        if (!r.empty() && r.back().from <= from && r.back().to >= to)
            return;
        while (!r.empty() && r.back().from <= to) {
            to = std::max(to, r.back().to);
            from = std::min(from, r.back().from);
            r.pop_back();
        }
        r.push_back({from, to});
    }
    void ranges()
    {
        const std::size_t nn = g.nodes.size();
        back.resize(nn);
        backUses.resize(nn);
        liveIn.resize(g.blocks.size());
        List<std::uint32_t> mark(nn, kNo), inThere(nn, kNo), stateMet(g.states.size(), kNo);
        // The last block of each loop, in layout order.
        loopEnd.assign(g.blocks.size(), 0);
        for (std::uint32_t b : live)
            for (std::uint32_t s : g.blocks[b].succs)
                if (s <= b)
                    loopEnd[s] = std::max(loopEnd[s], b);
        for (std::uint32_t b : live)  // (a loop's blocks are together: to the last one in it)
            for (std::uint32_t h = g.blocks[b].loop; h != kNo; h = g.blocks[g.blocks[h].idom].loop)
                loopEnd[h] = std::max(loopEnd[h], b);
        for (std::size_t lk = live.size(); lk-- > 0;) {
            const std::uint32_t b = live[lk];
            const GBlock& bl = g.blocks[b];
            List<Id> now;
            auto add = [&](Id v) {
                if (mark[v] != b) {
                    mark[v] = b;
                    now.push_back(v);
                }
            };
            for (std::uint32_t s : bl.succs) {
                for (Id v : liveIn[s])
                    add(v);
                const std::size_t k = std::size_t(std::find(g.blocks[s].preds.begin(), g.blocks[s].preds.end(), b) - g.blocks[s].preds.begin());
                for (Id p : g.blocks[s].code) {
                    if (g.nodes[p].op != NOp::Phi)
                        break;
                    if (const Id v = g.lists[g.nodes[p].ext][k]; !constant(v))
                        add(v);
                }
            }
            for (Id v : now)
                addRange(v, blockFrom[b], blockTo[b]);
            for (std::size_t k = bl.code.size(); k-- > 0;) {
                const Id v = bl.code[k];
                const Node& n = g.nodes[v];
                const std::uint32_t pos = 4 * out.placeOf[v];
                if (n.op == NOp::Phi) {
                    if (!back[v].empty() && back[v].back().from <= pos + 4)
                        back[v].back().from = blockFrom[b];
                    else
                        back[v].push_back({blockFrom[b], pos + 4});
                    mark[v] = kNo;
                    continue;
                }
                const Wants& w = wants[out.placeOf[v]];
                if (n.rep != Rep::None) {
                    const std::uint32_t def = w.outEarly ? pos : (n.op == NOp::Generic || (g.flags(v) & nf::Call) || w.late) ? pos + 3 : pos + 2;
                    if (!back[v].empty() && back[v].back().from <= def)
                        back[v].back().from = def;
                    else
                        back[v].push_back({def, pos + 4});
                    backUses[v].push_back({def, true});
                    mark[v] = kNo;
                }
                auto use = [&](Id x, bool reg, std::uint32_t to) {
                    if (g.nodes[x].rep == Rep::None)
                        return;
                    if (constant(x) && !reg)
                        return;  // made where it is wanted
                    addRange(x, blockFrom[b], to);
                    if (reg)  // (nothing asks for the others)
                        backUses[x].push_back({pos + 1, reg});
                    add(x);
                };
                // (A state that a node further down in the block has too: all it names lives from the block's start to there.)
                if (n.state != kNo && stateMet[n.state] != b) {
                    stateMet[n.state] = b;
                    g.eachState(n, [&](std::uint16_t, Id x) {
                        const bool own = w.stateLate && x == n.in[0] && (n.op == NOp::AddIO || n.op == NOp::SubIO) && (n.flag & kFImm);
                        use(x, false, pos + (w.stateLate && !own ? 4 : 2));
                    }, [&](Id x) { return mark[x] == b; });  // (from the block's start to a node further down already)
                }
                if (n.ext != kNo)
                    for (Id x : g.lists[n.ext])
                        if (x != kNo)
                            use(x, false, pos + 2);
                for (int i = 0; i < 4; ++i)
                    if (n.in[i] != kNo)
                        use(n.in[i], (w.regIn >> i & 1) != 0, pos + 2);
            }
            for (Id v : now)
                if (mark[v] == b)
                    liveIn[b].push_back(v);
            if (bl.header) {
                const std::uint32_t end = blockTo[loopEnd[b]];
                for (Id v : liveIn[b]) {
                    addRange(v, blockFrom[b], end);
                    bool in = false;
                    for (std::size_t k = backUses[v].size(); !in && k-- > 0 && backUses[v][k].pos < end;)
                        in = backUses[v][k].reg;
                    if (in)
                        backUses[v].push_back({end - 1, false, true});
                }
                // (Live in every block of the loop, those after its last use there too.)
                for (std::size_t k = lk + 1; k < live.size() && live[k] <= loopEnd[b]; ++k) {
                    List<Id>& in = liveIn[live[k]];
                    for (Id v : in)
                        inThere[v] = live[k];
                    for (Id v : liveIn[b])
                        if (inThere[v] != live[k])
                            in.push_back(v);
                }
            }
        }
        fixed.push_back({registers, {}});
        for (const Wants& w : wants)
            for (const std::uint64_t m : {w.early, w.late})
                for (std::size_t k = m ? fixed.size() : 0; k-- > 0;)
                    if (const std::uint64_t in = fixed[k].regs & m; in && in != fixed[k].regs) {
                        fixed[k].regs &= ~m;
                        fixed.push_back({in, {}});
                    }
        for (std::size_t k = 0; k < out.order.size(); ++k) {
            const Wants& w = wants[k];
            const std::uint32_t pos = std::uint32_t(4 * k);
            for (std::uint64_t left = (w.early | w.late) & registers; left;) {
                const std::size_t s = std::size_t(std::find_if(fixed.begin(), fixed.end(), [&](const Fixed& f) { return f.regs & left; }) - fixed.begin());
                left &= ~fixed[s].regs;
                const bool e = w.early & fixed[s].regs, l = w.late & fixed[s].regs;
                fixed[s].ranges.push_back({e ? pos : pos + 2, l ? pos + 3 : pos + 2});
            }
        }
        // What a loop makes for its next round is wanted at the round's end. (Rather than it, something the loop only reads goes:
        // that is stored once, and no round waits for the memory of the one before.)
        for (std::uint32_t h : live) {
            if (!g.blocks[h].header)
                continue;
            const std::uint32_t head = blockFrom[h], end = blockTo[loopEnd[h]];
            for (Id p : g.blocks[h].code) {
                if (g.nodes[p].op != NOp::Phi)
                    break;
                if (std::none_of(backUses[p].begin(), backUses[p].end(), [&](const Use& u) { return u.reg && u.pos < end; }))
                    continue;
                for (std::size_t k = 0; k < g.blocks[h].preds.size(); ++k) {
                    const std::uint32_t from = g.blocks[h].preds[k];
                    const Id x = g.lists[g.nodes[p].ext][k];
                    if (blockFrom[from] >= head && x != p && !constant(x) && 4 * out.placeOf[x] >= head)
                        backUses[x].push_back({blockTo[from] - 2, false, true});
                }
            }
        }
        for (Id v = 0; v < nn; ++v) {
            if (back[v].empty())
                continue;
            Interval i;
            i.v = v;
            i.first = true;
            i.ranges.assign(back[v].rbegin(), back[v].rend());
            i.uses.assign(backUses[v].rbegin(), backUses[v].rend());
            const auto before = [](const Use& a, const Use& b2) { return a.pos < b2.pos; };
            if (!std::is_sorted(i.uses.begin(), i.uses.end(), before))
                std::stable_sort(i.uses.begin(), i.uses.end(), before);
            all.push_back(std::move(i));
        }
    }

    std::uint32_t blockAt(std::uint32_t pos) const
    {
        std::size_t lo = 0, hi = live.size();
        while (hi - lo > 1) {
            const std::size_t mid = (lo + hi) / 2;
            if (blockFrom[live[mid]] <= pos)
                lo = mid;
            else
                hi = mid;
        }
        return live[lo];
    }
    /// Where in (lo, hi] a range is best cut: before the node at `hi`, or at the start of a block in fewer loops.
    std::uint32_t cutAt(std::uint32_t lo, std::uint32_t hi) const
    {
        hi &= ~3u;
        if (hi <= lo)
            return hi;
        const std::uint32_t bh = blockAt(hi), bl = blockAt(lo);
        if (bl == bh)
            return hi;
        std::uint32_t best = hi, depth = g.blocks[bh].depth;
        for (std::uint32_t b = bh;;) {
            if (blockFrom[b] <= lo)
                break;
            if (g.blocks[b].depth < depth) {
                depth = g.blocks[b].depth;
                // (The end of that block: as late as it can be there.)
                best = blockTo[b] - 4 > lo ? blockTo[b] - 4 : blockFrom[b];
            } else if (b == bh && depth == 0) {
                break;
            }
            const std::size_t at = std::size_t(std::lower_bound(live.begin(), live.end(), b) - live.begin());
            if (at == 0)
                break;
            b = live[at - 1];
        }
        return best;
    }

    struct Later
    {
        const List<Interval>* all;
        bool operator()(std::uint32_t a, std::uint32_t b) const
        {
            const std::uint32_t x = (*all)[a].from(), y = (*all)[b].from();
            return x != y ? x > y : a > b;
        }
    };
    List<std::uint32_t> queue;  // a heap of intervals, the first start on top
    List<std::uint32_t> active, inactive;
    void push(std::uint32_t i)
    {
        queue.push_back(i);
        std::push_heap(queue.begin(), queue.end(), Later{&all});
    }
    /// Interval `i` cut at `pos`: the rest, a new one, not queued.
    std::uint32_t split(std::uint32_t i, std::uint32_t pos)
    {
        Interval rest;
        Interval& a = all[i];
        rest.v = a.v;
        List<Range> keep;
        for (const Range& r : a.ranges) {
            if (r.to <= pos)
                keep.push_back(r);
            else if (r.from >= pos)
                rest.ranges.push_back(r);
            else {
                keep.push_back({r.from, pos});
                rest.ranges.push_back({pos, r.to});
            }
        }
        List<Use> uses;
        for (const Use& u : a.uses)
            (u.pos < pos ? uses : rest.uses).push_back(u);
        a.ranges = std::move(keep);
        a.uses = std::move(uses);
        all.push_back(std::move(rest));
        return std::uint32_t(all.size() - 1);
    }
    /// Interval `i` has no register from its start on: until shortly before the next node that wants it in one.
    void toMemory(std::uint32_t i)
    {
        const std::uint32_t from = all[i].from();
        std::uint32_t use = all[i].nextReg(from + (all[i].first ? 1 : 0));
        if (use != kNo) {
            const std::uint32_t cut = cutAt(from, use);
            if (cut <= from) {
                out.why = "a node wants more registers than there are";
                return;
            }
            const std::uint32_t rest = split(i, std::max(cut, all[i].ranges.front().from + 1));
            if (!all[rest].ranges.empty())
                push(rest);
        }
        all[i].loc = kNowhere;
        if (!constant(all[i].v))
            stored[all[i].v] = 1;
    }

    /// Interval `i` loses its register at its end. Where it came into a loop in it and nothing of the loop wanted it there, it
    /// was in memory from the loop's head on: the end of the loop does not bring it back for each round.
    void leaveEarly(std::uint32_t i)
    {
        const std::uint32_t end = all[i].to();
        std::uint32_t before = end;
        for (std::uint32_t h = g.blocks[blockAt(end - 1)].loop; h != kNo; h = g.blocks[g.blocks[h].idom].loop) {
            if (all[i].from() >= blockFrom[h] || all[i].nextReg(blockFrom[h]) != kNo)
                break;
            before = blockFrom[h];
        }
        if (before != end)
            if (const std::uint32_t rest = split(i, before); !all[rest].ranges.empty())
                toMemory(rest);
    }

    Loc hintOf(const Interval& i) const
    {
        const Node& n = g.nodes[i.v];
        if (i.first && n.op != NOp::Phi) {
            const Wants& w = wants[out.placeOf[i.v]];
            if (w.out != kNowhere)
                return w.out;
        }
        if (hint[i.v] != kNowhere)
            return hint[i.v];
        return kNowhere;
    }
    List<Loc> hint;
    List<List<std::uint32_t>> asked;  // per register: where values are made that would like to be there, for a loop's next round

    void walk()
    {
        for (std::uint32_t i = 0; i < all.size(); ++i)
            queue.push_back(i);
        std::make_heap(queue.begin(), queue.end(), Later{&all});
        std::size_t steps = 0;
        while (!queue.empty() && !out.why) {
            if (++steps > 200000) {
                out.why = "too much to allocate";
                return;
            }
            std::pop_heap(queue.begin(), queue.end(), Later{&all});
            const std::uint32_t cur = queue.back();
            queue.pop_back();
            const std::uint32_t pos = all[cur].from();
            for (std::size_t k = 0; k < active.size();) {
                Interval& a = all[active[k]];
                if (a.to() <= pos) {
                    active[k] = active.back();
                    active.pop_back();
                } else if (!a.covers(pos)) {
                    inactive.push_back(active[k]);
                    active[k] = active.back();
                    active.pop_back();
                } else {
                    ++k;
                }
            }
            for (std::size_t k = 0; k < inactive.size();) {
                Interval& a = all[inactive[k]];
                if (a.to() <= pos) {
                    inactive[k] = inactive.back();
                    inactive.pop_back();
                } else if (a.covers(pos)) {
                    active.push_back(inactive[k]);
                    inactive[k] = inactive.back();
                    inactive.pop_back();
                } else {
                    ++k;
                }
            }
            // A piece that starts inside a node (after a call took its register) has none until something wants it.
            const bool midNode = !all[cur].first && (pos & 3);
            const bool wanted = all[cur].nextReg(pos) != kNo;
            if (midNode || (!wanted && !all[cur].first)) {
                toMemory(cur);
                continue;
            }
            if (!wanted && all[cur].first && g.nodes[all[cur].v].op == NOp::Phi) {
                // (A phi only ways out look at: in memory from the start, when registers are short; else as any other.)
            }
            if (free(cur))
                continue;
            blocked(cur);
        }
    }

    void take(std::uint32_t cur, int r)
    {
        all[cur].loc = r;
        out.used |= 1ull << r;
        active.push_back(cur);
        const Id v = all[cur].v;
        if (hint[v] == kNowhere)
            hint[v] = r;
        // What a phi takes in, and what takes this in, would like to be there too.
        const Node& n = g.nodes[v];
        if (n.op == NOp::Phi && all[cur].first)
            for (Id x : g.lists[n.ext])
                if (hint[x] == kNowhere) {
                    hint[x] = r;
                    if (!constant(x) && 4 * out.placeOf[x] + 2 > all[cur].from())
                        asked[std::size_t(r)].push_back(4 * out.placeOf[x] + 2);
                }
        for (Id p : phisOf[v])
            if (hint[p] == kNowhere)
                hint[p] = r;
    }
    List<List<Id>> phisOf;
    List<std::uint32_t> loopEnd{};  // per head: the last block of its loop

    bool free(std::uint32_t cur)
    {
        const std::uint64_t cls = classOf(all[cur].v);
        std::uint32_t until[64];
        for (int r = 0; r < 64; ++r)
            until[r] = cls >> r & 1 ? kNo : 0;
        for (std::uint32_t a : active)
            until[all[a].loc] = 0;
        for (std::uint32_t a : inactive)
            if (until[all[a].loc])
                until[all[a].loc] = std::min(until[all[a].loc], meets(all[cur].ranges, all[a].ranges));
        for (const Fixed& f : fixed) {
            std::uint32_t at = 0;
            for (std::uint64_t m = f.regs & cls; m; m &= m - 1)
                if (const int r = __builtin_ctzll(m); until[r]) {
                    if (!at)
                        at = meets(all[cur].ranges, f.ranges);
                    until[r] = std::min(until[r], at);
                }
        }
        const std::uint32_t from = all[cur].from(), to = all[cur].to();
        int best = -1;
        if (const Loc h = hintOf(all[cur]); isReg(h) && (cls >> h & 1) && until[h] >= to)
            best = h;
        if (best < 0) {
            // One that is free to the end and wanted by nothing soon; else the one free longest.
            auto later = [&](int r) {
                return until[r] >= to && std::any_of(asked[std::size_t(r)].begin(), asked[std::size_t(r)].end(), [&](std::uint32_t p) { return p > from && p < to; });
            };
            for (std::uint64_t m = cls; m; m &= m - 1) {
                const int r = __builtin_ctzll(m);
                if (best < 0)
                    best = r;
                else if (until[best] >= to && until[r] >= to) {
                    // (the one whose freedom ends first leaves the others for longer ranges)
                    if (const bool a = later(r), b = later(best); a != b ? b : until[r] < until[best])
                        best = r;
                } else if (until[r] > until[best])
                    best = r;
            }
        }
        if (best < 0 || until[best] <= from + (all[cur].first ? 1 : 0))
            return false;
        if (until[best] < to) {
            // The register is another's from there on.
            if (all[cur].nextReg(from) == kNo || all[cur].nextReg(from) >= until[best])
                if (!all[cur].first)
                    return false;
            std::uint32_t cut = until[best];
            if ((cut & 3) == 0 || (cut & 3) == 1)
                cut = std::max(cutAt(from, cut), from + 1);
            const std::uint32_t rest = split(cur, cut);
            if (!all[rest].ranges.empty())
                push(rest);
            leaveEarly(cur);
        }
        take(cur, best);
        return true;
    }

    void blocked(std::uint32_t cur)
    {
        const std::uint64_t cls = classOf(all[cur].v);
        const std::uint32_t from = all[cur].from();
        std::uint32_t use[64], block[64];
        for (int r = 0; r < 64; ++r)
            use[r] = block[r] = cls >> r & 1 ? kNo : 0;
        auto note = [&](std::uint32_t a) {
            const Loc r = all[a].loc;
            use[r] = std::min(use[r], all[a].nextWant(from));
            // (One made or wanted at this very place cannot go.)
            for (const Use& u : all[a].uses)
                if (u.reg && (u.pos >> 2) == (from >> 2) && u.pos >= (from & ~3u))
                    use[r] = 0;
        };
        for (std::uint32_t a : active)
            note(a);
        for (std::uint32_t a : inactive)
            if (cls >> all[a].loc & 1 && meets(all[cur].ranges, all[a].ranges) != kNo)
                note(a);
        for (const Fixed& f : fixed)
            if (f.regs & cls) {
                const std::uint32_t at = meets(all[cur].ranges, f.ranges);
                for (std::uint64_t m = f.regs & cls; m; m &= m - 1) {
                    const int r = __builtin_ctzll(m);
                    block[r] = at;
                    use[r] = std::min(use[r], at);
                }
            }
        int best = -1;
        for (int r = 0; r < 64; ++r)
            if ((cls >> r & 1) && (best < 0 || use[r] > use[best]))
                best = r;
        const std::uint32_t after = from + (all[cur].first ? 1 : 0), mine = all[cur].nextReg(after) == kNo ? kNo : all[cur].nextWant(after);
        const bool must = all[cur].nextReg(from) != kNo && (all[cur].nextReg(from) >> 2) == (from >> 2);
        if (!must && (best < 0 || mine == kNo || use[best] <= mine)) {
            toMemory(cur);
            return;
        }
        // (What a call gives is there as the call ends: it may go to memory before the next node.)
        if (best < 0 || use[best] <= from + ((from & 3) != 3)) {
            out.why = "a node wants more registers than there are";
            return;
        }
        // The others leave `best` here.
        for (std::size_t k = 0; k < active.size();) {
            const std::uint32_t a = active[k];
            if (all[a].loc != best) {
                ++k;
                continue;
            }
            active[k] = active.back();
            active.pop_back();
            if (from == all[a].from()) {
                toMemory(a);  // (it has just come, and is wanted by nothing here)
                continue;
            }
            // One that the loop here does not want has left before the loop: it is not brought back for each round.
            std::uint32_t before = from;
            for (std::uint32_t h = g.blocks[blockAt(from)].loop; h != kNo; h = g.blocks[g.blocks[h].idom].loop) {
                const std::uint32_t head = blockFrom[h], next = all[a].nextReg(head);
                if (all[a].from() >= head || (next != kNo && next < blockTo[loopEnd[h]]))
                    break;
                before = head;
            }
            const std::uint32_t rest = split(a, before);
            if (before != from && !all[rest].ranges.empty()) {
                toMemory(rest);
                continue;
            }
            if (!all[rest].ranges.empty())
                push(rest);
            leaveEarly(a);
        }
        for (std::size_t k = 0; k < inactive.size();) {
            const std::uint32_t a = inactive[k];
            if (all[a].loc != best || meets(all[cur].ranges, all[a].ranges) == kNo) {
                ++k;
                continue;
            }
            inactive[k] = inactive.back();
            inactive.pop_back();
            // It is in a hole now: the register goes from the hole on.
            const std::uint32_t rest = split(a, from);
            if (!all[rest].ranges.empty())
                push(rest);
        }
        if (block[best] < all[cur].to()) {
            std::uint32_t cut = block[best];
            if ((cut & 3) <= 1)
                cut = std::max(cutAt(from, cut), from + 1);
            const std::uint32_t rest = split(cur, cut);
            if (!all[rest].ranges.empty())
                push(rest);
            leaveEarly(cur);
        }
        take(cur, best);
    }

    void finish()
    {
        const std::size_t nn = g.nodes.size();
        // Places on the stack: one is free again when its value is dead.
        List<std::pair<std::uint32_t, std::uint32_t>> span(nn, {kNo, 0});
        for (const Interval& i : all)
            if (!i.ranges.empty()) {
                span[i.v].first = std::min(span[i.v].first, i.from());
                span[i.v].second = std::max(span[i.v].second, i.to());
            }
        List<Id> need;
        for (Id v = 0; v < nn; ++v)
            if (stored[v] && home[v] == kNowhere)
                need.push_back(v);
        std::sort(need.begin(), need.end(), [&](Id a, Id b) { return span[a].first != span[b].first ? span[a].first < span[b].first : a < b; });
        List<std::uint32_t> freeAt;  // per slot: until when it is taken
        for (Id v : need) {
            std::size_t s = 0;
            while (s < freeAt.size() && freeAt[s] > span[v].first)
                ++s;
            if (s == freeAt.size())
                freeAt.push_back(0);
            freeAt[s] = span[v].second;
            home[v] = -1 - Loc(s);
            out.spill[v] = home[v];
        }
        out.slots = std::uint32_t(freeAt.size());
        out.pieces.resize(nn);
        for (const Interval& i : all) {
            const Loc l = isReg(i.loc) ? i.loc : constant(i.v) ? kNowhere : home[i.v];
            for (const Range& r : i.ranges)
                out.pieces[i.v].push_back({r.from, r.to, l});
        }
        for (auto& p : out.pieces)
            std::sort(p.begin(), p.end(), [](const Allocation::Piece& a, const Allocation::Piece& b) { return a.from < b.from; });
        // Moves where a value changes its place inside a block.
        out.before.resize(out.order.size());
        List<std::uint8_t> starts(out.order.size() + 1, 0);
        for (std::uint32_t b : live)
            starts[blockFrom[b] / 4] = 1;
        for (Id v = 0; v < nn; ++v)
            for (std::size_t k = 1; k < out.pieces[v].size(); ++k) {
                const Allocation::Piece &a = out.pieces[v][k - 1], &b = out.pieces[v][k];
                if (a.to != b.from || a.loc == b.loc || !isReg(b.loc))
                    continue;
                if (b.from & 3) {
                    out.why = "a move inside a node";
                    return;
                }
                if (!starts[b.from / 4])
                    out.before[b.from / 4].push_back({a.loc, b.loc, v});
            }
        // And from block to block.
        out.atStart.resize(g.blocks.size());
        out.atEnd.resize(g.blocks.size());
        for (std::uint32_t b : live)
            for (std::uint32_t s : g.blocks[b].succs) {
                List<Move> moves;
                for (Id v : liveIn[s]) {
                    if (out.pieces[v].size() == 1)
                        continue;  // (in one place all its life)
                    const Loc from = out.at(v, blockTo[b] - 1), to = out.at(v, blockFrom[s]);
                    if (from != to && isReg(to))
                        moves.push_back({from, to, v});
                }
                const std::size_t k = std::size_t(std::find(g.blocks[s].preds.begin(), g.blocks[s].preds.end(), b) - g.blocks[s].preds.begin());
                for (Id p : g.blocks[s].code) {
                    if (g.nodes[p].op != NOp::Phi)
                        break;
                    const Id v = g.lists[g.nodes[p].ext][k];
                    const Loc from = constant(v) ? kNowhere : out.at(v, blockTo[b] - 1), to = out.out(p);
                    if (from != to)
                        moves.push_back({from, to, v});
                }
                if (moves.empty())
                    continue;
                if (g.blocks[b].succs.size() == 1)
                    out.atEnd[b] = std::move(moves);
                else if (g.blocks[s].preds.size() == 1)
                    out.atStart[s] = std::move(moves);
                else {
                    static thread_local char why[80];
                    std::snprintf(why, sizeof why, "an edge with no block of its own: B%u to B%u", b, s);
                    out.why = why;
                }
            }
        // The registers that live on over a node with a call out of line.
        out.across.assign(out.order.size(), 0);
        List<std::uint32_t> cold;
        for (std::uint32_t k = 0; k < out.order.size(); ++k)
            if (g.flags(out.order[k]) & (nf::Cold | nf::CCall))
                cold.push_back(k);
        if (!cold.empty())
            for (Id v = 0; v < nn; ++v)
                for (const Allocation::Piece& p : out.pieces[v])
                    if (isReg(p.loc))
                        for (auto it = std::lower_bound(cold.begin(), cold.end(), p.from / 4); it != cold.end() && 4 * *it + 2 < p.to; ++it)
                            if (p.from <= 4 * *it + 1)
                                out.across[*it] |= 1ull << p.loc;
    }

    void run()
    {
        placeConstants();
        number();
        wants.resize(out.order.size());
        for (std::size_t k = 0; k < out.order.size(); ++k)
            wants[k] = wantsOf(g, g.nodes[out.order[k]]);
        ranges();
        home.assign(g.nodes.size(), kNowhere);
        stored.assign(g.nodes.size(), 0);
        hint.assign(g.nodes.size(), kNowhere);
        phisOf.resize(g.nodes.size());
        for (std::uint32_t b : live)
            for (Id p : g.blocks[b].code) {
                const Node& n = g.nodes[p];
                if (n.op == NOp::Phi)
                    for (Id x : g.lists[n.ext])
                        phisOf[x].push_back(p);
                else if (n.op == NOp::UnboxNum && dbl(n.in[0]))
                    phisOf[n.in[0]].push_back(p);  // (it is the same double)
            }
        homes();
        out.spill.assign(g.nodes.size(), kNowhere);
        walk();
        if (!out.why)
            finish();
    }
};

}  // namespace

Allocation allocate(Graph& g, WantsFn wants, std::uint64_t registers)
{
    Scan s{g, wants, registers, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    s.asked.resize(64);
    s.run();
    return std::move(s.out);
}

const char* verify(const Graph& g, const Allocation& a, WantsFn wants)
{
    static thread_local char why[160];
    struct In { std::uint32_t from, to; Id v; };
    Map<Loc, List<In>> at;
    for (Id v = 0; v < a.pieces.size(); ++v)
        for (const Allocation::Piece& p : a.pieces[v])
            if (p.loc != kNowhere && p.loc > kFrameLoc)
                at[p.loc].push_back({p.from, p.to, v});
    for (auto& [loc, l] : at) {
        std::sort(l.begin(), l.end(), [](const In& x, const In& y) { return x.from < y.from; });
        std::uint32_t to = 0;
        Id who = kNo;
        for (const In& x : l) {
            if (x.from < to && x.v != who) {
                std::snprintf(why, sizeof why, "v%u and v%u both in %d at %u.%u (v%u)", who, x.v, loc, x.from / 4, x.from & 3, a.order[x.from / 4]);
                return why;
            }
            if (x.to > to) {
                to = x.to;
                who = x.v;
            }
        }
    }
    for (std::uint32_t k = 0; k < a.order.size(); ++k) {
        const Wants w = wants(g, g.nodes[a.order[k]]);
        for (int r = 0; r < 64; ++r) {
            const bool e = w.early >> r & 1, l = w.late >> r & 1;
            if (!e && !l)
                continue;
            const std::uint32_t from = 4 * k + (e ? 0 : 2), to = 4 * k + (l ? 3 : 2);
            if (auto it = at.find(r); it != at.end())
                for (const In& x : it->second)
                    if (x.from < to && from < x.to) {
                        std::snprintf(why, sizeof why, "v%u in %d (%u.%u to %u.%u) over v%u", x.v, r, x.from / 4, x.from & 3, x.to / 4, x.to & 3, a.order[k]);
                        return why;
                    }
        }
    }
    return nullptr;
}

}  // namespace graph
}  // namespace vm
}  // namespace internal
}  // namespace script
