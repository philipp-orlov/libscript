// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The graph tier's sums of int32s (graph.hpp): which of them need no overflow check, and in which order a loop makes them.

#include "graph.hpp"

namespace script {
namespace internal {
namespace vm {
namespace graph {
namespace {

bool isSum(NOp op) noexcept
{
    return op == NOp::AddI || op == NOp::SubI || op == NOp::AddIO || op == NOp::SubIO;
}
bool isChecked(NOp op) noexcept
{
    return op == NOp::AddIO || op == NOp::SubIO;
}
bool isLess(NOp op) noexcept
{
    return op == NOp::SubI || op == NOp::SubIO;
}

/// The sums of a loop, each with the parts that were ready last added last. A round that waits for a value of the round before
/// then does with it only what it must: `(late + a) + b` is `(a + b) + late`.
class Order
{
public:
    Order(Graph& graph, const std::vector<std::uint8_t>& notes) : g(graph), notes_(notes) {}

    void run()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        List<std::uint8_t> outer(nb, 0);  // a head with a loop in its loop
        for (std::uint32_t h = 0; h < nb; ++h)
            if (g.blocks[h].header && !g.blocks[h].gone && g.blocks[h].idom != kNo)
                if (const std::uint32_t o = g.blocks[g.blocks[h].idom].loop; o != kNo)
                    outer[o] = 1;
        for (std::uint32_t h = 0; h < nb; ++h)
            if (g.blocks[h].header && !g.blocks[h].gone && !outer[h])
                loop(h);
        for (auto& r : g.regs)
            if (!unmade(r.second) && r.second < sum_.size() && sum_[r.second] != kNo)
                r.second = sum_[r.second];
    }

private:
    struct Part
    {
        Id v;
        bool less;         ///< taken away
        std::uint32_t at;  ///< when it is ready
    };
    static constexpr std::size_t kMostSums = 14;  ///< in a tree
    static constexpr std::uint32_t kSlow =
        3;  ///< cycles more from round to round: what waits for the round before

    Graph& g;
    const std::vector<std::uint8_t>& notes_;
    List<std::uint32_t> at_,
        before_;  ///< per node: when it is ready in the last round looked at, and in the one before
    List<std::uint32_t> uses_;  ///< per node: its uses by nodes
    List<std::uint8_t>
        held_;        ///< per node: an object that ways out make has it, or a block's way out
    List<Id> sum_;    ///< per node no longer made: the `Sum` for the ways out
    List<Id> inner_;  ///< the sums in the tree in hand below its root
    List<Part> parts_;

    static std::uint32_t cyclesOf(const Node& n)
    {
        switch (n.op) {
            case NOp::MulI:
            case NOp::MulIO: return 2;
            case NOp::DivIO:
            case NOp::ModIO: return 8;
            case NOp::KI32:
            case NOp::KTag:
            case NOp::KPtr:
            case NOp::KF64:
            case NOp::Phi:
            case NOp::UntagI32:
            case NOp::Proof: return 0;
            default:
                return (kOps[std::size_t(n.op)].flags & nf::Load) && n.rep != Rep::None ? 4 : 1;
        }
    }

    void loop(std::uint32_t h)
    {
        List<std::uint32_t> body;
        bool some = false;
        for (std::uint32_t b = h; b < g.blocks.size(); ++b)
            if (!g.blocks[b].gone && g.blocks[b].loop == h) {
                body.push_back(b);
                for (Id v : g.blocks[b].code)
                    some = some || isSum(g.nodes[v].op);
            }
        if (!some)
            return;
        // Four rounds, as if nothing but the values they hand on held them up.
        at_.assign(g.nodes.size(), 0);
        List<std::pair<Id, std::uint32_t>> next;
        for (int round = 0; round < 4; ++round) {
            before_ = at_;
            next.clear();
            for (Id p : g.blocks[h].code) {
                if (g.nodes[p].op != NOp::Phi)
                    break;
                std::uint32_t t = 0;
                for (std::size_t k = 0; k < g.blocks[h].preds.size(); ++k)
                    if (g.blocks[h].preds[k] >= h)
                        t = std::max(t, before_[g.lists[g.nodes[p].ext][k]]);
                next.push_back({p, t});
            }
            for (const auto& [p, t] : next)
                at_[p] = t;
            for (std::uint32_t b : body)
                for (Id v : g.blocks[b].code) {
                    const Node& n = g.nodes[v];
                    if (b == h && n.op == NOp::Phi)
                        continue;
                    std::uint32_t t = 0;
                    g.eachIn(n, [&](Id x) { t = std::max(t, at_[x]); });
                    at_[v] = t + cyclesOf(n);
                }
        }
        if (uses_.empty()) {
            uses_.assign(g.nodes.size(), 0);
            held_.assign(g.nodes.size(), 0);
            sum_.assign(g.nodes.size(), kNo);
            for (const GBlock& b : g.blocks) {
                for (Id v : b.code) {
                    g.eachIn(g.nodes[v], [&](Id x) { ++uses_[x]; });
                    g.eachState(g.nodes[v],
                                [&](std::uint16_t r, Id x) { held_[x] |= r == kSlotReg; });
                }
                if (b.state != kNo && !b.gone)
                    for (std::uint32_t k = g.states[b.state].first, e = k + g.states[b.state].count;
                         k < e; ++k)
                        if (!unmade(g.regs[k].second))
                            held_[g.regs[k].second] = 1;
            }
        }
        const Id known = Id(at_.size());  // (nodes made here have no times)
        for (std::uint32_t b : body) {
            List<std::uint8_t> done(known, 0);
            for (std::size_t k = g.blocks[b].code.size(); k-- > 0;) {
                const Id v = g.blocks[b].code[k];
                if (v < known && !done[v] && isSum(g.nodes[v].op)) {
                    order(b, k);
                    for (Id x : inner_)
                        done[x] = 1;
                }
            }
        }
    }

    /// Whether the sum `x` may be a part of the tree of the sum `n`: only that wants it. (One that wraps is no part of one that does not.)
    bool within(Id x, const Node& n, bool checked) const
    {
        const Node& m = g.nodes[x];
        return isSum(m.op) &&
               (checked ? isChecked(m.op) || (m.flag & kFExact) : !isChecked(m.op)) &&
               m.block == n.block && uses_[x] == 1 && !held_[x] && inner_.size() < kMostSums;
    }
    /// The parts of the sum `v`. `made`: of one in a tree made anew, else of a root.
    void gather(Id v, bool less, bool checked, bool made, std::int64_t& constant)
    {
        const Node n = g.nodes[v];
        const auto part = [&](Id x, bool minus) {
            const Node& m = g.nodes[x];
            if (m.op == NOp::KI32) {
                constant +=
                    minus ? -std::int64_t(std::int32_t(m.imm)) : std::int64_t(std::int32_t(m.imm));
                return;
            }
            if (made ? x < sum_.size() && sum_[x] != kNo : within(x, n, checked)) {
                inner_.push_back(x);
                gather(x, minus, checked, made, constant);
                return;
            }
            parts_.push_back({x, minus, x < at_.size() ? at_[x] : 0});
        };
        part(n.in[0], less);
        if (n.flag & kFImm)
            constant += less != isLess(n.op) ? -std::int64_t(std::int32_t(n.imm))
                                             : std::int64_t(std::int32_t(n.imm));
        else
            part(n.in[1], less != isLess(n.op));
    }

    void order(std::uint32_t b, std::size_t k)
    {
        const Id root = g.blocks[b].code[k];
        const bool checked = isChecked(g.nodes[root].op);
        const std::uint32_t bc = g.nodes[root].bc;
        inner_.clear();
        parts_.clear();
        std::int64_t constant = 0;
        gather(root, false, checked, false, constant);
        if (parts_.size() + (constant != 0) < 3 || parts_.size() < 2 ||
            constant != std::int32_t(constant))
            return;
        // Worth it where a part waits for the round before.
        const auto slow = [&](const Part& p) {
            return p.v < at_.size() && at_[p.v] >= before_[p.v] + kSlow;
        };
        if (std::none_of(parts_.begin(), parts_.end(), slow) ||
            std::all_of(parts_.begin(), parts_.end(), [](const Part& p) { return p.less; }))
            return;
        const std::uint32_t state = g.nodes[root].state;
        if (checked) {
            std::size_t checks = 1;
            for (Id x : inner_)
                checks += isChecked(g.nodes[x].op);
            // (An order that failed is not tried again.)
            if (parts_.size() + (constant != 0) - 1 > checks + 1 ||
                (bc < notes_.size() && (notes_[bc] & note::Other)))
                return;
        }
        // The two that are ready first are added, until one is left.
        struct Step
        {
            Part x, y;
        };
        List<Step> steps;
        List<Part> left = parts_;
        const auto first = [&](bool plus) {
            std::size_t m = left.size();
            for (std::size_t j = 0; j < left.size(); ++j)
                if ((!plus || !left[j].less) && (m == left.size() || left[j].at < left[m].at))
                    m = j;
            const Part p = left[m];
            left.erase(left.begin() + std::ptrdiff_t(m));
            return p;
        };
        constexpr Id kMade = 0x80000000u;  // (the value of a step)
        if (constant) {
            const Part x = first(true);
            steps.push_back({x, {kNo, false, 0}});
            left.push_back({kMade, false, x.at + 1});
        }
        while (left.size() > 1) {
            Part x = first(false), y = first(false);
            if (x.less && !y.less)
                std::swap(x, y);
            const std::uint32_t at = std::max(x.at, y.at) + 1;
            left.push_back({kMade + Id(steps.size()), x.less && y.less, at});
            steps.push_back({x, y});
        }
        if (left[0].at >= at_[root])
            return;
        List<Id> made;
        for (std::size_t j = 0; j < steps.size(); ++j) {
            const auto id = [&](const Part& p) {
                return p.v != kNo && p.v >= kMade ? made[p.v - kMade] : p.v;
            };
            Node n;
            const Step& s = steps[j];
            const bool minus = s.y.less && !s.x.less;
            n.op = checked ? minus ? NOp::SubIO : NOp::AddIO : minus ? NOp::SubI : NOp::AddI;
            n.rep = Rep::I32;
            n.type = ty::Int;
            n.bc = bc;
            n.block = b;
            n.state = state;
            n.in[0] = id(s.x);
            n.in[1] = id(s.y);
            n.flag = checked ? kFOrdered : 0;
            if (s.y.v == kNo) {
                n.imm = std::uint32_t(std::int32_t(constant));
                n.flag |= kFImm;
            }
            if (j + 1 == steps.size()) {
                g.nodes[root] = n;
                break;
            }
            g.nodes.push_back(n);
            made.push_back(Id(g.nodes.size() - 1));
        }
        auto& code = g.blocks[b].code;
        code.insert(code.begin() + std::ptrdiff_t(k), made.begin(), made.end());
        // A way out that has one of the sums makes it.
        const List<Id> gone = inner_;
        for (Id x : gone)
            sum_[x] = x;
        for (Id x : gone) {
            inner_.clear();
            parts_.clear();
            constant = 0;
            gather(x, false, checked, true, constant);
            Node n;
            n.op = NOp::Sum;
            n.rep = Rep::I32;
            n.type = ty::Int;
            n.cond = !checked;
            n.imm = std::uint64_t(constant);
            n.ext = std::uint32_t(g.lists.size());
            g.lists.emplace_back();
            for (const Part& p : parts_) {
                n.aux |= std::uint32_t(p.less) << g.lists.back().size();
                g.lists.back().push_back(p.v);
            }
            g.nodes.push_back(n);
            sum_[x] = Id(g.nodes.size() - 1);
        }
        inner_ = gone;
    }
};

}  // namespace

void lowSums(Graph& g)
{
    // Per node: its uses take its low 32 bits only, through how many sums at most; `kWhole`: something wants the number.
    constexpr std::uint8_t kWhole = 0xFF, kMost = 8;
    List<std::uint8_t> how(g.nodes.size(), 0);
    bool some = false;
    for (const GBlock& b : g.blocks) {
        for (Id v : b.code) {
            some = some || isChecked(g.nodes[v].op);
            if (g.nodes[v].op == NOp::Phi)  // (which may come before what it names)
                g.eachIn(g.nodes[v], [&](Id x) { how[x] = kWhole; });
            g.eachState(g.nodes[v], [&](std::uint16_t, Id x) { how[x] = kWhole; });
        }
        if (b.state != kNo && !b.gone)
            for (std::uint32_t k = g.states[b.state].first, e = k + g.states[b.state].count; k < e;
                 ++k)
                if (!unmade(g.regs[k].second))
                    how[g.regs[k].second] = kWhole;
    }
    for (std::size_t b = g.blocks.size(); some && b-- > 0;)
        for (std::size_t k = g.blocks[b].code.size(); k-- > 0;) {
            const Id v = g.blocks[b].code[k];
            Node& n = g.nodes[v];
            if (isChecked(n.op) && how[v] <= kMost) {
                n.op = isLess(n.op) ? NOp::SubI : NOp::AddI;
                n.flag |= kFLow;
                n.state = kNo;
            }
            std::uint8_t deep = kWhole;
            switch (n.op) {
                case NOp::AndI:
                case NOp::OrI:
                case NOp::XorI:
                case NOp::ShlI:
                case NOp::ShrI:
                case NOp::UShrI: deep = 0; break;
                case NOp::AddI:
                case NOp::SubI:
                    // (What a way out holds of such a sum is wanted for its low bits too: `Front::wants`.)
                    if (n.flag & kFLow)
                        deep = std::uint8_t(how[v] == kWhole ? 1 : how[v] + 1);
                    break;
                default: break;
            }
            g.eachIn(n, [&](Id x) { how[x] = std::max(how[x], deep); });
        }
    // (Nothing else tells such a sum from another.)
    for (Node& n : g.nodes)
        if (n.op == NOp::AddI || n.op == NOp::SubI)
            n.flag &= std::uint8_t(~kFLow);
}

void lateSums(Graph& g, const std::vector<std::uint8_t>& stay)
{
    // Per node: something but a way out wants it; a way out does.
    List<std::uint8_t> needed(g.nodes.size(), 0), held(g.nodes.size(), 0);
    for (Id v = 0; v < stay.size(); ++v)
        if (stay[v] == 2)
            needed[g.real(v)] = 1;
    const auto may = [&](const Node& n) { return isSum(n.op) || (n.op == NOp::ShrI && (n.flag & kFImm)); };
    for (const GBlock& b : g.blocks) {
        for (Id v : b.code) {
            const Node& n = g.nodes[v];
            if (n.op == NOp::Phi)
                g.eachIn(n, [&](Id x) { needed[x] = 1; });
            for (std::uint32_t k = n.state == kNo ? 0 : g.states[n.state].first, e = n.state == kNo ? 0 : k + g.states[n.state].count; k < e; ++k)
                if (const auto [r, x] = g.regs[k]; !unmade(x)) {
                    held[x] = 1;
                    needed[x] |= r == kSlotReg;
                    if (g.nodes[x].op == NOp::Sum)
                        for (Id part : g.lists[g.nodes[x].ext])
                            needed[part] = 1;
                }
        }
        if (b.state != kNo && !b.gone)
            for (std::uint32_t k = g.states[b.state].first, e = k + g.states[b.state].count; k < e; ++k)
                if (!unmade(g.regs[k].second))
                    needed[g.regs[k].second] = 1;
    }
    List<Id> late;
    for (std::size_t b = g.blocks.size(); b-- > 0;)
        for (std::size_t k = g.blocks[b].code.size(); k-- > 0;) {
            const Id v = g.blocks[b].code[k];
            const Node& n = g.nodes[v];
            if (!may(n) || needed[v])
                g.eachIn(n, [&](Id x) { needed[x] = 1; });
            else if (held[v])
                late.push_back(v);
        }
    if (late.empty())
        return;
    List<Id> sum(g.nodes.size(), kNo);
    List<std::pair<Id, bool>> work;
    for (Id v : late) {
        const bool exact = isChecked(g.nodes[v].op), shifted = g.nodes[v].op == NOp::ShrI;
        Node n;
        n.op = NOp::Sum;
        n.rep = Rep::I32;
        n.type = ty::Int;
        n.cond = !exact;
        n.flag = shifted ? std::uint8_t(g.nodes[v].imm & 31) : 0;
        n.ext = std::uint32_t(g.lists.size());
        std::int64_t constant = 0;
        List<Id> parts;
        work.emplace_back(shifted ? g.nodes[v].in[0] : v, false);
        while (!work.empty()) {
            const auto [x, less] = work.back();
            work.pop_back();
            const Node& m = g.nodes[x];
            const auto add = [&](std::uint64_t imm, bool minus) { constant += minus ? -std::int64_t(std::int32_t(imm)) : std::int64_t(std::int32_t(imm)); };
            if (m.op == NOp::KI32) {
                add(m.imm, less);
            } else if (x == v || (!needed[x] && isSum(m.op) && (!exact || isChecked(m.op) || (m.flag & kFExact)) && parts.size() + work.size() < 12)) {
                const bool minus = less != isLess(m.op);
                work.emplace_back(m.in[0], less);
                if (m.flag & kFImm)
                    add(m.imm, minus);
                else
                    work.emplace_back(m.in[1], minus);
            } else {
                n.aux |= std::uint32_t(less) << parts.size();
                parts.push_back(x);
            }
        }
        n.imm = std::uint64_t(constant);
        g.lists.push_back(std::move(parts));
        g.nodes.push_back(n);
        sum[v] = Id(g.nodes.size() - 1);
    }
    for (auto& r : g.regs)
        if (!unmade(r.second) && r.second < sum.size() && sum[r.second] != kNo)
            r.second = sum[r.second];
}

void orderSums(Graph& g, const std::vector<std::uint8_t>& notes)
{
    Order(g, notes).run();
}

}  // namespace graph
}  // namespace vm
}  // namespace internal
}  // namespace script
