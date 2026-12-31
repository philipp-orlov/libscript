// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The graph tier's elements near each other (graph.hpp): the fields of a record in a typed array (`HEAP32[p + 12 >> 2]`), and
// `a[i - 1]`, `a[i]`, `a[i + 1]`, are places a known number of elements from one that they share.

#include "graph.hpp"
#include "script/internal/vm/object.hpp"

namespace script {
namespace internal {
namespace vm {
namespace graph {
namespace {

/// Whether block `a` is on every way to block `b` (`Pass::shape` has set the numbers).
bool dominates(const Graph& g, std::uint32_t a, std::uint32_t b) noexcept
{
    return g.blocks[b].domAt - g.blocks[a].domAt < g.blocks[a].domSize;
}
bool isPlace(NOp op) noexcept
{
    return op == NOp::LdTyped || op == NOp::StTyped || op == NOp::LdElem || op == NOp::LdElemF || op == NOp::StElemI || op == NOp::StElemF;
}

}  // namespace

bool nearIndexes(Graph& g)
{
    // `p + c` needs no overflow check where it is only an index, and `p + c >> s` is `(p >> s) + (c >> s)` where the one or the
    // other is an index: a sum that is lost at 32 bits leaves both past the end of an array this short.
    constexpr std::int64_t kNear = 1 << 24, kBytes = std::int64_t(1) << 30;
    struct Base
    {
        Id of;
        std::uint32_t shift;
        Id v;
    };
    struct Index
    {
        Id was, now;
        std::uint32_t from;  ///< a block that a check of it is in
    };
    List<Base> bases;
    List<Index> known;
    const auto find = [&](Id was, std::uint32_t b) {
        for (std::size_t k = known.size(), left = 64; k-- > 0 && left--;)
            if (known[k].was == was && dominates(g, known[k].from, b))
                return known[k].now;
        return kNo;
    };
    // The nodes that something but an element wants: as the number it is.
    List<std::uint8_t> other(g.nodes.size(), 0);
    const auto shortLength = [&](Id len, std::uint32_t s) {
        return g.nodes[len].op == NOp::KI32 && (std::int64_t(std::int32_t(g.nodes[len].imm)) << s) <= kBytes;
    };
    for (const GBlock& b : g.blocks)
        for (Id v : b.code) {
            const Node& n = g.nodes[v];
            const Id index = n.op == NOp::CkBound && shortLength(n.in[1], 0) ? n.in[0] : n.op == NOp::LdTyped || n.op == NOp::StTyped ? n.in[1] : kNo;
            g.eachIn(n, [&](Id x) { other[x] |= x != index; });
        }
    const auto isSum = [&](const Node& n) {
        return (n.op == NOp::AddI || n.op == NOp::SubI || n.op == NOp::AddIO || n.op == NOp::SubIO) && (n.flag & kFImm);
    };
    bool any = false;
    List<Id> out;
    for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
        if (g.blocks[b].gone)
            continue;
        out.clear();
        for (const Id v : g.blocks[b].code) {
            const Node n = g.nodes[v];
            if (n.op == NOp::ShrI && (n.flag & kFImm))
                bases.push_back({n.in[0], std::uint32_t(n.imm & 31), v});
            if ((n.op == NOp::LdTyped || n.op == NOp::StTyped) && n.in[1] != kNo)
                if (const Id now = find(n.in[1], b); now != kNo)
                    g.nodes[v].in[1] = now;
            const Node* const i = n.op == NOp::CkBound && !other[n.in[0]] ? &g.nodes[n.in[0]] : nullptr;
            const std::uint32_t s = i && i->op == NOp::ShrI && (i->flag & kFImm) ? i->imm & 31 : 0;
            if (!i || !shortLength(n.in[1], s) || (!s && i->op != NOp::AddIO && i->op != NOp::SubIO)) {
                out.push_back(v);
                continue;
            }
            Id now = find(n.in[0], b), p = s ? i->in[0] : n.in[0];
            std::int64_t c = 0, far = 0;
            for (const Node* x = &g.nodes[p]; now == kNo && isSum(*x); x = &g.nodes[p]) {
                const std::int64_t by = std::int32_t(x->imm);
                far += std::abs(by);
                if (far > kNear)
                    break;
                c += x->op == NOp::SubI || x->op == NOp::SubIO ? -by : by;
                p = x->in[0];
            }
            if (now == kNo && c && !(c & ((1 << s) - 1))) {
                Id base = s ? kNo : p;
                for (std::size_t k = bases.size(), left = 64; k-- > 0 && left-- && base == kNo;)
                    if (bases[k].of == p && bases[k].shift == s && dominates(g, g.nodes[bases[k].v].block, b))
                        base = bases[k].v;
                const auto make = [&](NOp op, Id x, std::uint32_t imm, std::uint8_t flag) {
                    Node m;
                    m.op = op;
                    m.rep = Rep::I32;
                    m.type = ty::Int;
                    m.flag = std::uint8_t(kFImm | flag);
                    m.bc = n.bc;
                    m.block = b;
                    m.in[0] = x;
                    m.imm = imm;
                    g.nodes.push_back(m);
                    out.push_back(Id(g.nodes.size() - 1));
                    return out.back();
                };
                if (base == kNo) {
                    base = make(NOp::ShrI, p, s, 0);
                    bases.push_back({p, s, base});
                }
                now = make(NOp::AddI, base, std::uint32_t(std::int32_t(c >> s)), s ? kFExact : kFIndex);
                known.push_back({n.in[0], now, b});
                any = true;
            }
            if (now != kNo)
                g.nodes[v].in[0] = now;
            out.push_back(v);
        }
        g.blocks[b].code = out;
    }
    return any;
}

void addresses(Graph& g)
{
    struct Group
    {
        Id data, base;
        std::uint32_t shift, block;
        std::uint32_t saved;  ///< the sums it takes the place of
        Id first, made;
    };
    // The uses of each index that are not places.
    List<std::uint8_t> other(g.nodes.size(), 0);
    const auto placed = [&](const Node& n) { return isPlace(n.op) && !(n.flag & kFImm) && n.in[1] != kNo; };
    for (const GBlock& b : g.blocks)
        for (Id v : b.code) {
            const Node& n = g.nodes[v];
            const Id index = placed(n) ? n.in[1] : kNo;
            g.eachIn(n, [&](Id x) { other[x] |= x != index; });
        }
    const auto shiftOf = [](const Node& n) -> std::uint32_t {
        return n.op == NOp::LdTyped || n.op == NOp::StTyped ? std::uint32_t(__builtin_ctz(kElemSize[n.aux])) : 3;
    };
    List<Group> groups;
    List<std::pair<Id, std::uint32_t>> in;  // a place, and its group
    List<std::uint8_t> counted(g.nodes.size(), 0);
    for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
        if (g.blocks[b].gone)
            continue;
        for (Id v : g.blocks[b].code) {
            const Node& n = g.nodes[v];
            if (!placed(n))
                continue;
            const Node& i = g.nodes[n.in[1]];
            const bool sum = i.op == NOp::AddI && (i.flag & kFImm) && (i.flag & (kFExact | kFIndex));
            const Id base = sum ? i.in[0] : n.in[1];
            if (g.nodes[base].op == NOp::KI32)
                continue;
            const std::uint32_t s = shiftOf(n);
            std::size_t k = groups.size();
            bool found = false;
            for (int left = 64; k-- > 0 && left--;)
                if (groups[k].data == n.in[0] && groups[k].base == base && groups[k].shift == s && g.blocks[groups[k].block].loop == g.blocks[b].loop &&
                    dominates(g, groups[k].block, b)) {
                    found = true;
                    break;
                }
            if (!found) {
                k = groups.size();
                groups.push_back({n.in[0], base, s, b, 0, v, kNo});
            }
            in.emplace_back(v, std::uint32_t(k));
            if (sum && !other[n.in[1]] && !counted[n.in[1]]) {
                counted[n.in[1]] = 1;
                ++groups[k].saved;
            }
        }
    }
    for (const auto& [v, k] : in) {
        Group& p = groups[k];
        if (p.saved < 2)
            continue;
        if (p.made == kNo) {
            Node m;
            m.op = NOp::Address;
            m.rep = Rep::Ptr;
            m.bc = g.nodes[v].bc;
            m.block = p.block;
            m.in[0] = p.data;
            m.in[1] = p.base;
            m.aux = p.shift;
            g.nodes.push_back(m);
            p.made = Id(g.nodes.size() - 1);
            auto& code = g.blocks[p.block].code;
            code.insert(std::find(code.begin(), code.end(), p.first), p.made);
        }
        Node& n = g.nodes[v];
        const Node& i = g.nodes[n.in[1]];
        n.imm = n.in[1] == p.base ? 0 : i.imm;
        n.flag |= kFImm;
        n.in[0] = p.made;
        n.in[1] = kNo;
    }
}

}  // namespace graph
}  // namespace vm
}  // namespace internal
}  // namespace script
