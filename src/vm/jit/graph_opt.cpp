// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The graph tier's passes (graph.hpp). In their order:
//
//   values     one node for the same pure computation (or guard) where one dominates the other; constants folded; guards
//              dropped that the type of their input answers
//   memory     loads and checks whose answer an earlier node or a store has on every way here, with a phi where the ways
//              bring different ones (so a property a loop reads and writes lives in a register)
//   hoist      what a loop does not change, in front of it, with the guards it needs
//   frame      stores to frame registers that hold the value already, or that nothing reads
//   dead       what nothing uses

#include "graph.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace script {
namespace internal {
namespace vm {
namespace graph {

const OpInfo kOps[std::size_t(NOp::Count)] = {
#define X(name, rep, flags) {#name, Rep::rep, std::uint16_t(flags)},
    GRAPH_OPS(X)
#undef X
};

std::uint16_t readsOf(const Node& n) noexcept
{
    switch (n.op) {
    case NOp::CkShape: case NOp::CkShapes: case NOp::IsShape: case NOp::IsCls: case NOp::CkCls: case NOp::CkFlags: case NOp::CkFill: case NOp::LdOut: case NOp::IsArray: return mm::Shape;
    case NOp::CkFn: case NOp::IsFn: return 0;  // (a function's `root` stays)
    case NOp::InstOf: return mm::Shape | mm::Slot | mm::Glob;
    case NOp::LdPoly: return mm::Shape | mm::Slot | mm::Glob | (n.cond == kReflects || n.cond == kReflectsOr || n.cond == kArrays || n.cond == kLengths ? mm::Elem | mm::Len : 0);
    case NOp::CkPair: case NOp::CkMem: return mm::Slot | mm::Glob;
    case NOp::StPoly: return mm::Shape | mm::Glob | (n.cond == 2 ? mm::Elem | mm::Len : 0);
    case NOp::IsTest: return mm::Shape | mm::Slot | mm::Glob | mm::Len | mm::Epoch;
    case NOp::LdLenAny: return mm::Shape | mm::Len | (n.aux ? mm::TyHdr : 0);
    case NOp::LdElemAny: return mm::Shape | mm::Len | mm::Elem | mm::Glob | (n.aux & ~0xC1u ? mm::Typed | mm::TyHdr : 0);
    case NOp::CkValid: case NOp::LdC: return mm::Glob;
    case NOp::TabWalk: case NOp::CkGenIter: return mm::Shape | mm::Glob | mm::Epoch;
    case NOp::TabFind: case NOp::TabVal: case NOp::TabStep: case NOp::TabSeq:
    case NOp::TabSize: return mm::Glob;  // (the entries of a Map or a Set change in calls only)
    // (A proxy's state changes in calls only. What limits a trap's answer are the attributes of the target's properties.)
    case NOp::PxPart: return mm::Shape | mm::Slot | mm::Glob;
    case NOp::PxOpen: return mm::Shape | mm::Slot;
    case NOp::CkEpoch: return mm::Epoch;
    case NOp::CkTyped: return mm::TyHdr;
    case NOp::LdSlot: return mm::Slot;
    case NOp::LdLen: case NOp::LdElems: case NOp::LdPacked: return mm::Len;
    case NOp::LdElem: case NOp::LdElemF: return mm::Elem;
    case NOp::LdTyLen: case NOp::LdTyData: return mm::TyHdr;
    case NOp::CkView: case NOp::LdViewLen: case NOp::LdViewData: return mm::TyHdr;
    case NOp::LdTyped: case NOp::LdTypedOr: case NOp::LdView: return mm::Typed;
    case NOp::LdDict: case NOp::LdShape: case NOp::CkListed: return mm::Shape;
    case NOp::LdNth: return mm::Slot;
    case NOp::LdInt: return mm::Slot | mm::Shape;
    case NOp::HasOwn: return mm::All;
    case NOp::LdBox: return mm::Box;
    case NOp::LdFrame: return mm::Frame;
    default: return 0;
    }
}

std::uint16_t writesOf(const Node& n) noexcept
{
    switch (n.op) {
    case NOp::StSlot: case NOp::StOut: return mm::Slot;
    // (`cond`: one of them gains the property; 2: or it is an array, whose element it may be)
    // (Under a shape that the code does not know the store may be the first over a value that the code took for a constant.)
    case NOp::StPoly: return mm::Slot | (n.cond ? mm::Shape : 0) | (n.cond == 2 ? mm::Elem | mm::Len : 0) | (n.flag & kFAll ? 0 : mm::Epoch);
    case NOp::StAdd: return mm::Slot | mm::Shape;
    case NOp::StInt: return mm::Slot | mm::Shape | mm::Epoch;
    case NOp::StBox: return mm::Box | mm::Epoch;  // (a variable taken for a constant is one no more)
    case NOp::StTyped: case NOp::StTypedOr: case NOp::StTypedAny: case NOp::StView: case NOp::MoveB: return mm::Typed;
    case NOp::StElemI: case NOp::StElemF: case NOp::StElemN: return mm::Elem;
    case NOp::PutElem: return mm::Elem | mm::Len | (n.aux ? mm::Shape : 0) | (n.aux & 2 ? mm::Typed : 0);
    case NOp::StLit: case NOp::PushLit: return mm::Elem | mm::Len;
    case NOp::ArrCall: return mm::Elem | mm::Len;
    case NOp::StFrame: return mm::Frame;
    case NOp::CallC: return n.cond == 1 ? mm::Slot : n.cond == 3 ? mm::Glob : n.cond == 4 ? mm::Typed : n.cond == 5 ? mm::Elem | mm::Len : n.cond ? mm::All : 0;  // (1: a regular expression's `lastIndex`; 3: a table; 4: bytes; 5: an array)
    case NOp::CallN: return mm::Typed;  // (what C code is given of the program's is the bytes of buffers)
    // (What a cold allocation runs is a scan at most: nothing the code has looked at changes.)
    case NOp::NewObj: case NOp::NewArr: case NOp::NewClos: case NOp::NewBox: return 0;
    // (`cond`: it runs no script, and changes what `imm` says.)
    case NOp::Generic: case NOp::BrGen: return n.cond ? std::uint16_t(n.imm | mm::Frame) : std::uint16_t(mm::All | mm::Frame);
    case NOp::CallJs: return mm::All | mm::Frame;
    default: return 0;
    }
}

std::string Graph::dump() const
{
    std::string out;
    char buf[256];
    static const char* reps[] = {"", ":t", ":i", ":f", ":p"};
    for (std::uint32_t b = 0; b < blocks.size(); ++b) {
        const GBlock& bl = blocks[b];
        if (bl.gone)
            continue;
        std::snprintf(buf, sizeof buf, "B%u @%u depth %u loop %d%s <-", b, bl.bc, bl.depth, int(bl.loop), bl.header ? " head" : "");
        out += buf;
        for (std::uint32_t p : bl.preds)
            out += " B" + std::to_string(p);
        out += "\n";
        for (Id v : bl.code) {
            const Node& n = nodes[v];
            std::snprintf(buf, sizeof buf, "  v%u%s = %s", v, reps[int(n.rep)], kOps[int(n.op)].name);
            out += buf;
            for (Id x : n.in)
                if (x != kNo)
                    out += " v" + std::to_string(real(x));
            if (n.ext != kNo) {
                out += " (";
                for (Id x : lists[n.ext])
                    out += " v" + std::to_string(x == kNo ? x : real(x));
                out += " )";
            }
            if (n.imm) {
                std::snprintf(buf, sizeof buf, " #%llx", (unsigned long long)n.imm);
                out += buf;
            }
            std::snprintf(buf, sizeof buf, " a%u c%u f%u t%x @%u", n.aux, n.cond, n.flag, n.type, n.bc);
            out += buf;
            if (n.state != kNo) {
                const State& s = states[n.state];
                std::snprintf(buf, sizeof buf, " -> @%u/%u {", s.bc, s.kind);
                out += buf;
                eachState(n, [&](std::uint16_t r, Id x) { out += " r" + std::to_string(r) + "=v" + std::to_string(real(x)); });
                out += " }";
            }
            out += "\n";
        }
        out += "   ->";
        for (std::uint32_t s : bl.succs)
            out += " B" + std::to_string(s);
        out += "\n";
    }
    return out;
}

namespace {

bool isConst(NOp op) { return op == NOp::KTag || op == NOp::KI32 || op == NOp::KF64 || op == NOp::KPtr; }

/// For a walk over the blocks until nothing changes: a block is due again when one it is made from has changed since.
struct Due
{
    List<std::uint32_t> changedAt, walkedAt;
    std::uint32_t now = 1;
    explicit Due(std::size_t blocks) : changedAt(blocks, 1), walkedAt(blocks, 0) {}
    bool walk(std::uint32_t b, const List<std::uint32_t>& from)
    {
        const std::uint32_t last = std::exchange(walkedAt[b], now);
        return !last || std::any_of(from.begin(), from.end(), [&](std::uint32_t q) { return changedAt[q] > last; });
    }
    void changed(std::uint32_t b) { changedAt[b] = ++now; }
};

struct Pass
{
    Graph& g;
    const std::vector<std::uint8_t>& notes;
    bool noted(std::uint32_t bc, std::uint8_t bit) const { return bc < notes.size() && (notes[bc] & bit); }

    bool dominates(std::uint32_t a, std::uint32_t b) const
    {
        return a != kNo && b != kNo && g.blocks[b].domAt - g.blocks[a].domAt < g.blocks[a].domSize;
    }
    bool inLoop(std::uint32_t b, std::uint32_t head) const
    {
        for (std::uint32_t h = g.blocks[b].loop; h != kNo; h = outerOf(h))
            if (h == head)
                return true;
        return false;
    }
    std::uint32_t outerOf(std::uint32_t head) const
    {
        const std::uint32_t d = g.blocks[head].idom;
        return d == kNo ? kNo : g.blocks[d].loop;
    }
    std::uint32_t preheader(std::uint32_t head) const { return g.blocks[head].idom; }

    void replace(Id v, Id by)
    {
        g.nodes[v].alias = by;
        g.nodes[v].op = NOp::Dead;
    }
    /// Whether `by` can stand for `v`, of the same bits: a truth value and a whole number share a register, and a way out makes
    /// `false` of the one and 0 of the other.
    bool standsFor(Id by, Id v) const { return (g.nodes[g.real(by)].type == ty::Bool) == (g.nodes[v].type == ty::Bool) || g.nodes[v].rep != Rep::I32; }
    /// Every input names the node that stands for it.
    void settle()
    {
        std::size_t replaced = 0, gone = 0, checks = 0;
        for (const Node& n : g.nodes) {
            replaced += n.alias != kNo;
            gone += n.op == NOp::Dead;
            checks += n.op == NOp::Dead && n.rep == Rep::None;
        }
        // (Half of the calls come with nothing new.)
        if (replaced == replaced_ && gone == gone_ && g.nodes.size() == nodes_ && g.regs.size() == regs_)
            return;
        // (By a table: the states name some thousand nodes, each a line of the cache.)
        List<Id> to(g.nodes.size(), kNo);
        for (Id v = 0; v < g.nodes.size(); ++v)
            to[v] = g.real(v);
        if (replaced || checks)
            for (Node& n : g.nodes)
                for (Id& v : n.in)
                    if (v != kNo) {
                        v = to[v];
                        // (A check that is always so needs no node to say it.)
                        if (checks && g.nodes[v].op == NOp::Dead && g.nodes[v].rep == Rep::None)
                            v = kNo;
                    }
        if (replaced) {
            for (auto& l : g.lists)
                for (Id& v : l)
                    if (v != kNo)
                        v = to[v];
            // (Most of the work: the registers looked at before are right until another node is replaced.)
            for (std::size_t k = replaced == replaced_ ? regs_ : 0; k < g.regs.size(); ++k)
                if (Id& v = g.regs[k].second; v != kNo && !unmade(v))
                    v = to[v];
        }
        replaced_ = replaced;
        gone_ = gone;
        nodes_ = g.nodes.size();
        regs_ = g.regs.size();
        for (GBlock& b : g.blocks)
            b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) { return g.nodes[v].op == NOp::Dead; }), b.code.end());
    }

    std::size_t replaced_ = 0, gone_ = 0, nodes_ = 0, regs_ = 0;  ///< at the last `settle`

    /// The nodes numbered anew, in the order they are laid out, without the dead ones (half of all after the first round, and
    /// each pass goes through them all), and with them the lists and the states of those left. No pass keeps a number over it
    /// but `held_`.
    void compact()
    {
        settle();
        List<Id> to(g.nodes.size(), kNo), ext(g.lists.size(), kNo), states(g.states.size(), kNo);
        std::uint32_t count = 0;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                to[v] = count++;
        List<Node> nodes;
        List<List<Id>> lists;
        List<State> left;
        List<std::pair<std::uint16_t, Id>> regs;
        nodes.reserve(count + count / 4);
        bool whole = g.unmade.empty();
        const auto moved = [&](Id v) {
            whole = whole && (v == kNo || to[v] != kNo);
            return v == kNo ? kNo : to[v];
        };
        const auto stateOf = [&](std::uint32_t s) {
            if (s == kNo || states[s] != kNo)
                return s == kNo ? kNo : states[s];
            State x = g.states[s];
            const std::uint32_t first = std::uint32_t(regs.size());
            for (std::uint32_t k = x.first; k < x.first + x.count; ++k)
                regs.push_back({g.regs[k].first, moved(g.regs[k].second)});
            x.first = first;
            left.push_back(x);
            return states[s] = std::uint32_t(left.size() - 1);
        };
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                Node n = g.nodes[v];
                for (Id& x : n.in)
                    x = moved(x);
                if (n.ext != kNo) {
                    if (ext[n.ext] == kNo) {
                        ext[n.ext] = std::uint32_t(lists.size());
                        lists.push_back(g.lists[n.ext]);
                        for (Id& x : lists.back())
                            x = moved(x);
                    }
                    n.ext = ext[n.ext];
                }
                n.state = stateOf(n.state);
                nodes.push_back(n);
            }
        List<std::uint32_t> ofBlocks;
        for (const GBlock& b : g.blocks)
            ofBlocks.push_back(b.gone ? kNo : stateOf(b.state));
        if (!whole)
            return;
        std::vector<std::uint8_t> held(held_.empty() ? 0 : nodes.size(), 0);
        for (Id v = 0; v < held_.size(); ++v)
            if (const Id x = held_[v] ? g.real(v) : kNo; x != kNo && to[x] != kNo)
                held[to[x]] = std::max(held[to[x]], held_[v]);
        held_ = std::move(held);
        for (std::size_t k = 0; k < g.blocks.size(); ++k) {
            GBlock& b = g.blocks[k];
            b.state = ofBlocks[k];
            for (Id& v : b.code)
                v = to[v];
        }
        g.nodes = std::move(nodes);
        g.lists = std::move(lists);
        g.states = std::move(left);
        g.regs = std::move(regs);
        replaced_ = gone_ = 0;
        nodes_ = g.nodes.size();
        regs_ = g.regs.size();
    }

    // ---- values ----
    static double dbl(std::uint64_t b)
    {
        double d;
        std::memcpy(&d, &b, sizeof d);
        return d;
    }
    static std::uint64_t bitsOf(double d)
    {
        std::uint64_t b;
        std::memcpy(&b, &d, sizeof b);
        return b;
    }
    bool toConst(Node& n, NOp op, std::uint64_t imm, std::uint16_t type)
    {
        const std::uint32_t bc = n.bc, block = n.block;
        n = Node{};
        n.op = op;
        n.rep = kOps[int(op)].rep;
        n.imm = imm;
        n.type = type;
        n.bc = bc;
        n.block = block;
        return true;
    }
    bool toInt(Node& n, std::int64_t v) { return toConst(n, NOp::KI32, std::uint32_t(std::int32_t(v)), ty::Int); }
    bool toBool(Node& n, bool v) { return toConst(n, NOp::KI32, v, ty::Bool); }
    std::vector<std::uint8_t> held_{};  ///< per node: 1: seen by `hold`, 2: a guard that stays though nothing reads it
    /// What is known of `v` decides something, which no longer reads `v`: the guards that make it so are to stay.
    void hold(Id v)
    {
        if (v == kNo)
            return;
        held_.resize(g.nodes.size(), 0);
        std::vector<Id> work{v};
        while (!work.empty()) {
            const Id x = g.real(work.back());
            work.pop_back();
            if (x == kNo || held_[x])
                continue;
            held_[x] = (g.flags(x) & nf::Guard) && onlyValue(g.nodes[x]) ? 2 : 1;
            g.eachIn(g.nodes[x], [&](Id y) { work.push_back(y); });
        }
    }
    /// The truth value `n`, by what is known of its operands.
    bool decided(Node& n, bool v)
    {
        hold(n.in[0]);
        hold(n.in[1]);
        return toBool(n, v);
    }
    bool toDbl(Node& n, double v) { return toConst(n, NOp::KF64, bitsOf(v != v ? std::nan("") : v), ty::Dbl); }
    static bool compare(std::uint8_t cc, std::int64_t a, std::int64_t b)
    {
        switch (cc) {
        case EQ: return a == b;
        case NE: return a != b;
        case LT: return a < b;
        case LE: return a <= b;
        case GT: return a > b;
        case GE: return a >= b;
        case LO: return std::uint32_t(a) < std::uint32_t(b);
        case HS: return std::uint32_t(a) >= std::uint32_t(b);
        case HI: return std::uint32_t(a) > std::uint32_t(b);
        case LS: return std::uint32_t(a) <= std::uint32_t(b);
        default: return false;
        }
    }
    /// A bound of the whole number that double `v` is (sums and differences of int32s and of constants); infinity: not one.
    double wholeBelow(Id v, unsigned depth) const
    {
        const Node& n = g.nodes[v];
        switch (n.op) {
        case NOp::I2F: return 2147483648.0;
        case NOp::U2F: return 4294967296.0;
        case NOp::KF64: return std::floor(dbl(n.imm)) == dbl(n.imm) ? std::fabs(dbl(n.imm)) : INFINITY;
        case NOp::AddF: case NOp::SubF: return depth > 6 ? INFINITY : wholeBelow(n.in[0], depth + 1) + wholeBelow(n.in[1], depth + 1);
        default: return INFINITY;
        }
    }
    /// The int32 that number is modulo 2^32, made in `block`.
    Id wrapped(Id v, std::uint32_t block, std::uint32_t bc)
    {
        const Node n = g.nodes[v];
        if (n.op == NOp::I2F || n.op == NOp::U2F)
            return n.in[0];
        const bool sum = n.op != NOp::KF64;
        const Id p = sum ? wrapped(n.in[0], block, bc) : kNo, q = sum ? wrapped(n.in[1], block, bc) : kNo;
        const Id r = newNode(!sum ? NOp::KI32 : n.op == NOp::AddF ? NOp::AddI : NOp::SubI, block, bc);
        Node& m = g.nodes[r];
        m.type = ty::Int;
        m.in[0] = p;
        m.in[1] = q;
        if (!sum)
            m.imm = std::uint32_t(std::int64_t(dbl(n.imm)));
        fresh.push_back(r);
        return r;
    }
    /// Folded in place, or the node that `v` is (kNo: itself).
    Id fold(Id v)
    {
        Node& n = g.nodes[v];
        const Id a = n.in[0], b = n.in[1];
        const Node* x = a != kNo ? &g.nodes[a] : nullptr;
        const Node* y = b != kNo ? &g.nodes[b] : nullptr;
        // What the first input can be, with what the checks and the branches before say of it.
        const std::uint16_t tx = x ? known(a) : 0;
        // A constant on the right becomes an immediate; one on the left of what commutes goes right.
        switch (n.op) {
        case NOp::AddI: case NOp::MulI: case NOp::AndI: case NOp::OrI: case NOp::XorI: case NOp::AddIO: case NOp::MulIO: case NOp::MinI: case NOp::MaxI:
            if (y && x->op == NOp::KI32 && y->op != NOp::KI32) {
                std::swap(n.in[0], n.in[1]);
                return fold(v);
            }
            [[fallthrough]];
        case NOp::SubI: case NOp::ShlI: case NOp::ShrI: case NOp::UShrI: case NOp::SubIO: case NOp::DivIO: case NOp::ModIO: case NOp::CmpI: case NOp::CkI:
            if (y && y->op == NOp::KI32) {
                n.imm = y->imm;
                n.flag |= kFImm;
                n.in[1] = kNo;
            }
            break;
        case NOp::CmpT: case NOp::StrictEq: case NOp::LooseEq:
            if (y && x->op == NOp::KTag && y->op != NOp::KTag) {
                std::swap(n.in[0], n.in[1]);
                return fold(v);
            }
            if (n.op == NOp::CmpT && y && y->op == NOp::KTag) {
                n.imm = y->imm;
                n.flag |= kFImm;
                n.in[1] = kNo;
            }
            break;
        default: break;
        }
        const bool ki = x && x->op == NOp::KI32 && (n.flag & kFImm);
        const std::int32_t i = x && x->op == NOp::KI32 ? std::int32_t(x->imm) : 0, k = std::int32_t(n.imm);
        const bool imm = (n.flag & kFImm) != 0;
        switch (n.op) {
        case NOp::BoxI32:
            if (x->op == NOp::KI32) { toConst(n, NOp::KTag, JSValue::int32(i).bits, ty::Int); break; }
            if (x->op == NOp::UntagI32 || x->op == NOp::UnboxI32) return x->in[0];
            break;
        case NOp::BoxBool:
            if (x->op == NOp::KI32) { toConst(n, NOp::KTag, JSValue::boolean(i != 0).bits, ty::Bool); break; }
            if (x->op == NOp::UntagBool) return x->in[0];
            break;
        case NOp::TabFind:
            if (known(b) == ty::Int)
                n.flag |= kFIntKey;
            break;
        case NOp::BoxF64:
            if (x->op == NOp::KF64) { toConst(n, NOp::KTag, JSValue::boxDouble(dbl(x->imm)).bits, ty::Dbl); break; }
            if (x->op == NOp::UnboxNum) return x->in[0];
            break;
        case NOp::UntagBool:
            if (x->op == NOp::BoxBool) return x->in[0];
            if (x->op == NOp::KTag) toBool(n, x->imm == kTrue);
            break;
        case NOp::UntagI32:
            if (x->op == NOp::BoxI32) return x->in[0];
            if (x->op == NOp::KTag) toInt(n, JSValue::raw(x->imm).asInt32());
            break;
        case NOp::UnboxI32:
            if (x->op == NOp::BoxI32) return x->in[0];
            if (x->op == NOp::KTag && JSValue::raw(x->imm).isInt32()) { toInt(n, JSValue::raw(x->imm).asInt32()); break; }
            if (tx == ty::Int) {
                n.op = NOp::UntagI32;
                n.state = kNo;
            }
            break;
        case NOp::UnboxNum:
            if (x->op == NOp::BoxF64) return x->in[0];
            if (x->op == NOp::KTag && JSValue::raw(x->imm).isNumber()) { toDbl(n, JSValue::raw(x->imm).asNumber()); break; }
            if (x->op == NOp::BoxI32) {
                n.op = NOp::I2F;
                n.in[0] = x->in[0];
                n.state = kNo;
                break;
            }
            break;
        case NOp::I2F:
            if (x->op == NOp::KI32) toDbl(n, i);
            break;
        case NOp::U2F:
            if (x->op == NOp::KI32) toDbl(n, double(std::uint32_t(i)));
            break;
        case NOp::F2I:
            if (x->op == NOp::I2F) return x->in[0];
            if (x->op == NOp::KF64) {
                const double d = dbl(x->imm);
                if (d >= -2147483648.0 && d <= 2147483647.0 && double(std::int32_t(d)) == d && !(d == 0 && std::signbit(d) && !(n.flag & kFDirty)))
                    toInt(n, std::int32_t(d));
            }
            break;
        case NOp::TruncF:
            if (x->op == NOp::I2F || x->op == NOp::U2F) return x->in[0];
            // ToInt32 of a sum of whole numbers that went through doubles is the int32 sum, while no sum is rounded.
            if ((x->op == NOp::AddF || x->op == NOp::SubF) && wholeBelow(a, 0) <= 9007199254740992.0) {
                const Id sum = wrapped(a, n.block, n.bc);
                g.nodes[v] = Node(g.nodes[sum]);
                return fold(v);
            }
            break;
        case NOp::TruncTag:
            if (x->op == NOp::BoxI32) return x->in[0];
            if (x->type == ty::Int) {
                n.op = NOp::UntagI32;
                n.state = kNo;
                return fold(v);
            }
            if (x->op == NOp::BoxF64) {
                n.op = NOp::TruncF;
                n.in[0] = x->in[0];
                n.state = kNo;
                return fold(v);
            }
            break;
        case NOp::AddI: if (ki) toInt(n, std::int32_t(std::uint32_t(i) + std::uint32_t(k))); else if (imm && !k) return a; break;
        case NOp::SubI: if (ki) toInt(n, std::int32_t(std::uint32_t(i) - std::uint32_t(k))); else if (imm && !k) return a; break;
        case NOp::MulI: if (ki) toInt(n, std::int32_t(std::uint32_t(i) * std::uint32_t(k))); else if (imm && k == 1) return a; break;
        case NOp::AndI: if (ki) toInt(n, i & k); else if (imm && k == -1) return a; else if (imm && k == 1 && x->type == ty::Bool) return a; else if (imm && !k) toInt(n, 0); break;
        case NOp::OrI: if (ki) toInt(n, i | k); else if (imm && !k) return a; break;
        case NOp::XorI: if (ki) toInt(n, i ^ k); else if (imm && !k) return a; break;
        case NOp::ShlI: if (ki) toInt(n, std::int32_t(std::uint32_t(i) << (k & 31))); else if (imm && !(k & 31)) return a; break;
        case NOp::ShrI: if (ki) toInt(n, i >> (k & 31)); else if (imm && !(k & 31)) return a; break;
        case NOp::UShrI: if (ki) toInt(n, std::int32_t(std::uint32_t(i) >> (k & 31))); else if (imm && !(k & 31)) return a; break;
        case NOp::AddIO: case NOp::SubIO: case NOp::MulIO: {
            if (imm && !k && n.op != NOp::MulIO) return a;
            if (imm && k == 1 && n.op == NOp::MulIO) return a;
            if (ki) {
                const std::int64_t r = n.op == NOp::AddIO ? std::int64_t(i) + k : n.op == NOp::SubIO ? std::int64_t(i) - k : std::int64_t(i) * k;
                if (r == std::int32_t(r) && !(n.op == NOp::MulIO && r == 0))
                    toInt(n, r);
            }
            break;
        }
        case NOp::NonNeg:
            if (x->op == NOp::KI32 && i >= 0) return a;
            if (x->op == NOp::UShrI && (x->flag & kFImm) && (x->imm & 31)) return a;
            if (x->op == NOp::AndI && (x->flag & kFImm) && std::int32_t(x->imm) >= 0) return a;
            break;
        case NOp::CmpI:
            if (ki) toBool(n, compare(n.cond, i, k));
            else if (!imm && a == b) decided(n, compare(n.cond, 0, 0));
            break;
        case NOp::CmpF: {
            // Of two whole numbers, one of which may be a constant.
            const auto whole = [&](const Node& m) {
                return m.op == NOp::I2F || (m.op == NOp::KF64 && dbl(m.imm) >= -2147483648.0 && dbl(m.imm) <= 2147483647.0 && std::floor(dbl(m.imm)) == dbl(m.imm));
            };
            const bool wide = x->op == NOp::U2F && y->op == NOp::U2F;
            if (n.cond == VS || n.cond == VC || (!wide && !(whole(*x) && whole(*y) && (x->op == NOp::I2F || y->op == NOp::I2F))))
                break;
            // (By the flags of a comparison of doubles: MI, LS and their opposites are its "less" and "less or the same".)
            static constexpr std::uint8_t is[14] = {EQ, NE, HS, LO, LT, GE, VS, VC, GT, LE, GE, LT, GT, LE}, un[14] = {EQ, NE, HS, LO, LO, HS, VS, VC, HI, LS, HS, LO, HI, LS};
            const auto of = [&](const Node& m) {
                if (m.op != NOp::KF64)
                    return m.in[0];
                const std::int32_t c = std::int32_t(dbl(m.imm));
                const Id r = newNode(NOp::KI32, g.nodes[v].block, g.nodes[v].bc);
                g.nodes[r].type = ty::Int;
                g.nodes[r].imm = std::uint32_t(c);
                fresh.push_back(r);
                return r;
            };
            const Node mx = *x, my = *y;
            const Id p = of(mx), q = of(my);
            Node& m = g.nodes[v];
            m.op = NOp::CmpI;
            m.cond = wide ? un[m.cond] : is[m.cond];
            m.in[0] = p;
            m.in[1] = q;
            return fold(v);
        }
        case NOp::CkI:
            if (n.in[0] == n.in[1] && n.cond == EQ) n.op = NOp::Dead;
            if (ki && compare(n.cond, i, k)) n.op = NOp::Dead;
            break;
        case NOp::NotB:
            if (x->op == NOp::KI32) { toBool(n, !i); break; }
            if (x->op == NOp::NotB) return x->in[0];
            if (x->op == NOp::CmpI || x->op == NOp::CmpT) {
                const Node c = *x;
                const std::uint32_t block = n.block;
                n = c;
                n.block = block;
                n.cond ^= 1;
            }
            break;
        case NOp::CmpT:
            if (x->op == NOp::KTag && imm) toBool(n, (x->imm == n.imm) == (n.cond == EQ));
            else if (!imm && a == b) decided(n, n.cond == EQ);
            else if (imm && tx && !(tx & typeOf(JSValue::raw(n.imm)))) decided(n, n.cond == NE);
            break;
        case NOp::Nullish:
            if (x->op == NOp::KTag) toBool(n, JSValue::raw(x->imm).isNullish());
            else if (tx && !(tx & (ty::Undef | ty::Null))) decided(n, false);
            else if (tx && !(tx & ~(ty::Undef | ty::Null))) decided(n, true);
            break;
        case NOp::StrictEq: {
            // (A long constant is kept as bytes. Its units are not to be made here, on another thread.)
            auto bytes = [](const Node* key) { return key && key->op == NOp::KTag && isString(JSValue::raw(key->imm)) && (asString(JSValue::raw(key->imm))->bits & StringCell::kOutOfLine); };
            if (bytes(x) || bytes(y))
                break;
            if (y && x->op == NOp::KTag && y->op == NOp::KTag)
                if (const JSValue p = JSValue::raw(x->imm), q = JSValue::raw(y->imm); isString(p) && isString(q)) {
                    toBool(n, asString(p)->text() == asString(q)->text());
                    break;
                }
            // `text[i] === "x"`: of the units.
            if (y && x->op == NOp::CharStr && y->op == NOp::KTag && isString(JSValue::raw(y->imm))) {
                const StringView one = asString(JSValue::raw(y->imm))->text();
                if (one.size() != 1) {
                    decided(n, false);
                    break;
                }
                n.op = NOp::CmpI, n.cond = EQ;
                n.in[0] = x->in[0], n.in[1] = kNo;
                n.imm = one[0];
                n.flag = kFImm;
                break;
            }
            // `typeof v === "number"`: a look at v. (The names, by `VM::typeofName`'s numbers; symbols and BigInts are left.)
            if (!y || x->op != NOp::TypeOf || y->op != NOp::KTag || !isString(JSValue::raw(y->imm))) {
                // Of two that share no kind (a number is one kind, whatever holds it).
                const std::uint16_t ta = std::uint16_t(tx & ty::Num ? tx | ty::Num : tx), tb = y ? known(b) : std::uint16_t(ty::Any);
                if (y && ta && tb && !(ta & (tb & ty::Num ? tb | ty::Num : tb))) {
                    decided(n, false);
                } else if (y && y->op == NOp::KTag && !(tb & ~(ty::Sym | ty::Obj | ty::Bool | ty::Undef | ty::Null))) {
                    // (These are only themselves.)
                    n.op = NOp::CmpT, n.cond = EQ;
                    return fold(v);
                }
                break;
            }
            static constexpr const char16_t* names[8] = {u"undefined", u"object", u"boolean", u"number", u"string", nullptr, nullptr, u"function"};
            const StringView want = asString(JSValue::raw(y->imm))->text();
            for (std::uint32_t which = 0; which < 8; ++which)
                if (names[which] && want == StringView(names[which])) {
                    n.op = NOp::IsTypeOf;
                    n.aux = which;
                    n.in[0] = x->in[0];
                    n.in[1] = kNo;
                    return fold(v);
                }
            break;
        }
        case NOp::IsTypeOf: {
            static constexpr std::uint16_t of[8] = {ty::Undef | ty::Hole | ty::Uninit, ty::Null | ty::Obj, ty::Bool, ty::Num, ty::Str, 0, 0, ty::Obj};
            if (x->op == NOp::NewClos) decided(n, n.aux == 7);
            else if (tx && !(tx & of[n.aux])) decided(n, false);
            else if (tx && !(tx & ~of[n.aux]) && !(tx & ty::Obj)) decided(n, true);
            break;
        }
        case NOp::TypeOf: {
            // (The names, by `VM::typeofName`'s numbers.)
            const int name = !tx || !g.typeNames ? -1 : !(tx & ~ty::Num) ? 3 : tx == ty::Str ? 4 : tx == ty::Bool ? 2 : tx == ty::Undef ? 0 : tx == ty::Null ? 1 : -1;
            if (name >= 0)
                hold(a), toConst(n, NOp::KTag, g.typeNames[name], ty::Str);
            break;
        }
        case NOp::IsType:
            if (tx && !(tx & n.aux)) decided(n, false);
            else if (tx && !(tx & ~n.aux)) decided(n, true);
            break;
        case NOp::LdFnBox:
            // (Behind a check that it is another function, which fails, it may have fewer.)
            if (x->op == NOp::NewClos && std::size_t(n.imm) < g.lists[x->ext].size()) return g.lists[x->ext][n.imm];
            break;
        case NOp::Truth:
            if (x->op == NOp::BoxBool) return x->in[0];
            if (tx == ty::Bool) { n.op = NOp::UntagBool; break; }
            if (tx && !(tx & ~(ty::Obj | ty::Sym))) { decided(n, true); break; }
            if (tx && !(tx & ~(ty::Undef | ty::Null))) { decided(n, false); break; }
            // (What it may be, for the test: true only behind what says so.)
            n.aux = tx;
            if (tx != x->type) n.flag |= kFPin;
            if (x->op == NOp::BoxI32) {
                n.op = NOp::CmpI;
                n.cond = NE;
                n.in[0] = x->in[0];
                n.imm = 0;
                n.flag |= kFImm;
                return fold(v);
            }
            break;
        case NOp::CkType:
            if (x->type && !(x->type & ~n.aux)) hold(a), n.op = NOp::Dead;
            break;
        case NOp::CkBits:
            if (x->op == NOp::KTag && x->imm == n.imm) n.op = NOp::Dead;
            break;
        case NOp::CkOther:
            if (x->op == NOp::KTag && y->op == NOp::KTag && x->imm != y->imm) n.op = NOp::Dead;
            break;
        case NOp::CkNotBits:
            if (tx && !(tx & typeOf(JSValue::raw(n.imm)))) hold(a), n.op = NOp::Dead;
            break;
        case NOp::NegF: if (x->op == NOp::KF64) toDbl(n, -dbl(x->imm)); break;
        case NOp::AddF: if (x->op == NOp::KF64 && y->op == NOp::KF64) toDbl(n, dbl(x->imm) + dbl(y->imm)); break;
        case NOp::SubF: if (x->op == NOp::KF64 && y->op == NOp::KF64) toDbl(n, dbl(x->imm) - dbl(y->imm)); break;
        case NOp::MulF: if (x->op == NOp::KF64 && y->op == NOp::KF64) toDbl(n, dbl(x->imm) * dbl(y->imm)); break;
        case NOp::DivF:
            if (x->op == NOp::KF64 && y->op == NOp::KF64) { toDbl(n, dbl(x->imm) / dbl(y->imm)); break; }
            // Division by a power of two is a multiplication.
            if (y->op == NOp::KF64) {
                int e = 0;
                const double d = dbl(y->imm);
                if (std::isfinite(d) && d != 0 && std::fabs(std::frexp(d, &e)) == 0.5 && e > -1000 && e < 1000) {
                    const Id r = newNode(NOp::KF64, n.block, n.bc);
                    g.nodes[r].imm = bitsOf(1.0 / d);
                    g.nodes[r].type = ty::Dbl;
                    fresh.push_back(r);
                    g.nodes[v].op = NOp::MulF;
                    g.nodes[v].in[1] = r;
                }
            }
            break;
        default: break;
        }
        return kNo;
    }
    List<Id> fresh{};  ///< nodes `fold` made, which go in front of the one it folds
    Id newNode(NOp op, std::uint32_t block, std::uint32_t bc)
    {
        Node n;
        n.op = op;
        n.rep = kOps[int(op)].rep;
        n.block = block;
        n.bc = bc;
        g.nodes.push_back(n);
        return Id(g.nodes.size() - 1);
    }

    struct Key
    {
        std::uint64_t a, b, c;
        bool operator==(const Key& o) const { return a == o.a && b == o.b && c == o.c; }
    };
    struct KeyHash
    {
        std::size_t operator()(const Key& k) const
        {
            std::uint64_t h = k.a * base::kGoldenRatio64 ^ k.b;
            h = (h ^ (h >> 29)) * 0xBF58476D1CE4E5B9ull ^ k.c;
            return std::size_t(h ^ (h >> 32));
        }
    };
    static Key keyOf(const Node& n)
    {
        // (A truth value and the whole number 1 are of one representation, and not one value.)
        return {std::uint64_t(n.op) | std::uint64_t(n.rep) << 8 | std::uint64_t(n.type == ty::Bool) << 12 | std::uint64_t(n.cond) << 16 | std::uint64_t(n.flag & (kFImm | kFDirty | kFLow)) << 24 |
                    std::uint64_t(n.aux) << 32,
                std::uint64_t(n.in[0]) | std::uint64_t(n.in[1]) << 32, n.imm ^ (std::uint64_t(n.in[2]) << 32 | n.in[3])};
    }
    // ---- facts of types ----
    /// What a check, or the way a branch went, says of a value from there on.
    struct Fact
    {
        Id node;  ///< the check; kNo: the way into `block`
        std::uint32_t block;
        std::uint16_t type;
    };
    HashMap<Id, List<Fact>> facts{};
    List<std::pair<std::uint32_t, Id>> proofs{};  ///< nodes to be put at the start of their blocks
    std::uint32_t cur = 0;                             ///< the block in hand
    /// What `x` can be in the block in hand (0: not known).
    std::uint16_t known(Id x) const
    {
        const Node& n = g.nodes[x];
        if (n.rep != Rep::Tag || !n.type)
            return n.type;
        std::uint16_t t = n.type;
        if (const auto it = facts.find(x); it != facts.end())
            for (const Fact& f : it->second)
                if (dominates(f.block, cur))
                    t &= f.type;
        return t ? t : n.type;  // (nothing left: a way nothing takes)
    }
    void learn(Id x, Id node, std::uint32_t block, std::uint16_t type)
    {
        if (g.nodes[x].rep == Rep::Tag && type)
            facts[x].push_back({node, block, type});
    }
    /// The check `v`, which holds: what the blocks after it know.
    void learnCheck(Id v)
    {
        const Node& n = g.nodes[v];
        switch (n.op) {
        case NOp::CkType: learn(n.in[0], v, n.block, std::uint16_t(n.aux)); break;
        case NOp::UnboxI32: learn(n.in[0], v, n.block, ty::Int); break;
        case NOp::UnboxNum: case NOp::WholeTag: case NOp::WholeL: learn(n.in[0], v, n.block, ty::Num); break;
        case NOp::LdPoly: if (n.cond != kAnyValue && n.cond != kLengths) learn(n.in[0], v, n.block, ty::Obj); break;
        case NOp::CkShape: case NOp::CkShapes: case NOp::CkFn: case NOp::CkTyped: case NOp::CkView: learn(n.in[0], v, n.block, ty::Obj); break;
        case NOp::CkCls: if (n.aux) learn(n.in[0], v, n.block, ty::Obj); break;
        case NOp::CkBits: learn(n.in[0], v, n.block, typeOf(JSValue::raw(n.imm))); break;
        default: break;
        }
    }
    /// The truth value `c` is `is` in the block `s`, which has one way in.
    void learnTruth(Id c, bool is, std::uint32_t s)
    {
        const Node& n = g.nodes[c];
        constexpr std::uint16_t all = ty::Any, nil = ty::Undef | ty::Null, odd = ty::Hole | ty::Uninit;
        const auto say = [&](std::uint16_t yes, std::uint16_t no) { learn(n.in[0], kNo, s, is ? yes : no); };
        const auto same = [&](std::uint64_t bits) {
            const std::uint16_t t = typeOf(JSValue::raw(bits));
            const bool only = !(t & ~(nil | odd));
            say(t & ty::Num ? std::uint16_t(ty::Num) : t, only ? std::uint16_t(all & ~t) : all);
        };
        switch (n.op) {
        case NOp::NotB: learnTruth(n.in[0], !is, s); break;
        case NOp::AndI:
            if (is && n.type == ty::Bool && n.in[1] != kNo) {
                learnTruth(n.in[0], true, s);
                learnTruth(n.in[1], true, s);
            }
            break;
        case NOp::Nullish: say(nil, all & ~nil); break;
        case NOp::CmpT:
            if (n.flag & kFImm) {
                is = is == (n.cond == EQ);
                same(n.imm);
            }
            break;
        case NOp::StrictEq:
            if (n.in[1] != kNo && g.nodes[n.in[1]].op == NOp::KTag)
                same(g.nodes[n.in[1]].imm);
            break;
        case NOp::Truth: say(all & ~(nil | odd), all & ~(ty::Obj | ty::Sym | ty::Box)); break;
        case NOp::IsType: say(std::uint16_t(n.aux), std::uint16_t(all & ~n.aux)); break;
        case NOp::IsTypeOf:
            switch (n.aux) {
            case 0: say(ty::Undef, all & ~ty::Undef); break;
            case 1: say(ty::Null | ty::Obj, all & ~ty::Null); break;
            case 2: say(ty::Bool, all & ~ty::Bool); break;
            case 3: say(ty::Num, all & ~ty::Num); break;
            case 4: say(ty::Str, all & ~ty::Str); break;
            default: say(ty::Obj, all); break;
            }
            break;
        case NOp::IsFn: case NOp::InstOf: say(ty::Obj, all); break;
        default: break;
        }
    }
    /// A node that stands for what is known: `v`, a check of a type, holds. kNo: it does not follow.
    Id proofOf(Id v)
    {
        const Node n = g.nodes[v];
        if (known(n.in[0]) & ~n.aux)
            return kNo;
        const std::uint16_t type = g.nodes[n.in[0]].type;
        Fact* way = nullptr;
        for (Fact& f : facts[n.in[0]]) {
            if ((type & f.type & ~n.aux) || !dominates(f.block, cur))
                continue;
            if (f.node != kNo)
                return f.node;
            way = way ? way : &f;
        }
        // (What reads the cell stays behind the branch: it names a node there.)
        if (way) {
            const std::uint32_t block = way->block;
            const Id p = newNode(NOp::Proof, block, g.blocks[block].bc);
            proofs.emplace_back(block, p);
            for (Fact& f : facts[n.in[0]])
                if (f.node == kNo && f.block == block)
                    f.node = p;
            return p;
        }
        Node& c = g.nodes[v];
        c = Node{};
        c.op = NOp::Proof;
        c.bc = n.bc;
        c.block = n.block;
        return v;
    }
    void values()
    {
        facts.clear();
        HashMap<Key, List<Id>, KeyHash> table;
        table.reserve(g.nodes.size());
        List<Id> out;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            GBlock& bl = g.blocks[b];
            if (bl.gone)
                continue;
            // Its ways in are gone, by branches decided just now: so are its ways out (`sweep` does the rest), and what comes after
            // knows of one value where there was a choice.
            if (b && bl.preds.empty()) {
                for (std::uint32_t to : bl.succs)
                    cutEdge(b, to);
                bl.succs.clear();
                continue;
            }
            cur = b;
            out.clear();
            for (std::size_t at = 0; at < bl.code.size(); ++at) {
                const Id v = bl.code[at];
                if (g.nodes[v].op == NOp::Dead)
                    continue;
                if (g.nodes[v].op == NOp::Phi && bl.preds.size() == 1 && !bl.header)
                    if (const Id by = g.real(g.lists[g.nodes[v].ext][0]); by != v && standsFor(by, v)) {
                        replace(v, by);
                        continue;
                    }
                for (Id& x : g.nodes[v].in)
                    x = g.real(x);
                if (g.nodes[v].ext != kNo && g.nodes[v].op != NOp::Phi)
                    for (Id& x : g.lists[g.nodes[v].ext])
                        x = g.real(x);
                fresh.clear();
                const Id by = fold(v);
                out.insert(out.end(), fresh.begin(), fresh.end());  // (`by` may be one of them)
                if (by != kNo && standsFor(by, v)) {
                    replace(v, g.real(by));
                    continue;
                }
                Node& n = g.nodes[v];
                if (n.op == NOp::Dead)
                    continue;
                if (n.op == NOp::Br && g.nodes[n.in[0]].op == NOp::NotB && bl.succs.size() == 2) {
                    n.in[0] = g.nodes[n.in[0]].in[0];
                    std::swap(bl.succs[0], bl.succs[1]);
                }
                if (n.op == NOp::Br && g.nodes[n.in[0]].op == NOp::KI32 && bl.succs.size() == 2) {
                    const int keep = g.nodes[n.in[0]].imm ? 0 : 1;
                    cutEdge(b, bl.succs[std::size_t(1 - keep)]);
                    bl.succs = {bl.succs[std::size_t(keep)]};
                    n.op = NOp::Jump;
                    n.in[0] = kNo;
                }
                if (n.op == NOp::Br && bl.succs.size() == 2)
                    for (int k = 0; k < 2; ++k)
                        if (g.blocks[bl.succs[std::size_t(k)]].preds.size() == 1)
                            learnTruth(n.in[0], k == 0, bl.succs[std::size_t(k)]);
                if (n.op == NOp::CkType) {
                    const Id proof = proofOf(v);
                    if (proof == v) {
                        out.push_back(v);
                        continue;
                    }
                    if (proof != kNo) {
                        replace(v, proof);
                        continue;
                    }
                }
                Node& n2 = g.nodes[v];  // (`proofOf` makes nodes)
                const std::uint16_t fl = kOps[int(n2.op)].flags;
                if (fl & nf::Pure) {
                    List<Id>& same = table[keyOf(n2)];
                    Id twin = kNo;
                    for (Id x : same)
                        if (dominates(g.nodes[x].block, b)) {
                            twin = x;
                            break;
                        }
                    if (twin != kNo) {
                        g.nodes[twin].type &= n2.type ? n2.type : std::uint16_t(0xFFFF);
                        replace(v, twin);
                        continue;
                    }
                    same.push_back(v);
                }
                learnCheck(v);
                out.push_back(v);
            }
            bl.code = out;
        }
        for (const auto& [b, p] : proofs) {
            auto& code = g.blocks[b].code;
            code.insert(std::find_if_not(code.begin(), code.end(), [&](Id v) { return g.nodes[v].op == NOp::Phi; }), p);
        }
        proofs.clear();
        settle();
        sweep();
    }

    // ---- blocks no way leads to ----
    void cutEdge(std::uint32_t from, std::uint32_t to)
    {
        GBlock& t = g.blocks[to];
        const auto it = std::find(t.preds.begin(), t.preds.end(), from);
        const std::size_t k = std::size_t(it - t.preds.begin());
        t.preds.erase(it);
        for (Id v : t.code)
            if (g.nodes[v].op == NOp::Phi) {
                auto& l = g.lists[g.nodes[v].ext];
                l.erase(l.begin() + std::ptrdiff_t(k));
            }
    }
    void sweep()
    {
        List<std::uint8_t> seen(g.blocks.size(), 0);
        List<std::uint32_t> work{0};
        seen[0] = 1;
        while (!work.empty()) {
            const std::uint32_t b = work.back();
            work.pop_back();
            for (std::uint32_t s : g.blocks[b].succs)
                if (!seen[s]) {
                    seen[s] = 1;
                    work.push_back(s);
                }
        }
        bool any = false;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b)
            if (!seen[b] && !g.blocks[b].gone) {
                any = true;
                for (std::uint32_t s : g.blocks[b].succs)
                    if (seen[s])
                        cutEdge(b, s);
                g.blocks[b].succs.clear();
                g.blocks[b].gone = true;
                for (Id v : g.blocks[b].code)
                    g.nodes[v].op = NOp::Dead;
                g.blocks[b].code.clear();
            }
        if (any)
            shape();
        phis();
    }
    /// A phi of one value is that value.
    void phis()
    {
        // Per phi: the one value that comes in, as far as is known (kNo: none yet), or itself. (Two that only name each other and it are it.)
        List<Id> is(g.nodes.size(), kNo);
        const auto isPhi = [&](Id v) { return g.nodes[v].op == NOp::Phi && g.nodes[v].alias == kNo; };
        for (bool changed = true; changed;) {
            changed = false;
            for (GBlock& b : g.blocks)
                for (Id v : b.code) {
                    if (g.nodes[v].op != NOp::Phi && g.nodes[v].op != NOp::Dead)
                        break;  // (a block's phis are at its start)
                    if (!isPhi(v) || is[v] == v)
                        continue;
                    Id one = kNo;
                    for (Id x : g.lists[g.nodes[v].ext]) {
                        x = g.real(x);
                        x = isPhi(x) ? is[x] : x;
                        if (x != kNo)
                            one = one == kNo || one == x ? x : v;
                    }
                    if (one != is[v]) {
                        is[v] = one;
                        changed = true;
                    }
                }
        }
        for (GBlock& b : g.blocks)
            for (Id v : b.code)
                if (isPhi(v) && is[v] != v && is[v] != kNo)
                    replace(v, is[v]);
        settle();
    }
    /// Dominators, loops and depths again (blocks stay in order; ways only go away).
    void shape()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        for (GBlock& b : g.blocks) {
            b.idom = kNo;
            b.loop = kNo;
            b.depth = 0;
            b.header = false;
        }
        for (std::uint32_t b = 1; b < nb; ++b) {
            GBlock& bl = g.blocks[b];
            if (bl.gone)
                continue;
            std::uint32_t d = kNo;
            for (std::uint32_t p : bl.preds) {
                if (p >= b)
                    continue;  // (a way back: its source is dominated by this)
                if (d == kNo) {
                    d = p;
                    continue;
                }
                std::uint32_t x = p;
                while (x != d) {
                    while (x > d)
                        x = g.blocks[x].idom;
                    while (d > x)
                        d = g.blocks[d].idom;
                }
            }
            bl.idom = d;
        }
        // Each block's number in a walk of the tree of these, and how many it has below it (`dominates`).
        for (GBlock& b : g.blocks)
            b.domSize = 1;
        for (std::uint32_t b = nb; b-- > 1;)
            if (const std::uint32_t d = g.blocks[b].idom; d != kNo)
                g.blocks[d].domSize += g.blocks[b].domSize;
        List<std::uint32_t> next(nb, 0);
        std::uint32_t roots = 0;
        for (std::uint32_t b = 0; b < nb; ++b) {
            GBlock& bl = g.blocks[b];
            std::uint32_t& at = bl.idom != kNo ? next[bl.idom] : roots;
            bl.domAt = at;
            at += bl.domSize;
            next[b] = bl.domAt + 1;
        }
        for (std::uint32_t h = 0; h < nb; ++h) {
            List<std::uint32_t> work;
            List<std::uint8_t> in;
            for (std::uint32_t p : g.blocks[h].preds)
                if (p >= h) {
                    if (in.empty()) {
                        in.assign(nb, 0);
                        in[h] = 1;
                    }
                    if (!in[p]) {
                        in[p] = 1;
                        work.push_back(p);
                    }
                }
            if (in.empty())
                continue;
            while (!work.empty()) {
                const std::uint32_t b = work.back();
                work.pop_back();
                for (std::uint32_t p : g.blocks[b].preds)
                    if (!in[p]) {
                        in[p] = 1;
                        work.push_back(p);
                    }
            }
            g.blocks[h].header = true;
            for (std::uint32_t b = h; b < nb; ++b)
                if (in[b]) {
                    g.blocks[b].loop = h;
                    ++g.blocks[b].depth;
                }
        }
    }

    // ---- memory ----
    // A place a load names, or a fact a check states. What each instruction does to each: gives it a value, or takes it away.
    struct Place
    {
        std::uint8_t kind;  // NOp of the load or check
        Id base, index;
        std::uint64_t more;  // the slot's number; the shape, the class
        std::uint8_t cond = 0;  // which question of its kind (`in` or `hasOwnProperty`)
        bool operator<(const Place& o) const
        {
            return std::tie(kind, base, index, more, cond) < std::tie(o.kind, o.base, o.index, o.more, o.cond);
        }
    };
    struct PlaceInfo
    {
        std::uint16_t reads;
        std::uint64_t shape;  ///< LdSlot: of the object, as it was checked; CkShape: the one all of them ask for (0: several)
        Rep rep;
        bool check;
    };
    static std::uint64_t slotShape(const Node& n) { return n.imm >> 32; }
    static std::uint32_t slotIndex(const Node& n) { return std::uint32_t(n.imm); }
    /// What an object that takes a property must not have: `CkFlags` asks for nothing else, and no new object has it.
    static constexpr std::uint32_t kGrowing = cellflags::kIsProto | cellflags::kNotExtensible;
    Place placeOf(const Node& n) const
    {
        switch (n.op) {
        case NOp::LdSlot: return {std::uint8_t(NOp::LdSlot), n.in[0], kNo, slotIndex(n)};
        case NOp::LdElem: case NOp::LdElemF: case NOp::LdTyped:
            return {std::uint8_t(n.op), n.in[0], n.in[1], n.aux | (std::uint64_t(n.flag & kFImm) << 40) | (n.flag & kFImm ? n.imm : 0) << 41};
        case NOp::CkShape: return {std::uint8_t(NOp::CkShape), n.in[0], kNo, 0};
        case NOp::CkFlags: return {std::uint8_t(NOp::CkFlags), n.in[0], kNo, n.aux};
        // (The other input is the check before it, no part of the place.)
        case NOp::LdOut: case NOp::LdLen: case NOp::LdElems: case NOp::LdPacked: case NOp::LdTyLen: case NOp::LdTyData:
            return {std::uint8_t(n.op), n.in[0], kNo, n.imm ^ (std::uint64_t(n.aux) << 48)};
        case NOp::LdPoly:
            // (By the table, one name is one place, whatever shapes were seen where it is read.)
            if ((n.flag & kFTable) && n.imm)
                return {std::uint8_t(n.op), n.in[0], kNo, n.imm, n.cond};
            [[fallthrough]];
        default: return {std::uint8_t(n.op), n.in[0], n.in[1], n.imm ^ (std::uint64_t(n.aux) << 48), n.cond};
        }
    }
    bool fresh1(Id v) const
    {
        const Node& n = g.nodes[v];
        return n.op == NOp::NewObj || n.op == NOp::NewArr || n.op == NOp::NewClos || n.op == NOp::NewBox || (n.op == NOp::CallC && g.callees[n.aux].made);
    }
    /// Per node: an object that only the code here sees (`findOwn`).
    List<std::uint8_t> own{};
    bool isOwn(Id v) const { return v < own.size() && own[v]; }
    /// A store of a live cell where a scan would look for it, which nothing else reads: no use of what need not be made.
    static bool onlyScanned(const Node& n) { return n.op == NOp::StFrame && n.cond; }
    /// Whether what `n` throws is caught here: it writes the registers of its state to the frame, where the handler reads them.
    /// What such a state names has to be made.
    bool caught(const Node& n) const
    {
        const auto& all = g.code->handlers;
        return (n.op == NOp::ArrCall || n.op == NOp::PutElem) && std::any_of(all.begin(), all.end(), [&](const Handler& h) { return h.start <= n.bc && n.bc < h.end; });
    }
    /// The objects made here that go nowhere: their slots are read and written, and ways out name them. With `stored`, they
    /// may be in slots of each other, and nothing reads them.
    void findOwn(bool stored)
    {
        own.assign(g.nodes.size(), 0);
        bool any = false;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (g.nodes[v].op == NOp::NewObj)
                    own[v] = 1, any = true;
        const auto inside = [&](Id o, std::uint32_t slot) { return slot < (g.nodes[o].aux & 0xFF); };
        for (bool changed = any; changed;) {
            changed = false;
            const auto away = [&](Id x) {
                if (own[x])
                    changed = true, own[x] = 0;
            };
            for (const GBlock& b : g.blocks)
                for (Id v : b.code) {
                    const Node& n = g.nodes[v];
                    if (onlyScanned(n))
                        continue;
                    if (caught(n))
                        g.eachState(n, [&](std::uint16_t, Id x) { away(x); });
                    if (const Id o = n.in[0]; o != kNo && own[o]) {
                        const bool put = n.op == NOp::StSlot || n.op == NOp::StAdd;
                        if (put ? !inside(o, n.op == NOp::StAdd ? std::uint32_t(n.imm & 0xFFFF) : slotIndex(n)) : stored || (n.op != NOp::LdSlot && n.op != NOp::CkShape && n.op != NOp::CkFlags))
                            away(o);
                    }
                    if (const Id x = n.in[1]; x != kNo && own[x] && !(stored && (n.op == NOp::StSlot || n.op == NOp::StAdd) && own[n.in[0]]))
                        away(x);
                    for (int k = 2; k < 4; ++k)
                        if (n.in[k] != kNo)
                            away(n.in[k]);
                    if (n.ext != kNo)
                        for (Id x : g.lists[n.ext])
                            if (x != kNo)
                                away(x);
                }
        }
    }
    /// Objects nothing but ways out want are not made: each such way makes them, from what their slots would hold.
    void objects()
    {
        for (GBlock& b : g.blocks)
            b.state = kNo;  // (nothing moves any more)
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        constexpr std::uint32_t kShape = 0xFF;  // the place of its shape beside those of its slots
        const auto key = [](Id o, std::uint32_t slot) { return std::uint64_t(o) << 8 | slot; };
        findOwn(true);
        List<std::uint8_t> bad(g.nodes.size(), 0);
        struct Way { Id node; std::uint32_t first, count, made, makes; };
        for (bool again = true; again;) {
            again = false;
            if (std::find(own.begin(), own.end(), 1) == own.end())
                return;
            const std::size_t nodes = g.nodes.size(), lists = g.lists.size(), regs = g.regs.size(), made = g.unmade.size();
            Id undef = kNo;
            List<Map<std::uint64_t, std::uint64_t>> end(nb);  // what is stored last, or the shape
            HashMap<std::uint64_t, std::uint64_t> start[2];
            List<List<Id>> newPhis(nb);
            List<Way> ways;
            const auto drop = [&](Id o) {
                if (!bad[o])
                    again = true, bad[o] = 1;
            };
            const auto nothing = [&] {
                if (undef == kNo) {
                    undef = newNode(NOp::KTag, 0, 0);
                    g.nodes[undef].imm = JSValue::undefined().bits;
                    g.nodes[undef].type = ty::Undef;
                }
                return undef;
            };
            const auto step = [&](Map<std::uint64_t, std::uint64_t>& now, Id v) {
                const Node n = g.nodes[v];
                if (n.op == NOp::NewObj && own[v]) {
                    for (std::uint32_t s = 0; s < (n.aux & 0xFF); ++s)
                        now[key(v, s)] = nothing();
                    now[key(v, kShape)] = std::uint32_t(n.imm);
                } else if ((n.op == NOp::StSlot || n.op == NOp::StAdd) && own[n.in[0]]) {
                    now[key(n.in[0], n.op == NOp::StAdd ? std::uint32_t(n.imm & 0xFFFF) : slotIndex(n))] = n.in[1];
                    if (n.op == NOp::StAdd)
                        now[key(n.in[0], kShape)] = n.aux;
                }
            };
            for (std::uint32_t b = 0; b < nb; ++b)
                for (Id v : g.blocks[b].code)
                    step(end[b], v);
            std::function<std::uint64_t(std::uint32_t, std::uint64_t)> atStart, atEnd;
            atEnd = [&](std::uint32_t b, std::uint64_t k) {
                const auto it = end[b].find(k);
                return it != end[b].end() ? it->second : atStart(b, k);
            };
            const auto real = [&](std::uint64_t k, std::uint64_t x) { return (k & 0xFF) == kShape ? x : std::uint64_t(g.real(Id(x))); };
            atStart = [&](std::uint32_t b, std::uint64_t k) -> std::uint64_t {
                auto& memo = start[(k & 0xFF) == kShape];
                const std::uint64_t at = std::uint64_t(b) << 40 | k;
                if (const auto it = memo.find(at); it != memo.end())
                    return real(k, it->second);
                const List<std::uint32_t>& from = g.blocks[b].preds;
                const Id o = Id(k >> 8);
                if ((k & 0xFF) == kShape) {
                    // One shape on all ways here, or it is made.
                    std::uint64_t s = 0;
                    List<std::uint32_t> work{b};
                    List<std::uint8_t> seen(nb, 0);
                    while (!work.empty()) {
                        const List<std::uint32_t>& preds = g.blocks[work.back()].preds;
                        work.pop_back();
                        if (preds.empty())
                            drop(o);  // (it is made before all its uses: never here)
                        for (std::uint32_t q : preds) {
                            if (const auto it = end[q].find(k); it != end[q].end()) {
                                if (s && s != it->second)
                                    drop(o);
                                s = it->second;
                            } else if (!std::exchange(seen[q], 1)) {
                                work.push_back(q);
                            }
                        }
                    }
                    return memo[at] = s;
                }
                if (from.empty()) {
                    drop(o);
                    return memo[at] = nothing();
                }
                if (from.size() == 1)
                    return memo[at] = atEnd(from[0], k);
                const Id phi = newNode(NOp::Phi, b, g.blocks[b].bc);
                g.nodes[phi].rep = Rep::Tag;
                g.nodes[phi].type = ty::Any | ty::Hole | ty::Uninit;
                memo[at] = phi;
                List<Id> in;
                for (std::uint32_t q : from)
                    in.push_back(Id(atEnd(q, k)));
                Id one = kNo;
                bool same = true;
                for (Id x : in)
                    if (g.real(x) != phi) {
                        same = same && (one == kNo || one == g.real(x));
                        one = g.real(x);
                    }
                if (same && one != kNo) {
                    replace(phi, one);
                    return memo[at] = one;
                }
                for (Id x : in)
                    if (const Id y = g.real(x); y < own.size() && own[y])
                        drop(y);
                g.nodes[phi].ext = std::uint32_t(g.lists.size());
                g.lists.push_back(std::move(in));
                newPhis[b].push_back(phi);
                return phi;
            };
            // What each way out has to make.
            for (std::uint32_t b = 0; b < nb; ++b) {
                Map<std::uint64_t, std::uint64_t> now;
                for (Id v : g.blocks[b].code) {
                    if (const std::uint32_t s = g.nodes[v].state; s != kNo) {
                        const State st = g.states[s];
                        bool some = false;
                        for (std::uint32_t k = st.first; k < st.first + st.count; ++k)
                            some = some || own[g.regs[k].second];
                        if (some) {
                            Way w{v, std::uint32_t(g.regs.size()), 0, std::uint32_t(g.unmade.size()), 0};
                            List<Id> list;
                            const auto put = [&](std::uint16_t r, Id x) {
                                if (x < own.size() && own[x]) {
                                    const std::size_t at = std::size_t(std::find(list.begin(), list.end(), x) - list.begin());
                                    if (at == list.size())
                                        list.push_back(x);
                                    x = kUnmade + Id(at);
                                } else if (r == kSlotReg && (g.nodes[x].op == NOp::BoxF64 || g.nodes[x].op == NOp::BoxI32)) {
                                    x = g.nodes[x].in[0];
                                }
                                g.regs.emplace_back(r, x);
                            };
                            for (std::uint32_t k = st.first; k < st.first + st.count; ++k)
                                put(g.regs[k].first, g.regs[k].second);
                            const auto get = [&](std::uint64_t k) {
                                const auto it = now.find(k);
                                return it != now.end() ? real(k, it->second) : atStart(b, k);
                            };
                            for (std::size_t j = 0; j < list.size(); ++j) {
                                const Id o = list[j];
                                Unmade u{std::uint32_t(get(key(o, kShape))), g.nodes[o].aux & 0xFF, std::uint32_t(g.regs.size()) - w.first, 0};
                                u.count = u.aux;
                                for (std::uint32_t i = 0; i < u.aux; ++i)
                                    put(kSlotReg, g.real(Id(get(key(o, i)))));
                                while (u.count && !unmade(g.regs.back().second) && g.nodes[g.regs.back().second].op == NOp::KTag &&
                                       g.nodes[g.regs.back().second].imm == JSValue::undefined().bits)
                                    --u.count, g.regs.pop_back();
                                g.unmade.push_back(u);
                            }
                            if (list.size() > kMostUnmade)
                                drop(list[0]);
                            w.makes = std::uint32_t(list.size());
                            w.count = std::uint32_t(g.regs.size()) - w.first;
                            ways.push_back(w);
                        }
                    }
                    step(now, v);
                }
            }
            if (again) {
                // (One of them has to be made: once more without it.)
                g.nodes.resize(nodes);
                g.lists.resize(lists);
                g.regs.resize(regs);
                g.unmade.resize(made);
                findOwn(true);
                for (std::size_t v = 0; v < own.size(); ++v)
                    if (bad[v])
                        own[v] = 0;
                for (bool more = true; more;) {  // what is stored in one that is made
                    more = false;
                    for (const GBlock& b : g.blocks)
                        for (Id v : b.code) {
                            const Node& n = g.nodes[v];
                            if ((n.op == NOp::StSlot || n.op == NOp::StAdd) && !own[n.in[0]] && own[n.in[1]])
                                more = true, own[n.in[1]] = 0;
                        }
                }
                continue;
            }
            for (const Way& w : ways) {
                State s = g.states[g.nodes[w.node].state];
                s.first = w.first, s.count = w.count, s.made = w.made, s.makes = w.makes;
                g.nodes[w.node].state = std::uint32_t(g.states.size());
                g.states.push_back(s);
            }
            for (GBlock& b : g.blocks) {
                const std::size_t at = std::size_t(&b - g.blocks.data());
                b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) {
                    Node& n = g.nodes[v];
                    if (!(own[v] || ((n.op == NOp::StSlot || n.op == NOp::StAdd || n.op == NOp::StFrame) && own[n.in[0]])))
                        return false;
                    n = Node{};
                    return true;
                }), b.code.end());
                for (Id p : newPhis[at])
                    if (g.nodes[p].op == NOp::Phi)
                        b.code.insert(b.code.begin(), p);
            }
            if (undef != kNo)
                g.blocks[0].code.insert(std::find_if_not(g.blocks[0].code.begin(), g.blocks[0].code.end(), [&](Id v) { return g.nodes[v].op == NOp::Phi || g.nodes[v].op == NOp::Param; }), undef);
        }
        settle();
        phis();
        dead();
    }
    /// State `s` with closure `v` made on the way out.
    std::uint32_t without(std::uint32_t s, Id v)
    {
        State st = g.states[s];
        const std::uint32_t from = st.first, first = std::uint32_t(g.regs.size());
        for (std::uint32_t k = 0; k < st.count; ++k) {
            auto r = g.regs[from + k];
            if (r.second == v)
                r.second = kUnmade + st.makes;
            g.regs.push_back(r);
        }
        st.first = first;
        ownMade(st);
        const List<Id>& boxes = g.lists[g.nodes[v].ext];
        g.unmade.push_back({Unmade::kClosure, g.nodes[v].bc, std::uint32_t(g.regs.size()) - first, std::uint32_t(boxes.size())});
        for (Id x : boxes)
            g.regs.emplace_back(kSlotReg, x);
        st.count = std::uint32_t(g.regs.size()) - first;
        ++st.makes;
        g.states.push_back(st);
        return std::uint32_t(g.states.size() - 1);
    }
    /// Short array literals, and the arrays of a Map's entries (`GraphLower::pairOf`), of which only elements and the length are
    /// read: those reads give what was put in, and an array that nothing but ways out want then is not made: they name a `Lit`,
    /// one for each number of elements it has by then.
    bool literals()
    {
        struct Array { Id made; List<Id> puts; bool good = true, open = false; Id same = kNo; };
        List<Array> all;
        List<std::uint32_t> of(g.nodes.size(), kNo);  // which array: of the array, and of `LdElems`
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (const Node& n = g.nodes[v]; n.op == NOp::NewArr && ObjClass(n.aux) != ObjClass::Arguments &&
                                                 (g.code->code[n.bc].opcode() == Op::NewArray || g.code->code[n.bc].opcode() == Op::IterNext)) {
                    of[v] = std::uint32_t(all.size());
                    all.push_back({v, {}});
                }
        if (all.empty())
            return false;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (const Node& n = g.nodes[v]; n.op == NOp::LdElems && of[n.in[0]] != kNo)
                    of[v] = of[n.in[0]];
        // The elements read from an array that are no holes: the block that reads one asks so before anything goes on.
        List<Id> read(g.nodes.size(), kNo);  // the block so far, then `sure`
        constexpr Id sure = kNo - 1;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                const Node& n = g.nodes[v];
                if (n.op == NOp::LdElem)
                    read[v] = Id(&b - g.blocks.data());
                else if (n.op == NOp::CkNotBits && n.imm == JSValue::hole().bits && read[n.in[0]] == Id(&b - g.blocks.data()))
                    read[n.in[0]] = sure;
                if (onlyScanned(n))
                    continue;
                if (caught(n))
                    g.eachState(n, [&](std::uint16_t, Id x) {
                        if (of[x] != kNo)
                            all[of[x]].good = false;
                    });
                for (int k = 0; k < 4; ++k) {
                    if (n.in[k] == kNo || of[n.in[k]] == kNo)
                        continue;
                    Array& a = all[of[n.in[k]]];
                    const bool in = g.nodes[n.in[k]].op == NOp::LdElems;
                    if (k == 0 && !in && n.op == NOp::StLit) {
                        // (The key of an entry that is there is no hole.)
                        const bool there = read[n.in[1]] == sure || g.nodes[n.in[1]].op == NOp::TabVal;
                        a.good = a.good && n.aux == a.puts.size() && !(g.nodes[n.in[1]].type & (ty::Uninit | ty::Box | (there ? 0 : ty::Hole)));
                        a.puts.push_back(v);
                        a.same = n.in[2];
                    } else if (n.op == NOp::CallC && k == 0 && !in && g.callees[n.aux].reads) {
                        a.open = true;
                    } else {
                        a.good = a.good && k == 0 &&
                                 (in ? n.op == NOp::LdElem
                                     : (n.op == NOp::CkType && (n.aux & ty::Obj)) || (n.op == NOp::CkShape && n.imm == g.arrayShape) ||
                                           (n.op == NOp::CkCls && (n.aux == g.nodes[a.made].aux || ((n.aux & 256) && (n.aux & 0x1F) == (g.nodes[a.made].aux & 0x1F)))) || n.op == NOp::LdLen || n.op == NOp::LdLenAny ||
                                           n.op == NOp::LdElems || n.op == NOp::LdElemAny);
                    }
                }
                if (n.ext != kNo)
                    for (Id x : g.lists[n.ext])
                        if (x != kNo && of[x] != kNo)
                            all[of[x]].good = false;
            }
        bool any = false;
        List<std::pair<std::uint32_t, Id>> loops;  // that read an array made before them at places they count
        for (GBlock& b : g.blocks)
            for (Id v : b.code) {
                Node& n = g.nodes[v];
                if (n.in[0] == kNo || of[n.in[0]] == kNo || n.op == NOp::StLit || n.op == NOp::StFrame)
                    continue;
                Array& a = all[of[n.in[0]]];
                if (!a.good || n.op == NOp::LdElems || n.op == NOp::CallC)
                    continue;
                if (n.op == NOp::LdElem || n.op == NOp::LdElemAny) {
                    const Node& i = g.nodes[g.real(n.in[1])];
                    const bool past = i.op == NOp::KI32 && i.imm >= a.puts.size() && i.imm < 1u << 31 && n.op == NOp::LdElemAny && n.cond && n.cond != 3;
                    if (i.op != NOp::KI32 || (i.imm >= a.puts.size() && !past)) {
                        a.open = true;
                        if (i.op != NOp::KI32 && b.loop != kNo && !inLoop(g.nodes[a.made].block, b.loop))
                            loops.emplace_back(b.loop, a.made);
                        continue;
                    }
                    if (past)
                        toConst(n, NOp::KTag, n.cond != 2 ? JSValue::hole().bits : JSValue::undefined().bits, n.cond != 2 ? ty::Hole : ty::Undef);
                    else
                        replace(v, g.real(g.nodes[a.puts[i.imm]].in[1]));
                } else if (n.op == NOp::LdLen || n.op == NOp::LdLenAny) {
                    toInt(n, std::int64_t(a.puts.size()));
                } else {
                    toConst(n, NOp::Proof, 0, 0);
                }
                any = true;
            }
        for (const Array& a : all)
            if (a.good && !a.open && literals_ < kMostUnmade)
                unmake(a.made, a.puts), any = true;
        settle();
        // A loop along one, of rounds that are known: all of them one after the other, and each reads at a place that is known.
        for (const auto& [h, made] : loops)
            if (const Ends e = endOf(h, made, std::uint32_t(all[of[made]].puts.size())); e.test != kNo && unrollOne(h, &e)) {
                values();
                return true;
            }
        // One of constants, which is read where no place is known or searched: one array for all rounds. The ways out make their own.
        for (const Array& a : all)
            if (a.good && a.open && a.same != kNo && literals_ < kMostUnmade) {
                const Id same = g.real(a.same);
                for (GBlock& b : g.blocks)
                    for (Id v : b.code)
                        if (Node& n = g.nodes[v]; n.in[0] == a.made && n.op != NOp::StLit)
                            n.in[0] = same;
                unmake(a.made, a.puts);
                any = true;
            }
        settle();
        return any;
    }
    /// Boxes of variables that only loads, stores and ways out name (a function that captures them is made on ways that never ran):
    /// the loads give what was stored last, and where a way out names the box it names a `Lit` of that. So may functions that only
    /// ways out name (their calls are in place) have them: each way out names a `Lit` of the function with the boxes as they are there.
    bool boxes()
    {
        List<Id> of(g.nodes.size(), kNo);  // which box: of what makes it, and of each store
        std::size_t count = 0;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (g.nodes[v].op == NOp::NewBox)
                    of[v] = v, ++count;
        if (!count)
            return false;
        List<std::uint8_t> closure(g.nodes.size(), 0);  // the functions that only ways out name, then those of them with such a box
        std::size_t closures = 0;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (g.nodes[v].op == NOp::NewClos)
                    closure[v] = 1, ++closures;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                if (!onlyScanned(g.nodes[v]))
                    g.eachIn(g.nodes[v], [&](Id x) { closure[x] = 0; });
                if (caught(g.nodes[v]))
                    g.eachState(g.nodes[v], [&](std::uint16_t, Id x) { closure[x] = 0, of[x] = kNo; });
            }
        if (literals_ + count + closures > kMostUnmade)
            closure.assign(g.nodes.size(), 0);
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                const Node& n = g.nodes[v];
                if (closure[v] || onlyScanned(n))
                    continue;
                for (int k = 0; k < 4; ++k)
                    if (const Id x = n.in[k]; x != kNo && of[x] != kNo && !(k == 0 && (n.op == NOp::LdBox || n.op == NOp::StBox)))
                        of[x] = kNo;
                if (n.ext != kNo)
                    for (Id x : g.lists[n.ext])
                        if (x != kNo)
                            of[x] = kNo;
            }
        bool any = false;
        const auto lit = [&](Id v, List<Id> in, std::uint16_t type = ty::Box) {
            toConst(g.nodes[v], NOp::Lit, 0, type);
            g.nodes[v].ext = std::uint32_t(g.lists.size());
            g.lists.push_back(std::move(in));
        };
        List<Map<Id, Id>> last(g.blocks.size());  // the last store of each box in each block
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b)
            for (Id v : g.blocks[b].code) {
                const Node n = g.nodes[v];
                if (n.op == NOp::NewBox && of[v] != kNo) {
                    if (literals_ >= kMostUnmade) {
                        of[v] = kNo;
                        continue;
                    }
                    ++literals_;
                    any = true;
                    last[b][v] = v;
                    lit(v, {n.in[0]});
                } else if (n.op == NOp::StBox && of[n.in[0]] != kNo) {
                    last[b][n.in[0]] = v;
                    of[v] = n.in[0];
                    lit(v, {n.in[1]});
                }
            }
        if (!any)
            return false;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (closure[v]) {
                    const List<Id>& in = g.lists[g.nodes[v].ext];
                    closure[v] = std::any_of(in.begin(), in.end(), [&](Id x) { return of[x] != kNo; });
                    literals_ += closure[v];
                }
        const auto value = [&](Id l) { return g.lists[g.nodes[g.real(l)].ext][0]; };
        Map<std::pair<Id, std::uint32_t>, Id> start;
        List<List<Id>> joins(g.blocks.size());  // the phi and the `Lit` of each box where stores meet
        std::function<Id(Id, std::uint32_t)> atStart;
        const auto atEnd = [&](Id o, std::uint32_t b) {
            const auto it = last[b].find(o);
            return it != last[b].end() ? it->second : atStart(o, b);
        };
        atStart = [&](Id o, std::uint32_t b) -> Id {
            if (const auto it = start.find({o, b}); it != start.end())
                return g.real(it->second);
            const List<std::uint32_t> from = g.blocks[b].preds;
            if (from.empty())
                return o;  // (it is made before all its uses: never here)
            if (from.size() == 1) {
                const Id l = atEnd(o, from[0]);
                return start[{o, b}] = l;
            }
            const Id phi = newNode(NOp::Phi, b, g.blocks[b].bc), join = newNode(NOp::Lit, b, g.nodes[o].bc);
            g.nodes[phi].rep = Rep::Tag;
            g.nodes[phi].type = ty::Any & ~ty::Box;
            lit(join, {phi});
            start[{o, b}] = join;
            List<Id> stores;
            for (std::uint32_t q : from)
                stores.push_back(atEnd(o, q));
            Id one = kNo;
            bool same = true;
            for (Id l : stores)
                if (g.real(l) != join) {
                    same = same && (one == kNo || one == g.real(l));
                    one = g.real(l);
                }
            if (same && one != kNo) {
                replace(phi, value(one));
                replace(join, one);
                return one;
            }
            for (Id& l : stores)
                l = value(l);
            g.nodes[phi].ext = std::uint32_t(g.lists.size());
            g.lists.push_back(std::move(stores));
            joins[b].push_back(phi), joins[b].push_back(join);
            return join;
        };
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            if (g.blocks[b].gone)
                continue;
            Map<Id, Id> stands;
            const auto now = [&](Id o) {
                const auto it = stands.find(o);
                return it != stands.end() ? it->second : atStart(o, b);
            };
            const auto ours = [&](Id x) { return x < of.size() && (of[x] != kNo || closure[x]); };
            Map<std::uint32_t, std::uint32_t> done;  // the states with the boxes as they are here
            Map<Id, Id> with;                        // and the functions
            List<Id> code;
            const auto name = [&](std::uint32_t& s) {
                if (s == kNo)
                    return;
                const auto [it, added] = done.emplace(s, s);
                if (added) {
                    State st = g.states[s];
                    if (std::any_of(g.regs.begin() + st.first, g.regs.begin() + st.first + st.count, [&](const auto& r) { return ours(r.second); })) {
                        const std::uint32_t first = std::uint32_t(g.regs.size());
                        for (std::uint32_t k = st.first; k < st.first + st.count; ++k) {
                            const auto r = g.regs[k];
                            Id x = r.second;
                            if (ours(x) && closure[x]) {
                                Id& made = with.emplace(x, kNo).first->second;
                                if (made == kNo) {
                                    List<Id> in = g.lists[g.nodes[x].ext];
                                    for (Id& y : in)
                                        y = of[y] != kNo ? now(of[y]) : y;
                                    made = newNode(NOp::Lit, b, g.nodes[x].bc);
                                    lit(made, std::move(in), ty::Obj);
                                    g.nodes[made].aux = 1;
                                    code.push_back(made);
                                }
                                x = made;
                            } else if (ours(x)) {
                                x = now(of[x]);
                            }
                            g.regs.emplace_back(r.first, x);
                        }
                        st.first = first;
                        it->second = std::uint32_t(g.states.size());
                        g.states.push_back(st);
                    }
                }
                s = it->second;
            };
            bool front = true;
            for (Id v : g.blocks[b].code) {
                if (front && g.nodes[v].op != NOp::Phi) {
                    front = false;
                    std::uint32_t s = g.blocks[b].state;
                    name(s);
                    g.blocks[b].state = s;
                }
                if (g.nodes[v].op == NOp::Lit && of[v] != kNo) {
                    stands[of[v]] = v;
                    done.clear();
                    with.clear();
                    code.push_back(v);
                    continue;
                }
                if (closure[v] || (g.nodes[v].op == NOp::StFrame && ours(g.nodes[v].in[0]))) {
                    g.nodes[v].op = NOp::Dead;
                    continue;
                }
                std::uint32_t s = g.nodes[v].state;
                name(s);
                g.nodes[v].state = s;
                code.push_back(v);
                if (g.nodes[v].op == NOp::LdBox && of[g.nodes[v].in[0]] != kNo) {
                    const Id x = value(now(of[g.nodes[v].in[0]]));
                    replace(v, x);
                }
            }
            g.blocks[b].code = std::move(code);
        }
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            auto& code = g.blocks[b].code;
            for (std::size_t k = 0; k < joins[b].size(); k += 2) {
                code.insert(std::find_if(code.begin(), code.end(), [&](Id x) { return g.nodes[x].op != NOp::Phi; }), joins[b][k + 1]);
                code.insert(code.begin(), joins[b][k]);
            }
        }
        settle();
        phis();
        dead();
        return true;
    }
    /// Where a loop ends: the test of a branch out of it, what that says then, and the round, from 0.
    struct Ends
    {
        Id test = kNo;
        bool says = false;
        std::uint32_t round = 0;
    };
    static constexpr std::uint32_t kWholeRounds = 9;  ///< the most rounds a loop is copied for (the last may only ask)
    /// The first end of the loop `h` that a count from a known number to a known number says, or that of a walk along `array`, which has
    /// `length` elements.
    Ends endOf(std::uint32_t h, Id array, std::uint32_t length) const
    {
        Ends e;
        e.round = kWholeRounds;
        if (g.blocks[h].preds.size() != 2)
            return e;
        const std::size_t back = g.blocks[h].preds[0] >= h ? 0 : 1;
        const auto plus = [&](Id v, Id* of) -> std::int64_t {  // (`v` is `*of` and this)
            const Node& n = g.nodes[v];
            *of = v;
            const bool less = n.op == NOp::SubI || n.op == NOp::SubIO;
            if (!less && n.op != NOp::AddI && n.op != NOp::AddIO)
                return 0;
            const bool imm = n.flag & kFImm;
            if (!imm && g.nodes[g.real(n.in[1])].op != NOp::KI32)
                return 0;
            *of = g.real(n.in[0]);
            const std::int64_t k = std::int32_t(std::uint32_t(imm ? n.imm : g.nodes[g.real(n.in[1])].imm));
            return less ? -k : k;
        };
        for (std::uint32_t b = h; b < g.blocks.size(); ++b) {
            const GBlock& bl = g.blocks[b];
            if (bl.gone || !inLoop(b, h) || bl.succs.size() != 2 || !dominates(b, g.blocks[h].preds[back]) || inLoop(bl.succs[0], h) == inLoop(bl.succs[1], h) ||
                g.nodes[bl.code.back()].op != NOp::Br)
                continue;
            const bool says = !inLoop(bl.succs[0], h);
            const Id test = g.real(g.nodes[bl.code.back()].in[0]);
            const Node& c = g.nodes[test];
            Id x = c.in[0] == kNo ? kNo : g.real(c.in[0]);
            std::int64_t limit = length;
            std::uint8_t cond = GE;
            if (c.op == NOp::CmpT && c.cond == EQ && (c.flag & kFImm) && c.imm == JSValue::hole().bits && g.nodes[x].op == NOp::LdElemAny &&
                g.nodes[x].cond == 1 && g.real(g.nodes[x].in[0]) == array) {
                x = g.real(g.nodes[x].in[1]);
            } else if (c.op == NOp::CmpI && ((c.flag & kFImm) || g.nodes[g.real(c.in[1])].op == NOp::KI32)) {
                limit = std::int32_t(std::uint32_t(c.flag & kFImm ? c.imm : g.nodes[g.real(c.in[1])].imm));
                cond = c.cond;
            } else {
                continue;
            }
            Id i, j;
            const std::int64_t off = plus(x, &i);
            if (g.nodes[i].op != NOp::Phi || g.nodes[i].block != h)
                continue;
            const auto& in = g.lists[g.nodes[i].ext];
            const Node& first = g.nodes[g.real(in[1 - back])];
            const std::int64_t step = plus(g.real(in[back]), &j);
            if (first.op != NOp::KI32 || j != i || !step)
                continue;
            for (std::uint32_t k = 0; k < e.round; ++k) {
                const std::int64_t at = std::int32_t(std::uint32_t(first.imm)) + step * k + off;
                if (at != std::int32_t(at))
                    break;
                const bool is = cond == GE ? at >= limit : cond == LT ? at < limit : cond == GT ? at > limit : cond == LE ? at <= limit
                              : cond == EQ ? at == limit : cond == NE ? at != limit : !says;
                if (is == says)
                    e = Ends{test, says, k};
            }
        }
        return e;
    }
    std::size_t literals_ = 0;
    /// The state `s` gets objects of its own to make, those it has already first.
    void ownMade(State& s)
    {
        const std::uint32_t made = std::uint32_t(g.unmade.size());
        for (std::uint32_t k = 0; k < s.makes; ++k)
            g.unmade.push_back(Unmade(g.unmade[s.made + k]));
        s.made = made;
    }
    void unmake(Id made, const List<Id>& puts)
    {
        ++literals_;
        const auto names = [&](std::uint32_t s) {
            for (std::uint32_t k = g.states[s].first, e = k + g.states[s].count; k < e; ++k)
                if (g.regs[k].second == made)
                    return true;
            return false;
        };
        Map<std::pair<std::uint32_t, Id>, std::uint32_t> done;
        const auto name = [&](std::uint32_t& s, Id now) {
            if (s == kNo || now == made || !names(s))
                return;
            std::uint32_t& to = done.emplace(std::make_pair(s, now), kNo).first->second;
            if (to == kNo) {
                State st = g.states[s];
                const std::uint32_t from = st.first;
                st.first = std::uint32_t(g.regs.size());
                for (std::uint32_t k = 0; k < st.count; ++k) {
                    const auto r = g.regs[from + k];
                    g.regs.emplace_back(r.first, r.second == made ? now : r.second);
                }
                to = std::uint32_t(g.states.size());
                g.states.push_back(st);
            }
            s = to;
        };
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            if (g.blocks[b].gone || !dominates(g.nodes[made].block, b))
                continue;
            Id now = made;
            for (Id p : puts)
                if (g.nodes[p].block != b && dominates(g.nodes[p].block, b))
                    now = p;
            if (g.nodes[made].block != b)
                name(g.blocks[b].state, now);
            for (Id v : g.blocks[b].code) {
                if (std::find(puts.begin(), puts.end(), v) != puts.end())
                    now = v;
                else
                    name(g.nodes[v].state, now);
            }
        }
        List<Id> in;
        const std::uint32_t bc = g.nodes[made].bc;
        const auto lit = [&](Id v) {
            toConst(g.nodes[v], NOp::Lit, 0, ty::Obj);
            g.nodes[v].bc = bc;
            g.nodes[v].ext = std::uint32_t(g.lists.size());
            g.lists.push_back(in);
        };
        lit(made);
        for (Id p : puts) {
            in.push_back(g.real(g.nodes[p].in[1]));
            lit(p);
        }
        for (GBlock& b : g.blocks)
            for (Id v : b.code)
                if ((g.nodes[v].op == NOp::LdElems || g.nodes[v].op == NOp::StFrame) && g.nodes[v].in[0] == made)
                    g.nodes[v].op = NOp::Dead;
    }
    /// The arrays of `literals`: made on the ways out.
    void arrays()
    {
        if (!literals_)
            return;
        List<std::uint32_t> done(g.states.size(), kNo);
        for (GBlock& b : g.blocks) {
            b.state = kNo;  // (nothing moves any more)
            for (Id v : b.code) {
                if (g.nodes[v].op == NOp::Lit || g.nodes[v].state == kNo)
                    continue;
                std::uint32_t& s = g.nodes[v].state;
                if (done[s] == kNo)
                    done[s] = withArrays(s);
                s = done[s];
            }
        }
        for (GBlock& b : g.blocks)
            b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) {
                if (g.nodes[v].op != NOp::Lit)
                    return false;
                g.nodes[v] = Node{};
                return true;
            }), b.code.end());
    }
    std::uint32_t withArrays(std::uint32_t s)
    {
        State st = g.states[s];
        const std::uint32_t from = st.first, first = std::uint32_t(g.regs.size()), was = st.makes;
        List<Id> lits;  // (what one is made of before it)
        const std::function<void(Id)> add = [&](Id x) {
            if (unmade(x) || g.nodes[x].op != NOp::Lit || std::find(lits.begin(), lits.end(), x) != lits.end())
                return;
            for (Id y : g.lists[g.nodes[x].ext])
                add(y);
            lits.push_back(x);
        };
        for (std::uint32_t k = 0; k < st.count; ++k)
            add(g.regs[from + k].second);
        if (lits.empty())
            return s;
        if (was + lits.size() > 2 * kMostUnmade)
            g.why = "more made on a way out than it has room for";
        const auto named = [&](Id x) {
            const auto at = std::find(lits.begin(), lits.end(), x);
            return at == lits.end() ? x : kUnmade + was + Id(at - lits.begin());
        };
        for (std::uint32_t k = 0; k < st.count; ++k) {
            const auto r = g.regs[from + k];
            g.regs.emplace_back(r.first, named(r.second));
        }
        st.first = first;
        ownMade(st);
        for (Id v : lits) {
            const List<Id>& in = g.lists[g.nodes[v].ext];
            g.unmade.push_back({g.nodes[v].type == ty::Box ? Unmade::kBox : g.nodes[v].aux ? Unmade::kClosure : Unmade::kArray, g.nodes[v].bc, std::uint32_t(g.regs.size()) - first, std::uint32_t(in.size())});
            for (Id x : in)
                g.regs.emplace_back(kSlotReg, g.nodes[x].op == NOp::BoxF64 || g.nodes[x].op == NOp::BoxI32 ? g.nodes[x].in[0] : named(x));
        }
        st.count = std::uint32_t(g.regs.size()) - first;
        st.makes = was + std::uint32_t(lits.size());
        g.states.push_back(st);
        return std::uint32_t(g.states.size() - 1);
    }
    /// A closure is made where all that wants it begins, when that is not on every way (`case` of a loop that names a helper
    /// function in each round); the ways out before that make it themselves.
    void closures()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        List<Id> all;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (g.nodes[v].op == NOp::NewClos)
                    all.push_back(v);
        for (Id v : all) {
            const std::uint32_t from = g.nodes[v].block;
            std::uint32_t to = kNo;
            const auto wanted = [&](std::uint32_t b) {
                if (to == kNo)
                    to = b;
                while (!dominates(to, b))
                    to = g.blocks[to].idom;
            };
            for (std::uint32_t b = 0; b < nb; ++b)
                for (Id w : g.blocks[b].code) {
                    const Node& n = g.nodes[w];
                    if (onlyScanned(n))
                        continue;
                    if (std::find(n.in, n.in + 4, v) != n.in + 4)
                        wanted(b);
                    if (caught(n))
                        g.eachState(n, [&](std::uint16_t, Id x) {
                            if (x == v)
                                wanted(b);
                        });
                    if (n.ext != kNo)
                        for (std::size_t k = 0; k < g.lists[n.ext].size(); ++k)
                            if (g.lists[n.ext][k] == v)
                                wanted(n.op == NOp::Phi ? g.blocks[b].preds[k] : b);
                }
            while (to != kNo && to != from && g.blocks[to].loop != kNo && !inLoop(from, g.blocks[to].loop))
                to = g.blocks[to].idom;  // (not in a loop that it was not made in)
            if (to == from)
                continue;
            const auto names = [&](std::uint32_t s) {
                for (std::uint32_t k = g.states[s].first, e = k + g.states[s].count; k < e; ++k)
                    if (g.regs[k].second == v)
                        return true;
                return false;
            };
            // Its place there: before the first use, at a node with a way out, up to which nothing happens.
            std::size_t place = 0;
            std::uint32_t state = kNo;
            List<std::uint8_t> later(nb, 0);  // reached from there, without making it again
            if (to != kNo) {
                const List<Id>& code = g.blocks[to].code;
                std::size_t use = 0;
                while (use + 1 < code.size() && std::find(g.nodes[code[use]].in, g.nodes[code[use]].in + 4, v) == g.nodes[code[use]].in + 4 &&
                       !(g.nodes[code[use]].op != NOp::Phi && g.nodes[code[use]].ext != kNo &&
                         std::find(g.lists[g.nodes[code[use]].ext].begin(), g.lists[g.nodes[code[use]].ext].end(), v) != g.lists[g.nodes[code[use]].ext].end()))
                    ++use;
                for (std::size_t k = use + 1; k-- > 0 && state == kNo;)
                    if (g.nodes[code[k]].state != kNo && g.nodes[code[k]].op != NOp::Phi)
                        state = g.nodes[code[k]].state, place = k;
                for (std::size_t k = use; k < code.size() && state == kNo; ++k) {
                    if (const std::uint32_t s = g.nodes[code[k]].state; s != kNo) {
                        // (Unless it names what is made in between.)
                        const auto between = [&](Id x) { return x != v && std::find(code.begin() + std::ptrdiff_t(use), code.begin() + std::ptrdiff_t(k), x) != code.begin() + std::ptrdiff_t(k); };
                        bool here = true;
                        for (std::uint32_t r = g.states[s].first, e = r + g.states[s].count; r < e; ++r)
                            here = here && !between(g.regs[r].second);
                        if (!here)
                            break;
                        state = s, place = use;
                    }
                    if ((g.flags(code[k]) & nf::Effect) && g.nodes[code[k]].op != NOp::StFrame)
                        break;
                }
                if (state == kNo || g.states[state].kind)
                    continue;
                List<std::uint32_t> work{to};
                while (!work.empty()) {
                    const std::uint32_t b = work.back();
                    work.pop_back();
                    for (std::uint32_t s : g.blocks[b].succs)
                        if (s != from && !later[s])
                            later[s] = 1, work.push_back(s);
                }
            }
            // The ways out that name it: behind its new place as before, elsewhere they make it.
            bool good = true;
            Map<std::uint32_t, std::uint32_t> now;
            List<Id> ways;
            for (std::uint32_t b = 0; b < nb && good; ++b) {
                const bool behind = to != kNo && dominates(to, b);
                for (std::size_t k = 0; k < g.blocks[b].code.size() && good; ++k) {
                    const Id w = g.blocks[b].code[k];
                    const std::uint32_t s = g.nodes[w].state;
                    if (w == v || s == kNo || (behind && (b != to || k >= place)) || !names(s))
                        continue;
                    good = !later[b] && g.states[s].makes < kMostUnmade;
                    ways.push_back(w);
                }
            }
            if (!good)
                continue;
            for (Id w : ways) {
                std::uint32_t& s = now.emplace(g.nodes[w].state, kNo).first->second;
                if (s == kNo)
                    s = without(g.nodes[w].state, v);
                g.nodes[w].state = s;
            }
            for (std::uint32_t b = 0; b < nb; ++b)
                if (auto& code = g.blocks[b].code; to == kNo || !dominates(to, b))
                    code.erase(std::remove_if(code.begin(), code.end(), [&](Id w) {
                        if (g.nodes[w].op != NOp::StFrame || g.nodes[w].in[0] != v)
                            return false;
                        g.nodes[w] = Node{};
                        return true;
                    }), code.end());
            auto& was = g.blocks[from].code;
            was.erase(std::find(was.begin(), was.end(), v));
            if (to == kNo) {
                g.nodes[v].op = NOp::Dead;
                continue;
            }
            g.nodes[v].aux = 1;
            g.nodes[v].block = to;
            g.nodes[v].state = names(state) ? without(state, v) : state;
            g.blocks[to].code.insert(g.blocks[to].code.begin() + std::ptrdiff_t(place), v);
        }
    }
    /// `s += c` of a variable in a box, with a character: the string goes on in place where the one in the box is what the last
    /// such addition here made, and nothing can have read it from there since. `in[2]` of the `Append` says so when the code runs.
    void builders()
    {
        struct Add
        {
            Id load, join, store;
        };
        List<Add> adds;
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (const Node& n = g.nodes[v]; n.op == NOp::Join && g.nodes[n.in[0]].op == NOp::LdBox && g.nodes[n.in[1]].op == NOp::CharStr &&
                                                g.nodes[n.in[0]].block == n.block)
                    adds.push_back({n.in[0], v, kNo});
        if (adds.empty())
            return;
        const auto box = [&](Id v) {  // (a variable of the function around has a node for each use)
            const Node& n = g.nodes[g.nodes[v].in[0]];
            return n.op == NOp::LdUpBox ? std::uint64_t(1) << 32 | n.imm : g.nodes[v].in[0];
        };
        // The string that was read goes to the addition only, its result to the box only, and no way out behind names them.
        List<std::uint8_t> bad(adds.size(), 0);
        for (const GBlock& b : g.blocks)
            for (std::size_t a = 0; a < adds.size(); ++a) {
                Add& x = adds[a];
                const bool here = g.nodes[x.join].block == std::uint32_t(&b - g.blocks.data());
                bool within = false;
                for (Id w : b.code) {
                    const Node& n = g.nodes[w];
                    within = within || (here && w == x.load);
                    if (here && n.op == NOp::StBox && n.in[1] == x.join && box(w) == box(x.load))
                        x.store = w;
                    else if (w != x.join && n.op != NOp::CkType)
                        g.eachIn(n, [&](Id i) { bad[a] = bad[a] || i == x.load || i == x.join; });
                    if (!within)
                        g.eachState(n, [&](std::uint16_t, Id i) { bad[a] = bad[a] || i == x.load || i == x.join; });
                    within = within && w != x.store;
                }
            }
        for (std::size_t a = adds.size(); a-- > 0;)
            if (bad[a] || adds[a].store == kNo)
                adds.erase(adds.begin() + std::ptrdiff_t(a));
        if (adds.empty())
            return;
        Id zero = kNo, one = kNo;
        const auto known = [&](bool v) {
            Id& k = v ? one : zero;
            if (k == kNo) {
                k = newNode(NOp::KI32, 0, 0);
                g.nodes[k].imm = v;
                g.nodes[k].type = ty::Int;
            }
            return k;
        };
        List<List<Id>> phis(nb);
        List<std::pair<Id, Id>> flags;
        for (const Add& add : adds) {
            const std::uint64_t place = box(add.load);
            // What `w` leaves of it: 1 the string is the box's alone, 0 it may not be, -1 as it was.
            const auto after = [&](Id w) {
                const Node& n = g.nodes[w];
                if (n.op == NOp::StBox || n.op == NOp::LdBox) {
                    for (const Add& x : adds)
                        if (box(x.load) == place && (w == x.store || w == x.load))
                            return w == x.store ? 1 : -1;
                    return box(w) != place && distinct(n.in[0], g.nodes[add.load].in[0]) ? -1 : 0;
                }
                return (writesOf(n) & mm::Box) || n.op == NOp::Generic || n.op == NOp::BrGen || n.op == NOp::CallJs ? 0 : -1;
            };
            const auto last = [&](std::uint32_t b, std::size_t to) {
                for (std::size_t k = to; k-- > 0;)
                    if (const int s = after(g.blocks[b].code[k]); s >= 0)
                        return known(s);
                return kNo;
            };
            List<Id> start(nb, kNo);
            std::function<Id(std::uint32_t)> atStart = [&](std::uint32_t b) {
                if (start[b] != kNo)
                    return start[b];
                const List<std::uint32_t>& from = g.blocks[b].preds;
                const auto atEnd = [&](std::uint32_t p) {
                    const Id k = last(p, g.blocks[p].code.size());
                    return k != kNo ? k : atStart(p);
                };
                if (from.empty())
                    return start[b] = known(false);
                if (from.size() == 1)
                    return start[b] = atEnd(from[0]);
                const Id phi = start[b] = newNode(NOp::Phi, b, g.blocks[b].bc);
                g.nodes[phi].rep = Rep::I32;
                g.nodes[phi].type = ty::Int;
                List<Id> in;
                for (std::uint32_t p : from)
                    in.push_back(atEnd(p));
                g.nodes[phi].ext = std::uint32_t(g.lists.size());
                g.lists.push_back(std::move(in));
                phis[b].push_back(phi);
                return phi;
            };
            const std::uint32_t b = g.nodes[add.join].block;
            const List<Id>& code = g.blocks[b].code;
            const Id k = last(b, std::size_t(std::find(code.begin(), code.end(), add.join) - code.begin()));
            flags.push_back({add.join, k != kNo ? k : atStart(b)});
        }
        for (const auto& [v, flag] : flags) {
            if (flag == zero)
                continue;
            Node& n = g.nodes[v];
            n.op = NOp::Append;
            n.in[1] = g.nodes[n.in[1]].in[0];
            n.in[2] = flag;
            n.aux = 2;
            n.type = ty::Str;
        }
        for (std::uint32_t b = 0; b < nb; ++b)
            g.blocks[b].code.insert(g.blocks[b].code.begin(), phis[b].begin(), phis[b].end());
        List<Id>& first = g.blocks[0].code;
        for (Id k : {zero, one})
            if (k != kNo)
                first.insert(std::find_if_not(first.begin(), first.end(), [&](Id v) { return g.nodes[v].op == NOp::Phi || g.nodes[v].op == NOp::Param; }), k);
        this->phis();
        dead();
    }
    static constexpr std::size_t kMostUnmade = 16;  ///< `scriptVmGraphExit` has room for so many, and as many `Lit`
    /// Whether two values surely are different cells.
    bool distinct(Id a, Id b) const
    {
        if (a == b)
            return false;
        if (isOwn(a) || isOwn(b))
            return true;
        const Node &x = g.nodes[a], &y = g.nodes[b];
        if (x.op == NOp::KTag && y.op == NOp::KTag)
            return x.imm != y.imm;  // (one constant has a node in each of two branches)
        auto older = [&](const Node& o, const Node& made) {  // o was there before `made` was
            return o.op == NOp::KTag || o.op == NOp::Param || (o.op != NOp::Phi && o.op != NOp::LdSlot && o.op != NOp::LdElem && o.op != NOp::LdBox && o.op != NOp::LdPoly &&
                                                             o.op != NOp::LdFrame && o.op != NOp::CallJs && dominates(o.block, made.block) && o.block != made.block);
        };
        if (fresh1(a) && (fresh1(b) || older(y, x)))
            return true;
        return fresh1(b) && older(x, y);
    }
    bool sameIndex(Id a, Id b) const
    {
        a = g.real(a), b = g.real(b);
        return a == b || (g.nodes[a].op == NOp::KI32 && g.nodes[b].op == NOp::KI32 && g.nodes[a].imm == g.nodes[b].imm);
    }
    bool sameValue(Id a, Id b) const
    {
        a = g.real(a), b = g.real(b);
        return a == b || (g.nodes[a].op == NOp::KTag && g.nodes[b].op == NOp::KTag && g.nodes[a].imm == g.nodes[b].imm);
    }
    /// The store `t` of an element leaves what a read `op` finds among the elements `from` as it is: an array of doubles is no array of
    /// values, and of a `StElemN` it is known which arrays it does not write (`storesOver`).
    bool apart(const Node& t, NOp op, Id from, Id index) const
    {
        if ((op == NOp::LdElem || op == NOp::LdElemF) && (t.op == NOp::StElemN || t.op == NOp::StElemF) && index != kNo && t.in[1] != kNo) {
            const Part x = partOf(t.in[1]), y = partOf(index);
            if (x.base == y.base && x.c != y.c)
                return true;
        }
        if (op == NOp::LdElemF)
            return t.op == NOp::StElemN;
        if (op != NOp::LdElem || t.op == NOp::StElemF)
            return op == NOp::LdElem;
        const Node& e = g.nodes[g.real(from)];
        return t.op == NOp::StElemN && t.ext != kNo && e.op == NOp::LdElems &&
               std::any_of(g.lists[t.ext].begin(), g.lists[t.ext].end(), [&](Id x) { return sameValue(x, e.in[0]); });
    }
    /// How a store takes places away: by the kind of memory they read (`mm`), of which the slots by shape and the facts of
    /// shapes are apart, as most stores leave most of those.
    static constexpr int kMemSlots = 9, kMemShapes = 10, kMems = 11;
    static std::uint32_t memsOfPlace(NOp op, std::uint16_t reads)
    {
        if (op == NOp::LdSlot)
            return 1u << kMemSlots;
        if (op == NOp::CkShape || op == NOp::CkShapes || op == NOp::CkCls || op == NOp::CkFlags || op == NOp::LdOut)
            return 1u << kMemShapes;
        return reads & mm::All;
    }
    bool memory()
    {
        findOwn(false);
        // The places loads and checks name.
        List<Place> places;
        List<PlaceInfo> info;
        List<std::uint32_t> mems;
        List<std::uint64_t> from;  // shapes some store here takes an object away from
        std::size_t loads = 0;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                loads += (g.flags(v) & nf::Load) != 0;
        std::size_t cap = 16;
        while (cap < 2 * loads)
            cap *= 2;
        List<std::uint32_t> table(cap, kNo);
        auto cell = [&](const Place& p) {
            std::uint64_t h = (std::uint64_t(p.base) << 32 | p.index) * base::kGoldenRatio64 ^ (p.more + p.kind + (std::uint64_t(p.cond) << 8)) * 0xC2B2AE3D27D4EB4Full;
            for (std::size_t k = (h ^ h >> 32) & (cap - 1);; k = (k + 1) & (cap - 1)) {
                if (table[k] == kNo)
                    return k;
                const Place& q = places[table[k]];
                if (q.kind == p.kind && q.base == p.base && q.index == p.index && q.more == p.more && q.cond == p.cond)
                    return k;
            }
        };
        List<std::uint32_t> placeAt(g.nodes.size(), kNo);  // of each load
        List<std::pair<std::uint32_t, std::uint32_t>> bySlot;  // slots by number
        List<std::uint32_t> shapes, boxes, elems;  // facts of shapes, but for classes; boxes; elements
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                const Node& n = g.nodes[v];
                if (n.op == NOp::StAdd)
                    from.push_back(n.imm >> 32);
                if (!(g.flags(v) & nf::Load))
                    continue;
                const Place p = placeOf(n);
                std::uint32_t& at = table[cell(p)];
                if (at == kNo) {
                    at = std::uint32_t(places.size());
                    places.push_back(p);
                    info.push_back({readsOf(n), n.op == NOp::LdSlot ? slotShape(n) : n.op == NOp::CkShape ? n.imm : 0, n.rep, (g.flags(v) & nf::Guard) != 0 && n.rep == Rep::None});
                    // (What nothing else sees, no call changes.)
                    mems.push_back(isOwn(n.in[0]) && (n.op == NOp::LdSlot || n.op == NOp::CkShape || n.op == NOp::CkFlags) ? 0 : memsOfPlace(n.op, readsOf(n)));
                    if (n.op == NOp::LdSlot)
                        bySlot.emplace_back(slotIndex(n), at);
                    else if (n.op == NOp::CkShape || n.op == NOp::CkShapes || n.op == NOp::CkFlags || n.op == NOp::LdOut)
                        shapes.push_back(at);
                    else if (n.op == NOp::LdBox)
                        boxes.push_back(at);
                    else if (readsOf(n) & mm::Elem)
                        elems.push_back(at);
                } else if ((n.op == NOp::LdSlot && info[at].shape != slotShape(n)) || (n.op == NOp::CkShape && info[at].shape != n.imm)) {
                    info[at].shape = 0;
                }
                placeAt[v] = at;
            }
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (const NOp op = g.nodes[v].op; op == NOp::StAdd || op == NOp::NewObj)
                    if (const std::uint32_t at = table[cell({std::uint8_t(NOp::CkShape), op == NOp::StAdd ? g.nodes[v].in[0] : v, kNo, 0})]; at != kNo)
                        info[at].shape = 0;
        if (places.empty())
            return false;
        std::sort(bySlot.begin(), bySlot.end());
        std::sort(from.begin(), from.end());
        const std::uint32_t np = std::uint32_t(places.size()), nb = std::uint32_t(g.blocks.size());
        const std::size_t words = (np + 63) / 64;
        if (std::uint64_t(words) * nb > 4000000)
            return false;
        auto steady = [&](std::uint64_t s) { return s && !std::binary_search(from.begin(), from.end(), s); };
        List<std::uint64_t> placesOf(kMems * words, 0);
        for (std::uint32_t p = 0; p < np; ++p)
            for (int m = 0; m < kMems; ++m)
                if (mems[p] >> m & 1)
                    placesOf[m * words + p / 64] |= 1ull << (p & 63);
        // Along a block: when each place got its value last, and when each kind of memory or place was taken away.
        constexpr Id kUp = kNo - 1;  // as at the block's start (kNo: gone)
        std::uint32_t now = 1, start = 1, killedMems = 0;
        std::uint32_t memGone[kMems] = {};
        List<std::uint32_t> setAt(np, 0), goneAt(np, 0), seenAt(np, 0), touched;
        List<Id> value(np, kNo);
        auto begin = [&] {
            start = ++now;
            killedMems = 0;
            touched.clear();
        };
        auto touch = [&](std::uint32_t p) {
            if (seenAt[p] != start) {
                seenAt[p] = start;
                touched.push_back(p);
            }
        };
        auto currentOf = [&](std::uint32_t p) -> Id {
            std::uint32_t gone = goneAt[p];
            for (std::uint32_t m = mems[p]; m; m &= m - 1)
                gone = std::max(gone, memGone[__builtin_ctz(m)]);
            if (setAt[p] > start && setAt[p] > gone)
                return value[p];
            return gone > start ? kNo : kUp;
        };
        auto set = [&](std::uint32_t p, Id v) {
            setAt[p] = now;
            value[p] = v;
            touch(p);
        };
        auto takeAway = [&](std::uint32_t p) {
            goneAt[p] = now;
            touch(p);
        };
        auto takeKinds = [&](std::uint32_t kinds) {
            killedMems |= kinds;
            for (; kinds; kinds &= kinds - 1)
                memGone[__builtin_ctz(kinds)] = now;
        };
        auto step = [&](Id v) {
            const Node& n = g.nodes[v];
            const std::uint16_t w = writesOf(n) & mm::All;
            ++now;
            if (w) {
                if (n.op == NOp::StSlot || n.op == NOp::StAdd) {
                    const std::uint32_t slot = n.op == NOp::StAdd ? std::uint32_t(n.imm & 0xFFFF) : slotIndex(n);
                    for (auto it = std::lower_bound(bySlot.begin(), bySlot.end(), std::make_pair(slot, 0u)); it != bySlot.end() && it->first == slot; ++it) {
                        const std::uint32_t p = it->second;
                        // (What takes a property in this place had none there.)
                        if (n.op == NOp::StAdd && places[p].base != n.in[0])
                            continue;
                        if (!distinct(places[p].base, n.in[0]) &&
                            !(n.op == NOp::StSlot && info[p].shape != slotShape(n) && steady(info[p].shape) && steady(slotShape(n))))
                            takeAway(p);
                    }
                    if (n.op == NOp::StAdd) {
                        // Only an object of the shape it leaves changes; the classes stay.
                        for (std::uint32_t p : shapes) {
                            if (distinct(places[p].base, n.in[0]) || NOp(places[p].kind) == NOp::CkFlags)
                                continue;
                            if (NOp(places[p].kind) == NOp::CkShape && places[p].base != n.in[0])
                                if (const Id c = currentOf(p); c != kNo)
                                    if (const std::uint64_t is = c == kUp ? info[p].shape : shapeOf(c); (is || c != kUp) && is != (n.imm >> 32))
                                        continue;
                            takeAway(p);
                        }
                    }
                    takeKinds(w);
                } else if (n.op == NOp::StBox) {
                    for (std::uint32_t p : boxes)
                        if (!distinct(places[p].base, n.in[0]))
                            takeAway(p);
                    takeKinds(mm::Epoch);
                } else if (n.op == NOp::StElemN || n.op == NOp::StElemF) {
                    for (std::uint32_t p : elems)
                        if (!apart(n, NOp(places[p].kind), places[p].base, places[p].index))
                            takeAway(p);
                } else {
                    takeKinds(w | (w & mm::Slot ? 1u << kMemSlots : 0) | (w & mm::Shape ? 1u << kMemShapes : 0));
                }
            }
            ++now;
            auto gives = [&](const Place& p, Id x) {
                if (const std::uint32_t at = table[cell(p)]; at != kNo && (g.nodes[x].rep == info[at].rep || g.nodes[x].op == NOp::NewObj))
                    set(at, x);
            };
            if (n.op == NOp::StSlot)
                gives({std::uint8_t(NOp::LdSlot), n.in[0], kNo, slotIndex(n)}, n.in[1]);
            else if (n.op == NOp::StAdd) {
                gives({std::uint8_t(NOp::LdSlot), n.in[0], kNo, n.imm & 0xFFFF}, n.in[1]);
                gives({std::uint8_t(NOp::CkShape), n.in[0], kNo, 0}, v);
            } else if (n.op == NOp::StBox)
                gives({std::uint8_t(NOp::LdBox), n.in[0], n.in[2], 0}, n.in[1]);
            else if (n.op == NOp::StElemF || n.op == NOp::StElemN)
                gives({std::uint8_t(n.op == NOp::StElemF ? NOp::LdElemF : NOp::LdElem), n.in[0], n.in[1], (std::uint64_t(n.flag & kFImm) << 40) | (n.flag & kFImm ? n.imm : 0) << 41}, n.in[2]);
            else if (n.op == NOp::NewBox)
                gives({std::uint8_t(NOp::LdBox), v, kNo, 0}, n.in[0]);
            else if (n.op == NOp::NewObj) {
                gives({std::uint8_t(NOp::CkShape), v, kNo, 0}, v);
                gives({std::uint8_t(NOp::CkFlags), v, kNo, kGrowing}, v);
            }
            else if (v < placeAt.size() && placeAt[v] != kNo)
                set(placeAt[v], v);
        };
        auto sameCheck = [&](std::uint32_t p, Id a, Id b) {  // two nodes state the same fact
            return NOp(places[p].kind) != NOp::CkShape || shapeOf(a) == shapeOf(b);
        };
        // What each block does, then: at which starts a place has a value on every way.
        List<List<std::pair<std::uint32_t, Id>>> effect(nb);  // the values it leaves, by place
        List<std::uint64_t> gone(nb * words, 0), made(nb * words, 0), in(nb * words, 0), outA(nb * words, ~0ull);
        for (std::uint32_t b = 0; b < nb; ++b) {
            if (g.blocks[b].gone)
                continue;
            begin();
            for (Id v : g.blocks[b].code)
                step(v);
            std::uint64_t* const gb = &gone[b * words];
            for (std::uint32_t m = killedMems; m; m &= m - 1)
                for (std::size_t w = 0; w < words; ++w)
                    gb[w] |= placesOf[std::size_t(__builtin_ctz(m)) * words + w];
            for (std::uint32_t p : touched) {
                const Id c = currentOf(p);
                gb[p / 64] |= 1ull << (p & 63);
                if (c < kUp) {
                    made[b * words + p / 64] |= 1ull << (p & 63);
                    effect[b].emplace_back(p, c);
                }
            }
            std::sort(effect[b].begin(), effect[b].end());
        }
        Due due(nb);
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t b = 0; b < nb; ++b) {
                if (g.blocks[b].gone || !due.walk(b, g.blocks[b].preds))
                    continue;
                for (std::size_t w = 0; w < words; ++w) {
                    std::uint64_t a = b != 0 ? ~0ull : 0;
                    for (std::uint32_t q : g.blocks[b].preds)
                        a &= outA[q * words + w];
                    const std::uint64_t o = (a & ~gone[b * words + w]) | made[b * words + w];
                    in[b * words + w] = a;
                    if (o != outA[b * words + w]) {
                        outA[b * words + w] = o;
                        due.changed(b);
                        changed = true;
                    }
                }
            }
        }
        // The value at a block's start, made on demand; a check's fact is a `Proof` where the ways bring different ones.
        HashMap<std::uint64_t, Id> at;
        List<List<Id>> newPhis(nb);
        List<std::pair<Id, List<Id>>> newProofs;  // with what comes in, as a phi's list
        List<std::uint32_t> badPlace(np, 0);
        std::function<Id(std::uint32_t, std::uint32_t)> atStart, atEnd;
        atEnd = [&](std::uint32_t b, std::uint32_t p) {
            if (!(made[b * words + p / 64] >> (p & 63) & 1))
                return atStart(b, p);
            return g.real(std::lower_bound(effect[b].begin(), effect[b].end(), std::make_pair(p, Id(0)))->second);
        };
        atStart = [&](std::uint32_t b, std::uint32_t p) -> Id {
            const std::uint64_t key = std::uint64_t(b) << 32 | p;
            if (auto it = at.find(key); it != at.end())
                return g.real(it->second);
            const GBlock& bl = g.blocks[b];
            if (bl.preds.size() == 1)
                return at[key] = atEnd(bl.preds[0], p);
            const Id phi = newNode(info[p].rep == Rep::None ? NOp::Proof : NOp::Phi, b, bl.bc);
            g.nodes[phi].rep = info[p].rep;
            // (Where every check of the object asks for one shape, that is what this says, also to a loop inside while it is made.)
            if (g.nodes[phi].op == NOp::Proof)
                g.nodes[phi].imm = info[p].shape;
            at[key] = phi;
            List<Id> from2;
            for (std::uint32_t q : bl.preds)
                from2.push_back(atEnd(q, p));
            bool one = true, agree = true;
            Id first = kNo;
            std::uint16_t type = 0;
            for (Id x : from2) {
                if (g.real(x) == phi)
                    continue;
                if (first == kNo)
                    first = g.real(x);
                one = one && g.real(x) == first;
                agree = agree && sameCheck(p, g.real(x), first);
                type |= g.nodes[g.real(x)].type;
            }
            if (one && first != kNo) {
                replace(phi, first);
                return at[key] = first;
            }
            if (!agree)
                badPlace[p] = 1;
            Node& n = g.nodes[phi];
            n.type = ty::Any | ty::Hole | ty::Uninit;
            (void)type;
            if (n.op == NOp::Proof) {
                n.imm = first == kNo ? 0 : shapeOf(first);
                newProofs.emplace_back(phi, std::move(from2));
            } else {
                n.ext = std::uint32_t(g.lists.size());
                g.lists.push_back(from2);
            }
            newPhis[b].push_back(phi);
            return phi;
        };
        // The loads whose place has a value already.
        bool any = false;
        for (std::uint32_t b = 0; b < nb; ++b) {
            if (g.blocks[b].gone)
                continue;
            begin();
            const List<Id> code = g.blocks[b].code;
            for (Id v : code) {
                const Node n = g.nodes[v];  // (a copy: `atStart` makes nodes)
                if (n.op == NOp::Dead)
                    continue;
                if (v < placeAt.size() && placeAt[v] != kNo) {
                    const std::uint32_t p = placeAt[v];
                    Id have = currentOf(p);
                    if (have == kUp)
                        have = in[b * words + p / 64] >> (p & 63) & 1 ? atStart(b, p) : kNo;
                    if (have != kNo)
                        have = g.real(have);
                    if (have != kNo && g.nodes[have].op == NOp::NewObj && !badPlace[p] &&
                        (n.op == NOp::CkFlags || (n.op == NOp::CkShape && shapeOf(have) == n.imm))) {
                        // (The object says it itself.)
                        g.nodes[v].op = NOp::Dead;
                        any = true;
                        ++now;
                        set(p, have);
                        continue;
                    }
                    if (have != kNo && have != v && !badPlace[p] && g.nodes[have].rep == n.rep &&
                        (n.op != NOp::CkShape || shapeOf(have) == n.imm)) {
                        // (Of a value that was stored, what a slot can hold says nothing where it was made: it may be the hole there.)
                        if (g.nodes[have].type && n.type && g.nodes[have].op == n.op)
                            g.nodes[have].type &= n.type;
                        replace(v, have);
                        any = true;
                        ++now;
                        set(p, have);
                        continue;
                    }
                }
                step(v);
            }
        }
        for (std::uint32_t b = 0; b < nb; ++b)
            if (!newPhis[b].empty())
            {
                // (The phis of a block stay together at its start: what looks at them stops at the first other node.)
                auto& code = g.blocks[b].code;
                const auto isPhi = [&](Id v) { return g.nodes[v].op == NOp::Phi; };
                const auto mid = std::stable_partition(newPhis[b].begin(), newPhis[b].end(), isPhi);
                code.insert(std::find_if_not(code.begin(), code.end(), isPhi), mid, newPhis[b].end());
                code.insert(code.begin(), newPhis[b].begin(), mid);
            }
        // (A proof of one fact is that fact, as a phi of one value is: the check of a loop that the one before it made needless.)
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [v, list] : newProofs) {
                if (g.nodes[v].alias != kNo)
                    continue;
                Id one = kNo;
                bool many = false;
                for (Id x : list) {
                    x = g.real(x);
                    many = many || (x != v && one != kNo && x != one);
                    one = x == v ? one : x;
                }
                if (!many && one != kNo) {
                    replace(v, one);
                    changed = true;
                }
            }
        }
        settle();
        phis();
        if (any)
            dead();
        return any;
    }
    /// The shape a node proves of its object (0: not known).
    std::uint64_t shapeOf(Id v) const
    {
        const Node& n = g.nodes[v];
        switch (n.op) {
        case NOp::CkShape: case NOp::Proof: return n.imm;
        case NOp::StAdd: return n.aux;
        case NOp::NewObj: return n.imm & 0xFFFFFFFFu;
        default: return 0;
        }
    }
    // ---- shapes known by the way taken ----
    // Of an object read under several shapes: those it can have, by checks and by the branches gone. A call of the method of one
    // of several classes asks for the shape once, and what it runs reads that shape's slots.
    using Set = List<std::uint32_t>;
    struct Shapes
    {
        struct Of
        {
            Id first;
            Set second;
            Id by;  // the check that says so on every way here (kNo: none alone does)
            bool operator==(const Of& o) const { return first == o.first && second == o.second && by == o.by; }
        };
        List<Of> sets;  // by object
        List<Id> reads;                 // the `LdPoly` whose object has the shape still under which it was read
        bool operator==(const Shapes& o) const { return sets == o.sets && reads == o.reads; }
        Of* at(Id x)
        {
            for (Of& s : sets)
                if (s.first == x)
                    return &s;
            return nullptr;
        }
        const Set* of(Id x) const
        {
            const Of* s = const_cast<Shapes*>(this)->at(x);
            return s ? &s->second : nullptr;
        }
        bool read(Id v) const { return std::find(reads.begin(), reads.end(), v) != reads.end(); }
        void put(Id x, Set s, Id by)
        {
            if (Of* have = at(x))
                *have = {x, std::move(s), by};
            else
                sets.insert(std::upper_bound(sets.begin(), sets.end(), x, [](Id a, const Of& b) { return a < b.first; }), {x, std::move(s), by});
        }
        void only(Id x, const Set& s, Id by)  // it is one of `s`, too, as `by` says
        {
            Set both;
            if (const Set* have = of(x)) {
                std::set_intersection(have->begin(), have->end(), s.begin(), s.end(), std::back_inserter(both));
                if (both == *have && at(x)->by != kNo)
                    return;
                by = both.size() < s.size() && !both.empty() ? kNo : by;
            }
            put(x, both.empty() ? s : std::move(both), by);
        }
    };
    static constexpr std::size_t kMostShapes = 16;
    static bool has(const Set& s, std::uint32_t x) { return std::binary_search(s.begin(), s.end(), x); }
    static bool within(const Set& a, const Set& b) { return std::includes(b.begin(), b.end(), a.begin(), a.end()); }
    template <class E>
    static Set shapesOf(const List<E>& es)
    {
        Set s;
        for (const E& e : es)
            s.push_back(e.shape);
        std::sort(s.begin(), s.end());
        s.erase(std::unique(s.begin(), s.end()), s.end());
        return s;
    }
    std::uint32_t setNumber(Set s)
    {
        const auto it = std::find(g.sets.begin(), g.sets.end(), s);
        const std::uint32_t k = std::uint32_t(it - g.sets.begin());
        if (it == g.sets.end())
            g.sets.push_back(std::move(s));
        return k;
    }
    List<std::uint8_t> several_{};  // per node: an object read under several shapes
    void shapesAfter(Shapes& f, Id v) const
    {
        const Node& n = g.nodes[v];
        const Id o = n.in[0];
        if (n.op == NOp::StAdd) {
            const std::uint32_t from = std::uint32_t(n.imm >> 32);
            auto keeps = [&](Id x) {
                const Set* s = f.of(x);
                return x != o && (distinct(x, o) || (s && !has(*s, from)));
            };
            // (A read that `kinds` has decided is one no more.)
            f.reads.erase(std::remove_if(f.reads.begin(), f.reads.end(), [&](Id r) { return g.nodes[r].in[0] == kNo || !keeps(g.nodes[r].in[0]); }),
                          f.reads.end());
            Shapes left;
            for (auto& s : f.sets)
                if (keeps(s.first))
                    left.sets.push_back(s);
            f.sets = std::move(left.sets);
            if (several_[o])
                f.put(o, {n.aux}, v);
            return;
        }
        if (writesOf(n) & mm::Shape) {
            f.reads.clear();
            f.sets.erase(std::remove_if(f.sets.begin(), f.sets.end(), [&](const auto& s) { return !isOwn(s.first); }), f.sets.end());
            return;
        }
        if (n.op == NOp::NewObj && several_[v])
            f.put(v, {std::uint32_t(n.imm)}, kNo);
        if (o == kNo || !several_[o])
            return;
        if (n.op == NOp::CkShape) {
            f.only(o, {std::uint32_t(n.imm)}, v);
        } else if (n.op == NOp::CkShapes) {
            f.only(o, g.sets[n.aux], v);
        } else if (n.op == NOp::LdPoly) {
            f.reads.push_back(v);
            if (!(n.flag & kFTable))
                f.only(o, shapesOf(g.gets[n.aux]), kNo);
        }
    }
    /// The test of the shape that ends `b`, if nothing after it changes one.
    const Node* shapeTest(std::uint32_t b) const
    {
        const GBlock& bl = g.blocks[b];
        const Node& t = g.nodes[bl.code.back()];
        if (t.op != NOp::Br || bl.succs[0] == bl.succs[1])
            return nullptr;
        const Id c = g.real(t.in[0]);
        if (g.nodes[c].op != NOp::IsShape || g.nodes[c].block != b)
            return nullptr;
        for (std::size_t k = bl.code.size(); k-- > 0 && bl.code[k] != c;)
            if (writesOf(g.nodes[bl.code[k]]) & mm::Shape)
                return nullptr;
        return &g.nodes[c];
    }
    /// The block `b` goes to when its test holds (`is`), or does not.
    std::uint32_t wayOf(std::uint32_t b, bool is) const { return g.blocks[b].succs[is == !g.nodes[g.blocks[b].code.back()].cond ? 0 : 1]; }
    /// In what `block` dominates, and in `rest`, `v` is `by`.
    void knownAs(Id v, Id by, std::uint32_t block, const List<Id>* rest)
    {
        Map<std::uint32_t, std::uint32_t> made;  // states other ways out may share
        auto state = [&](std::uint32_t& s) {
            if (s == kNo)
                return;
            if (const auto it = made.find(s); it != made.end()) {
                s = it->second;
                return;
            }
            State t = g.states[s];
            bool some = false;
            for (std::uint32_t k = t.first; k < t.first + t.count; ++k)
                some = some || g.regs[k].second == v;
            if (!some)
                return;
            const std::uint32_t first = std::uint32_t(g.regs.size());
            for (std::uint32_t k = t.first; k < t.first + t.count; ++k) {
                auto r = g.regs[k];
                r.second = r.second == v ? by : r.second;
                g.regs.push_back(r);
            }
            t.first = first;
            made[s] = std::uint32_t(g.states.size());
            s = std::uint32_t(g.states.size());
            g.states.push_back(t);
        };
        auto node = [&](Id x) {
            Node& n = g.nodes[x];
            if (n.op == NOp::Phi || n.op == NOp::Dead)
                return;
            for (Id& i : n.in)
                i = i == v ? by : i;
            if (n.ext != kNo)
                for (Id& i : g.lists[n.ext])
                    i = i == v ? by : i;
            state(n.state);
        };
        if (rest)
            for (Id x : *rest)
                node(x);
        for (std::uint32_t b = block; b < g.blocks.size(); ++b) {
            GBlock& bl = g.blocks[b];
            if (bl.gone || !dominates(block, b))
                continue;
            if (b != block || !rest) {
                for (Id x : bl.code)
                    node(x);
            }
            state(bl.state);
            for (std::uint32_t s : bl.succs)
                for (Id x : g.blocks[s].code) {
                    if (g.nodes[x].op != NOp::Phi)
                        break;
                    auto& l = g.lists[g.nodes[x].ext];
                    for (std::size_t k = 0; k < l.size(); ++k)
                        if (g.blocks[s].preds[k] == b && l[k] == v)
                            l[k] = by;
                }
        }
    }
    /// Whether every use of `v` is in what `block` dominates.
    bool usedIn(Id v, std::uint32_t block) const
    {
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            const GBlock& bl = g.blocks[b];
            if (bl.gone || dominates(block, b))
                continue;
            bool used = false;
            for (Id x : bl.code) {
                const Node& n = g.nodes[x];
                if (n.op != NOp::Phi)
                    g.eachIn(n, [&](Id i) { used = used || i == v; });
                g.eachState(n, [&](std::uint16_t, Id i) { used = used || i == v; });
            }
            if (bl.state != kNo)
                for (std::uint32_t k = g.states[bl.state].first, e = k + g.states[bl.state].count; k < e; ++k)
                    used = used || g.regs[k].second == v;
            for (std::uint32_t s : bl.succs)
                for (Id x : g.blocks[s].code) {
                    if (g.nodes[x].op != NOp::Phi)
                        break;
                    const auto& l = g.lists[g.nodes[x].ext];
                    for (std::size_t k = 0; k < l.size(); ++k)
                        used = used || (g.blocks[s].preds[k] == b && l[k] == v);
                }
            if (used)
                return false;
        }
        return true;
    }
    /// A read of a method that only the way past the tests of its object's shape wants is made there.
    void sink(Id v, const List<Id>& tested)
    {
        std::uint32_t b = g.nodes[v].block, to = kNo;
        for (bool first = true;; first = false) {
            const auto& code = g.blocks[b].code;
            const auto from = first ? std::find(code.begin(), code.end(), v) : code.begin();
            const bool test = tested[b] == v;
            if (std::any_of(from, code.end() - 1, [&](Id x) { return (g.flags(x) & nf::Effect) != 0; }) || (!test && g.blocks[b].succs.size() != 1))
                break;
            b = test ? wayOf(b, false) : g.blocks[b].succs[0];
            if (g.blocks[b].preds.size() != 1)
                break;
            to = test ? b : to;
        }
        if (to == kNo || !usedIn(v, to))
            return;
        auto& from = g.blocks[g.nodes[v].block].code;
        from.erase(std::find(from.begin(), from.end(), v));
        g.nodes[v].block = to;
        g.blocks[to].code.insert(g.blocks[to].code.begin(), v);
    }
    /// The shapes known at the start of each block.
    List<Shapes> shapesAt() const
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        List<Shapes> in(nb), out(nb);
        List<std::uint8_t> done(nb, 0);
        Due due(nb);
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t b = 0; b < nb; ++b) {
                if (g.blocks[b].gone || !due.walk(b, g.blocks[b].preds))
                    continue;
                Shapes f;
                bool first = true;
                for (std::uint32_t p : g.blocks[b].preds) {
                    if (!done[p])
                        continue;
                    Shapes w = out[p];
                    if (const Node* t = shapeTest(p)) {
                        const Set& s = g.sets[t->aux];
                        if (b == wayOf(p, true)) {
                            w.only(t->in[0], s, kNo);
                        } else if (const Set* have = w.of(t->in[0])) {
                            Set left;
                            std::set_difference(have->begin(), have->end(), s.begin(), s.end(), std::back_inserter(left));
                            if (!left.empty())
                                w.put(t->in[0], std::move(left), left.size() == have->size() ? w.at(t->in[0])->by : kNo);
                        }
                    }
                    if (first) {
                        f = std::move(w);
                        first = false;
                        continue;
                    }
                    Shapes both;
                    for (const Shapes::Of& s : f.sets)
                        if (const Shapes::Of* o = w.at(s.first)) {
                            Set u;
                            std::set_union(s.second.begin(), s.second.end(), o->second.begin(), o->second.end(), std::back_inserter(u));
                            if (u.size() <= kMostShapes)
                                both.sets.push_back({s.first, std::move(u), s.by == o->by ? s.by : kNo});
                        }
                    for (Id r : f.reads)
                        if (w.read(r))
                            both.reads.push_back(r);
                    f = std::move(both);
                }
                in[b] = f;
                for (Id v : g.blocks[b].code)
                    shapesAfter(f, v);
                if (!done[b] || !(f == out[b])) {
                    done[b] = 1;
                    out[b] = std::move(f);
                    due.changed(b);
                    changed = true;
                }
            }
        }
        return in;
    }
    /// The shapes of the objects whose read found the function `n` asks for, and that function if it is one (else 0).
    bool shapesOfFn(const Node& n, const Node& read, Set& to, std::uint64_t& fn) const
    {
        const bool code = n.op == NOp::IsFn || n.op == NOp::CkFn;
        if (((read.flag & kFTable) && n.op != NOp::IsFn) || g.gets[read.aux].empty())
            return false;  // (by the table too another shape's may be it)
        fn = 0;
        bool one = true;
        for (const GetEntry& e : g.gets[read.aux]) {
            if (!e.constant || e.valid)
                return false;
            if ((code ? e.code : e.constant) != n.imm)
                continue;
            one = one && (!fn || fn == e.constant);
            fn = e.constant;
            to.push_back(e.shape);
        }
        fn = one ? fn : 0;
        std::sort(to.begin(), to.end());
        return !to.empty();
    }
    bool kinds()
    {
        several_.assign(g.nodes.size(), 0);
        bool some = false;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                const NOp op = g.nodes[v].op;
                if (op == NOp::LdPoly || op == NOp::StPoly || op == NOp::CkShapes || op == NOp::IsShape)
                    several_[g.nodes[v].in[0]] = some = true;
            }
        if (!some)
            return false;
        findOwn(false);
        bool any = false;
        auto constant = [&](std::uint32_t block, std::uint64_t bits) {
            const Id k = newNode(NOp::KTag, block, g.blocks[block].bc);
            g.nodes[k].imm = bits;
            g.nodes[k].type = typeOf(JSValue::raw(bits));
            several_.push_back(0);
            return k;
        };
        // Tests of the function read become tests of the shape.
        List<Shapes> in = shapesAt();
        List<Id> tested(g.blocks.size(), kNo);  // the read whose function each block's end asked for
        List<Id> reads;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            if (g.blocks[b].gone)
                continue;
            Shapes f = in[b];
            const List<Id> code = g.blocks[b].code;
            const Node t = g.nodes[code.back()];
            for (std::size_t k = 0; k < code.size(); ++k) {
                const Id v = code[k];
                const Node n = g.nodes[v];
                const bool check = n.op == NOp::CkFn || n.op == NOp::CkBits;
                const bool test = (n.op == NOp::IsFn || (n.op == NOp::CmpT && n.cond == EQ && (n.flag & kFImm))) && t.op == NOp::Br && t.in[0] == v;
                Set shapes;
                std::uint64_t fn = 0;
                if ((check || test) && g.nodes[n.in[0]].op == NOp::LdPoly && f.read(n.in[0]) && shapesOfFn(n, g.nodes[n.in[0]], shapes, fn)) {
                    const Id r = n.in[0];
                    Node& m = g.nodes[v];
                    m = Node{};
                    m.op = check ? NOp::CkShapes : NOp::IsShape;
                    m.rep = kOps[int(m.op)].rep;
                    m.type = check ? 0 : ty::Bool;
                    m.in[0] = g.nodes[r].in[0];
                    m.in[1] = g.nodes[r].in[1];
                    m.aux = setNumber(std::move(shapes));
                    m.state = n.state;
                    m.bc = n.bc;
                    m.block = b;
                    any = true;
                    if (check && fn) {
                        const Id by = constant(b, fn);
                        const List<Id> rest(code.begin() + std::ptrdiff_t(k) + 1, code.end());
                        auto& now = g.blocks[b].code;
                        now.insert(std::find(now.begin(), now.end(), v) + 1, by);
                        knownAs(r, by, b, &rest);
                    } else if (test) {
                        const std::uint32_t to = wayOf(b, true);
                        if (fn && g.blocks[to].preds.size() == 1 && g.blocks[b].succs[0] != g.blocks[b].succs[1]) {
                            tested[b] = r;
                            reads.push_back(r);
                            const Id by = constant(to, fn);
                            g.blocks[to].code.insert(g.blocks[to].code.begin(), by);
                            knownAs(r, by, to, nullptr);
                        }
                    }
                }
                shapesAfter(f, v);
            }
        }
        std::sort(reads.begin(), reads.end());
        reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
        for (Id r : reads)
            sink(r, tested);
        // What the shapes known decide.
        in = shapesAt();
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            if (g.blocks[b].gone)
                continue;
            Shapes f = in[b];
            const List<Id> code = g.blocks[b].code;
            List<Id> now;
            for (Id v : code) {
                const Node n = g.nodes[v];
                const Set* const s = n.in[0] == kNo ? nullptr : f.of(n.in[0]);
                const Id by = s ? f.at(n.in[0])->by : kNo;
                auto proof = [&](Id at) {
                    Node& m = g.nodes[at];
                    m = Node{};
                    m.op = NOp::Proof;
                    m.imm = s->size() == 1 ? s->front() : 0;
                    m.bc = n.bc;
                    m.block = b;
                };
                auto proved = [&] {
                    if (by != kNo)
                        return by;
                    const Id p = newNode(NOp::Proof, b, n.bc);
                    several_.push_back(0);
                    proof(p);
                    now.push_back(p);
                    return p;
                };
                auto outsideOf = [&](Id tok) {
                    const Id p = newNode(NOp::LdOut, b, n.bc);
                    several_.push_back(0);
                    g.nodes[p].in[0] = n.in[0];
                    g.nodes[p].in[1] = tok;
                    now.push_back(p);
                    return p;
                };
                auto slotOf = [&](Id at, NOp op, Id tok, Id outside, std::uint32_t index, std::uint32_t aux) {
                    Node& m = g.nodes[at];
                    m = Node{};
                    m.op = op;
                    m.rep = kOps[int(op)].rep;
                    m.in[0] = n.in[0];
                    m.in[2] = tok;
                    m.in[3] = outside;
                    m.imm = std::uint64_t(s->size() == 1 ? s->front() : 0) << 32 | index;
                    m.aux = aux;
                    m.bc = n.bc;
                    m.block = b;
                };
                if (!s) {
                } else if ((n.op == NOp::CkShape && s->size() == 1 && s->front() == n.imm) || (n.op == NOp::CkShapes && within(*s, g.sets[n.aux]))) {
                    if (by == kNo || (n.op == NOp::CkShape && !shapeOf(by)))
                        proof(v);
                    else
                        replace(v, by);
                    any = true;
                } else if (n.op == NOp::IsShape) {
                    Set both;
                    const Set& is = g.sets[n.aux];
                    std::set_intersection(s->begin(), s->end(), is.begin(), is.end(), std::back_inserter(both));
                    if (both.empty() || both.size() == s->size())
                        any |= toBool(g.nodes[v], !both.empty());
                    else if (both.size() < is.size())
                        g.nodes[v].aux = setNumber(std::move(both)), any = true;
                } else if (n.op == NOp::LdPoly && !(n.flag & kFAll)) {
                    List<GetEntry> es;
                    for (const GetEntry& e : g.gets[n.aux])
                        if (has(*s, e.shape))
                            es.push_back(e);
                    if (!es.empty() && es.size() == s->size()) {
                        const GetEntry& a = es[0];
                        bool sameValue = true, sameSlot = true;
                        for (const GetEntry& e : es) {
                            sameValue = sameValue && a.constant && e.constant == a.constant && !e.valid;
                            sameSlot = sameSlot && !e.constant && !e.holder && !e.valid && e.index == a.index &&
                                       (e.index < e.aux ? a.index < a.aux : e.aux == a.aux);
                        }
                        any = true;
                        if (sameValue) {
                            toConst(g.nodes[v], NOp::KTag, a.constant, typeOf(JSValue::raw(a.constant)));
                        } else if (sameSlot) {
                            const Id tok = proved();
                            slotOf(v, NOp::LdSlot, tok, a.index >= a.aux ? outsideOf(tok) : kNo, a.index, a.aux);
                            g.nodes[v].type = n.type;
                        } else {
                            Node& m = g.nodes[v];
                            m.flag = std::uint8_t((m.flag & ~kFTable) | kFAll);
                            m.aux = std::uint32_t(g.gets.size());
                            g.gets.push_back(std::move(es));
                        }
                    }
                } else if (n.op == NOp::StPoly && !(n.flag & kFAll)) {
                    List<PutEntry> es;
                    bool grows = false, sameSlot = true;
                    for (const PutEntry& e : g.puts[n.aux])
                        if (has(*s, e.shape)) {
                            es.push_back(e);
                            grows = grows || e.next;
                            sameSlot = sameSlot && !e.next && e.index == es[0].index && (e.index < e.aux ? es[0].index < es[0].aux : e.aux == es[0].aux);
                        }
                    if (!es.empty() && shapesOf(es) == *s && es.size() == s->size()) {
                        any = true;
                        if (sameSlot) {
                            const Id tok = proved();
                            const Id outside = es[0].index >= es[0].aux ? outsideOf(tok) : kNo;
                            slotOf(v, NOp::StSlot, tok, outside, es[0].index, es[0].aux);
                            g.nodes[v].in[1] = n.in[1];
                        } else {
                            Node& m = g.nodes[v];
                            m.flag |= kFAll;
                            m.cond = grows;
                            m.aux = std::uint32_t(g.puts.size());
                            g.puts.push_back(std::move(es));
                        }
                    }
                }
                now.push_back(v);
                shapesAfter(f, v);
            }
            g.blocks[b].code = std::move(now);
        }
        settle();
        return any;
    }

    // ---- dead ----
    /// A guard that only its value needs: its input is a number (a string) already, so nothing would have run at it.
    static bool onlyValue(const Node& n)
    {
        switch (n.op) {
        case NOp::AddIO: case NOp::SubIO: case NOp::MulIO: case NOp::DivIO: case NOp::ModIO: case NOp::NonNeg: case NOp::AbsIO:
        case NOp::F2I: case NOp::LdChar: case NOp::LdText: case NOp::CharStr: return true;
        case NOp::PureC: return n.cond;
        default: return false;
        }
    }
    void dead()
    {
        List<std::uint8_t> live(g.nodes.size(), 0);
        List<Id> work;
        auto use = [&](Id v) {
            if (v != kNo && !live[v]) {
                live[v] = 1;
                work.push_back(v);
            }
        };
        for (const GBlock& b : g.blocks) {
            for (Id v : b.code) {
                const std::uint16_t f = g.flags(v);
                if ((f & (nf::Effect | nf::Term)) || ((f & nf::Guard) && !onlyValue(g.nodes[v])))
                    use(v);
            }
            if (b.state != kNo && !b.gone)
                for (std::uint32_t k = g.states[b.state].first, e = k + g.states[b.state].count; k < e; ++k)
                    use(g.regs[k].second);
        }
        for (Id v = 0; v < held_.size(); ++v)
            if (const Id x = held_[v] == 2 ? g.real(v) : kNo; x != kNo && g.nodes[x].op != NOp::Dead)
                use(x);
        List<std::uint8_t> seen(g.states.size(), 0);  // (many nodes share a state)
        while (!work.empty()) {
            const Node& n = g.nodes[work.back()];
            work.pop_back();
            g.eachIn(n, use);
            if (n.state != kNo && !seen[n.state]) {
                seen[n.state] = 1;
                g.eachState(n, [&](std::uint16_t, Id v) { use(v); }, [&](Id v) { return live[v] != 0; });
            }
        }
        for (GBlock& b : g.blocks) {
            for (Id v : b.code)
                if (!live[v])
                    g.nodes[v].op = NOp::Dead;
            b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) { return !live[v]; }), b.code.end());
        }
    }

    // ---- hoist ----
    void hoist()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        List<std::uint32_t> heads;
        for (std::uint32_t b = 0; b < nb; ++b)
            if (g.blocks[b].header && !g.blocks[b].gone)
                heads.push_back(b);
        std::stable_sort(heads.begin(), heads.end(), [&](std::uint32_t a, std::uint32_t b) { return g.blocks[a].depth > g.blocks[b].depth; });
        for (std::uint32_t h : heads) {
            const std::uint32_t pre = preheader(h);
            GBlock& pb = g.blocks[pre];
            List<std::uint32_t> body;
            for (std::uint32_t b = h; b < nb; ++b)
                if (!g.blocks[b].gone && inLoop(b, h))
                    body.push_back(b);
            std::uint16_t clobbers = 0;
            List<Id> stores;
            List<std::uint64_t> from;
            for (std::uint32_t b : body)
                for (Id v : g.blocks[b].code) {
                    const Node& n = g.nodes[v];
                    const std::uint16_t w = writesOf(n) & mm::All;
                    if (n.op == NOp::StSlot || n.op == NOp::StAdd || n.op == NOp::StBox || n.op == NOp::StElemN || n.op == NOp::StElemF)
                        stores.push_back(v);
                    else
                        clobbers |= w;
                    if (n.op == NOp::StAdd)
                        from.push_back(n.imm >> 32);
                }
            const bool guards = pb.state != kNo && !noted(g.blocks[h].bc, note::NoHoist) && !early_;
            List<std::uint32_t> latches;
            for (std::uint32_t p : g.blocks[h].preds)
                if (p >= h)
                    latches.push_back(p);
            // (A constant goes along with what needs it.)
            auto outside = [&](Id x) { return x == kNo || isConst(g.nodes[x].op) || !inLoop(g.nodes[x].block, h); };
            auto steady = [&](std::uint64_t s) { return s && std::find(from.begin(), from.end(), s) == from.end(); };
            auto untouched = [&](const Node& n) {
                const std::uint16_t r = readsOf(n);
                if (r & clobbers)
                    return false;
                for (Id s : stores) {
                    const Node& t = g.nodes[s];
                    if (!(writesOf(t) & r) || apart(t, n.op, n.in[0], n.in[1]))
                        continue;
                    if (n.op == NOp::LdSlot && t.op == NOp::StSlot &&
                        (slotIndex(n) != slotIndex(t) || distinct(n.in[0], t.in[0]) || (slotShape(n) != slotShape(t) && steady(slotShape(n)) && steady(slotShape(t)))))
                        continue;
                    if (n.op == NOp::LdSlot && t.op == NOp::StAdd && (slotIndex(n) != (t.imm & 0xFFFF) || distinct(n.in[0], t.in[0])))
                        continue;
                    if (n.op == NOp::CkShape && t.op == NOp::StAdd && ((t.imm >> 32) != n.imm || distinct(n.in[0], t.in[0])))
                        continue;
                    if (n.op == NOp::CkShapes && t.op == NOp::StAdd && (!has(g.sets[n.aux], std::uint32_t(t.imm >> 32)) || distinct(n.in[0], t.in[0])))
                        continue;
                    if ((n.op == NOp::CkCls || n.op == NOp::CkFlags) && t.op == NOp::StAdd)
                        continue;
                    if (n.op == NOp::LdBox && t.op == NOp::StBox && distinct(n.in[0], t.in[0]))
                        continue;
                    return false;
                }
                return true;
            };
            for (std::uint32_t b : body) {
                bool always = true;  // the block runs in each round that goes round
                for (std::uint32_t l : latches)
                    always = always && dominates(b, l);
                List<Id>& code = g.blocks[b].code;
                bool effects = false;  // something before in the block (or a way to it) that an exit must not come before
                (void)effects;
                for (std::size_t k = 0; k < code.size(); ++k) {
                    const Id v = code[k];
                    if (v == kNo)
                        continue;
                    Node& n = g.nodes[v];
                    const std::uint16_t f = kOps[int(n.op)].flags;
                    if ((!(f & (nf::Pure | nf::Load)) && !(n.op == NOp::Proof && n.aux)) || isConst(n.op) || (n.flag & kFPin))
                        continue;
                    bool ok = true;
                    for (Id x : n.in)
                        ok = ok && outside(x);
                    if (!ok || ((f & nf::Load) && !untouched(n)))
                        continue;
                    if (f & nf::Guard) {
                        // (An index in a block that has run: it was inside then.)
                        const bool likely = n.op == NOp::CkBound && !noted(n.bc, note::Ran);
                        if (!guards || (!always && !likely))
                            continue;
                        n.state = pb.state;
                        if (!always)
                            n.aux = 1;
                        else if (!(n.op == NOp::CkBound && n.aux) && n.op != NOp::CkCls && n.op != NOp::CkTyped)  // (their exit tells the site what array it was)
                            n.bc = g.blocks[h].bc;
                        n.flag |= kFHoisted;
                    }
                    for (Id x : n.in)
                        if (x != kNo && isConst(g.nodes[x].op) && inLoop(g.nodes[x].block, h)) {
                            List<Id>& at = g.blocks[g.nodes[x].block].code;
                            *std::find(at.begin(), at.end(), x) = kNo;
                            g.nodes[x].block = pre;
                            pb.code.insert(pb.code.end() - 1, x);
                        }
                    n.block = pre;
                    pb.code.insert(pb.code.end() - 1, v);
                    code[k] = kNo;
                }
            }
            for (std::uint32_t b : body)
                g.blocks[b].code.erase(std::remove(g.blocks[b].code.begin(), g.blocks[b].code.end(), kNo), g.blocks[b].code.end());
        }
    }

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    /// For tests (`GRAPH_EARLY`): what is pure goes up as far as its inputs let it, and no check does. A node that reads what a check
    /// alone makes safe, and does not name the check among its inputs, comes before it then.
    void early()
    {
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            if (g.blocks[b].gone)
                continue;
            List<Id>& code = g.blocks[b].code;
            for (std::size_t k = 0; k < code.size(); ++k) {
                Node& n = g.nodes[code[k]];
                const std::uint16_t f = kOps[int(n.op)].flags;
                if (!(f & nf::Pure) || (f & nf::Guard) || (n.flag & kFPin))
                    continue;
                std::uint32_t to = b;
                while (g.blocks[to].idom != kNo && std::all_of(n.in, n.in + 4, [&](Id x) { return x == kNo || dominates(g.nodes[x].block, g.blocks[to].idom); }))
                    to = g.blocks[to].idom;
                if (to == b)
                    continue;
                n.block = to;
                g.blocks[to].code.insert(g.blocks[to].code.end() - 1, code[k]);
                code.erase(code.begin() + std::ptrdiff_t(k--));
            }
        }
    }
#endif
    bool early_ = false;

    /// A variable in a box or a slot, or an element at a place that stays, that a loop reads and writes is read once before it: `memory` then has its value from round
    /// to round, and no round waits for what the one before it stored.
    void carry()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        for (std::uint32_t h = 0; h < nb; ++h) {
            if (!g.blocks[h].header || g.blocks[h].gone)
                continue;
            const auto outside = [&](Id x) { return x == kNo || isConst(g.nodes[x].op) || (!inLoop(g.nodes[x].block, h) && dominates(g.nodes[x].block, preheader(h))); };
            const auto there = [&](Id x) {  // (or what says that checks made outside do)
                return outside(x) || (g.nodes[x].op == NOp::Proof && g.nodes[x].aux && std::all_of(g.nodes[x].in, g.nodes[x].in + 4, outside));
            };
            List<Id> loads, stores;
            std::uint16_t others = 0;  // what the rest of it changes
            for (std::uint32_t b = h; b < nb; ++b) {
                if (g.blocks[b].gone || !inLoop(b, h))
                    continue;
                for (Id v : g.blocks[b].code) {
                    const Node& n = g.nodes[v];
                    if (n.op == NOp::StBox || n.op == NOp::StSlot || n.op == NOp::StElemN || n.op == NOp::StElemF)
                        stores.push_back(v);
                    else
                        others |= writesOf(n);
                    if ((n.op == NOp::LdBox || n.op == NOp::LdSlot || n.op == NOp::LdElem || n.op == NOp::LdElemF) && std::all_of(n.in, n.in + 4, there))
                        loads.push_back(v);
                }
            }
            List<Id> made;
            for (Id v : loads) {
                const Node n = g.nodes[v];
                const Place place = placeOf(n);
                const auto same = [&](const Place& q) { return q.kind == place.kind && q.base == place.base && q.index == place.index && q.more == place.more; };
                if ((others & readsOf(n)) || std::any_of(made.begin(), made.end(), [&](Id m) { return !isConst(g.nodes[m].op) && g.nodes[m].op != NOp::Proof && same(placeOf(g.nodes[m])); }))
                    continue;
                if (n.op == NOp::LdElem || n.op == NOp::LdElemF) {
                    const NOp by = n.op == NOp::LdElem ? NOp::StElemN : NOp::StElemF;
                    bool here = false, near = false;
                    for (Id s : stores) {
                        const Node& t = g.nodes[s];
                        if (t.op != NOp::StElemN && t.op != NOp::StElemF)
                            continue;
                        const bool at = t.op == by && g.real(t.in[0]) == g.real(n.in[0]) && (t.flag & kFImm) == (n.flag & kFImm) &&
                                        (n.flag & kFImm ? t.imm == n.imm : sameIndex(t.in[1], n.in[1]));
                        here = here || at;
                        near = near || (!at && !apart(t, n.op, n.in[0], n.in[1]));
                    }
                    if (!here || near)
                        continue;
                }
                const NOp by = n.op == NOp::LdBox ? NOp::StBox : NOp::StSlot;
                if (n.op != NOp::LdElem && n.op != NOp::LdElemF && std::none_of(stores.begin(), stores.end(), [&](Id s) {
                        const Node& t = g.nodes[s];
                        return t.op == by && t.in[0] == n.in[0] && (by == NOp::StBox || slotIndex(t) == slotIndex(n)) && g.nodes[t.in[1]].rep == n.rep;
                    }))
                    continue;
                const Id m = newNode(n.op, preheader(h), g.blocks[h].bc);
                const std::uint32_t block = g.nodes[m].block, bc = g.nodes[m].bc;
                g.nodes[m] = n;
                g.nodes[m].block = block;
                g.nodes[m].bc = bc;
                for (Id x : n.in)
                    if (x != kNo && (isConst(g.nodes[x].op) || g.nodes[x].op == NOp::Proof) && inLoop(g.nodes[x].block, h)) {
                        List<Id>& at = g.blocks[g.nodes[x].block].code;
                        at.erase(std::find(at.begin(), at.end(), x));
                        g.nodes[x].block = block;
                        made.push_back(x);
                    }
                made.push_back(m);
            }
            List<Id>& code = g.blocks[preheader(h)].code;
            code.insert(code.end() - 1, made.begin(), made.end());
        }
    }

    // ---- unswitch ----
    /// A small loop with a way inside that does not depend on the round: the question is asked once, before it, and there is a loop
    /// for each answer. What only one answer needs is then done in each round of its loop, so that `hoist` may take it out (a check
    /// of a row's kind behind "is this a matrix or a view of one"). The kind of one array whose elements are read, of several that
    /// come, is such a question too: a loop for an array of doubles, and one for the others.
    static bool sameTest(const Node& a, const Node& b)
    {
        return a.op == b.op && a.cond == b.cond && a.flag == b.flag && a.imm == b.imm && a.aux == b.aux && std::equal(a.in, a.in + 4, b.in);
    }
    /// A way out of one of several copies of a loop (`side`: which copy a block is of, from 1; 0: none), which meets those of the
    /// others now, has a block of its own where its source has another way too: `made(block, copy)`.
    template <class F>
    void edgesOut(std::uint32_t nb, List<std::uint8_t>& side, F&& made)
    {
        for (std::uint32_t e = 0; e < nb; ++e)
            for (std::size_t k = 0; !side[e] && k < g.blocks[e].preds.size(); ++k) {
                const std::uint32_t p = g.blocks[e].preds[k], x = std::uint32_t(g.blocks.size());
                if (!side[p] || g.blocks[p].succs.size() < 2)
                    continue;
                const Id j = newNode(NOp::Jump, x, g.blocks[e].bc);
                GBlock w;
                w.code = {j};
                w.preds = {p};
                w.succs = {e};
                w.bc = g.blocks[e].bc;
                g.blocks.push_back(std::move(w));
                side.push_back(side[p]);
                made(x, side[p]);
                g.blocks[e].preds[k] = x;
                *std::find(g.blocks[p].succs.begin(), g.blocks[p].succs.end(), e) = x;
            }
    }
    /// What the loop made (`ofLoop`) and is wanted after it is that of the copy that was left: `of(value, copy)`. `only`: the
    /// blocks that can name any of it, when that is known.
    template <class M, class F>
    void afterLoop(std::uint32_t nb, const List<std::uint8_t>& side, M&& ofLoop, F&& of, const List<std::uint32_t>* only = nullptr)
    {
        auto ofBody = [&](Id v) { return v != kNo && !unmade(v) && ofLoop(v); };
        Map<std::pair<Id, std::uint32_t>, Id> from;
        std::function<Id(Id, std::uint32_t)> atStart;
        auto atEnd = [&](Id v, std::uint32_t b) { return side[b] ? of(v, side[b]) : atStart(v, b); };
        atStart = [&](Id v, std::uint32_t b) {
            if (const auto it = from.find({v, b}); it != from.end())
                return it->second;
            const List<std::uint32_t> preds = g.blocks[b].preds;
            if (preds.size() == 1)
                return from[{v, b}] = atEnd(v, preds[0]);
            const Node n = g.nodes[v];
            if (n.op == NOp::Lit) {
                // (An array not made has no value to join: one of what its elements are.)
                List<Id> in = g.lists[n.ext];
                for (Id& x : in)
                    x = ofBody(x) ? atStart(x, b) : x;
                const Id lit = newNode(NOp::Lit, b, n.bc);
                g.nodes[lit].rep = n.rep;
                g.nodes[lit].type = n.type;
                g.nodes[lit].aux = n.aux;
                g.nodes[lit].ext = std::uint32_t(g.lists.size());
                g.lists.push_back(std::move(in));
                auto& code = g.blocks[b].code;
                code.insert(std::find_if(code.begin(), code.end(), [&](Id x) { return g.nodes[x].op != NOp::Phi; }), lit);
                return from[{v, b}] = lit;
            }
            const bool token = n.rep == Rep::None;
            const Id phi = newNode(token ? NOp::Proof : NOp::Phi, b, g.blocks[b].bc);
            from[{v, b}] = phi;
            auto& code = g.blocks[b].code;
            if (token) {
                g.nodes[phi].imm = n.op == NOp::CkShape || n.op == NOp::Proof ? n.imm : 0;
                code.insert(std::find_if(code.begin(), code.end(), [&](Id x) { return g.nodes[x].op != NOp::Phi; }), phi);
                return phi;
            }
            code.insert(code.begin(), phi);
            List<Id> l;
            for (std::uint32_t p : preds)
                l.push_back(atEnd(v, p));
            Node& m = g.nodes[phi];
            m.rep = n.rep;
            m.type = n.type;
            m.ext = std::uint32_t(g.lists.size());
            g.lists.push_back(std::move(l));
            return phi;
        };
        // (Each once: of a round is what another made, too.)
        // (A state that another block has too stays as it is there: what stands for a value may be another one here.)
        auto& done = renamed;
        done.resize(std::max(done.size(), g.states.size()), {0, kNo});
        const Id nodesThen = Id(g.nodes.size());
        for (std::uint32_t at = 0, end = only ? std::uint32_t(only->size()) : nb; at < end; ++at) {
            const std::uint32_t b = only ? (*only)[at] : at;
            if (side[b] || g.blocks[b].gone)
                continue;
            ++renames;
            auto state = [&](const std::uint32_t s) {
                if (s == kNo)
                    return s;
                if (done[s].first != renames) {
                    State t = g.states[s];
                    const std::uint32_t begin = t.first;
                    bool some = false;
                    for (std::uint32_t k = begin; k < begin + t.count; ++k)
                        some = some || ofBody(g.regs[k].second);
                    done[s] = {renames, s};
                    if (some) {
                        t.first = std::uint32_t(g.regs.size());
                        for (std::uint32_t k = begin; k < begin + t.count; ++k) {
                            auto r = g.regs[k];
                            r.second = ofBody(r.second) ? atStart(r.second, b) : r.second;
                            g.regs.push_back(r);
                        }
                        done[s].second = std::uint32_t(g.states.size());
                        g.states.push_back(t);
                    }
                }
                return done[s].second;
            };
            const List<Id> code = g.blocks[b].code;
            for (Id v : code) {
                if (v >= nodesThen)
                    continue;
                for (int k = 0; k < 4; ++k)
                    if (const Id x = g.nodes[v].in[k]; ofBody(x)) {
                        const Id by = atStart(x, b);
                        g.nodes[v].in[k] = by;
                    }
                if (const std::uint32_t e = g.nodes[v].ext; e != kNo)
                    for (std::size_t k = 0; k < g.lists[e].size(); ++k)
                        if (const Id x = g.lists[e][k]; ofBody(x)) {
                            const Id by = g.nodes[v].op == NOp::Phi ? atEnd(x, g.blocks[b].preds[k]) : atStart(x, b);
                            g.lists[e][k] = by;
                        }
                const std::uint32_t s = state(g.nodes[v].state);
                g.nodes[v].state = s;
            }
            g.blocks[b].state = state(g.blocks[b].state);
        }
    }
    List<std::pair<std::uint32_t, std::uint32_t>> renamed{};  ///< per state: the last look at a block that met it, and what stands for it there
    std::uint32_t renames = 0;
    /// The blocks in the order `order`, which has them all.
    void arrange(const List<std::uint32_t>& order)
    {
        List<std::uint32_t> now(g.blocks.size());
        List<GBlock> blocks(g.blocks.size());
        for (std::uint32_t k = 0; k < order.size(); ++k)
            now[order[k]] = k;
        for (std::uint32_t k = 0; k < order.size(); ++k) {
            blocks[k] = std::move(g.blocks[order[k]]);
            for (std::uint32_t& p : blocks[k].preds)
                p = now[p];
            for (std::uint32_t& s : blocks[k].succs)
                s = now[s];
            for (Id v : blocks[k].code)
                g.nodes[v].block = k;
        }
        g.blocks = std::move(blocks);
        sweep();  // (first: what no loop goes to any more has no dominator)
        shape();
    }
    // ---- branches decided by the way taken ----
    /// What the slot `slot` of `o` holds at the end of block `b`, or (`kShapeOf`) the shape `o` has there. kNo: not known.
    static constexpr std::uint32_t kShapeOf = kNo;
    std::uint32_t heldAt(Id o, std::uint32_t slot, std::uint32_t b) const
    {
        for (int most = 300;; b = g.blocks[b].preds[0]) {
            const auto& code = g.blocks[b].code;
            for (std::size_t k = code.size(); k-- > 0;) {
                const Node& n = g.nodes[code[k]];
                if (--most < 0)
                    return kNo;
                if (code[k] == o && n.op != NOp::NewObj)
                    return kNo;
                if (slot == kShapeOf ? (n.in[0] == o || code[k] == o) && shapeOf(code[k]) : n.in[0] == o && n.op == NOp::StAdd && (n.imm & 0xFFFF) == slot)
                    return slot == kShapeOf ? std::uint32_t(shapeOf(code[k])) : n.in[1];
                if (code[k] == o)
                    return kNo;
                if (slot != kShapeOf && n.in[0] == o && (n.op == NOp::StSlot || n.op == NOp::LdSlot) && slotIndex(n) == slot)
                    return n.op == NOp::StSlot ? n.in[1] : code[k];
                if (!(writesOf(n) & (slot == kShapeOf ? mm::Shape : mm::Slot)))
                    continue;
                if (n.op == NOp::StSlot ? slotIndex(n) != slot || distinct(o, n.in[0]) : n.op == NOp::StAdd && distinct(o, n.in[0]))
                    continue;
                if (n.op == NOp::StAdd && slot != kShapeOf && (n.imm & 0xFFFF) != slot)
                    continue;
                return kNo;
            }
            if (g.blocks[b].preds.size() != 1)
                return kNo;
        }
    }
    /// What the branches before the end of block `p`, whose ways lead only there, have decided; first `c`, if any, as `is`.
    void decidedBefore(std::uint32_t p, Id c, bool is)
    {
        before.clear();
        for (int most = 32; most--;) {
            for (; c != kNo; c = g.nodes[c].op == NOp::NotB ? g.nodes[c].in[0] : kNo, is = !is)
                before.push_back({c, is});
            if (g.blocks[p].preds.size() != 1)
                break;
            const GBlock& q = g.blocks[g.blocks[p].preds[0]];
            if (const Node& end = g.nodes[q.code.back()]; end.op == NOp::Br && q.succs.size() == 2 && q.succs[0] != q.succs[1])
                c = end.in[0], is = q.succs[0] == p;
            p = g.blocks[p].preds[0];
        }
    }
    List<std::pair<Id, bool>> before{};
    /// 1 or 0, as they say of `c`; -1: nothing.
    int saidOf(Id c) const
    {
        const Node& n = g.nodes[c];
        if (n.op == NOp::KI32)
            return n.imm != 0;
        if (n.op == NOp::NotB) {
            const int x = saidOf(n.in[0]);
            return x < 0 ? x : !x;
        }
        for (const auto& [v, is] : before) {
            const Node& m = g.nodes[v];
            if (v == c || (m.op == n.op && (kOps[int(n.op)].flags & nf::Pure) && n.state == kNo && std::equal(n.in, n.in + 4, m.in) && n.ext == kNo && m.ext == kNo &&
                           n.imm == m.imm && n.cond == m.cond && (n.op == NOp::Truth || n.aux == m.aux)))
                return is;
        }
        return -1;
    }
    /// Whether the way out of the branch at the end of `p` into `to` decides the next branch, behind `to` or blocks that only go on.
    bool decidesNext(std::uint32_t p, std::uint32_t to)
    {
        const GBlock& b = g.blocks[p];
        const Node& end = g.nodes[b.code.back()];
        if (end.op != NOp::Br || b.succs.size() != 2 || b.succs[0] == b.succs[1])
            return false;
        const auto last = [&](std::uint32_t x) -> const Node& { return g.nodes[g.blocks[x].code.back()]; };
        Id c = kNo;
        List<std::pair<Id, Id>> now;
        for (int most = 4; most-- && !g.blocks[to].header;) {
            const std::size_t way = std::size_t(std::find(g.blocks[to].preds.begin(), g.blocks[to].preds.end(), p) - g.blocks[to].preds.begin());
            for (Id v : g.blocks[to].code)
                if (g.nodes[v].op == NOp::Phi)
                    now.push_back({v, g.lists[g.nodes[v].ext][way]});
            if (last(to).op != NOp::Jump) {
                if (last(to).op == NOp::Br)
                    c = last(to).in[0];
                break;
            }
            p = to;
            to = g.blocks[to].succs[0];
        }
        if (c == kNo)
            return false;
        const auto of = [&](Id v) {
            for (std::size_t k = now.size(); k-- > 0;)
                v = now[k].first == v ? now[k].second : v;
            return v;
        };
        // (Decided, or a look at a value that such a branch looked at.)
        const Id by = of(c);
        if (saidOf(by) >= 0)
            return true;
        const Node& n = g.nodes[by];
        return n.in[0] != kNo && n.in[1] == kNo && std::any_of(before.begin(), before.end(), [&](const auto& x) {
            return g.nodes[x.first].op == n.op && g.nodes[x.first].in[0] == of(n.in[0]);
        });
    }
    /// The way from `p` into `to`, which others go into too, leads through a branch it decides (what was stored in an object,
    /// the value of a phi, or a branch before says so): it goes on behind that branch at once. `order`: where a block made here belongs.
    bool shortcut(std::uint32_t p, std::uint32_t to, List<std::uint32_t>& order)
    {
        const std::size_t nodes = g.nodes.size(), lists = g.lists.size();
        Map<Id, Id> now;  // what stands for what the blocks passed make
        const auto of = [&](Id v) {
            const auto it = now.find(v);
            return it != now.end() ? it->second : v;
        };
        List<Id> made;
        List<std::uint32_t> passed;
        struct { std::uint32_t to = kNo; std::size_t passed = 0, made = 0; } best;
        bool decides = false;
        int copies = 4;
        cur = p;
        for (std::uint32_t from = p, b = to; !g.blocks[b].header;) {
            const std::uint32_t way = std::uint32_t(std::find(g.blocks[b].preds.begin(), g.blocks[b].preds.end(), from) - g.blocks[b].preds.begin());
            if (decides)
                best.to = b, best.passed = passed.size(), best.made = made.size();
            const Node end = g.nodes[g.blocks[b].code.back()];
            if (end.op != NOp::Jump && end.op != NOp::Br)
                break;
            bool all = true;
            for (std::size_t k = 0; k + 1 < g.blocks[b].code.size() && all; ++k) {
                const Id v = g.blocks[b].code[k];
                Node n = g.nodes[v];
                if (n.op == NOp::Phi) {
                    now[v] = of(g.lists[n.ext][way]);
                    continue;
                }
                for (Id& x : n.in)
                    x = x == kNo ? kNo : of(x);
                Id by = kNo;
                if (n.op == NOp::Proof) {
                    continue;
                } else if (n.op == NOp::CkShape) {
                    all = heldAt(n.in[0], kShapeOf, p) == n.imm;
                    continue;
                } else if (n.op == NOp::LdSlot) {
                    by = heldAt(n.in[0], slotIndex(n), p);
                } else if (n.op == NOp::CkType || (kOps[int(n.op)].flags & nf::Pure)) {
                    n.block = p;
                    by = Id(g.nodes.size());
                    g.nodes.push_back(n);
                    fresh.clear();
                    Id x = fold(by);
                    if (x == kNo && g.nodes[by].op != n.op)
                        x = fold(by);  // (a truth value that is one)
                    if (x != kNo)
                        by = g.real(x);
                    if (g.nodes[by].op == NOp::Dead)
                        continue;
                    made.insert(made.end(), fresh.begin(), fresh.end());
                    if (by >= nodes && std::find(made.begin(), made.end(), by) == made.end()) {
                        made.push_back(by);
                        copies -= !isConst(g.nodes[by].op);
                    }
                    all = g.nodes[by].state == kNo && copies >= 0;  // (a check with a way out of its own stays where it is)
                }
                all = all && by != kNo && g.nodes[by].rep == g.nodes[v].rep && standsFor(by, v);
                now[v] = by;
            }
            if (!all)
                break;
            passed.push_back(b);
            from = b;
            if (end.op == NOp::Jump) {
                b = g.blocks[b].succs[0];
                continue;
            }
            const int is = saidOf(of(end.in[0]));
            if (is < 0 || g.blocks[b].succs.size() != 2)
                break;
            decides = true;
            b = g.blocks[b].succs[is ? 0 : 1];
        }
        if (best.to == kNo) {
            g.nodes.resize(nodes);
            g.lists.resize(lists);
            return false;
        }
        // The way out of the last block passed, where nothing else came in, gets a block of its own.
        const std::uint32_t nb = std::uint32_t(g.blocks.size()), last = passed[best.passed - 1], t = best.to;
        List<std::uint8_t> side(nb, 0);
        for (std::size_t k = 0; k < best.passed; ++k)
            side[passed[k]] = 1;
        if (g.blocks[t].preds.size() == 1) {
            const Id j = newNode(NOp::Jump, nb, g.blocks[t].bc);
            GBlock w;
            w.code = {j};
            w.preds = {last};
            w.succs = {t};
            w.bc = g.blocks[t].bc;
            g.blocks.push_back(std::move(w));
            side.push_back(0);
            g.blocks[t].preds[0] = nb;
            *std::find(g.blocks[last].succs.begin(), g.blocks[last].succs.end(), t) = nb;
            order.insert(std::find(order.begin(), order.end(), t), nb);
            for (Id v : g.blocks[t].code)
                if (g.nodes[v].op == NOp::Phi)
                    g.lists[g.nodes[v].ext].push_back(of(g.lists[g.nodes[v].ext][0]));
        } else {
            const std::size_t way = std::size_t(std::find(g.blocks[t].preds.begin(), g.blocks[t].preds.end(), last) - g.blocks[t].preds.begin());
            for (Id v : g.blocks[t].code)
                if (g.nodes[v].op == NOp::Phi)
                    g.lists[g.nodes[v].ext].push_back(of(g.lists[g.nodes[v].ext][way]));
        }
        cutEdge(p, to);
        g.blocks[p].succs[0] = t;
        g.blocks[t].preds.push_back(p);
        auto& code = g.blocks[p].code;
        code.insert(code.end() - 1, made.begin(), made.begin() + std::ptrdiff_t(best.made));
        side[p] = 2;
        const auto ofPassed = [&](Id v) { return g.nodes[v].block < nb && side[g.nodes[v].block] == 1; };
        if (namedIn.empty())
            for (std::uint32_t b = 0; b < nb; ++b)
                nameIn(b);
        nameIn(t);
        if (g.blocks.size() > nb)
            nameIn(nb);
        List<std::uint32_t> only;
        for (std::size_t k = 0; k < best.passed; ++k)
            if (passed[k] < namedIn.size())
                only.insert(only.end(), namedIn[passed[k]].begin(), namedIn[passed[k]].end());
        std::sort(only.begin(), only.end());
        only.erase(std::unique(only.begin(), only.end()), only.end());
        const std::size_t count = g.nodes.size();
        afterLoop(std::uint32_t(g.blocks.size()), side, ofPassed, [&](Id v, std::uint32_t copy) { return copy == 1 ? v : of(v); }, &only);
        only.push_back(p);
        for (std::size_t v = count; v < g.nodes.size(); ++v)
            only.push_back(g.nodes[v].block);
        for (std::uint32_t b : only)
            nameIn(b);
        return true;
    }
    /// The elements a literal gets one after another, where nothing between can ask what the array holds, nor leave: the last of
    /// them writes the length, and says how many are numbers. (`GraphEmit::stLit`: of `imm`, 2: no length yet; 4: no count; 8:
    /// all before the first of them are numbers; the first at 16. The ones before this that may be none are the third and fourth
    /// input and, from 32 on, a bit for each that is read again.)
    void pushes()
    {
        List<Id> ask;  // of those since the count was written, the ones that may be no numbers
        for (const GBlock& b : g.blocks) {
            Id last = kNo;
            bool never = false;  // (one of them is no number: what follows it is not counted)
            for (Id v : b.code) {
                Node& n = g.nodes[v];
                if (n.op != NOp::StLit) {
                    if ((g.flags(v) & ~(nf::Pure | nf::Load)) || (readsOf(n) & mm::Len))
                        last = kNo;
                    continue;
                }
                const bool may = g.nodes[n.in[1]].type & ty::Num;
                n.imm = (n.imm & 1) | (n.cond ? 8 : 0) | std::uint64_t(n.aux) << 16;
                if (last == kNo || g.nodes[last].in[0] != n.in[0] || g.nodes[last].aux + 1 != n.aux || n.aux >= 32) {
                    never = false;
                    ask.clear();
                } else {
                    Node& l = g.nodes[last];
                    if (may && !never) {
                        if (g.nodes[l.in[1]].type & ~ty::Num)
                            ask.push_back(last);
                        n.imm = l.imm & 0xFFFFFFFFu;
                        for (std::size_t k = ask.size(), slot = 2; k-- > 0;) {
                            const Node& e = g.nodes[ask[k]];
                            if (slot < 4)
                                n.in[slot++] = e.in[1];
                            else
                                n.imm |= std::uint64_t(1) << (32 + e.aux);
                        }
                        l.in[2] = l.in[3] = kNo;
                        l.imm |= 4;
                    }
                    l.imm |= 2;
                }
                never = never || !may;
                n.imm |= never ? 4 : 0;
                last = v;
            }
        }
    }
    /// `if (x < 0) x = -x` and its like, of doubles: no branch, which nobody could foretell. (`NegIfF`: -x when `cond` holds of x and
    /// zero, else x.) Other values chosen by a branch stay: a way that is foretold waits for nothing.
    void signs()
    {
        bool any = false;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            const GBlock& at = g.blocks[b];
            if (at.gone || at.succs.size() != 2 || g.nodes[at.code.back()].op != NOp::Br)
                continue;
            const Node& c = g.nodes[g.nodes[at.code.back()].in[0]];
            if (c.op != NOp::CmpF || c.in[1] == kNo || g.nodes[c.in[1]].op != NOp::KF64 || dbl(g.nodes[c.in[1]].imm) != 0)
                continue;
            // The ways: each into the join itself, or through a block that has nothing but the other sign.
            const Id x = c.in[0];
            std::uint32_t to[2], last[2];
            Id neg[2] = {kNo, kNo};
            for (int w = 0; w < 2; ++w) {
                const std::uint32_t s = at.succs[std::size_t(w)];
                const auto& code = g.blocks[s].code;
                const bool only = g.blocks[s].preds.size() == 1 && g.nodes[code.back()].op == NOp::Jump &&
                                  (code.size() == 1 || (code.size() == 2 && g.nodes[code[0]].op == NOp::NegF && g.nodes[code[0]].in[0] == x));
                to[w] = only ? g.blocks[s].succs[0] : s;
                last[w] = only ? s : b;
                neg[w] = only && code.size() == 2 ? code[0] : kNo;
            }
            const std::uint32_t j = to[0];
            if (j != to[1] || last[0] == last[1] || g.blocks[j].header || (neg[0] == kNo) == (neg[1] == kNo))
                continue;
            const int with = neg[0] != kNo ? 0 : 1;
            const auto wayOf = [&](int w) {
                return std::size_t(std::find(g.blocks[j].preds.begin(), g.blocks[j].preds.end(), last[w]) - g.blocks[j].preds.begin());
            };
            const std::size_t way[2] = {wayOf(0), wayOf(1)};
            bool all = true;
            for (Id v : g.blocks[j].code)
                if (g.nodes[v].op == NOp::Phi) {
                    const auto& l = g.lists[g.nodes[v].ext];
                    all = all && (l[way[0]] == l[way[1]] || (l[way[with]] == neg[with] && l[way[1 - with]] == x));
                }
            if (!all)
                continue;
            const Id v = newNode(NOp::NegIfF, b, c.bc);
            g.nodes[v].in[0] = x;
            g.nodes[v].type = g.nodes[neg[with]].type;
            const Node& is = g.nodes[g.nodes[at.code.back()].in[0]];
            g.nodes[v].cond = std::uint8_t(with ? is.cond ^ 1 : is.cond);
            for (Id p : g.blocks[j].code)
                if (g.nodes[p].op == NOp::Phi)
                    if (auto& l = g.lists[g.nodes[p].ext]; l[way[0]] != l[way[1]])
                        l[way[with]] = v;
            const std::uint32_t kept = last[with], cut = last[1 - with];
            for (std::uint32_t s : {kept, cut})
                if (s != b) {
                    for (Id m : g.blocks[s].code)
                        g.nodes[m].op = NOp::Dead;
                    g.blocks[s].code.clear(), g.blocks[s].succs.clear(), g.blocks[s].preds.clear();
                    g.blocks[s].gone = true;
                }
            *std::find(g.blocks[j].preds.begin(), g.blocks[j].preds.end(), kept) = kept == b ? b : nowhere;
            cutEdge(cut, j);
            if (kept != b)
                *std::find(g.blocks[j].preds.begin(), g.blocks[j].preds.end(), nowhere) = b;
            GBlock& from = g.blocks[b];
            const std::uint32_t bc = g.nodes[from.code.back()].bc;
            g.nodes[from.code.back()] = Node{};
            from.code.back() = v;
            from.code.push_back(newNode(NOp::Jump, b, bc));
            from.succs = {j};
            any = true;
        }
        if (any) {
            shape();
            phis();
            dead();
        }
    }
    static constexpr std::uint32_t nowhere = kNo - 1;
    /// An operation on int32s that rests on nothing the way to it has shown.
    static bool isWord(NOp op)
    {
        switch (op) {
        case NOp::AddI: case NOp::SubI: case NOp::MulI: case NOp::AndI: case NOp::OrI: case NOp::XorI: case NOp::ShlI: case NOp::ShrI: case NOp::UShrI:
        case NOp::MinI: case NOp::MaxI: case NOp::ClzI: case NOp::CmpI: case NOp::PickI: return true;
        default: return false;
        }
    }
    /// `-x` of an int32 that is only read bit by bit (`k | -x`): zero gives zero there, and the least one itself, so nothing is asked.
    void negations()
    {
        List<std::pair<Id, Id>> found;  // the test for zero, the negation
        for (const GBlock& b : g.blocks)
            for (std::size_t k = 0; k < b.code.size(); ++k) {
                const Node& n = g.nodes[b.code[k]];
                if ((n.op != NOp::SubI && n.op != NOp::SubIO) || (n.flag & kFImm) || g.nodes[n.in[0]].op != NOp::KI32 || g.nodes[n.in[0]].imm)
                    continue;
                for (std::size_t m = k; m-- > 0 && g.nodes[b.code[m]].bc == n.bc;)
                    if (const Node& z = g.nodes[b.code[m]]; z.op == NOp::CkI && z.cond == NE && (z.flag & kFImm) && !z.imm && z.in[0] == n.in[1])
                        found.push_back({b.code[m], b.code[k]});
            }
        if (found.empty())
            return;
        List<std::uint8_t> asked(g.nodes.size(), 0);  // (somebody would see the difference, or names the test)
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                const Node& n = g.nodes[v];
                const bool bits = n.op == NOp::AndI || n.op == NOp::OrI || n.op == NOp::XorI || n.op == NOp::ShlI || n.op == NOp::ShrI || n.op == NOp::UShrI;
                g.eachIn(n, [&](Id x) { asked[x] |= !bits; });
            }
        for (const auto& reg : g.regs)
            if (reg.second != kNo && !unmade(reg.second))
                asked[reg.second] = 1;
        for (const auto& [z, n] : found)
            if (!asked[z] && !asked[n]) {
                auto& code = g.blocks[g.nodes[z].block].code;
                code.erase(std::find(code.begin(), code.end(), z));
                g.nodes[z] = Node{};
                g.nodes[n].op = NOp::SubI;
                g.nodes[n].state = kNo;
            }
    }
    /// The word that block `b` makes of the same numbers in the same way as `x` does.
    Id twin(std::uint32_t b, const Node& x) const
    {
        for (Id y : g.blocks[b].code)
            if (const Node& n = g.nodes[y]; isWord(x.op) && n.op == x.op && n.in[0] == x.in[0] && n.in[1] == x.in[1] && n.in[2] == x.in[2] && n.in[3] == x.in[3] &&
                                            n.imm == x.imm && n.flag == x.flag && n.cond == x.cond)
                return y;
        return kNo;
    }
    /// `c ? x : y` of int32s that are at hand, or one operation away (`v > 255 ? 255 : v`): no branch, which nobody could foretell. With more
    /// to make, or two values that depend on it (as in a search by halves), it stays: what comes next would wait for that. But where
    /// one bit of a number says what is made of its others (the sign in `v & 1 ? -(v >>> 1) : v >>> 1`), nothing foretells it: a few.
    /// (A search by halves of the groups of letters of a text, with one variable, gains by it in a real text, 1.92 ms and not 2.45,
    /// and loses in a phrase that comes again and again, 0.19 and not 0.14.)
    void choices()
    {
        bool any = false;
        for (std::uint32_t b = std::uint32_t(g.blocks.size()); b-- > 0;) {
            GBlock& at = g.blocks[b];
            if (at.gone || at.succs.size() != 2 || g.nodes[at.code.back()].op != NOp::Br)
                continue;
            const Node c = g.nodes[g.nodes[at.code.back()].in[0]];
            // The ways: each into the join itself, or through a block that makes its value.
            const Node& bit = c.op == NOp::CmpI && (c.flag & kFImm) && !c.imm ? g.nodes[c.in[0]] : c;
            const bool one = bit.op == NOp::AndI && (bit.flag & kFImm) && __builtin_popcount(std::uint32_t(bit.imm)) == 1;
            bool rest = false;  // (a way takes the others)
            std::uint32_t to[2], last[2];
            std::size_t made = 0;
            for (int w = 0; w < 2; ++w) {
                const std::uint32_t s = at.succs[std::size_t(w)];
                const GBlock& way = g.blocks[s];
                bool only = way.preds.size() == 1 && g.nodes[way.code.back()].op == NOp::Jump && g.nodes[way.code.back()].state == kNo && way.code.size() <= 7;
                std::size_t n = 0;
                for (std::size_t k = 0; only && k + 1 < way.code.size(); ++k) {
                    const Node& x = g.nodes[way.code[k]];
                    if (x.op == NOp::Dead || isConst(x.op))
                        continue;
                    only = isWord(x.op);
                    rest = rest || (one && x.in[0] == bit.in[0]);
                    n += !w || twin(at.succs[0], x) == kNo;
                }
                to[w] = only ? way.succs[0] : s;
                last[w] = only ? s : b;
                made += only ? n : 0;
            }
            const std::uint32_t j = to[0];
            if (j != to[1] || last[0] == last[1] || g.blocks[j].header || made > (rest ? 3u : 1u))
                continue;
            const auto wayOf = [&](int w) {
                return std::size_t(std::find(g.blocks[j].preds.begin(), g.blocks[j].preds.end(), last[w]) - g.blocks[j].preds.begin());
            };
            const std::size_t way[2] = {wayOf(0), wayOf(1)};
            Id phi = kNo;
            bool sole = true;
            for (Id v : g.blocks[j].code)
                if (g.nodes[v].op == NOp::Phi)
                    if (const auto& l = g.lists[g.nodes[v].ext]; l[way[0]] != l[way[1]]) {
                        sole = sole && phi == kNo && g.nodes[v].rep == Rep::I32;
                        phi = v;
                    }
            if (!sole || phi == kNo)
                continue;
            // The place of the least so far (`if (a[i] < a[m]) m = i`) is seldom another, and the next round would wait for it.
            const auto readAt = [&](Id x) {
                while (x != kNo && (g.nodes[x].op == NOp::UnboxI32 || g.nodes[x].op == NOp::UnboxNum))
                    x = g.nodes[x].in[0];
                return x != kNo && (g.nodes[x].op == NOp::LdElem || g.nodes[x].op == NOp::LdElemF || g.nodes[x].op == NOp::LdTyped) ? g.real(g.nodes[x].in[1]) : kNo;
            };
            if (const Id x = readAt(c.in[0]), y = readAt(c.in[1]); x != kNo && y != kNo) {
                const auto& l = g.lists[g.nodes[phi].ext];
                const Id p = g.real(l[way[0]]), q = g.real(l[way[1]]);
                if ((x == p && y == q) || (x == q && y == p))
                    continue;
            }
            // What both ways make is made once.
            if (last[0] != b && last[1] != b)
                for (Id x : g.blocks[last[1]].code)
                    if (const Id y = twin(last[0], g.nodes[x]); y != kNo) {
                        for (Id z : g.blocks[last[1]].code)
                            for (Id& in : g.nodes[z].in)
                                in = in == x ? y : in;
                        for (Id q : g.blocks[j].code)
                            if (Node& f = g.nodes[q]; f.op == NOp::Phi)
                                if (Id& in = g.lists[f.ext][way[1]]; in == x)
                                    in = y;
                    }
            const Id v = newNode(NOp::PickI, b, c.bc);
            Node& pick = g.nodes[v];
            if (c.op == NOp::CmpI) {
                pick.in[0] = c.in[0], pick.in[1] = c.in[1];
                pick.imm = c.imm, pick.cond = c.cond, pick.flag = c.flag & kFImm;
            } else {
                pick.in[0] = g.nodes[at.code.back()].in[0];
                pick.cond = NE, pick.flag = kFImm;
            }
            auto& l = g.lists[g.nodes[phi].ext];
            pick.in[2] = l[way[0]], pick.in[3] = l[way[1]];
            pick.type = g.nodes[phi].type;
            l[way[0]] = v;
            const std::uint32_t bc = g.nodes[at.code.back()].bc;
            g.nodes[at.code.back()] = Node{};
            at.code.pop_back();
            for (std::uint32_t s : last)
                if (s != b) {
                    GBlock& from = g.blocks[s];
                    g.nodes[from.code.back()] = Node{};
                    from.code.pop_back();
                    for (Id m : from.code)
                        g.nodes[m].block = b;
                    at.code.insert(at.code.end(), from.code.begin(), from.code.end());
                    from.code.clear(), from.succs.clear(), from.preds.clear();
                    from.gone = true;
                }
            at.code.push_back(v);
            at.code.push_back(newNode(NOp::Jump, b, bc));
            at.succs = {j};
            cutEdge(last[1], j);
            *std::find(g.blocks[j].preds.begin(), g.blocks[j].preds.end(), last[0]) = b;
            any = true;
        }
        if (any) {
            shape();
            phis();
            dead();
        }
    }
    /// A block of its own on the way from the branch at the end of `p` to `to`.
    std::uint32_t between(std::uint32_t p, std::uint32_t to, List<std::uint32_t>& order)
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        GBlock w;
        w.code = {newNode(NOp::Jump, nb, g.blocks[to].bc)};
        w.preds = {p};
        w.succs = {to};
        w.bc = g.blocks[to].bc;
        w.idom = p;
        w.domAt = g.blocks[p].domAt;  // (what comes before `p` comes before it, and nothing has it before)
        g.blocks.push_back(std::move(w));
        *std::find(g.blocks[to].preds.begin(), g.blocks[to].preds.end(), p) = nb;
        *std::find(g.blocks[p].succs.begin(), g.blocks[p].succs.end(), to) = nb;
        order.insert(std::find(order.begin(), order.end(), to), nb);
        return nb;
    }
    /// Per block, for `shortcut`: the blocks that name a value of it (or did).
    List<List<std::uint32_t>> namedIn{};
    void nameIn(std::uint32_t b)
    {
        namedIn.resize(g.blocks.size());
        const auto names = [&](Id x) {
            if (x != kNo && !unmade(x))
                if (auto& l = namedIn[g.nodes[x].block]; l.empty() || l.back() != b)
                    l.push_back(b);
        };
        std::uint32_t last = kNo;
        const auto state = [&](std::uint32_t s) {
            if (s == kNo || s == last)
                return;
            last = s;
            for (std::uint32_t k = g.states[s].first; k < g.states[s].first + g.states[s].count; ++k)
                names(g.regs[k].second);
        };
        for (Id v : g.blocks[b].code) {
            const Node& n = g.nodes[v];
            std::for_each(n.in, n.in + 4, names);
            if (n.ext != kNo)
                std::for_each(g.lists[n.ext].begin(), g.lists[n.ext].end(), names);
            state(n.state);
        }
        state(g.blocks[b].state);
    }
    bool shortcuts()
    {
        findOwn(false);
        facts.clear();
        namedIn.clear();
        int most = 16;
        const std::size_t blocks = g.blocks.size();
        List<std::uint32_t> order(blocks);
        std::iota(order.begin(), order.end(), 0u);
        for (std::uint32_t b = 1; b < g.blocks.size() && most; ++b)
            for (std::size_t k = 0; !g.blocks[b].gone && k < g.blocks[b].preds.size() && g.blocks[b].preds.size() > 1 && !g.blocks[b].header && most;) {
                std::uint32_t p = g.blocks[b].preds[k];
                decidedBefore(p, kNo, false);
                if (g.blocks[p].succs.size() != 1) {
                    if (const Node& end = g.nodes[g.blocks[p].code.back()]; end.op == NOp::Br)
                        decidedBefore(p, end.in[0], g.blocks[p].succs[0] == b);
                    p = decidesNext(p, b) ? between(p, b, order) : kNo;
                }
                if (p != kNo && shortcut(p, b, order))
                    --most, k = 0;
                else
                    ++k;
            }
        if (g.blocks.size() > blocks || most < 16)
            arrange(order);
        return most < 16;
    }
    // ---- stores over elements ----
    /// A store into a plain array in a loop that reads elements, of it or another, at a place that has never put one behind the last:
    /// only the element is written (`StElemN`), so what is known of the arrays holds after it. (Alone a `PutElem` is less code, but
    /// for an array that all rounds write.) An array whose elements are arrays there, the rows of a matrix, is asked not to be the one
    /// written: its rows stay what they are then, and are read once for all rounds.
    bool storesOver()
    {
        List<Id> puts, reads;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                const Node& n = g.nodes[v];
                if (n.op == NOp::LdElems)
                    reads.push_back(v);
                else if (n.op == NOp::PutElem && b.loop != kNo && n.cond == std::uint8_t(ObjClass::Array) && !n.aux && (n.flag & kFRest) && !(n.flag & kFAppends) &&
                         !noted(n.bc, note::Miss))
                    puts.push_back(v);
            }
        const auto shared = [&](const Node& put) {
            const std::uint32_t h = g.blocks[put.block].loop;
            const Node& to = g.nodes[g.real(put.in[0])];
            return to.op == NOp::KTag || !inLoop(to.block, h) || std::any_of(reads.begin(), reads.end(), [&](Id r) {
                return inLoop(g.nodes[r].block, h);
            });
        };
        puts.erase(std::remove_if(puts.begin(), puts.end(), [&](Id v) { return !shared(g.nodes[v]); }), puts.end());
        List<Id> rows;  // elements that are asked what array or object they are
        if (!puts.empty())
            for (const GBlock& b : g.blocks)
                for (Id v : b.code)
                    if (const Node& n = g.nodes[v]; n.op == NOp::CkCls || n.op == NOp::CkShape || n.op == NOp::CkShapes)
                        if (const Id r = g.real(n.in[0]); g.nodes[r].op == NOp::LdElem && g.nodes[g.real(g.nodes[r].in[0])].op == NOp::LdElems && b.loop != kNo)
                            rows.push_back(r);
        for (Id v : puts) {
            const Node put = g.nodes[v];
            List<Id> others;
            for (Id r : rows) {
                const Id of = g.real(g.nodes[g.real(g.nodes[r].in[0])].in[0]);
                if (others.size() < 4 && inLoop(g.nodes[r].block, g.blocks[put.block].loop) && !sameValue(of, put.in[0]) &&
                    (g.nodes[of].op == NOp::KTag || (g.nodes[of].block != put.block && dominates(g.nodes[of].block, put.block))) &&
                    std::none_of(others.begin(), others.end(), [&](Id x) { return sameValue(x, of); }))
                    others.push_back(of);
            }
            List<Id> asks;
            for (Id& x : others) {
                if (g.nodes[x].op == NOp::KTag) {
                    const Id k = newNode(NOp::KTag, put.block, put.bc);
                    g.nodes[k].rep = Rep::Tag, g.nodes[k].type = g.nodes[x].type, g.nodes[k].imm = g.nodes[x].imm;
                    asks.push_back(x = k);
                }
                const Id ask = newNode(NOp::CkOther, put.block, put.bc);
                g.nodes[ask].in[0] = put.in[0], g.nodes[ask].in[1] = x, g.nodes[ask].state = put.state;
                asks.push_back(ask);
            }
            const Id len = newNode(NOp::LdLen, put.block, put.bc), in = newNode(NOp::CkBound, put.block, put.bc), els = newNode(NOp::LdElems, put.block, put.bc),
                     flags = newNode(NOp::CkFlags, put.block, put.bc);
            for (Id x : {len, els, flags})
                g.nodes[x].in[0] = put.in[0], g.nodes[x].in[1] = put.in[3];
            g.nodes[len].type = ty::Int;
            g.nodes[in].in[0] = put.in[1];
            g.nodes[in].in[1] = len;
            g.nodes[in].state = g.nodes[flags].state = put.state;
            g.nodes[flags].aux = cellflags::kFrozen | cellflags::kNotExtensible;
            Node& n = g.nodes[v];
            n.op = NOp::StElemN;
            n.in[0] = els;
            n.in[3] = put.in[0];
            n.cond = 0;
            if (!others.empty()) {
                n.ext = std::uint32_t(g.lists.size());
                g.lists.push_back(std::move(others));
            }
            List<Id>& code = g.blocks[put.block].code;
            asks.insert(asks.end(), {flags, len, in, els});
            code.insert(std::find(code.begin(), code.end(), v), asks.begin(), asks.end());
        }
        return !puts.empty();
    }
    // ---- objects made where they are wanted ----
    /// An object that only some ways want (one that is filled, then thrown away where nothing was found) is made on those: a new
    /// one there takes over what is stored by then, and the first is left to the ways out (`objects`).
    bool lateObjects()
    {
        findOwn(true);
        List<Id> all;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (g.nodes[v].op == NOp::NewObj && !own[v])
                    all.push_back(v);
        bool any = false;
        for (Id o : all)
            any |= lateObject(o);
        return any;
    }
    bool lateObject(Id o)
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size()), from = g.nodes[o].block, cap = g.nodes[o].aux & 0xFF;
        // A store into it, or what `memory` will answer, does not want it.
        const auto fills = [&](const Node& n) {
            if (n.in[0] != o || n.in[1] == o)
                return false;
            if (n.op == NOp::StAdd || n.op == NOp::StSlot || n.op == NOp::LdSlot)
                return (n.op == NOp::StAdd ? std::uint32_t(n.imm & 0xFFFF) : slotIndex(n)) < cap;
            return n.op == NOp::CkShape || n.op == NOp::CkFlags;
        };
        const auto wants = [&](const Node& n) {
            return (std::find(n.in, n.in + 4, o) != n.in + 4 && !fills(n)) ||
                   (n.op != NOp::Phi && n.ext != kNo && std::find(g.lists[n.ext].begin(), g.lists[n.ext].end(), o) != g.lists[n.ext].end());
        };
        std::uint32_t to = kNo;
        const auto wanted = [&](std::uint32_t b) {
            if (to == kNo)
                to = b;
            while (!dominates(to, b))
                to = g.blocks[to].idom;
        };
        if (cap > 24)
            return false;  // (`NewObj` has no more bits for what is stored just after)
        for (std::uint32_t b = 0; b < nb && to != from; ++b)
            for (Id v : g.blocks[b].code) {
                const Node& n = g.nodes[v];
                if (wants(n))
                    wanted(b);
                if (n.op == NOp::Phi)
                    for (std::size_t k = 0; k < g.lists[n.ext].size(); ++k)
                        if (g.lists[n.ext][k] == o)
                            wanted(g.blocks[b].preds[k]);
            }
        // Its place: the last before that where the state of a way out is the frame's. Not in a loop it was not made in.
        std::size_t place = kNo;
        std::uint32_t state = kNo;
        for (; to != kNo && to != from && place == kNo; to = place == kNo ? g.blocks[to].idom : to) {
            const auto& code = g.blocks[to].code;
            if (g.blocks[to].loop != kNo && !inLoop(from, g.blocks[to].loop))
                continue;
            std::size_t use = 0;
            while (use + 1 < code.size() && !wants(g.nodes[code[use]]))
                ++use;
            for (std::size_t k = use + 1; k-- > 0 && place == kNo;)
                if (const Node& n = g.nodes[code[k]]; n.op != NOp::Phi && n.state != kNo && !g.states[n.state].kind)
                    place = k, state = n.state;
            // (Or of one before the block, when nothing has happened since.)
            for (std::uint32_t b = to; place == kNo;) {
                const auto& above = g.blocks[b].code;
                std::size_t k = b == to ? use : above.size();
                for (; k > 0; --k) {
                    const Node& n = g.nodes[above[k - 1]];
                    if (b == to && n.op == NOp::StFrame)
                        use = k - 1;  // (it is made before what a call in the block finds in the frame is stored)
                    else if (above[k - 1] == o || (!fills(n) && ((g.flags(above[k - 1]) & nf::Effect) || (n.op != NOp::Phi && n.state != kNo))))
                        break;  // (what fills it is done again from where it was made)
                }
                if (k > 0) {
                    const Node& n = g.nodes[above[k - 1]];
                    if ((above[k - 1] == o || !(g.flags(above[k - 1]) & nf::Effect)) && !g.states[n.state].kind)
                        place = use, state = n.state;
                    break;
                }
                if (g.blocks[b].preds.size() != 1 || b == from)
                    break;
                b = g.blocks[b].preds[0];
            }
        }
        if (to == kNo || to == from)
            return false;
        // Some way from where it was made does not come there, and what comes after both kinds of ways does not name it.
        List<std::uint8_t> above(nb, 0), after(nb, 0);
        const auto reach = [&](std::uint32_t at, std::uint32_t stop, List<std::uint8_t>& seen) {
            List<std::uint32_t> work{at};
            while (!work.empty()) {
                const std::uint32_t b = work.back();
                work.pop_back();
                for (std::uint32_t s : g.blocks[b].succs)
                    if (s != stop && !seen[s])
                        seen[s] = 1, work.push_back(s);
            }
        };
        reach(from, to, above);
        reach(to, from, after);
        bool other = false;
        for (std::uint32_t b = 0; b < nb; ++b)
            other = other || (above[b] && (g.blocks[b].succs.empty() || !dominates(from, b) || b == from));
        if (!other)
            return false;
        const auto names = [&](std::uint32_t s) {
            for (std::uint32_t k = s == kNo ? 0 : g.states[s].first, e = s == kNo ? 0 : k + g.states[s].count; k < e; ++k)
                if (g.regs[k].second == o)
                    return true;
            return false;
        };
        for (std::uint32_t b = 0; b < nb; ++b)
            if (after[b] && !dominates(to, b)) {
                if (names(g.blocks[b].state))
                    return false;
                for (Id v : g.blocks[b].code)
                    if (g.nodes[v].in[0] == o || names(g.nodes[v].state))
                        return false;
            }
        // Its shape there, and which slots that has.
        std::uint32_t shape = kNo;
        std::uint32_t stored = 0;
        {
            List<std::uint32_t> end(nb, 0);  // (0: not known yet, kNo: several)
            bool changed = true;
            while (changed) {
                changed = false;
                for (std::uint32_t b = from; b < nb; ++b) {
                    if (g.blocks[b].gone || !dominates(from, b))
                        continue;
                    std::uint32_t s = 0;
                    if (b != from)
                        for (std::uint32_t p : g.blocks[b].preds)
                            s = !end[p] ? s : !s || s == end[p] ? end[p] : kNo;
                    for (Id v : g.blocks[b].code) {
                        const Node& n = g.nodes[v];
                        if (b == to && v == g.blocks[b].code[place])
                            shape = s;
                        s = v == o || (n.op == NOp::StAdd && n.in[0] == o) ? std::uint32_t(shapeOf(v)) : s;
                    }
                    if (s != end[b])
                        end[b] = s, changed = true;
                }
            }
        }
        if (shape == kNo || !shape)
            return false;
        for (std::uint32_t s = shape, first = std::uint32_t(shapeOf(o)); s != first;) {
            const std::uint32_t was = s;
            for (std::uint32_t b = from; b < nb && s == was; ++b)
                for (Id v : g.blocks[b].code)
                    if (const Node& n = g.nodes[v]; n.op == NOp::StAdd && n.in[0] == o && n.aux == was && fills(n)) {
                        stored |= 1u << (n.imm & 0xFFFF);
                        s = std::uint32_t(n.imm >> 32);
                        break;
                    }
            if (s == was)
                return false;
        }
        // (And those it began with: each is stored where it was made.)
        for (std::uint32_t b = from; b < nb; ++b)
            for (std::size_t k = 0; k < g.blocks[b].code.size() && (b == to ? k < place : !dominates(to, b)); ++k)
                if (const Node& n = g.nodes[g.blocks[b].code[k]]; n.op == NOp::StSlot && fills(n) && !(stored >> slotIndex(n) & 1)) {
                    if (b != from)
                        return false;
                    stored |= 1u << slotIndex(n);
                }
        // The new one, with what is in the slots of the first (`memory` finds the values).
        const std::uint32_t bc = g.states[state].bc;
        List<Id> made, puts;
        const Id by = newNode(NOp::NewObj, to, bc);
        for (std::uint32_t k = 0; k < cap; ++k)
            if (stored >> k & 1) {
                const Id x = newNode(NOp::LdSlot, to, bc), p = newNode(NOp::StSlot, to, bc);
                g.nodes[x].in[0] = o;
                g.nodes[x].type = ty::Any;
                g.nodes[p].in[0] = by;
                g.nodes[p].in[1] = x;
                g.nodes[p].flag = kFNum;  // (nothing to let go of)
                g.nodes[x].imm = g.nodes[p].imm = std::uint64_t(shape) << 32 | k;
                g.nodes[x].aux = g.nodes[p].aux = cap;
                made.push_back(x);
                puts.push_back(p);
            }
        Node& n = g.nodes[by];
        n.type = ty::Obj;
        n.imm = shape;
        n.aux = (g.nodes[o].aux & ~0xFFu) | cap | stored << 8;
        n.state = state;
        const List<Id> rest(g.blocks[to].code.begin() + std::ptrdiff_t(place), g.blocks[to].code.end());
        knownAs(o, by, to, &rest);
        made.push_back(by);
        made.insert(made.end(), puts.begin(), puts.end());
        auto& code = g.blocks[to].code;
        code.insert(code.begin() + std::ptrdiff_t(place), made.begin(), made.end());
        return true;
    }
    /// An object made on each way to a join (the result of `next()` in a loop that begins with its test), of one shape there, and only
    /// read after it: each slot gets a value of its own there, and a new object after the join, for the ways out, has them. After a
    /// loop that makes one on each round it may be wanted for more: it is made once then.
    bool joinedObjects()
    {
        List<Id> all;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                if (g.nodes[v].op != NOp::Phi)
                    break;
                const auto& in = g.lists[g.nodes[v].ext];
                if (std::all_of(in.begin(), in.end(), [&](Id x) { return x == v || g.nodes[x].op == NOp::NewObj; }))
                    all.push_back(v);
            }
        // (Two that a way out names would be made as two, and may be one.)
        const auto one = [&](Id p, Id q) {
            const auto &a = g.lists[g.nodes[p].ext], &b = g.lists[g.nodes[q].ext];
            return p != q && std::find_first_of(a.begin(), a.end(), b.begin(), b.end()) != a.end();
        };
        if (all.size() > 1)
            for (const GBlock& b : g.blocks)
                for (Id v : b.code) {
                    List<Id> named;
                    g.eachState(g.nodes[v], [&](std::uint16_t, Id x) {
                        if (g.nodes[x].op == NOp::Phi && std::find(all.begin(), all.end(), x) != all.end())
                            named.push_back(x);
                    });
                    all.erase(std::remove_if(all.begin(), all.end(), [&](Id p) {
                        return std::find(named.begin(), named.end(), p) != named.end() && std::any_of(named.begin(), named.end(), [&](Id q) { return one(p, q); });
                    }), all.end());
                }
        List<Join> joins;
        for (bool changed = true; changed;) {
            changed = false;
            joins.clear();
            for (Id p : all)
                if (Join j; joinable(p, all, j))
                    joins.push_back(j);
            changed = joins.size() != all.size();
            all.clear();
            for (const Join& j : joins)
                all.push_back(j.phi);
        }
        for (const Join& j : joins)
            joinObject(j);
        return !joins.empty();
    }
    struct Join { Id phi; std::uint32_t shape, stored, cap; };
    /// The place of the new object, which is a way out too should it be made after all: at the first one after the join.
    std::uint32_t firstState(Id p, std::size_t& place) const
    {
        const auto& code = g.blocks[g.nodes[p].block].code;
        for (place = 0; place < code.size(); ++place) {
            const Node& n = g.nodes[code[place]];
            if (n.op == NOp::Phi)
                continue;
            // (That of another object made at this join will do.)
            if (n.state != kNo)
                return g.states[n.state].kind > (n.op == NOp::NewObj) ? kNo : n.state;
            if ((g.flags(code[place]) & nf::Effect) || std::find(n.in, n.in + 4, p) != n.in + 4)
                break;
        }
        return kNo;
    }
    /// Whether `p` is such a join; `all`: the others.
    bool joinable(Id p, const List<Id>& all, Join& j) const
    {
        const std::uint32_t to = g.nodes[p].block, nb = std::uint32_t(g.blocks.size());
        const List<Id> in = g.lists[g.nodes[p].ext];
        const Id one = *std::find_if(in.begin(), in.end(), [&](Id x) { return x != p; });
        const std::uint32_t cap = g.nodes[one].aux & 0xFF;
        if (cap > 24)
            return false;  // (as in `lateObject`)
        List<Id> objects = in;
        objects.push_back(p);
        std::sort(objects.begin(), objects.end());
        objects.erase(std::unique(objects.begin(), objects.end()), objects.end());
        const bool after = std::any_of(in.begin(), in.end(), [&](Id x) { return g.blocks[g.nodes[x].block].depth > g.blocks[to].depth; });
        std::uint32_t shape = 0, stored = 0;
        for (Id o : objects) {
            if (o == p && after)
                continue;
            if ((g.nodes[o].aux & 0xFF) != cap && o != p)
                return false;
            // Nothing but its slots is wanted of it, and nothing of one made before the join after that.
            const bool early = o != p && !dominates(to, g.nodes[o].block);
            std::uint32_t adds = 0, has = 0;
            for (std::uint32_t b = 0; b < nb; ++b)
                for (Id v : g.blocks[b].code) {
                    const Node& n = g.nodes[v];
                    bool named = false, used = false;
                    g.eachState(n, [&](std::uint16_t, Id x) { named = named || x == o; });
                    if (n.ext != kNo && v != p && !(o != p && n.op == NOp::Phi && std::find(all.begin(), all.end(), v) != all.end()))
                        for (Id x : g.lists[n.ext])
                            used = used || x == o;
                    for (int k = 1; k < 4; ++k)
                        used = used || (n.in[k] == o && !(k == 1 && onlyScanned(n)));
                    if (n.in[0] == o) {
                        const bool put = n.op == NOp::StSlot || n.op == NOp::StAdd;
                        const std::uint32_t slot = n.op == NOp::StAdd ? std::uint32_t(n.imm & 0xFFFF) : slotIndex(n);
                        used = used || !(put || n.op == NOp::LdSlot || n.op == NOp::CkShape || n.op == NOp::CkFlags) || ((put || n.op == NOp::LdSlot) && slot >= cap) || (put && o == p);
                        has |= put && slot < cap ? 1u << slot : 0;
                        adds += n.op == NOp::StAdd;
                        named = true;
                    }
                    if (used || (named && (caught(n) || (early && dominates(to, b)))))
                        return false;
                }
            if (o == p)
                continue;
            std::uint32_t last = std::uint32_t(shapeOf(o));
            for (bool more = true; more && adds;) {
                more = false;
                for (std::uint32_t b = 0; b < nb && !more; ++b)
                    for (Id v : g.blocks[b].code)
                        if (const Node& n = g.nodes[v]; n.op == NOp::StAdd && n.in[0] == o && std::uint32_t(n.imm >> 32) == last) {
                            for (std::size_t k = 0; k < in.size(); ++k)
                                if (in[k] == o && !dominates(b, g.blocks[to].preds[k]))
                                    return false;
                            last = n.aux;
                            more = true;
                            --adds;
                            break;
                        }
            }
            if (adds || (shape && (shape != last || stored != has)))
                return false;
            shape = last;
            stored = has;
        }
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (const Node& n = g.nodes[v]; n.op == NOp::CkShape && n.in[0] == p && std::uint32_t(n.imm) != shape)
                    return false;
        std::size_t place;
        j = {p, shape, stored, cap};
        return stored && firstState(p, place) != kNo;
    }
    void joinObject(const Join& join)
    {
        const Id p = join.phi;
        const std::uint32_t to = g.nodes[p].block, bc = g.blocks[to].bc, shape = join.shape, stored = join.stored, cap = join.cap;
        const List<Id> in = g.lists[g.nodes[p].ext];
        std::size_t place;
        const std::uint32_t state = firstState(p, place);
        const Id none = newNode(NOp::KTag, to, bc), by = newNode(NOp::NewObj, to, bc);
        g.nodes[none].imm = JSValue::undefined().bits;
        g.nodes[none].type = ty::Undef;
        State st = g.states[state];
        const std::uint32_t first = std::uint32_t(g.regs.size());
        for (std::uint32_t k = st.first; k < st.first + st.count; ++k) {
            auto r = g.regs[k];
            r.second = r.second == p ? none : r.second;
            g.regs.push_back(r);
        }
        st.first = first;
        st.kind = 1;  // (it does not name what the phi was: no other way out may take it for its own)
        List<Id> phis, puts;
        for (std::uint32_t k = 0; k < cap; ++k) {
            if (!(stored >> k & 1))
                continue;
            const Id f = newNode(NOp::Phi, to, bc), put = newNode(NOp::StSlot, to, bc);
            List<Id> from;
            for (std::size_t j = 0; j < in.size(); ++j) {
                const std::uint32_t q = g.blocks[to].preds[j];
                const Id x = newNode(NOp::LdSlot, q, g.blocks[q].bc);
                g.nodes[x].in[0] = in[j] == p ? by : in[j];
                g.nodes[x].type = ty::Any;
                g.nodes[x].imm = std::uint64_t(shape) << 32 | k;
                g.nodes[x].aux = cap;
                g.blocks[q].code.insert(g.blocks[q].code.end() - 1, x);
                from.push_back(x);
            }
            g.nodes[f].rep = Rep::Tag;
            g.nodes[f].type = ty::Any;
            g.nodes[f].ext = std::uint32_t(g.lists.size());
            g.lists.push_back(std::move(from));
            Node& n = g.nodes[put];
            n.in[0] = by;
            n.in[1] = f;
            n.flag = kFNum;  // (nothing to let go of)
            n.imm = std::uint64_t(shape) << 32 | k;
            n.aux = cap;
            phis.push_back(f);
            puts.push_back(put);
        }
        Node& n = g.nodes[by];
        n.type = ty::Obj;
        n.imm = shape;
        n.aux = cap | stored << 8;
        n.state = std::uint32_t(g.states.size());
        g.states.push_back(st);
        replace(p, by);
        auto& code = g.blocks[to].code;
        puts.insert(puts.begin(), {none, by});
        code.insert(code.begin() + std::ptrdiff_t(place), puts.begin(), puts.end());
        *std::find(code.begin(), code.end(), p) = phis[0];
        code.insert(code.begin(), phis.begin() + 1, phis.end());
    }
    std::size_t added_ = 0;  ///< nodes copied so far
    bool unswitch()
    {
        bool any = false;
        for (int times = 0; times < 8 && added_ < 400; ++times) {
            bool done = false;
            for (std::uint32_t h = 0; h < g.blocks.size() && !done; ++h)
                done = g.blocks[h].header && !g.blocks[h].gone && unswitchOne(h);
            if (!done)
                break;
            any = true;
        }
        return any;
    }
    bool unswitchOne(std::uint32_t h)
    {
        const std::uint32_t pre = preheader(h), nb = std::uint32_t(g.blocks.size());
        if (pre == kNo || g.blocks[pre].succs.size() != 1 || g.nodes[g.blocks[pre].code.back()].op != NOp::Jump ||
            std::count_if(g.blocks[h].preds.begin(), g.blocks[h].preds.end(), [&](std::uint32_t p) { return p < h; }) != 1 ||
            noted(g.blocks[h].bc, note::NoHoist))
            return false;
        List<std::uint32_t> body;
        std::size_t size = 0;
        Id test = kNo, elem = kNo;
        Id into = kNo;  // the one array that all `PutElem` here put numbers into, when it is one
        std::uint16_t clobbers = 0;
        // A number for an array that has been one of doubles, or one of whole numbers that turned into one.
        const auto numberInto = [&](const Node& n, Id o) {
            if (n.op != NOp::PutElem || n.in[0] != o || n.cond != std::uint8_t(ObjClass::NumArray) || !n.aux || (n.flag & kFAppends) || noted(n.bc, note::Miss))
                return false;
            const Node& x = g.nodes[n.in[2]];
            return x.op == NOp::BoxF64 || x.op == NOp::BoxI32 || (x.op == NOp::KTag && JSValue::raw(x.imm).isNumber());
        };
        // Whether the loop is the one for an array of another kind already.
        const auto asked = [&](Id o) {
            if (g.blocks[pre].preds.size() != 1)
                return false;
            const Node& t = g.nodes[g.blocks[g.blocks[pre].preds[0]].code.back()];
            return t.op == NOp::Br && g.nodes[t.in[0]].op == NOp::IsCls && g.nodes[t.in[0]].in[0] == o;
        };
        for (std::uint32_t b = h; b < nb; ++b) {
            if (g.blocks[b].gone || !inLoop(b, h))
                continue;
            if (b != h && g.blocks[b].header)
                return false;
            body.push_back(b);
            size += g.blocks[b].code.size();
            for (Id v : g.blocks[b].code) {
                const NOp op = g.nodes[v].op;
                if (runsCode(op) || (writesFrame(op) && op != NOp::PutElem))
                    return false;
                if (op != NOp::PutElem || !numberInto(g.nodes[v], g.nodes[v].in[0]) || (into != kNo && into != g.nodes[v].in[0]))
                    clobbers |= writesOf(g.nodes[v]);
                else
                    into = g.nodes[v].in[0];
            }
        }
        if (size > 150 || added_ + size > 400)
            return false;
        for (std::uint32_t b : body) {
            const Id v = g.blocks[b].code.back();
            const Node& n = g.nodes[v];
            const auto& s = g.blocks[b].succs;
            if (s.size() != 2 || s[0] == s[1] || n.state != kNo || n.ext != kNo)
                continue;
            switch (n.op) {
            case NOp::Br: case NOp::BrI: case NOp::BrF: case NOp::BrT: case NOp::BrBits: case NOp::BrNull: case NOp::BrTruth: case NOp::BrType: case NOp::BrTypeOf: break;
            default: continue;
            }
            if (std::all_of(n.in, n.in + 4, [&](Id x) { return x == kNo || isConst(g.nodes[x].op) || !inLoop(g.nodes[x].block, h); })) {
                test = v;
                break;
            }
        }
        auto ofDoubles = [&](const Node& n, Id o) {
            return n.op == NOp::LdElemAny && n.in[0] == o && !n.cond && (n.aux & elemprof::kNumArray) && !noted(n.bc, note::Miss);
        };
        for (std::uint32_t b : body)
            for (Id v : g.blocks[b].code)
                if (const Node& n = g.nodes[v]; test == kNo && elem == kNo && g.blocks[pre].state != kNo && !(clobbers & (mm::Shape | mm::Len)) &&
                                                ((ofDoubles(n, n.in[0]) && (n.aux & ~elemprof::kNumArray)) || numberInto(n, n.in[0])) &&
                                                (into == kNo || into == n.in[0]) && !inLoop(g.nodes[n.in[0]].block, h) && !asked(n.in[0]))
                    elem = v;
        if (test == kNo && elem == kNo)
            return false;
        const Id array = elem == kNo ? kNo : g.nodes[elem].in[0];
        added_ += size;
        List<std::uint8_t> inBody(nb, 0);
        for (std::uint32_t b : body)
            inBody[b] = 1;
        // Constants are of both loops.
        for (std::uint32_t b : body) {
            auto& code = g.blocks[b].code;
            auto& to = g.blocks[pre].code;
            for (Id v : code)
                if (isConst(g.nodes[v].op)) {
                    g.nodes[v].block = pre;
                    to.insert(to.end() - 1, v);
                }
            code.erase(std::remove_if(code.begin(), code.end(), [&](Id v) { return isConst(g.nodes[v].op); }), code.end());
        }
        // The copy: its blocks, then what is in them.
        const std::uint32_t way[2] = {nb, nb + 1};
        List<std::uint32_t> copyOf(nb, kNo);
        g.blocks.resize(nb + 2 + body.size());
        for (std::size_t k = 0; k < body.size(); ++k)
            copyOf[body[k]] = nb + 2 + std::uint32_t(k);
        const Id nodes = Id(g.nodes.size());
        List<Id> twin(nodes, kNo);
        for (std::uint32_t b : body)
            for (Id v : g.blocks[b].code) {
                const Node n = g.nodes[v];
                twin[v] = Id(g.nodes.size());
                g.nodes.push_back(n);
                g.nodes.back().block = copyOf[b];
                g.blocks[copyOf[b]].code.push_back(twin[v]);
                if (v < held_.size() && held_[v]) {
                    held_.resize(g.nodes.size(), 0);
                    held_[twin[v]] = held_[v];
                }
            }
        auto twinOf = [&](Id v) { return v != kNo && !unmade(v) && v < nodes && twin[v] != kNo ? twin[v] : v; };
        auto stateOf = [&](std::uint32_t s) {
            if (s == kNo)
                return s;
            State t = g.states[s];
            const std::uint32_t first = std::uint32_t(g.regs.size());
            for (std::uint32_t k = 0; k < t.count; ++k) {
                const auto r = g.regs[t.first + k];
                g.regs.emplace_back(r.first, twinOf(r.second));
            }
            t.first = first;
            g.states.push_back(t);
            return std::uint32_t(g.states.size() - 1);
        };
        for (std::uint32_t b : body) {
            for (Id v : g.blocks[b].code) {
                Node& n = g.nodes[twin[v]];
                for (Id& x : n.in)
                    x = twinOf(x);
                if (n.ext != kNo) {
                    List<Id> l = g.lists[n.ext];
                    for (Id& x : l)
                        x = twinOf(x);
                    n.ext = std::uint32_t(g.lists.size());
                    g.lists.push_back(std::move(l));
                }
                n.state = stateOf(n.state);
            }
            const std::uint32_t state = stateOf(g.blocks[b].state);
            GBlock& c = g.blocks[copyOf[b]];
            const GBlock& o = g.blocks[b];
            c.bc = o.bc;
            c.state = state;
            for (std::uint32_t p : o.preds)
                c.preds.push_back(p == pre ? way[1] : copyOf[p]);
            for (std::uint32_t s : o.succs)
                c.succs.push_back(inBody[s] ? copyOf[s] : s);
        }
        for (std::uint32_t e = 0; e < nb; ++e) {
            if (inBody[e] || g.blocks[e].gone)
                continue;
            const List<std::uint32_t> preds = g.blocks[e].preds;
            for (std::size_t k = 0; k < preds.size(); ++k)
                if (inBody[preds[k]]) {
                    g.blocks[e].preds.push_back(copyOf[preds[k]]);
                    for (Id v : g.blocks[e].code)
                        if (g.nodes[v].op == NOp::Phi) {
                            auto& l = g.lists[g.nodes[v].ext];
                            l.push_back(twinOf(l[k]));
                        }
                }
        }
        // The question, before both.
        {
            Node t;
            if (test != kNo) {
                t = g.nodes[test];
            } else {
                const Id is = newNode(NOp::IsCls, pre, g.blocks[pre].bc);
                g.nodes[is].in[0] = array;
                g.nodes[is].aux = std::uint32_t(ObjClass::NumArray);
                g.nodes[is].type = ty::Bool;
                g.blocks[pre].code.insert(g.blocks[pre].code.end() - 1, is);
                t.op = NOp::Br;
                t.in[0] = is;
                t.bc = g.blocks[pre].bc;
            }
            t.block = pre;
            g.nodes[g.blocks[pre].code.back()] = t;
            g.blocks[pre].succs = {way[0], way[1]};
            for (int k = 0; k < 2; ++k) {
                const Id j = newNode(NOp::Jump, way[k], g.blocks[pre].bc);
                GBlock& w = g.blocks[way[k]];
                w.code = {j};
                w.preds = {pre};
                w.succs = {k ? copyOf[h] : h};
                w.bc = g.blocks[pre].bc;
                w.state = g.blocks[pre].state;
            }
            std::replace(g.blocks[h].preds.begin(), g.blocks[h].preds.end(), pre, way[0]);
        }
        List<std::uint8_t> side(g.blocks.size(), 0);  // the loop a block is of: 1, the copy 2
        for (std::uint32_t b : body)
            side[b] = 1, side[copyOf[b]] = 2;
        List<std::uint32_t> outs[2];
        edgesOut(nb, side, [&](std::uint32_t x, std::uint32_t of) { outs[of - 1].push_back(x); });
        afterLoop(
            nb, side, [&](Id v) { return v < nodes && twin[v] != kNo; }, [&](Id v, std::uint32_t of) { return of == 1 ? v : twin[v]; });
        // Each loop goes the way of its answer.
        for (std::uint32_t b : body) {
            if (!sameTest(g.nodes[g.blocks[b].code.back()], g.nodes[g.blocks[pre].code.back()]) || g.blocks[b].succs.size() != 2 ||
                g.blocks[b].succs[0] == g.blocks[b].succs[1])
                continue;
            for (int k = 0; k < 2; ++k) {
                const std::uint32_t at = k ? copyOf[b] : b;
                const std::uint32_t off = g.blocks[at].succs[1 - k];
                Node& n = g.nodes[g.blocks[at].code.back()];
                const std::uint32_t bc = n.bc;
                n = Node{};
                n.op = NOp::Jump;
                n.bc = bc;
                n.block = at;
                g.blocks[at].succs = {g.blocks[at].succs[k]};
                cutEdge(at, off);
            }
        }
        if (test == kNo) {
            // The array is one of doubles in the first loop, and none in the other.
            const std::uint32_t w = way[0], bc = g.nodes[elem].bc;
            auto inFront = [&](NOp op, std::uint16_t type, Id tok) {
                const Id v = newNode(op, w, bc);
                g.nodes[v].in[0] = array;
                g.nodes[v].in[1] = tok;
                g.nodes[v].type = type;
                g.blocks[w].code.insert(g.blocks[w].code.end() - 1, v);
                return v;
            };
            const Id is = inFront(NOp::CkCls, 0, kNo);
            g.nodes[is].aux = std::uint32_t(ObjClass::NumArray);
            g.nodes[is].state = g.blocks[w].state;
            const Id len = inFront(NOp::LdLen, ty::Int, is), els = inFront(NOp::LdElems, 0, is);
            for (std::uint32_t b : body) {
                List<Id> now;
                for (Id v : g.blocks[b].code) {
                    const Node n = g.nodes[v];
                    if (ofDoubles(n, array)) {
                        const Id in = newNode(NOp::CkBound, b, n.bc), x = newNode(NOp::LdElemF, b, n.bc), hole = newNode(NOp::CkHoleF, b, n.bc);
                        g.nodes[in].in[0] = n.in[1];
                        g.nodes[in].in[1] = len;
                        g.nodes[in].state = n.state;
                        g.nodes[x].in[0] = els;
                        g.nodes[x].in[1] = n.in[1];
                        g.nodes[x].in[2] = in;
                        g.nodes[x].type = ty::Num;
                        g.nodes[hole].in[0] = x;
                        g.nodes[hole].state = n.state;
                        now.insert(now.end(), {in, x, hole});
                        Node& m = g.nodes[v];
                        m = Node{};
                        m.op = NOp::BoxF64;
                        m.rep = Rep::Tag;
                        m.type = ty::Num;
                        m.in[0] = x;
                        m.bc = n.bc;
                        m.block = b;
                        // (One kind of plain array is always named, as `getElem` has it: the code asks for that first.)
                        if (into == kNo)
                            g.nodes[twin[v]].aux = (n.aux & ~std::uint32_t(elemprof::kNumArray)) | elemprof::kArray;
                    } else if (numberInto(n, array)) {
                        // (What is no number there, or past the end, is left to the code outside before anything is written.)
                        const Node x = g.nodes[n.in[2]];
                        const Id num = x.op == NOp::BoxF64 ? x.in[0] : newNode(x.op == NOp::KTag ? NOp::KF64 : NOp::I2F, b, n.bc);
                        if (x.op == NOp::KTag)
                            g.nodes[num].imm = bitsOf(JSValue::raw(x.imm).asNumber());
                        else if (x.op == NOp::BoxI32)
                            g.nodes[num].in[0] = x.in[0];
                        if (x.op != NOp::BoxF64) {
                            g.nodes[num].rep = Rep::F64;
                            g.nodes[num].type = ty::Num;
                            now.push_back(num);
                        }
                        const Id in = newNode(NOp::CkBound, b, n.bc), old = newNode(NOp::LdElemF, b, n.bc), hole = newNode(NOp::CkHoleF, b, n.bc);
                        const Id nan = newNode(NOp::CkHoleF, b, n.bc);
                        g.nodes[in].in[0] = n.in[1];
                        g.nodes[in].in[1] = len;
                        g.nodes[old].in[0] = els;
                        g.nodes[old].in[1] = n.in[1];
                        g.nodes[old].in[2] = in;
                        g.nodes[old].type = ty::Num;
                        g.nodes[hole].in[0] = old;
                        g.nodes[nan].in[0] = num;
                        g.nodes[in].state = g.nodes[hole].state = g.nodes[nan].state = n.state;
                        now.insert(now.end(), {in, old, hole, nan});
                        Node& m = g.nodes[v];
                        m = Node{};
                        m.op = NOp::StElemF;
                        m.in[0] = els;
                        m.in[1] = n.in[1];
                        m.in[2] = num;
                        m.bc = n.bc;
                        m.block = b;
                    }
                    now.push_back(v);
                }
                g.blocks[b].code = std::move(now);
            }
        }
        // In order: what was before, a loop and then the other, the rest.
        List<std::uint32_t> order;
        for (std::uint32_t b = 0; b < h; ++b)
            order.push_back(b);
        order.push_back(way[0]);
        order.insert(order.end(), body.begin(), body.end());
        order.insert(order.end(), outs[0].begin(), outs[0].end());
        order.push_back(way[1]);
        for (std::uint32_t b : body)
            order.push_back(copyOf[b]);
        order.insert(order.end(), outs[1].begin(), outs[1].end());
        for (std::uint32_t b = h; b < nb; ++b)
            if (!inBody[b])
                order.push_back(b);
        arrange(order);
        return true;
    }

    // ---- unroll ----
    /// A small loop without calls does several rounds for one way back, each with its own test of the end. What the rounds hand on to
    /// one another stays where it is, in place of being moved to where the next one looks for it, and what two of them have in common
    /// is done once.
    bool unroll()
    {
        bool any = false;
        std::size_t added = 0;
        for (std::uint32_t h = std::uint32_t(g.blocks.size()); h-- > 0;)
            if (h < g.blocks.size() && g.blocks[h].header && !g.blocks[h].gone && added < 900)
                if (const std::size_t n = unrollOne(h)) {
                    added += n;
                    any = true;
                }
        return any;
    }
    /// A small loop of rounds that are known and few: all of them one after the other, with no test and no way back.
    bool unrollWhole()
    {
        bool any = false;
        for (std::uint32_t h = std::uint32_t(g.blocks.size()); h-- > 0;)
            if (h < g.blocks.size() && g.blocks[h].header && !g.blocks[h].gone && g.nodes.size() < 6000)
                if (const Ends e = endOf(h, kNo, 0); e.test != kNo && unrollOne(h, &e))
                    any = true;
        return any;
    }
    /// The nodes it has added. `whole`: as many rounds as the loop has, which ends there.
    std::size_t unrollOne(std::uint32_t h, const Ends* whole = nullptr)
    {
        if (whole && !whole->round)
            return toBool(g.nodes[whole->test], whole->says);
        const std::uint32_t pre = preheader(h), nb = std::uint32_t(g.blocks.size());
        if (pre == kNo || g.blocks[h].preds.size() != 2)
            return 0;
        const std::size_t back = g.blocks[h].preds[0] >= h ? 0 : 1;
        const std::uint32_t latch = g.blocks[h].preds[back];
        if (latch < h || g.blocks[h].preds[1 - back] >= h || g.blocks[latch].succs.size() != 1 || g.nodes[g.blocks[latch].code.back()].op != NOp::Jump)
            return 0;
        List<std::uint32_t> body;
        std::size_t size = 0;
        int phis = 0;
        bool elements = false;
        for (std::uint32_t b = h; b < nb; ++b) {
            if (g.blocks[b].gone || !inLoop(b, h))
                continue;
            if (b != h && g.blocks[b].header)
                return 0;
            body.push_back(b);
            for (Id v : g.blocks[b].code) {
                const Node& n = g.nodes[v];
                // (With `StElemN` the copies took more time to make than they saved: heaps and sorts, whose loops do few rounds.)
                if (runsCode(n.op) || writesFrame(n.op) || (!whole && n.op == NOp::StElemN) || (!whole && n.op != NOp::LdChar && (g.flags(v) & (nf::Call | nf::Cold | nf::JsCall))))
                    return 0;
                size += !isConst(n.op);
                phis += b == h && n.op == NOp::Phi;
                elements = elements || n.op == NOp::CkBound;
            }
        }
        if (whole ? size * whole->round > 400 : size > 200 || body.size() > 8 || (phis < 3 && !elements))
            return 0;
        const std::uint32_t copies = whole ? whole->round : size <= 110 ? 3 : 1;
        for (std::uint32_t b : body) {
            auto& code = g.blocks[b].code;
            auto& to = g.blocks[pre].code;
            for (Id v : code)
                if (isConst(g.nodes[v].op)) {
                    g.nodes[v].block = pre;
                    to.insert(to.end() - 1, v);
                }
            code.erase(std::remove_if(code.begin(), code.end(), [&](Id v) { return isConst(g.nodes[v].op); }), code.end());
        }
        const Id nodes = Id(g.nodes.size());
        const std::uint32_t nn = std::uint32_t(body.size());
        List<std::uint32_t> place(nb, kNo);
        for (std::uint32_t k = 0; k < nn; ++k)
            place[body[k]] = k;
        const auto copyOf = [&](std::uint32_t b, std::uint32_t k) { return k ? nb + (k - 1) * nn + place[b] : b; };  // (of the round `k`)
        g.blocks.resize(nb + copies * nn);
        List<List<Id>> twin(copies + 1);
        const auto at = [&](Id v, std::uint32_t k) { return k && v != kNo && !unmade(v) && v < nodes && twin[k][v] != kNo ? twin[k][v] : v; };
        for (std::uint32_t k = 1; k <= copies; ++k) {
            twin[k].assign(nodes, kNo);
            for (std::uint32_t b : body)
                for (Id v : g.blocks[b].code) {
                    const Node n = g.nodes[v];
                    if (b == h && n.op == NOp::Phi) {
                        twin[k][v] = at(g.lists[n.ext][back], k - 1);
                        continue;
                    }
                    twin[k][v] = Id(g.nodes.size());
                    g.nodes.push_back(n);
                    g.nodes.back().block = copyOf(b, k);
                    g.blocks[copyOf(b, k)].code.push_back(twin[k][v]);
                    if (v < held_.size() && held_[v]) {
                        held_.resize(g.nodes.size(), 0);
                        held_[twin[k][v]] = held_[v];
                    }
                }
            const auto stateOf = [&](std::uint32_t s) {
                if (s == kNo)
                    return s;
                State t = g.states[s];
                const std::uint32_t first = std::uint32_t(g.regs.size());
                for (std::uint32_t j = 0; j < t.count; ++j) {
                    const auto r = g.regs[t.first + j];
                    g.regs.emplace_back(r.first, at(r.second, k));
                }
                t.first = first;
                g.states.push_back(t);
                return std::uint32_t(g.states.size() - 1);
            };
            for (std::uint32_t b : body) {
                for (Id v : g.blocks[copyOf(b, k)].code) {
                    for (Id& x : g.nodes[v].in)
                        x = at(x, k);
                    if (g.nodes[v].ext != kNo) {
                        List<Id> l = g.lists[g.nodes[v].ext];
                        for (Id& x : l)
                            x = at(x, k);
                        g.nodes[v].ext = std::uint32_t(g.lists.size());
                        g.lists.push_back(std::move(l));
                    }
                    const std::uint32_t state = stateOf(g.nodes[v].state);
                    g.nodes[v].state = state;
                }
                const std::uint32_t state = stateOf(g.blocks[b].state);
                GBlock& c = g.blocks[copyOf(b, k)];
                const GBlock& o = g.blocks[b];
                c.bc = o.bc;
                c.state = state;
                if (b == h)
                    c.preds = {copyOf(latch, k - 1)};
                else
                    for (std::uint32_t p : o.preds)
                        c.preds.push_back(copyOf(p, k));
                for (std::uint32_t t : o.succs)
                    c.succs.push_back(t == h ? h : place[t] != kNo ? copyOf(t, k) : t);
            }
        }
        for (std::uint32_t k = 0; k < copies; ++k) {
            g.blocks[copyOf(latch, k)].succs = {copyOf(h, k + 1)};
            g.nodes[g.blocks[copyOf(latch, k)].code.back()].state = kNo;  // (the last way back asks whether to stop)
        }
        if (whole)
            toBool(g.nodes[at(whole->test, copies)], whole->says);
        g.blocks[h].preds[back] = copyOf(latch, copies);
        for (Id v : g.blocks[h].code)
            if (g.nodes[v].op == NOp::Phi) {
                Id& x = g.lists[g.nodes[v].ext][back];
                x = at(x, copies);
            }
        List<std::uint8_t> side(g.blocks.size(), 0);  // the round a block is of, from 1
        for (std::uint32_t b : body)
            for (std::uint32_t k = 0; k <= copies; ++k)
                side[copyOf(b, k)] = std::uint8_t(k + 1);
        for (std::uint32_t e = 0; e < nb; ++e) {
            if (side[e] || g.blocks[e].gone)
                continue;
            const List<std::uint32_t> preds = g.blocks[e].preds;
            for (std::size_t j = 0; j < preds.size(); ++j)
                for (std::uint32_t k = 1; k <= copies && side[preds[j]]; ++k) {
                    g.blocks[e].preds.push_back(copyOf(preds[j], k));
                    for (Id v : g.blocks[e].code)
                        if (g.nodes[v].op == NOp::Phi) {
                            auto& l = g.lists[g.nodes[v].ext];
                            const Id x = l[j];
                            l.push_back(x);  // (`afterLoop` makes it that of the round)
                        }
                }
        }
        List<std::uint32_t> outs;
        edgesOut(nb, side, [&](std::uint32_t x, std::uint32_t) { outs.push_back(x); });
        afterLoop(
            nb, side, [&](Id v) { return v < nodes && twin[1][v] != kNo; }, [&](Id v, std::uint32_t round) { return at(v, round - 1); });
        List<std::uint32_t> order;
        for (std::uint32_t b = 0; b < h; ++b)
            order.push_back(b);
        for (std::uint32_t k = 0; k <= copies; ++k)
            for (std::uint32_t b : body)
                order.push_back(copyOf(b, k));
        order.insert(order.end(), outs.begin(), outs.end());
        for (std::uint32_t b = h; b < nb; ++b)
            if (place[b] == kNo)
                order.push_back(b);
        arrange(order);
        return size * copies + (whole ? 1 : 0);
    }

    // ---- frame ----
    // `StFrame` writes a register's slot before something that reads the frame. The slots a call reads are listed in its
    // `lists` entry `aux`; one it writes, or that it may use for what it calls, holds nothing known after.
    // ---- types ----
    /// What each phi of values can be: the union of what comes in.
    void types()
    {
        for (Node& n : g.nodes)
            if (n.rep == Rep::Tag && n.op != NOp::Dead) {
                if (n.op == NOp::Phi)
                    n.type = 0;
                else if (!n.type)
                    n.type = ty::Any;
            }
        for (bool changed = true; changed;) {
            changed = false;
            for (const GBlock& b : g.blocks)
                for (Id v : b.code) {
                    Node& n = g.nodes[v];
                    if (n.op != NOp::Phi)
                        break;
                    if (n.rep != Rep::Tag)
                        continue;
                    std::uint16_t t = n.type;
                    for (Id x : g.lists[n.ext])
                        t |= g.nodes[g.real(x)].type;
                    if (t != n.type) {
                        n.type = t;
                        changed = true;
                    }
                }
        }
    }

    // ---- ranges ----
    /// Between which numbers each int32 is, from what makes it and from the branches and the checks passed on the way to a use:
    /// a sum that fits needs no check, an index below the length known to be so needs none either.
    struct Range { std::int64_t lo, hi; };
    static constexpr std::int64_t kLeast = INT32_MIN, kMost = INT32_MAX;
    static constexpr Range kAll{kLeast, kMost};
    /// `x` compares with `y` (kNo: with `k`) as `cond` says.
    struct Bound { Id x, y; std::int64_t k; std::uint8_t cond; std::uint32_t block = 0, next = kNo; };
    List<Range> range_{};
    List<Bound> bounds_{};         ///< what holds from a block on, those of the checks as they are passed
    List<std::uint32_t> ofX_{};    ///< per node: the last of `bounds_` about it

    static std::uint8_t turned(std::uint8_t c)
    {
        switch (c) {
        case LT: return GT;
        case LE: return GE;
        case GT: return LT;
        case GE: return LE;
        case LO: return HI;
        case HI: return LO;
        case HS: return LS;
        case LS: return HS;
        default: return c;
        }
    }
    static void meet(Range& r, std::uint8_t cond, Range y)
    {
        switch (cond) {
        case EQ: r.lo = std::max(r.lo, y.lo); r.hi = std::min(r.hi, y.hi); break;
        case NE:
            if (y.lo == y.hi && r.lo == y.lo) ++r.lo;
            if (y.lo == y.hi && r.hi == y.lo) --r.hi;
            break;
        case LT: r.hi = std::min(r.hi, y.hi - 1); break;
        case LE: r.hi = std::min(r.hi, y.hi); break;
        case GT: r.lo = std::max(r.lo, y.lo + 1); break;
        case GE: r.lo = std::max(r.lo, y.lo); break;
        // (Unsigned, below a number that is not negative: neither is it.)
        case LO: if (y.lo >= 0) { r.lo = std::max<std::int64_t>(r.lo, 0); r.hi = std::min(r.hi, y.hi - 1); } break;
        case LS: if (y.lo >= 0) { r.lo = std::max<std::int64_t>(r.lo, 0); r.hi = std::min(r.hi, y.hi); } break;
        default: break;
        }
    }
    template <class F>
    void eachBound(Id x, std::uint32_t b, F&& f) const
    {
        int left = 32;
        for (std::uint32_t e = ofX_[x]; e != kNo && left-- > 0; e = bounds_[e].next)
            if (dominates(bounds_[e].block, b))
                f(bounds_[e]);
    }
    void holds(List<Bound>& some, std::uint32_t b)
    {
        for (Bound& t : some) {
            t.block = b;
            t.next = ofX_[t.x];
            ofX_[t.x] = std::uint32_t(bounds_.size());
            bounds_.push_back(t);
        }
        some.clear();
    }
    /// An index as a value and what is added to it (a constant: to nothing).
    struct Part { Id base; std::int64_t c; };
    Part partOf(Id x) const
    {
        Part p{x, 0};
        for (int k = 0; k < 4; ++k) {
            const Node& n = g.nodes[p.base];
            if (n.op == NOp::KI32)
                return {kNo, p.c + std::int32_t(n.imm)};
            const bool less = n.op == NOp::SubI || n.op == NOp::SubIO;
            if ((!less && n.op != NOp::AddI && n.op != NOp::AddIO) || !(n.flag & kFImm) || std::abs(std::int64_t(std::int32_t(n.imm))) > kNear)
                break;
            p = {n.in[0], p.c + (less ? -std::int64_t(std::int32_t(n.imm)) : std::int32_t(n.imm))};
        }
        return p;
    }
    static constexpr std::int64_t kNear = 1 << 24;
    /// `base + c` is known from a block on to be an index below `len`, a length (the sum taken as int32s are added).
    struct Within { Id base, len; std::int64_t c; std::uint32_t block; Id check; };
    List<Within> within_{};
    /// Of `p`: 1 surely not negative, 2 surely below `len` (kNo: no more than some length), as others of the same base are. It
    /// takes the first for the second to mean something: the sum of the two is what it is, then, with nothing lost at 32 bits.
    /// `from`: the checks that say so, and whether they are all there is to it, no branch before `b`.
    struct From { Id low = kNo, high = kNo; bool all = false; };
    int besides(Part p, Id len, std::uint32_t b, From* from = nullptr) const
    {
        bool low = p.base == kNo ? p.c >= 0 : range_[p.base].lo + p.c >= 0, high = false;
        const bool always = low;
        low = low || (p.base != kNo && rangeAt(p.base, b).lo + p.c >= 0);
        From by;
        int left = 32;
        for (std::size_t k = within_.size(); k-- > 0 && left-- > 0;) {
            const Within& w = within_[k];
            if (w.base != p.base || std::abs(w.c - p.c) > kNear || !dominates(w.block, b))
                continue;
            // (With nothing lost at 32 bits in the sum itself, too, where that is asked.)
            if (w.c <= p.c && (len != kNo || w.c >= 0)) {
                by.low = by.low == kNo ? w.check : by.low;
                low = true;
            }
            if (!high && (len == kNo ? p.c <= w.c + 1 : w.len == len && p.c <= w.c)) {
                by.high = w.check;
                high = true;
            }
        }
        by.all = always || by.low != kNo;
        by.low = always ? kNo : by.low;
        if (from)
            *from = by;
        return (low ? 1 : 0) | (high ? 2 : 0);
    }
    Range rangeAt(Id x, std::uint32_t b) const
    {
        const Node& n = g.nodes[x];
        if (n.op == NOp::KI32)
            return {std::int32_t(n.imm), std::int32_t(n.imm)};
        const Range all = range_[x];
        Range r = all;
        eachBound(x, b, [&](const Bound& t) { meet(r, t.cond, t.y == kNo ? Range{t.k, t.k} : g.nodes[t.y].op == NOp::KI32 ? Range{std::int32_t(g.nodes[t.y].imm), std::int32_t(g.nodes[t.y].imm)} : range_[t.y]); });
        return r.lo <= r.hi ? r : all;  // (nothing left: a way nothing takes)
    }
    static void addBound(List<Bound>& to, const Node& c, std::uint8_t cond)
    {
        if (c.flag & kFImm) {
            to.push_back({c.in[0], kNo, std::int32_t(c.imm), cond});
        } else {
            to.push_back({c.in[0], c.in[1], 0, cond});
            to.push_back({c.in[1], c.in[0], 0, turned(cond)});
        }
    }
    /// What the truth value `c` says when it is `is`.
    void boundsOf(Id c, bool is, List<Bound>& to) const
    {
        const Node& n = g.nodes[c];
        if (n.op == NOp::NotB)
            boundsOf(n.in[0], !is, to);
        else if (n.op == NOp::AndI && is && n.type == ty::Bool && n.in[1] != kNo)
            boundsOf(n.in[0], true, to), boundsOf(n.in[1], true, to);
        else if (n.op == NOp::CmpI)
            addBound(to, n, is ? n.cond : std::uint8_t(n.cond ^ 1));
    }
    /// What holds on the way from `p` to its successor `b`.
    void boundsOnWay(std::uint32_t p, std::uint32_t b, List<Bound>& to) const
    {
        const GBlock& pb = g.blocks[p];
        if (pb.succs.size() != 2 || pb.succs[0] == pb.succs[1] || pb.code.empty())
            return;
        const Node& t = g.nodes[pb.code.back()];
        if (t.op == NOp::Br)
            boundsOf(t.in[0], (pb.succs[0] == b) != (t.cond != 0), to);
    }
    /// The same on all of the way that leads only from `p` to `b`.
    void boundsUpFrom(std::uint32_t p, std::uint32_t b, List<Bound>& to) const
    {
        for (int k = 0; k < 4; ++k) {
            boundsOnWay(p, b, to);
            if (g.blocks[p].succs.size() != 1 || g.blocks[p].preds.size() != 1)
                return;
            b = p;
            p = g.blocks[p].preds[0];
        }
    }
    /// A counter that is below the same length on both ways into the loop `b` is below it there: what is left of the test of a loop
    /// that was turned over.
    void boundsOfLoop(std::uint32_t b, List<Bound>& way)
    {
        const GBlock& bl = g.blocks[b];
        if (!bl.header || bl.preds.size() != 2)
            return;
        List<Bound> again, first, all;
        boundsUpFrom(bl.preds[1], b, again);
        if (again.empty())
            return;
        boundsUpFrom(bl.preds[0], b, first);
        for (Id v : bl.code) {
            const Node& n = g.nodes[v];
            if (n.op != NOp::Phi || n.rep != Rep::I32)
                continue;
            const Id from = g.lists[n.ext][0], next = g.lists[n.ext][1];
            for (const Bound& t : again) {
                if (t.x != next || t.y == kNo || (t.cond != LT && t.cond != LO) || g.nodes[t.y].block == b || !dominates(g.nodes[t.y].block, bl.preds[0]))
                    continue;
                Range y = rangeAt(t.y, bl.preds[0]);
                bool below = false;
                for (const Bound& f : first) {
                    below = below || (f.x == from && f.y == t.y && (f.cond == LT || f.cond == LO));
                    if (f.x == t.y && f.y == kNo)
                        meet(y, f.cond, Range{f.k, f.k});
                }
                if (below || rangeAt(from, bl.preds[0]).hi < y.lo)
                    all.push_back({v, t.y, 0, LT});
            }
        }
        way = std::move(all);
        holds(way, b);
    }
    static Range made(std::int64_t lo, std::int64_t hi) { return lo >= kLeast && hi <= kMost ? Range{lo, hi} : kAll; }
    static Range sumOf(Range a, Range b, bool less) { return less ? Range{a.lo - b.hi, a.hi - b.lo} : Range{a.lo + b.lo, a.hi + b.hi}; }
    static Range productOf(Range a, Range b)
    {
        const std::int64_t p[4] = {a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi};
        return {*std::min_element(p, p + 4), *std::max_element(p, p + 4)};
    }
    Range second(const Node& n, std::uint32_t b) const
    {
        return n.flag & kFImm ? Range{std::int32_t(n.imm), std::int32_t(n.imm)} : rangeAt(n.in[1], b);
    }
    static std::int64_t onesOver(std::int64_t v)
    {
        std::int64_t m = 0;
        while (m < v)
            m = m << 1 | 1;
        return m;
    }
    Range rangeOf(const Node& n, std::uint32_t b) const
    {
        const auto clamp = [](Range r) { return Range{std::max(r.lo, kLeast), std::min(r.hi, kMost)}; };
        auto first = [&]() { return rangeAt(n.in[0], b); };
        switch (n.op) {
        case NOp::KI32: return {std::int32_t(n.imm), std::int32_t(n.imm)};
        case NOp::AddI: case NOp::SubI: { const Range r = sumOf(first(), second(n, b), n.op == NOp::SubI); return made(r.lo, r.hi); }
        case NOp::AddIO: case NOp::SubIO: return clamp(sumOf(first(), second(n, b), n.op == NOp::SubIO));
        case NOp::MulI: { const Range r = productOf(first(), second(n, b)); return made(r.lo, r.hi); }
        case NOp::MulIO: return n.flag & kFLow ? kAll : clamp(productOf(first(), second(n, b)));
        case NOp::AndI: {
            const Range x = first(), y = second(n, b);
            if (x.lo >= 0 && y.lo >= 0) return {0, std::min(x.hi, y.hi)};
            if (x.lo >= 0) return {0, x.hi};
            if (y.lo >= 0) return {0, y.hi};
            return {kLeast, std::max(x.hi, y.hi) < 0 ? -1 : kMost};
        }
        case NOp::OrI: case NOp::XorI: {
            const Range x = first(), y = second(n, b);
            if (x.lo >= 0 && y.lo >= 0) return {n.op == NOp::OrI ? std::max(x.lo, y.lo) : 0, onesOver(std::max(x.hi, y.hi))};
            return kAll;
        }
        case NOp::ShlI:
            if (n.flag & kFImm) {
                const Range x = first();
                return made(x.lo * (std::int64_t(1) << (n.imm & 31)), x.hi * (std::int64_t(1) << (n.imm & 31)));
            }
            return kAll;
        case NOp::ShrI: {
            const Range x = first();
            if (n.flag & kFImm) return {x.lo >> (n.imm & 31), x.hi >> (n.imm & 31)};
            return {std::min<std::int64_t>(x.lo, 0), std::max<std::int64_t>(x.hi, x.lo < 0 ? -1 : 0)};
        }
        case NOp::UShrI: {
            const Range x = first();
            if (n.flag & kFImm) {
                const unsigned k = n.imm & 31;
                return x.lo >= 0 ? Range{x.lo >> k, x.hi >> k} : k ? Range{0, std::int64_t(0xFFFFFFFFu >> k)} : kAll;
            }
            return x.lo >= 0 ? Range{0, x.hi} : kAll;
        }
        case NOp::MinI: { const Range x = first(), y = second(n, b); return {std::min(x.lo, y.lo), std::min(x.hi, y.hi)}; }
        case NOp::MaxI: { const Range x = first(), y = second(n, b); return {std::max(x.lo, y.lo), std::max(x.hi, y.hi)}; }
        case NOp::AbsIO: return {0, kMost};
        case NOp::NonNeg: { const Range x = first(); return {std::max<std::int64_t>(x.lo, 0), std::max<std::int64_t>(x.hi, 0)}; }
        case NOp::ModIO: {
            const Range x = first(), y = second(n, b);
            const std::int64_t m = std::max(std::abs(y.lo), std::abs(y.hi)) - 1;
            return {x.lo >= 0 ? 0 : std::max(x.lo, -m), x.hi <= 0 ? 0 : std::min(x.hi, m)};
        }
        case NOp::DivIO: {
            const Range x = first(), y = second(n, b);
            const std::int64_t m = std::max(std::abs(x.lo), std::abs(x.hi));
            return x.lo >= 0 && y.lo >= 0 ? Range{0, x.hi} : Range{std::max(-m, kLeast), std::min(m, kMost)};
        }
        case NOp::ClzI: return {0, 32};
        case NOp::LdLen: case NOp::LdPacked: case NOp::LdTyLen: case NOp::LdViewLen: case NOp::LdLenAny: case NOp::LdStrLen: case NOp::LdArgc: return {0, kMost};
        case NOp::LdUnit: return {0, 0xFFFF};
        case NOp::LdChar: return {0, n.aux ? 0x10FFFF : 0xFFFF};  // (`codePointAt`: a pair of halves)
        case NOp::LdTyped: case NOp::LdView:
            switch (ElemKind(n.op == NOp::LdTyped ? n.aux : 99)) {
            case ElemKind::Int8: return {-128, 127};
            case ElemKind::Uint8: case ElemKind::Uint8Clamped: return {0, 255};
            case ElemKind::Int16: return {-32768, 32767};
            case ElemKind::Uint16: return {0, 65535};
            default: return kAll;
            }
        default: return n.type == ty::Bool ? Range{0, 1} : kAll;
        }
    }
    void findRanges()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        range_.assign(g.nodes.size(), Range{1, 0});  // (not seen)
        List<Bound> way;
        int less = 0;  // rounds since it settled: what was let grow too far comes back
        for (int round = 0; round < 10; ++round) {
            bool changed = false;
            bounds_.clear();
            ofX_.assign(g.nodes.size(), kNo);
            for (std::uint32_t b = 0; b < nb; ++b) {
                const GBlock& bl = g.blocks[b];
                if (bl.gone)
                    continue;
                if (bl.preds.size() == 1) {
                    boundsOnWay(bl.preds[0], b, way);
                    holds(way, b);
                }
                for (Id v : bl.code) {
                    const Node& n = g.nodes[v];
                    if (n.op == NOp::CkBound) {
                        way.push_back({n.in[0], n.in[1], 0, LO});
                        holds(way, b);
                        continue;
                    }
                    if (n.op == NOp::CkI) {
                        addBound(way, n, n.cond);
                        holds(way, b);
                        continue;
                    }
                    if (n.rep != Rep::I32)
                        continue;
                    Range r{1, 0};
                    if (n.op == NOp::Phi) {
                        const auto& in = g.lists[n.ext];
                        for (std::size_t k = 0; k < in.size(); ++k) {
                            const std::uint32_t p = bl.preds[k];
                            if (g.nodes[in[k]].op != NOp::KI32 && range_[in[k]].lo > range_[in[k]].hi)
                                continue;  // (a way back not seen yet)
                            Range x = rangeAt(in[k], p);
                            way.clear();
                            boundsOnWay(p, b, way);
                            const Range had = x;
                            for (const Bound& t : way)
                                if (t.x == in[k])
                                    meet(x, t.cond, t.y == kNo ? Range{t.k, t.k} : rangeAt(t.y, p));
                            way.clear();
                            if (x.lo > x.hi)
                                x = had;
                            r = r.lo > r.hi ? x : Range{std::min(r.lo, x.lo), std::max(r.hi, x.hi)};
                        }
                        if (r.lo > r.hi)
                            r = kAll;
                        // What still grows after two rounds goes all the way.
                        const Range& had2 = range_[v];
                        if (had2.lo <= had2.hi && !less) {
                            if (r.lo < had2.lo) r.lo = round >= 2 ? kLeast : r.lo;
                            else r.lo = had2.lo;
                            if (r.hi > had2.hi) r.hi = round >= 2 ? kMost : r.hi;
                            else r.hi = had2.hi;
                        }
                    } else {
                        r = rangeOf(n, b);
                    }
                    Range& at = range_[v];
                    if (at.lo != r.lo || at.hi != r.hi) {
                        at = r;
                        changed = true;
                    }
                }
            }
            if (less ? !changed || ++less > 2 : false)
                return;
            if (!changed)
                less = 1;
        }
        if (less)
            return;
        // (Not settled: nothing is known.)
        for (Id v = 0; v < range_.size(); ++v)
            range_[v] = kAll;
    }
    /// Sums of doubles of which only the low 32 bits are wanted, of whole numbers: they are sums of int32s. What comes out of
    /// memory is taken for whole until the code finds otherwise (`WholeTag`; noted Miss at what wanted the bits). A phi of
    /// such parts is one, and so is the product of an int32 and a whole constant above zero (it is never minus zero). A product
    /// of what comes out of memory is not: `x * 10 | 0` is seldom of a whole `x`.
    void wholeSums()
    {
        const auto isSum = [](NOp op) { return op == NOp::AddF || op == NOp::SubF || op == NOp::MulF; };
        List<Id> sums, unboxed;  // (in an order in which the parts of a sum are before it)
        bool any = false;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                any = any || isSum(g.nodes[v].op);
                if (isSum(g.nodes[v].op) || (g.nodes[v].op == NOp::Phi && g.nodes[v].rep == Rep::F64))
                    sums.push_back(v);
            }
        if (!any)
            return;
        const auto isPart = [&](const Node& n) { return isSum(n.op) || (n.op == NOp::Phi && n.rep == Rep::F64); };
        constexpr double kLimit = 9007199254740992.0;
        List<double> most(g.nodes.size(), 0);  // per sum: what it is no larger than; 0: not one of those
        List<std::uint32_t> root(g.nodes.size(), kNo);  // where the bits are wanted
        for (Id v : sums)
            most[v] = 1;
        const auto part = [&](Id x) {  // (0: no whole number)
            const Node& n = g.nodes[x];
            switch (n.op) {
            case NOp::I2F: case NOp::U2F: return 4294967296.0;
            case NOp::UnboxNum: return most[x] < 0 || n.state == kNo ? 0 : 140737488355328.0;  // (2^47)
            case NOp::KF64: {
                double d;
                std::memcpy(&d, &n.imm, 8);
                return std::fabs(d) < 2147483648.0 && d == std::floor(d) && !(d == 0 && std::signbit(d)) ? std::fabs(d) + 1 : 0;
            }
            default: return isPart(n) ? most[x] : 0;
            }
        };
        const auto drop = [&](Id x) {
            if (x != kNo && (g.nodes[x].op == NOp::UnboxNum ? most[x] >= 0 : isPart(g.nodes[x]) && most[x] > 0)) {
                most[x] = g.nodes[x].op == NOp::UnboxNum ? -1 : 0;
                return true;
            }
            return false;
        };
        int rounds = 0;
        for (bool changed = true, first = true; changed; first = false) {
            changed = false;
            ++rounds;
            for (Id v : sums) {
                if (most[v] <= 0)
                    continue;
                double all = 0;
                if (g.nodes[v].op == NOp::Phi) {
                    for (Id x : g.lists[g.nodes[v].ext]) {
                        const double p = part(x);
                        all = p > 0 && all >= 0 ? std::max(all, p) : -1;
                    }
                    if (all > most[v] && rounds > 4)
                        all = -1;  // (it grows on each round of its loop)
                } else {
                    const double a = part(g.nodes[v].in[0]), b = part(g.nodes[v].in[1]);
                    all = a > 0 && b > 0 ? a + b : -1;
                    if (g.nodes[v].op == NOp::MulF) {
                        const auto isInt = [&](int k) { const NOp op = g.nodes[g.nodes[v].in[k]].op; return op == NOp::I2F || op == NOp::U2F; };
                        const auto above = [&](int k) { const Node& c = g.nodes[g.nodes[v].in[k]]; return c.op == NOp::KF64 && !(c.imm >> 63); };
                        all = a > 0 && b > 0 && ((isInt(0) && above(1)) || (above(0) && isInt(1))) ? a * b : -1;
                    }
                }
                all = all > 0 && all <= kLimit ? all : 0;
                changed = changed || all != most[v];
                most[v] = all;
            }
            for (std::size_t k = g.blocks.size(); k-- > 0;) {
                const GBlock& b = g.blocks[k];
                if (first && b.state != kNo && !b.gone)
                    for (std::uint32_t r = g.states[b.state].first, e = r + g.states[b.state].count; r < e; ++r)
                        if (const Id x = g.regs[r].second; !unmade(x) && g.nodes[x].op == NOp::UnboxNum)
                            drop(x);
                for (std::size_t j = b.code.size(); j-- > 0;) {
                    const Node& n = g.nodes[b.code[j]];
                    if (first)
                        g.eachState(n, [&](std::uint16_t, Id x) { if (g.nodes[x].op == NOp::UnboxNum) drop(x); });
                    if (n.op == NOp::TruncF) {
                        if (n.in[0] != kNo && (noted(n.bc, note::Miss) || g.nodes[n.in[0]].op == NOp::UnboxNum))
                            changed |= drop(n.in[0]);
                    } else if (!isPart(n) || !(most[b.code[j]] > 0)) {
                        g.eachIn(n, [&](Id x) { changed |= drop(x); });
                    }
                }
            }
        }
        for (int pass = 0; pass < 3; ++pass)
            for (std::size_t k = g.blocks.size(); k-- > 0;)
                for (std::size_t j = g.blocks[k].code.size(); j-- > 0;) {
                    const Id v = g.blocks[k].code[j];
                    const Node& n = g.nodes[v];
                    if (n.op == NOp::TruncF)
                        root[n.in[0]] = n.bc;
                    else if (isPart(n) && most[v] > 0)
                        g.eachIn(n, [&](Id x) { root[x] = root[v] != kNo ? root[v] : n.bc; });
                }
        // Those a state holds, and all they are made of or into, are 64 bits wide: a way out makes a double of them.
        List<std::uint8_t> wide(g.nodes.size(), 0);
        const auto held = [&](Id x) {
            if (!unmade(x) && isPart(g.nodes[x]) && most[x] > 0)
                wide[x] = 1;
        };
        for (const GBlock& b : g.blocks) {
            if (b.state != kNo && !b.gone)
                for (std::uint32_t r = g.states[b.state].first, e = r + g.states[b.state].count; r < e; ++r)
                    held(g.regs[r].second);
            for (Id v : b.code)
                g.eachState(g.nodes[v], [&](std::uint16_t, Id x) { held(x); });
        }
        for (bool more = true; more;) {
            more = false;
            for (Id v : sums)
                if (most[v] > 0)
                    g.eachIn(g.nodes[v], [&](Id x) {
                        if (wide[v] != wide[x] && (g.nodes[x].op == NOp::UnboxNum || isPart(g.nodes[x])))
                            wide[v] = wide[x] = 1, more = true;
                    });
        }
        // The same part as an int32, or as an int64 (`big`), for a reader at the end of `out`.
        const auto bits = [&](Id x, bool big, std::uint32_t b, List<Id>& out, std::size_t at) {
            const Node p = g.nodes[x];
            const auto put = [&](NOp op, Id in, std::uint64_t imm) {
                const Id c = newNode(op, b, p.bc);
                g.nodes[c].type = ty::Int, g.nodes[c].in[0] = in, g.nodes[c].imm = imm;
                out.insert(out.end() - std::ptrdiff_t(at), c);
                return c;
            };
            if (p.op == NOp::KF64) {
                double d;
                std::memcpy(&d, &p.imm, 8);
                x = put(NOp::KI32, kNo, std::uint32_t(std::int32_t(d)));
            } else if (p.op == NOp::I2F || p.op == NOp::U2F) {
                x = p.in[0];
            } else {
                return x;
            }
            return big ? put(p.op == NOp::U2F ? NOp::UxL : NOp::SxL, x, 0) : x;
        };
        List<Id> out;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            out.clear();
            for (std::size_t at = 0; at < g.blocks[b].code.size(); ++at) {
                const Id v = g.blocks[b].code[at];
                const NOp op = g.nodes[v].op;
                if (op == NOp::UnboxNum && most[v] >= 0 && root[v] != kNo) {
                    Node& n = g.nodes[v];
                    n.op = wide[v] ? NOp::WholeL : NOp::WholeTag, n.rep = wide[v] ? Rep::I64 : Rep::I32, n.type = ty::Int, n.bc = root[v], n.flag = 0;
                } else if (isSum(op) && most[v] > 0) {
                    for (int k = 0; k < 2; ++k) {
                        const Id x = bits(g.nodes[v].in[k], wide[v], b, out, 0);
                        g.nodes[v].in[k] = x;
                    }
                    Node& n = g.nodes[v];
                    n.op = op == NOp::AddF ? wide[v] ? NOp::AddL : NOp::AddI : op == NOp::SubF ? wide[v] ? NOp::SubL : NOp::SubI : wide[v] ? NOp::MulL : NOp::MulI;
                    n.rep = wide[v] ? Rep::I64 : Rep::I32, n.type = ty::Int, n.flag = 0;
                } else if (op == NOp::Phi && v < most.size() && most[v] > 0) {
                    g.nodes[v].rep = wide[v] ? Rep::I64 : Rep::I32, g.nodes[v].type = ty::Int;
                } else if (op == NOp::TruncF && most[g.nodes[v].in[0]] > 0) {
                    if (!wide[g.nodes[v].in[0]]) {
                        replace(v, g.nodes[v].in[0]);
                        continue;
                    }
                    g.nodes[v].op = NOp::TruncL;
                }
                out.push_back(v);
            }
            g.blocks[b].code = out;
        }
        // (What comes into a phi may be further down.)
        for (Id v : sums)
            if (g.nodes[v].op == NOp::Phi && most[v] > 0)
                for (std::size_t k = 0; k < g.lists[g.nodes[v].ext].size(); ++k) {
                    const std::uint32_t from = g.blocks[g.nodes[v].block].preds[k];
                    const Id x = bits(g.lists[g.nodes[v].ext][k], wide[v], from, g.blocks[from].code, 1);
                    g.lists[g.nodes[v].ext][k] = x;
                }
        settle();
    }
    void narrow()
    {
        findRanges();
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        bounds_.clear();
        ofX_.assign(g.nodes.size(), kNo);
        within_.clear();
        List<Bound> way;
        List<Id> out;
        List<std::pair<std::uint32_t, Id>> made;  // proofs, to be put where they hold from
        for (std::uint32_t b = 0; b < nb; ++b) {
            if (g.blocks[b].gone)
                continue;
            if (g.blocks[b].preds.size() == 1) {
                boundsOnWay(g.blocks[b].preds[0], b, way);
                holds(way, b);
            } else {
                boundsOfLoop(b, way);
            }
            out.clear();
            for (std::size_t at = 0; at < g.blocks[b].code.size(); ++at) {
                const Id v = g.blocks[b].code[at];
                Node& n = g.nodes[v];
                bool keep = true;
                switch (n.op) {
                case NOp::AddIO: case NOp::SubIO: {
                    const Range r = sumOf(rangeAt(n.in[0], b), second(n, b), n.op == NOp::SubIO);
                    if ((r.lo >= kLeast && r.hi <= kMost) || ((n.flag & kFImm) && !within_.empty() && besides(partOf(v), kNo, b) == 3)) {
                        n.op = n.op == NOp::AddIO ? NOp::AddI : NOp::SubI;
                        n.flag |= kFExact;
                        n.state = kNo;
                    }
                    break;
                }
                case NOp::MulIO: {
                    const Range x = rangeAt(n.in[0], b), y = second(n, b), r = productOf(x, y);
                    // (Minus zero comes of a zero and a negative number.)
                    if (x.lo > 0 || y.lo > 0 || (x.lo >= 0 && y.lo >= 0) || ((x.hi < 0 || x.lo > 0) && (y.hi < 0 || y.lo > 0)))
                        n.flag |= kFDirty;
                    if (n.flag & kFLow ? std::max(std::abs(r.lo), std::abs(r.hi)) <= (std::int64_t(1) << 53) : (n.flag & kFDirty) && r.lo >= kLeast && r.hi <= kMost) {
                        n.op = NOp::MulI;
                        n.flag &= kFImm;
                        n.state = kNo;
                    }
                    break;
                }
                case NOp::NonNeg: case NOp::AbsIO:
                    if (rangeAt(n.in[0], b).lo >= 0 && standsFor(n.in[0], v)) {
                        replace(v, n.in[0]);
                        keep = false;
                    }
                    break;
                case NOp::ShrI: case NOp::UShrI: case NOp::AndI: {
                    // `x << 16 >> 16`, `x << 24 >>> 24` and `x & 255` of a number that fits.
                    const bool mask = n.op == NOp::AndI, sign = n.op == NOp::ShrI;
                    const Id from = g.real(n.in[0]);
                    const Node& m = g.nodes[from];
                    if (!(n.flag & kFImm) || (mask ? n.imm & (n.imm + 1) : m.op != NOp::ShlI || !(m.flag & kFImm) || (m.imm & 31) != (n.imm & 31)))
                        break;
                    const Id x = mask ? from : g.real(m.in[0]);
                    const std::int64_t most = mask ? std::int32_t(n.imm) : std::int64_t(0xFFFFFFFFu >> (n.imm & 31)) >> sign;
                    const Range r = rangeAt(x, b);
                    if (r.lo >= (sign ? -most - 1 : 0) && r.hi <= most && standsFor(x, v)) {
                        replace(v, x);
                        keep = false;
                    }
                    break;
                }
                case NOp::CkBound: {
                    const Range x = rangeAt(n.in[0], b), y = rangeAt(n.in[1], b);
                    // (Whoever reads the element stays behind what says so: it names a node there.)
                    std::uint32_t where = x.hi < y.lo ? b : kNo;
                    if (x.lo >= 0 && where == kNo) {
                        eachBound(n.in[0], b, [&](const Bound& t) { if (t.y == n.in[1] && (t.cond == LT || t.cond == LO)) where = t.block; });
                        if (where != kNo && (g.nodes[n.in[0]].op == NOp::KI32 ? false : range_[n.in[0]].lo < 0))
                            where = b;
                    }
                    const Part p = partOf(n.in[0]);
                    From from;
                    if (where == b) {
                        const auto always = [&](Id id) { return g.nodes[id].op == NOp::KI32 ? rangeAt(id, b) : range_[id]; };
                        from.all = always(n.in[0]).lo >= 0 && always(n.in[0]).hi < always(n.in[1]).lo;
                    }
                    const int known = where == kNo ? besides(p, n.in[1], b, &from) : 0;
                    if (known == 3)
                        where = b;
                    if ((x.lo >= 0 || known == 3) && where != kNo) {
                        const std::uint32_t bc = n.bc;
                        const Id proof = newNode(NOp::Proof, where, bc);  // (`n` is no more)
                        if (from.all && where == b)
                            g.nodes[proof].in[0] = from.low, g.nodes[proof].in[1] = from.high, g.nodes[proof].aux = 1;
                        if (where == b)
                            out.push_back(proof);
                        else
                            made.emplace_back(where, proof);
                        ofX_.push_back(kNo);
                        range_.push_back(kAll);
                        replace(v, proof);
                        keep = false;
                    } else {
                        // Others of the same base to come in this block: the least and the greatest of them are looked at here.
                        const Id len = n.in[1], index = n.in[0];
                        std::int64_t least = p.c, most = p.c;
                        std::uint32_t leastBc = n.bc, mostBc = n.bc;
                        int count = 1;
                        const auto& code = g.blocks[b].code;
                        for (std::size_t k = at + 1; k < code.size(); ++k) {
                            const Node& m = g.nodes[code[k]];
                            if (m.op != NOp::CkBound || m.in[1] != len)
                                continue;
                            const Part q = partOf(m.in[0]);
                            if (q.base != p.base || std::abs(q.c - p.c) > kNear / 2)
                                continue;
                            ++count;
                            if (q.c < least) least = q.c, leastBc = m.bc;
                            if (q.c > most) most = q.c, mostBc = m.bc;
                        }
                        const bool low = besides({p.base, least}, len, b, &from) & 1;
                        Id last = kNo, first = low ? from.low : kNo;
                        // (Of an array of a known length one check, of the least, says that all of them are inside.)
                        const std::int64_t room = g.nodes[len].op == NOp::KI32 ? std::int32_t(g.nodes[len].imm) - (most - least) : 0;
                        const bool one = low || least == most || room > 0;
                        if (count > (one ? 1 : 2)) {
                            const auto check = [&](std::int64_t c, std::uint32_t bc, Id length) {
                                Id i = index;
                                if (c != p.c) {
                                    i = c == 0 && p.base != kNo ? p.base : newNode(p.base == kNo ? NOp::KI32 : NOp::AddI, b, bc);
                                    if (c != 0 || p.base == kNo) {
                                        Node& m = g.nodes[i];
                                        m.type = ty::Int, m.in[0] = p.base, m.imm = std::uint32_t(std::int32_t(c)), m.flag = p.base == kNo ? 0 : kFImm;
                                        out.push_back(i);
                                    }
                                }
                                const Id k = newNode(NOp::CkBound, b, bc);
                                g.nodes[k].state = g.nodes[v].state, g.nodes[k].in[0] = i, g.nodes[k].in[1] = length;
                                out.push_back(k);
                                within_.push_back({p.base, length, c, b, k});
                                (last == kNo ? last : first) = k;
                            };
                            const std::uint32_t bc = n.bc;
                            if (!low && least != most && room > 0) {
                                const Id less = newNode(NOp::KI32, b, bc);
                                g.nodes[less].type = ty::Int, g.nodes[less].imm = std::uint64_t(room);
                                out.push_back(less);
                                check(least, leastBc, less);
                                within_.push_back({p.base, len, least, b, last});
                                within_.push_back({p.base, len, most, b, last});
                            } else {
                                check(most, mostBc, len);
                                if (!low && least != most)
                                    check(least, leastBc, len);
                            }
                            const Id proof = newNode(NOp::Proof, b, bc);
                            if (!low || from.all)
                                g.nodes[proof].in[0] = first, g.nodes[proof].in[1] = last, g.nodes[proof].aux = 1;
                            out.push_back(proof);
                            ofX_.resize(g.nodes.size(), kNo);
                            range_.resize(g.nodes.size(), kAll);
                            replace(v, proof);
                            keep = false;
                            way.push_back({index, len, 0, LO});
                            holds(way, b);
                            break;
                        }
                        within_.push_back({p.base, len, p.c, b, v});
                        way.push_back({n.in[0], n.in[1], 0, LO});
                        holds(way, b);
                    }
                    break;
                }
                case NOp::CmpI: case NOp::CkI: {
                    Range x = rangeAt(n.in[0], b);
                    const Range y = second(n, b);
                    auto never = [&](std::uint8_t cond) {
                        Range r = x;
                        if (cond == EQ || cond == NE || (cond >= GE && cond <= LE))
                            meet(r, cond, y);
                        return r.lo > r.hi;
                    };
                    const bool yes = never(std::uint8_t(n.cond ^ 1));
                    if (n.op == NOp::CkI) {
                        if (yes)
                            hold(n.in[0]), hold(n.in[1]), n.op = NOp::Dead, keep = false;
                        else
                            addBound(way, n, n.cond), holds(way, b);
                    } else if (yes || never(n.cond)) {
                        decided(n, yes);
                    }
                    break;
                }
                default: break;
                }
                if (keep)
                    out.push_back(v);
            }
            g.blocks[b].code = out;
        }
        for (const auto& [b, p] : made) {
            auto& code = g.blocks[b].code;
            code.insert(std::find_if_not(code.begin(), code.end(), [&](Id v) { return g.nodes[v].op == NOp::Phi; }), p);
        }
        settle();
    }

    // ---- branches ----
    static NOp branchOf(NOp op)
    {
        switch (op) {
        case NOp::Nullish: return NOp::BrNull;
        case NOp::Truth: return NOp::BrTruth;
        case NOp::IsType: return NOp::BrType;
        case NOp::IsTypeOf: return NOp::BrTypeOf;
        case NOp::IsFn: return NOp::BrFn;
        case NOp::IsShape: return NOp::BrShape;
        case NOp::IsTest: return NOp::BrTest;
        case NOp::InstOf: return NOp::BrInst;
        case NOp::StrictEq: return NOp::BrStrict;
        case NOp::LooseEq: return NOp::BrLoose;
        default: return NOp::Dead;
        }
    }
    /// A new object goes down to where something can first see it, behind the checks on the way there: it begins with the shape and
    /// the slots it has by then, each stored once. A way out before that makes it again (its own state is from before it).
    void births()
    {
        joins();
        findOwn(true);
        Map<Id, Id> known;  // a store that added a slot said what shape the object has: that is what the object says now
        for (GBlock& b : g.blocks)
            for (std::size_t k = b.code.size(); k-- > 0;)
                if (const Node& n = g.nodes[b.code[k]]; n.op == NOp::NewObj && !own[b.code[k]] && n.state != kNo && !g.states[n.state].kind)
                    birth(b.code, k, known);
        if (!known.empty())
            for (const GBlock& b : g.blocks)
                for (Id v : b.code)
                    for (Id& x : g.nodes[v].in)
                        if (const auto it = known.find(x); it != known.end())
                            x = it->second;
    }
    /// A block that only one jump goes to is the end of the one with the jump, when that makes an object: the stores to it are
    /// in one block then. (Not after the first block: what `floats` puts at its end comes before all that uses it.)
    void joins()
    {
        bool any = false;
        for (std::uint32_t b = 1; b < g.blocks.size(); ++b) {
            GBlock& to = g.blocks[b];
            if (std::none_of(to.code.begin(), to.code.end(), [&](Id v) { return g.nodes[v].op == NOp::NewObj; }))
                continue;
            while (to.succs.size() == 1 && g.nodes[to.code.back()].op == NOp::Jump) {
                const std::uint32_t s = to.succs[0];
                GBlock& from = g.blocks[s];
                if (s == b || from.header || from.preds.size() != 1 || g.nodes[from.code[0]].op == NOp::Phi || g.nodes[from.code[0]].op == NOp::Proof)
                    break;
                g.nodes[to.code.back()] = Node{};
                to.code.pop_back();
                for (Id v : from.code)
                    g.nodes[v].block = b;
                to.code.insert(to.code.end(), from.code.begin(), from.code.end());
                to.succs = from.succs;
                to.state = from.state;
                for (std::uint32_t t : to.succs)
                    std::replace(g.blocks[t].preds.begin(), g.blocks[t].preds.end(), s, b);
                from.code.clear();
                from.succs.clear();
                from.preds.clear();
                from.gone = true;
                any = true;
            }
        }
        if (any)
            shape();
    }
    void birth(List<Id>& code, std::size_t at, Map<Id, Id>& known)
    {
        const Id o = code[at];
        const std::uint32_t cap = g.nodes[o].aux & 0xFF, first = g.nodes[o].state;
        std::uint32_t shape = std::uint32_t(shapeOf(o)), stored = g.nodes[o].aux >> 8;
        List<Id> puts, rest;
        std::size_t end = at + 1;
        for (; end < code.size(); ++end) {
            const Node& n = g.nodes[code[end]];
            if ((n.op == NOp::StSlot || n.op == NOp::StAdd) && n.in[0] == o) {
                const std::uint32_t slot = n.op == NOp::StAdd ? std::uint32_t(n.imm & 0xFFFF) : slotIndex(n);
                if (slot >= cap)
                    break;
                shape = n.op == NOp::StAdd ? n.aux : shape;
                stored |= slot < 24 ? 1u << slot : 0;  // (there is no bit for more: `newObj` fills those)
                // (Of two stores to a slot the first stays, with the last value: only it can have added the slot.)
                const auto was = std::find_if(puts.begin(), puts.end(), [&](Id p) { return (g.nodes[p].op == NOp::StAdd ? std::uint32_t(g.nodes[p].imm & 0xFFFF) : slotIndex(g.nodes[p])) == slot; });
                if (was == puts.end())
                    puts.push_back(code[end]);
                else
                    g.nodes[*was].in[1] = n.in[1], g.nodes[code[end]] = Node{};
                continue;
            }
            bool names = false;
            g.eachIn(n, [&](Id x) { names = names || x == o; });
            if (names || (g.flags(code[end]) & ~(nf::Pure | nf::Guard | nf::Load)))
                break;
            rest.push_back(code[end]);
        }
        if (puts.empty())
            return;
        for (Id v : rest) {
            bool names = false;
            g.eachState(g.nodes[v], [&](std::uint16_t, Id x) { names = names || x == o; });
            if (names)
                g.nodes[v].state = first;
        }
        g.nodes[o].imm = shape;
        g.nodes[o].aux = cap | stored << 8;
        for (Id p : puts) {
            Node& n = g.nodes[p];
            if (n.op == NOp::StAdd)
                known[p] = o;
            n.imm = std::uint64_t(shape) << 32 | (n.op == NOp::StAdd ? std::uint32_t(n.imm & 0xFFFF) : slotIndex(n));
            n.op = NOp::StSlot;
            n.in[2] = kNo;
            n.aux = cap;
            n.flag = kFNum;  // (nothing to let go of)
        }
        rest.push_back(o);
        rest.insert(rest.end(), puts.begin(), puts.end());
        rest.insert(rest.end(), code.begin() + std::ptrdiff_t(end), code.end());
        code.resize(at);
        code.insert(code.end(), rest.begin(), rest.end());
    }
    /// A store to a slot that the next one in the block writes again, with nothing between that could see it.
    void stores()
    {
        List<std::pair<Id, std::uint32_t>> over;
        for (GBlock& b : g.blocks) {
            over.clear();
            bool some = false;
            for (std::size_t k = b.code.size(); k-- > 0;) {
                Node& n = g.nodes[b.code[k]];
                if (n.op == NOp::StSlot || n.op == NOp::StBox) {
                    const std::pair<Id, std::uint32_t> at{n.in[0], n.op == NOp::StBox ? ~0u : std::uint32_t(n.imm)};
                    if (std::find(over.begin(), over.end(), at) != over.end()) {
                        n = Node{};
                        some = true;
                    } else {
                        over.push_back(at);
                    }
                } else if ((kOps[int(n.op)].flags & (nf::Guard | nf::Effect | nf::Term | nf::Call | nf::Cold | nf::CCall)) || (readsOf(n) & (mm::Slot | mm::Box))) {
                    over.clear();
                }
            }
            if (some)
                b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) { return g.nodes[v].op == NOp::Dead; }), b.code.end());
        }
    }
    /// A hole of an array of doubles is a NaN, and so is a sum with one. The checks of the elements a value is made from are left to
    /// the check of that value: nothing between them writes or runs anything, and what leaves the code there goes back to the first
    /// (and teaches its own place).
    void holes()
    {
        List<Id> open, made;
        List<std::uint32_t> seen(g.states.size(), 0);  // the last block, from 1, with a guard of that state
        for (std::uint32_t at = 0; at < g.blocks.size(); ++at) {
            GBlock& b = g.blocks[at];
            open.clear();
            std::uint32_t last = kNo;
            for (Id v : b.code) {
                Node& n = g.nodes[v];
                // (A guard with the state of one further up is not of this place.)
                const bool moved = n.state != kNo && n.state != last && seen[n.state] == at + 1;
                if (n.state != kNo)
                    last = n.state, seen[last] = at + 1;
                if ((n.op != NOp::CkHoleF && n.op != NOp::CkBound) || (n.flag & kFHoisted) || moved) {
                    if (g.flags(v) & ~(nf::Pure | nf::Load))
                        open.clear();
                    continue;
                }
                made.clear();
                if (n.op == NOp::CkHoleF)
                    made.push_back(n.in[0]);
                for (std::size_t k = 0; k < made.size() && made.size() < 32; ++k) {
                    const Node& m = g.nodes[made[k]];
                    if (m.op == NOp::AddF || m.op == NOp::SubF || m.op == NOp::MulF || m.op == NOp::DivF || m.op == NOp::NegF)
                        g.eachIn(m, [&](Id x) { made.push_back(x); });
                }
                auto covers = [&](Id x) { return g.nodes[x].op == NOp::CkHoleF && std::find(made.begin(), made.end(), g.nodes[x].in[0]) != made.end(); };
                // (One that found a NaN and no hole, maybe: that place has its own check from then on.)
                const bool failed = std::any_of(open.begin(), open.end(), [&](Id x) { return covers(x) && noted(g.nodes[x].bc, note::Ran); });
                const auto first = failed ? open.end() : std::find_if(open.begin(), open.end(), covers);
                if (first != open.end()) {
                    const std::uint32_t state = g.nodes[*first].state;
                    n.bc = g.nodes[*first].bc;
                    n.flag |= kFFirst;
                    n.state = state;
                    for (auto x = first; x != open.end(); ++x)
                        if (covers(*x))
                            g.nodes[*x].op = NOp::Dead;
                        else
                            g.nodes[*x].state = state;
                    open.erase(std::remove_if(first, open.end(), [&](Id x) { return g.nodes[x].op == NOp::Dead; }), open.end());
                }
                open.push_back(v);
            }
            b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) { return g.nodes[v].op == NOp::Dead; }), b.code.end());
        }
    }

    /// Several tests of what code one function runs become comparisons of the uid of that code, which is read once: a function
    /// changes its block only for a copy of it (`CodeBlock::rootUid` stays).
    void functionTests()
    {
        struct First { Id x, test, uid; };
        List<First> firsts;
        auto compares = [&](Id v, Id uid) {
            Node& n = g.nodes[v];
            const bool check = n.op == NOp::CkFn;
            n.op = check ? NOp::CkBits : NOp::CmpT;
            n.cond = check ? n.cond : std::uint8_t(EQ);
            n.flag |= check ? 0 : kFImm;
            n.aux = 0;
            n.in[0] = uid;
        };
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            if (g.blocks[b].gone)
                continue;
            const List<Id> code = g.blocks[b].code;
            for (Id v : code) {
                const Node n = g.nodes[v];
                if (n.op != NOp::IsFn && n.op != NOp::CkFn)
                    continue;
                const auto f = std::find_if(firsts.begin(), firsts.end(), [&](const First& p) { return p.x == n.in[0] && dominates(g.nodes[p.test].block, b); });
                if (f == firsts.end()) {
                    firsts.push_back({n.in[0], v, kNo});
                    continue;
                }
                if (f->uid == kNo) {
                    const std::uint32_t at = g.nodes[f->test].block;
                    f->uid = newNode(NOp::FnUid, at, g.nodes[f->test].bc);
                    g.nodes[f->uid].in[0] = f->x;
                    auto& there = g.blocks[at].code;
                    there.insert(std::find(there.begin(), there.end(), f->test), f->uid);
                    compares(f->test, f->uid);
                }
                compares(v, f->uid);
            }
        }
    }
    /// `text.slice(a, b) === "word"`: a part of a text that is only compared with constants is not made (`sliceTest`).
    void sliceTests()
    {
        List<Id> cuts;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (!b.gone && g.nodes[v].op == NOp::PureC && g.nodes[v].imm)
                    cuts.push_back(v);
        for (Id v : cuts) {
            List<Id> users;
            bool only = true;
            const auto word = [&](const Node& n) -> const Node* {
                const Node& k = g.nodes[n.in[n.in[0] == v]];
                return n.op == NOp::StrictEq && k.op == NOp::KTag && isString(JSValue::raw(k.imm)) ? &k : nullptr;
            };
            for (const GBlock& b : g.blocks) {
                if (b.gone)
                    continue;
                if (b.state != kNo)
                    for (std::uint32_t k = g.states[b.state].first, e = k + g.states[b.state].count; k < e; ++k)
                        only = only && g.regs[k].second != v;
                for (Id x : b.code) {
                    const Node& n = g.nodes[x];
                    bool used = false, held = false;
                    g.eachIn(n, [&](Id i) { used = used || i == v; });
                    g.eachState(n, [&](std::uint16_t, Id i) { held = held || i == v; });
                    if (used && word(n))
                        users.push_back(x);
                    else
                        only = only && !used && (!held || x == v);
                }
            }
            if (!only || users.empty() || users.size() > 3)
                continue;
            for (Id x : users) {
                const std::uint64_t text = word(g.nodes[x])->imm;
                const Id is = newNode(NOp::PureC, g.nodes[v].block, g.nodes[v].bc);
                g.nodes[is] = g.nodes[v];
                g.nodes[is].type = ty::Bool;
                g.nodes[is].imm = 0;
                g.nodes[is].aux = std::uint32_t(g.callees.size());
                g.callees.push_back(CCallee{reinterpret_cast<std::uint64_t>(sliceTest(unsigned(g.nodes[v].imm - 1))),
                                            {0, 1, 2, CCallee::kImm + std::int64_t(text)}});
                auto& there = g.blocks[g.nodes[v].block].code;
                there.insert(std::find(there.begin(), there.end(), v), is);
                Node& n = g.nodes[x];
                n.op = NOp::CmpT;
                n.cond = EQ;
                n.flag |= kFImm;
                n.imm = JSValue::boolean(true).bits;
                n.in[0] = is;
                n.in[1] = kNo;
            }
            g.nodes[v].op = NOp::Dead;
        }
    }
    /// `s += text.slice(a, b)`: a part that is only appended is not made (`sliceAppend`). Whatever goes wrong is made again from the slice on.
    void sliceAppends()
    {
        countUses();
        for (GBlock& b : g.blocks)
            for (std::size_t k = 0; !b.gone && k < b.code.size(); ++k) {
                const Id v = b.code[k];
                const Node cut = g.nodes[v];
                if (cut.op != NOp::PureC || !cut.imm || !cut.cond || cut.state == kNo)
                    continue;
                const auto holds = [&](const Node& n) {
                    unsigned c = 0;
                    g.eachState(n, [&](std::uint16_t, Id x) { c += x == v; });
                    return c;
                };
                unsigned left = cut.uses;
                List<Id> between;
                for (std::size_t j = k + 1; j < b.code.size(); ++j) {
                    Node& n = g.nodes[b.code[j]];
                    const unsigned held = holds(n);
                    const bool here = n.op == NOp::Append && !n.aux && n.in[1] == v && n.in[0] != v;
                    if (held)
                        between.push_back(b.code[j]);
                    left -= held + here;
                    if (here) {
                        if (left)
                            break;
                        n.op = NOp::CallC;
                        n.in[1] = cut.in[0];
                        n.in[2] = cut.in[1];
                        n.in[3] = cut.in[2];
                        const std::uint64_t fn = reinterpret_cast<std::uint64_t>(sliceAppend(unsigned(cut.imm - 1)));
                        const auto same = std::find_if(g.callees.begin(), g.callees.end(), [&](const CCallee& c) { return c.fn == fn; });
                        n.aux = std::uint32_t(same - g.callees.begin());
                        if (same == g.callees.end())
                            g.callees.push_back(CCallee{fn, {CCallee::kVm, 0, 1, 2, 3}});
                        for (Id x : between)
                            g.nodes[x].state = cut.state;
                        g.nodes[v].op = NOp::Dead;
                        break;
                    }
                    if ((kOps[int(n.op)].flags & nf::Effect) || (held && !(kOps[int(n.op)].flags & nf::Guard)))
                        break;
                }
            }
    }
    /// A comparison only a branch wants is the branch's.
    void countUses()
    {
        for (Node& n : g.nodes)
            n.uses = 0;
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                g.eachIn(g.nodes[v], [&](Id x) { g.nodes[x].uses = std::uint16_t(std::min(0xFFFF, g.nodes[x].uses + 1)); });
                g.eachState(g.nodes[v], [&](std::uint16_t, Id x) { g.nodes[x].uses = std::uint16_t(std::min(0xFFFF, g.nodes[x].uses + 1)); });
            }
    }
    /// An element that is no hole and then of a type that a hole is not of: the test of the type, made where the hole was looked for,
    /// is both. (Its way out is that of the first; what it teaches is of its own place.)
    void holeTests()
    {
        const auto refuses = [](const Node& n) {
            constexpr std::uint16_t sets[] = {ty::Num, ty::Int, ty::Bool, ty::Obj, ty::Str, ty::Big, ty::Cell, ty::Str | ty::Num};
            return n.op == NOp::CkInt || n.op == NOp::UnboxI32 || n.op == NOp::UnboxNum ||
                   (n.op == NOp::CkType && std::find(std::begin(sets), std::end(sets), n.aux) != std::end(sets));
        };
        for (GBlock& b : g.blocks)
            for (std::size_t k = 0; k < b.code.size(); ++k) {
                const Node& c = g.nodes[b.code[k]];
                if (c.op != NOp::CkNotBits || c.imm != JSValue::hole().bits || g.nodes[c.in[0]].rep != Rep::Tag)
                    continue;
                // (On into the blocks that only this one leads to, as those of a function run in place.)
                GBlock* in = &b;
                for (std::size_t j = k + 1;; ++j) {
                    if (j >= in->code.size()) {
                        if (in->succs.size() != 1 || g.blocks[in->succs[0]].preds.size() != 1 || in->succs[0] <= Id(in - g.blocks.data()))
                            break;
                        in = &g.blocks[in->succs[0]];
                        j = std::size_t(-1);
                        continue;
                    }
                    const Id v = in->code[j];
                    Node& t = g.nodes[v];
                    if (kOps[int(t.op)].flags & nf::Effect)
                        break;
                    if (t.in[0] != c.in[0] || !refuses(t) || t.state == kNo)
                        continue;
                    if (g.states[t.state].bc == t.bc)
                        t.flag |= kFFirst;  // (of what its instruction works on)
                    t.state = c.state;
                    t.block = c.block;
                    in->code.erase(in->code.begin() + std::ptrdiff_t(j));
                    replace(b.code[k], v);
                    b.code[k] = v;
                    break;
                }
            }
        settle();
    }
    void fuse()
    {
        countUses();
        for (GBlock& b : g.blocks) {
            if (b.code.empty())
                continue;
            Node& t = g.nodes[b.code.back()];
            if (t.op != NOp::Br)
                continue;
            const Node& c = g.nodes[t.in[0]];
            if (c.uses != 1)
                continue;
            if (const NOp op = branchOf(c.op); op != NOp::Dead) {
                // Made at the end of the block: nothing in between may change what it reads, nor come before its way out.
                bool ok = c.block == t.block;
                const std::uint16_t f = kOps[int(c.op)].flags, reads = readsOf(c);
                for (std::size_t k = b.code.size() - 1; ok && k-- > 0 && b.code[k] != t.in[0];) {
                    const Node& m = g.nodes[b.code[k]];
                    ok = !(writesOf(m) & reads) && !((f & nf::Guard) && (kOps[int(m.op)].flags & nf::Effect));
                }
                if (!ok)
                    continue;
                if (t.cond)
                    std::swap(b.succs[0], b.succs[1]);
                const std::uint32_t block = t.block;
                const Id was = t.in[0];
                t = Node(c);
                t.op = op;
                t.rep = Rep::None;
                t.type = 0;
                t.block = block;
                // (Its way out is the branch's now: `dead` would leave the test where it is for that.)
                g.nodes[was] = Node{};
                b.code.erase(std::find(b.code.begin(), b.code.end(), was));
                continue;
            }
            if (c.op != NOp::CmpI && c.op != NOp::CmpF && c.op != NOp::CmpT)
                continue;
            if (const Node& m = g.nodes[c.in[0]]; c.op == NOp::CmpI && (c.flag & kFImm) && !c.imm && (c.cond == EQ || c.cond == NE) &&
                                                  m.op == NOp::AndI && (m.flag & kFImm) && m.uses == 1) {
                t.op = NOp::BrBits;
                t.cond = std::uint8_t(c.cond ^ t.cond);
                t.imm = m.imm;
                t.in[0] = m.in[0];
                continue;
            }
            t.op = c.op == NOp::CmpI ? NOp::BrI : c.op == NOp::CmpF ? NOp::BrF : NOp::BrT;
            t.cond = std::uint8_t(c.cond ^ t.cond);
            t.flag |= c.flag & kFImm;
            t.imm = c.imm;
            t.in[1] = c.in[1];
            t.in[0] = c.in[0];
        }
        dead();
    }

    /// Two operations on int32s that are one instruction: a product added or taken away, an operand shifted, some of the bits.
    void combine()
    {
        countUses();
        auto part = [&](Id x, const Node& n) { return x != kNo && g.nodes[x].uses == 1 && g.nodes[x].block == n.block; };
        auto shifted = [&](Id x, const Node& n) {
            const NOp op = x == kNo ? NOp::Dead : g.nodes[x].op;
            return (op == NOp::ShlI || op == NOp::ShrI || op == NOp::UShrI) && (g.nodes[x].flag & kFImm) && (g.nodes[x].imm & 31) && part(x, n);
        };
        for (GBlock& b : g.blocks)
            for (Id v : b.code) {
                Node& n = g.nodes[v];
                const int k = n.op == NOp::AddI ? 0 : n.op == NOp::SubI ? 1 : n.op == NOp::AndI ? 2 : n.op == NOp::OrI ? 3 : n.op == NOp::XorI ? 4 : -1;
                if (k < 0)
                    continue;
                if (n.flag & kFImm) {
                    // `x >> s & 0xff`
                    const std::uint32_t mask = std::uint32_t(n.imm), s = shifted(n.in[0], n) ? std::uint32_t(g.nodes[n.in[0]].imm & 31) : 0;
                    const std::uint32_t width = mask && !(mask & (mask + 1)) ? std::uint32_t(__builtin_popcount(mask)) : 0;
                    if (k != 2 || !s || g.nodes[n.in[0]].op == NOp::ShlI || !width || s + width > 32)
                        continue;
                    n.op = NOp::Bits;
                    n.flag = 0;
                    n.aux = s | width << 5;
                    n.in[0] = g.nodes[n.in[0]].in[0];
                    continue;
                }
                auto product = [&](Id x) { return x != kNo && g.nodes[x].op == NOp::MulI && part(x, n); };
                if (k < 2 && (product(n.in[1]) || (!k && product(n.in[0])))) {
                    if (!product(n.in[1]))
                        std::swap(n.in[0], n.in[1]);
                    const Node& m = g.nodes[n.in[1]];
                    n.op = k ? NOp::MSubI : NOp::MAddI;
                    n.in[2] = n.in[0];
                    n.in[0] = m.in[0];
                    n.in[1] = m.in[1];
                    n.flag = m.flag & kFImm;
                    n.imm = m.imm;
                    continue;
                }
                if (k != 1 && !shifted(n.in[1], n))
                    std::swap(n.in[0], n.in[1]);
                if (!shifted(n.in[1], n))
                    continue;
                const Node& m = g.nodes[n.in[1]];
                n.op = NOp::ShArith;
                n.cond = std::uint8_t(k);
                n.aux = std::uint32_t(m.imm & 31) | (m.op == NOp::ShlI ? 0u : m.op == NOp::UShrI ? 1u : 2u) << 5;
                n.in[1] = m.in[0];
            }
        dead();
    }
    /// Whole numbers that go round a loop only to be made doubles in it go round as those doubles, where that makes fewer of them:
    /// each on its own, or those that hand their values on to one another (`before = now; now = next`) together.
    void doublesAround()
    {
        List<Id> made(g.nodes.size(), kNo);            // its `I2F`, the first
        List<std::uint32_t> asked(g.nodes.size(), 0);  // how many there are of it
        List<std::uint8_t> other(g.nodes.size(), 0);   // something else wants it: no way out, and no phi (2: one of another block)
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b)
            for (Id v : g.blocks[b].code) {
                const Node& n = g.nodes[v];
                g.eachIn(n, [&](Id x) {
                    if (n.op == NOp::I2F) {
                        ++asked[x];
                        if (made[x] == kNo)
                            made[x] = v;
                    } else if (n.op != NOp::Phi || g.nodes[x].block != b) {
                        other[x] = 1;
                    }
                });
            }
        List<Id> of(g.nodes.size(), kNo);  // of a phi that may be one: another of its group, or itself
        auto group = [&](Id p) {
            while (of[p] != p)
                p = of[p];
            return p;
        };
        List<std::uint8_t> now(g.nodes.size(), 0);  // it is one
        List<int> saved(g.nodes.size(), 0);         // per group
        List<Id> phis;
        bool any = false;
        for (std::uint32_t h = 0; h < g.blocks.size(); ++h) {
            if (g.blocks[h].gone || !g.blocks[h].header)
                continue;
            const List<std::uint32_t> preds = g.blocks[h].preds;
            phis.clear();
            for (Id p : g.blocks[h].code) {
                if (g.nodes[p].op != NOp::Phi)
                    break;
                if (g.nodes[p].rep == Rep::I32 && g.nodes[p].type == ty::Int && !other[p])
                    phis.push_back(p), of[p] = p;
            }
            // A phi that hands its value to one that stays whole stays whole too.
            for (bool more = true; more;) {
                more = false;
                for (Id p : g.blocks[h].code) {
                    if (g.nodes[p].op != NOp::Phi)
                        break;
                    if (of[p] == kNo)
                        for (Id x : g.lists[g.nodes[p].ext])
                            if (g.nodes[x].op == NOp::Phi && g.nodes[x].block == h && of[x] != kNo)
                                of[x] = kNo, more = true;
                }
            }
            phis.erase(std::remove_if(phis.begin(), phis.end(), [&](Id p) { return of[p] == kNo; }), phis.end());
            auto ready = [&](Id x, std::uint32_t pred) { return made[x] != kNo && dominates(g.nodes[made[x]].block, pred); };
            for (Id p : phis)
                for (Id x : g.lists[g.nodes[p].ext])
                    if (of[x] != kNo)
                        of[group(x)] = group(p);
            for (Id p : phis) {
                int& s = saved[group(p)];
                s += int(asked[p]);
                for (std::size_t j = 0; j < preds.size(); ++j)
                    if (const Id x = g.lists[g.nodes[p].ext][j]; preds[j] >= h && of[x] == kNo && !ready(x, preds[j]))
                        --s;
            }
            for (Id p : phis) {
                if (saved[group(p)] <= 0)
                    continue;
                List<Id> in = g.lists[g.nodes[p].ext];
                for (std::size_t j = 0; j < in.size(); ++j) {
                    if (of[in[j]] != kNo)
                        continue;
                    if (ready(in[j], preds[j])) {
                        in[j] = made[in[j]];
                        continue;
                    }
                    const Id d = newNode(NOp::I2F, preds[j], g.nodes[p].bc);
                    g.nodes[d].in[0] = in[j];
                    g.nodes[d].type = ty::Num;
                    List<Id>& code = g.blocks[preds[j]].code;
                    code.insert(code.end() - 1, d);
                    in[j] = d;
                }
                g.lists[g.nodes[p].ext] = in;
                g.nodes[p].rep = Rep::F64;
                g.nodes[p].type = ty::Num;
                now[p] = 1;
                any = true;
            }
            for (Id p : phis)
                of[p] = kNo;
        }
        if (!any)
            return;
        // The doubles made of those are those.
        for (GBlock& b : g.blocks)
            for (Id v : b.code)
                if (Node& n = g.nodes[v]; n.op == NOp::I2F && n.in[0] < now.size() && now[n.in[0]])
                    n.alias = n.in[0];
        settle();
        dead();
    }

    /// A double that goes round a loop, or out of the ways of a test, and that something only wants the low 32 bits of
    /// (`h = Math.imul(h ^ c, p) >>> 0`): where it is made of whole numbers of 32 bits, those go round beside it.
    void wordsAround()
    {
        constexpr std::size_t kMostNodes = 16;
        List<Id> word(g.nodes.size(), kNo);  // of a phi of doubles: the phi of its low 32 bits
        List<Id> phis;
        bool any = false;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            if (g.blocks[b].gone)
                continue;
            for (std::size_t at = 0; at < g.blocks[b].code.size(); ++at) {
                const Id v = g.blocks[b].code[at];
                const Id top = g.nodes[v].in[0];
                if (g.nodes[v].op != NOp::TruncF || g.nodes[top].op != NOp::Phi)
                    continue;
                if (word[top] == kNo) {
                    // All phis it comes through. What is made of no whole number is cut down where it comes in: only outside of the loop.
                    phis.assign(1, top);
                    bool good = true, gains = false;
                    for (std::size_t k = 0; k < phis.size() && good; ++k) {
                        const std::uint32_t home = g.nodes[phis[k]].block;
                        for (std::size_t j = 0; j < g.lists[g.nodes[phis[k]].ext].size() && good; ++j) {
                            const Node& x = g.nodes[g.lists[g.nodes[phis[k]].ext][j]];
                            if (x.op == NOp::U2F || x.op == NOp::I2F) {
                                gains = true;
                            } else if (x.op == NOp::Phi && x.rep == Rep::F64) {
                                if (const Id p = g.lists[g.nodes[phis[k]].ext][j]; std::find(phis.begin(), phis.end(), p) == phis.end())
                                    phis.push_back(p);
                                good = phis.size() <= kMostNodes;
                            } else if (x.op != NOp::KF64) {
                                good = g.blocks[g.blocks[home].preds[j]].depth < g.blocks[b].depth;
                            }
                        }
                    }
                    if (!good || !gains)
                        continue;
                    for (Id p : phis)
                        if (word[p] == kNo) {
                            word[p] = newNode(NOp::Phi, g.nodes[p].block, g.nodes[p].bc);
                            Node& n = g.nodes[word[p]];
                            n.rep = Rep::I32;
                            n.type = ty::Int;
                            n.aux = g.nodes[p].aux;
                            List<Id>& code = g.blocks[n.block].code;
                            code.insert(code.begin(), word[p]);
                            at += n.block == b;
                        }
                    for (Id p : phis) {
                        if (g.nodes[word[p]].ext != kNo)
                            continue;
                        List<Id> in = g.lists[g.nodes[p].ext];
                        for (std::size_t j = 0; j < in.size(); ++j) {
                            const Node x = g.nodes[in[j]];
                            if (x.op == NOp::Phi && x.rep == Rep::F64) {
                                in[j] = word[in[j]];
                                continue;
                            }
                            if (x.op == NOp::U2F || x.op == NOp::I2F) {
                                in[j] = x.in[0];
                                continue;
                            }
                            const std::uint32_t pred = g.blocks[g.nodes[p].block].preds[j];
                            const Id w = newNode(NOp::TruncF, pred, g.nodes[p].bc);
                            g.nodes[w].in[0] = in[j];
                            g.nodes[w].type = ty::Int;
                            List<Id>& code = g.blocks[pred].code;
                            code.insert(code.end() - 1, w);
                            in[j] = w;
                        }
                        g.nodes[word[p]].ext = std::uint32_t(g.lists.size());
                        g.lists.push_back(std::move(in));
                    }
                    any = true;
                }
                if (word[top] != kNo)
                    g.nodes[v].alias = word[top];
            }
        }
        if (!any)
            return;
        settle();
        dead();
    }

    /// A value that goes round a loop as a boxed double, and that the loop only takes for a number (a variable in a box or a slot
    /// that `memory` keeps out of it), goes round as the double: that it is one is asked before the loop. What wants it boxed
    /// behind the loop boxes it there.
    void unboxedAround()
    {
        List<std::uint8_t> asked(g.nodes.size(), 0);  // an `UnboxNum` wants it
        List<std::pair<Id, Id>> given;                // a phi, and what else wants it but for the ways out
        List<std::uint8_t> now(g.nodes.size(), 0);
        for (const GBlock& b : g.blocks)
            for (Id v : b.code) {
                const Node& n = g.nodes[v];
                g.eachIn(n, [&](Id x) {
                    if (n.op == NOp::UnboxNum)
                        asked[x] = 1;
                    else if (g.nodes[x].op == NOp::Phi && g.nodes[x].rep == Rep::Tag)
                        given.emplace_back(x, v);
                });
            }
        std::sort(given.begin(), given.end());
        findOwn(true);
        // (An object that only ways out want: they take the double out of its box. It may have to be made after all, or meet another value there.)
        const auto forOwn = [&](const Node& n) { return n.op == NOp::StSlot && isOwn(n.in[0]); };
        bool any = false;
        List<Id> all;  // the phi of the loop and those inside through which it comes round
        const auto member = [&](Id x) { return std::find(all.begin(), all.end(), x) != all.end(); };
        for (std::uint32_t h = 0; h < g.blocks.size(); ++h) {
            if (g.blocks[h].gone || !g.blocks[h].header)
                continue;
            const std::uint32_t pre = preheader(h);
            const bool asks = g.blocks[pre].state != kNo && !noted(g.blocks[h].bc, note::NoHoist);
            const auto number = [&](Id x) { return g.nodes[x].op == NOp::KTag && JSValue::raw(g.nodes[x].imm).isNumber(); };
            const List<Id> code = g.blocks[h].code;
            for (Id p : code) {
                if (g.nodes[p].op != NOp::Phi)
                    break;
                if (g.nodes[p].rep != Rep::Tag)
                    continue;
                all.assign(1, p);
                bool ok = true, wanted = false, made = false;
                for (std::size_t k = 0; ok && k < all.size(); ++k) {
                    const Node& m = g.nodes[all[k]];
                    ok = all.size() <= 16;
                    wanted = wanted || asked[all[k]];
                    for (std::size_t j = 0; ok && j < g.lists[m.ext].size(); ++j) {
                        const Id x = g.lists[m.ext][j];
                        const Node& in = g.nodes[x];
                        if (in.op == NOp::BoxF64)
                            made = made || inLoop(in.block, h);
                        else if (in.op == NOp::Phi && in.rep == Rep::Tag && inLoop(in.block, h))
                            member(x) ? void() : all.push_back(x);
                        else
                            ok = k == 0 && g.blocks[h].preds[j] == pre && (asks || number(x));
                    }
                }
                const auto eachUse = [&](auto f) {
                    for (Id m : all)
                        for (auto it = std::lower_bound(given.begin(), given.end(), std::make_pair(m, Id(0))); ok && it != given.end() && it->first == m; ++it)
                            if (!member(it->second))
                                f(m, it->second);
                };
                eachUse([&](Id m, Id v) {
                    const Node& n = g.nodes[v];
                    if (n.op != NOp::Phi) {
                        ok = !inLoop(n.block, h) || forOwn(n) || n.op == NOp::CkNotBits;  // (an element's: a number is no hole)
                        return;
                    }
                    for (std::size_t j = 0; j < g.lists[n.ext].size(); ++j)
                        ok = ok && (g.lists[n.ext][j] != m || !inLoop(g.blocks[n.block].preds[j], h));
                });
                if (!ok || !wanted || !made)
                    continue;
                const auto box = [&](Id m, std::uint32_t b, Id inFront) {
                    const Id d = newNode(NOp::BoxF64, b, g.blocks[b].bc);
                    g.nodes[d].in[0] = m;
                    g.nodes[d].type = ty::Num;
                    List<Id>& at = g.blocks[b].code;
                    at.insert(inFront == kNo ? at.end() - 1 : std::find(at.begin(), at.end(), inFront), d);
                    return d;
                };
                eachUse([&](Id m, Id v) {
                    const std::uint32_t b = g.nodes[v].block;
                    if (g.nodes[v].op == NOp::CkNotBits) {
                        toConst(g.nodes[v], NOp::Proof, 0, 0);
                        return;
                    }
                    if (g.nodes[v].op != NOp::Phi) {
                        const Id d = box(m, b, v);
                        for (Id& x : g.nodes[v].in)
                            x = x == m ? d : x;
                        if (g.nodes[v].ext != kNo)
                            std::replace(g.lists[g.nodes[v].ext].begin(), g.lists[g.nodes[v].ext].end(), m, d);
                        return;
                    }
                    for (std::size_t j = 0; j < g.blocks[b].preds.size(); ++j)
                        if (g.lists[g.nodes[v].ext][j] == m) {
                            const Id d = box(m, g.blocks[b].preds[j], kNo);
                            g.lists[g.nodes[v].ext][j] = d;
                        }
                });
                for (Id m : all) {
                    List<Id>& in = g.lists[g.nodes[m].ext];
                    for (Id& x : in) {
                        if (member(x))
                            continue;
                        if (g.nodes[x].op == NOp::BoxF64) {
                            x = g.nodes[x].in[0];
                            continue;
                        }
                        const Id d = newNode(number(x) ? NOp::KF64 : NOp::UnboxNum, pre, g.blocks[h].bc);
                        g.nodes[d].type = ty::Num;
                        if (number(x)) {
                            const double k = JSValue::raw(g.nodes[x].imm).asNumber();
                            std::memcpy(&g.nodes[d].imm, &k, 8);
                        } else {
                            g.nodes[d].in[0] = x;
                            g.nodes[d].state = g.blocks[pre].state;
                            g.nodes[d].flag |= kFHoisted;
                        }
                        List<Id>& ahead = g.blocks[pre].code;
                        ahead.insert(ahead.end() - 1, d);
                        x = d;
                    }
                    g.nodes[m].rep = Rep::F64;
                    g.nodes[m].type = ty::Num;
                    now[m] = 1;
                }
                any = true;
            }
        }
        if (!any)
            return;
        for (GBlock& b : g.blocks)
            for (Id v : b.code)
                if (Node& n = g.nodes[v]; n.op == NOp::UnboxNum && n.in[0] < now.size() && now[n.in[0]])
                    n.alias = n.in[0];
        settle();
        for (GBlock& b : g.blocks)
            b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) {
                Node& n = g.nodes[v];
                const bool none = n.op == NOp::UnboxNum && n.alias != kNo;  // (nothing wants it: `dead` leaves a check where it is)
                if (none)
                    n.op = NOp::Dead;
                return none;
            }), b.code.end());
        dead();
    }

    /// A double that each round of a loop makes from that of the round before is made where the next round looks for it: a move on
    /// that way would cost it half of an addition and more. What still wants the old one then has a copy, made just before.
    void recurrences()
    {
        List<Id> phis;
        for (std::uint32_t h = 0; h < g.blocks.size(); ++h) {
            if (g.blocks[h].gone || !g.blocks[h].header)
                continue;
            const auto& preds = g.blocks[h].preds;
            if (preds.size() != 2 || preds[1] < h)
                continue;
            phis.clear();
            for (Id p : g.blocks[h].code) {
                if (g.nodes[p].op != NOp::Phi)
                    break;
                if (g.nodes[p].rep == Rep::F64)
                    phis.push_back(p);
            }
            for (Id p : phis) {
                const Id x = g.lists[g.nodes[p].ext][1];
                if (kOps[int(g.nodes[x].op)].rep != Rep::F64 || !(g.flags(x) & nf::Pure) || isConst(g.nodes[x].op) || !inLoop(g.nodes[x].block, h))
                    continue;
                const std::uint32_t at = g.nodes[x].block;
                if (!dominates(at, preds[1]))
                    continue;
                // Who wants the old one after that: each must come by here.
                List<Id> users;
                List<std::uint32_t> states;
                List<std::pair<Id, std::size_t>> on;  // (phis, and which way)
                bool ok = true;
                for (std::uint32_t b = h; ok && b < g.blocks.size(); ++b) {
                    bool after = b > at;
                    for (Id v : g.blocks[b].code) {
                        const Node& n = g.nodes[v];
                        if (n.op == NOp::Phi) {
                            for (std::size_t j = 0; j < g.blocks[b].preds.size(); ++j)
                                if (g.lists[n.ext][j] == p && g.blocks[b].preds[j] >= at) {
                                    ok = ok && dominates(at, g.blocks[b].preds[j]);
                                    on.push_back({v, j});
                                }
                            continue;
                        }
                        if (v == x) {
                            after = true;
                            continue;
                        }
                        bool in = false, way = false;
                        g.eachIn(n, [&](Id y) { in = in || y == p; });
                        g.eachState(n, [&](std::uint16_t, Id y) { way = way || y == p; });
                        if (!after) {
                            continue;
                        }
                        if (in)
                            users.push_back(v);
                        if (way && std::find(states.begin(), states.end(), n.state) == states.end())
                            states.push_back(n.state);
                        ok = ok && (!(in || way) || (dominates(at, b) && (!way || !g.states[n.state].makes)));
                    }
                }
                if (!ok || (users.empty() && states.empty() && on.empty()))
                    continue;
                const Id c = newNode(NOp::CopyF, at, g.nodes[x].bc);
                g.nodes[c].in[0] = p;
                g.nodes[c].type = g.nodes[p].type;
                auto& code = g.blocks[at].code;
                code.insert(std::find(code.begin(), code.end(), x), c);
                for (Id u : users) {
                    for (Id& y : g.nodes[u].in)
                        y = y == p ? c : y;
                    if (g.nodes[u].ext != kNo)
                        for (Id& y : g.lists[g.nodes[u].ext])
                            y = y == p ? c : y;
                }
                for (auto& [q, j] : on)
                    g.lists[g.nodes[q].ext][j] = c;
                // (What came before keeps its ways out as they are.)
                for (std::uint32_t s : states) {
                    State t = g.states[s];
                    const std::uint32_t first = std::uint32_t(g.regs.size());
                    for (std::uint32_t k = 0; k < t.count; ++k) {
                        auto r = g.regs[t.first + k];
                        if (r.second == p)
                            r.second = c;
                        g.regs.push_back(r);
                    }
                    t.first = first;
                    const std::uint32_t copy = std::uint32_t(g.states.size());
                    g.states.push_back(t);
                    for (std::uint32_t b = at; b < g.blocks.size(); ++b) {
                        bool after = b > at;
                        for (Id v : g.blocks[b].code) {
                            after = after || v == x;
                            if (after && v != x && g.nodes[v].state == s)
                                g.nodes[v].state = copy;
                        }
                    }
                }
            }
        }
    }

    /// The comparison with a constant that ends block `b`: `hit` and `miss` are places in its `succs`.
    struct Case { Id x; std::uint64_t key; bool cell, string; int hit; };
    bool caseOf(std::uint32_t b, Case& c) const
    {
        const Node& t = g.nodes[g.blocks[b].code.back()];
        if ((t.op == NOp::BrI || t.op == NOp::BrT) && (t.flag & kFImm) && (t.cond == EQ || t.cond == NE)) {
            c = {t.in[0], t.op == NOp::BrI ? std::uint32_t(t.imm) : t.imm, t.op == NOp::BrT, false, t.cond == EQ ? 0 : 1};
            return t.op == NOp::BrI || (g.nodes[t.in[0]].rep == Rep::Tag && JSValue::raw(t.imm).isCell());
        }
        if (t.op != NOp::BrStrict)
            return false;
        const Node& k = g.nodes[t.in[1]];
        c = {t.in[0], k.imm, true, true, 0};
        return k.op == NOp::KTag && isString(JSValue::raw(k.imm)) && asString(JSValue::raw(k.imm))->interned;
    }
    /// Blocks that only compare a function's number (`FnUid`), enough of them for a table: the number is a whole number there.
    void functionNumbers()
    {
        const auto asks = [&](std::uint32_t b) {
            const Node& t = g.nodes[g.blocks[b].code.back()];
            return !g.blocks[b].gone && t.op == NOp::BrT && (t.flag & kFImm) && t.cond == EQ && t.imm < 0x80000000u && g.nodes[t.in[0]].op == NOp::FnUid;
        };
        List<std::uint32_t> chain;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            if (g.blocks[b].gone || !asks(b))
                continue;
            const Id x = g.nodes[g.blocks[b].code.back()].in[0];
            chain.assign(1, b);
            for (;;) {
                const std::uint32_t miss = g.blocks[chain.back()].succs[1];
                const GBlock& m = g.blocks[miss];
                if (m.preds.size() != 1 || m.header || !asks(miss) || g.nodes[m.code.back()].in[0] != x ||
                    !std::all_of(m.code.begin(), m.code.end() - 1, [&](Id v) { return isConst(g.nodes[v].op); }))
                    break;
                chain.push_back(miss);
            }
            if (chain.size() < 5)
                continue;
            const Id id = newNode(NOp::LdFnId, b, g.nodes[g.blocks[b].code.back()].bc);
            g.nodes[id].type = ty::Int;
            g.nodes[id].in[0] = x;
            g.blocks[b].code.insert(g.blocks[b].code.end() - 1, id);
            for (std::uint32_t at : chain) {
                Node& t = g.nodes[g.blocks[at].code.back()];
                t.op = NOp::BrI, t.in[0] = id;
            }
        }
    }
    /// A block that only one other goes to, which goes nowhere else, is the end of that one.
    void straighten()
    {
        bool any = false;
        // (What others put at the end of the first block is for all that follow it.)
        for (std::uint32_t b = 1; b < g.blocks.size(); ++b)
            while (!g.blocks[b].gone && g.nodes[g.blocks[b].code.back()].op == NOp::Jump) {
                const std::uint32_t t = g.blocks[b].succs[0];
                GBlock &from = g.blocks[b], &to = g.blocks[t];
                if (to.preds.size() != 1 || to.header || g.nodes[to.code[0]].op == NOp::Phi)
                    break;
                g.nodes[from.code.back()] = Node{};
                from.code.pop_back();
                for (Id v : to.code)
                    g.nodes[v].block = b;
                from.code.insert(from.code.end(), to.code.begin(), to.code.end());
                from.succs = to.succs;
                for (std::uint32_t x : to.succs)
                    *std::find(g.blocks[x].preds.begin(), g.blocks[x].preds.end(), t) = b;
                to.code.clear(), to.preds.clear(), to.succs.clear();
                to.gone = true;
                any = true;
            }
        if (any)
            shape();
    }
    /// Blocks that only compare one value with one constant after another become one that looks the value up.
    void switches()
    {
        straighten();
        functionNumbers();
        bool any = false;
        std::vector<std::uint32_t> chain;
        const std::uint32_t nb = std::uint32_t(g.blocks.size());
        List<std::uint32_t> order(nb);
        std::iota(order.begin(), order.end(), 0u);
        for (std::uint32_t b = 0; b < nb; ++b) {
            Case c;
            if (g.blocks[b].gone || !caseOf(b, c))
                continue;
            SwitchTable s;
            s.cells = c.cell;
            const Id x = c.x;
            std::uint64_t least = c.key, most = c.key;
            List<std::uint32_t> to;
            chain.clear();
            std::uint32_t at = b, rest = kNo;
            for (Case d = c;;) {
                const std::uint32_t hit = g.blocks[at].succs[std::size_t(d.hit)], miss = g.blocks[at].succs[std::size_t(1 - d.hit)];
                const std::uint64_t lo = std::min(least, d.key), hi = std::max(most, d.key);
                if (hit == miss || g.blocks[hit].header || g.blocks[miss].header ||
                    (s.cells && hi - lo > 0xFFFFFFFFu) || std::find(s.keys.begin(), s.keys.end(), d.key) != s.keys.end())
                    break;
                least = lo, most = hi;
                s.keys.push_back(d.key);
                s.strings = s.strings || d.string;
                to.push_back(hit);
                chain.push_back(at);
                at = rest = miss;
                const List<Id>& code = g.blocks[at].code;
                if (g.blocks[at].preds.size() != 1 || !std::all_of(code.begin(), code.end() - 1, [&](Id v) { return isConst(g.nodes[v].op); }) || !caseOf(at, d) || d.x != x || d.cell != s.cells)
                    break;
            }
            // (Whole numbers close together are found by a table of ways, others by their hash: a few are compared as they are. For
            // strings the value is looked at once then, not at each of them.)
            const bool dense = !s.cells && std::int64_t(std::int32_t(most)) - std::int32_t(least) >= 0 && most - least < 4 * s.keys.size() + 8;
            if (s.keys.size() < (dense ? 5u : s.strings ? 3u : 8u))
                continue;
            for (std::uint64_t k : s.keys) {
                const std::uint32_t n = s.strings && isString(JSValue::raw(k)) ? asString(JSValue::raw(k))->length : 64;
                s.lengths = n < 64 && (s.lengths || k == s.keys[0]) ? s.lengths | std::uint64_t(1) << n : 0;
            }
            // (What several cases share, or others come to too, is reached by a block of the case's own.)
            for (std::size_t k = 0; k < to.size(); ++k)
                if (g.blocks[to[k]].preds.size() != 1)
                    to[k] = between(chain[k], to[k], order);
            if (g.blocks[rest].preds.size() != 1)
                rest = between(chain.back(), rest, order);
            GBlock& from = g.blocks[b];
            const Id t = from.code.back();
            from.code.pop_back();
            for (std::size_t k = 1; k < chain.size(); ++k) {
                GBlock& bl = g.blocks[chain[k]];
                for (std::size_t j = 0; j + 1 < bl.code.size(); ++j) {
                    g.nodes[bl.code[j]].block = b;
                    from.code.push_back(bl.code[j]);
                }
                g.nodes[bl.code.back()] = Node{};
                bl.code.clear(), bl.preds.clear(), bl.succs.clear();
                bl.gone = true;
            }
            from.code.push_back(t);
            to.push_back(rest);
            for (std::uint32_t w : to)
                g.blocks[w].preds[0] = b;
            from.succs = to;
            Node& n = g.nodes[t];
            const std::uint32_t bc = n.bc;
            n = Node{};
            n.op = NOp::Switch, n.block = b, n.bc = bc, n.in[0] = x, n.aux = std::uint32_t(g.switches.size());
            g.switches.push_back(std::move(s));
            any = true;
        }
        if (any) {
            if (order.size() > nb)
                arrange(order);
            shape();
            dead();
        }
    }

    static bool runs(const Node& n) { return runsCode(n.op); }
    void frame()
    {
        const std::uint32_t nb = std::uint32_t(g.blocks.size()), nr = g.code->nregs;
        // A value a loop does not change, stored in a slot nothing else in the loop writes: once, before it.
        for (std::uint32_t h = nb; h-- > 0;) {
            if (!g.blocks[h].header || g.blocks[h].gone)
                continue;
            const std::uint32_t pre = preheader(h);
            Map<std::uint32_t, Id> want;  // slot -> value (kNo: several)
            List<std::uint8_t> read(nr, 0);  // not `onlyScanned`
            List<std::pair<std::uint16_t, Id>> others;  // what may be written there besides
            std::uint32_t wiped = nr;
            for (std::uint32_t b = h; b < nb; ++b) {
                if (g.blocks[b].gone || !inLoop(b, h))
                    continue;
                for (Id v : g.blocks[b].code) {
                    const Node& n = g.nodes[v];
                    if (n.op == NOp::StFrame) {
                        read[n.aux] |= !n.cond;
                        auto [it, isNew] = want.emplace(n.aux, n.in[0]);
                        if (!isNew && it->second != n.in[0])
                            it->second = kNo;
                    } else if (runs(n)) {
                        const CallFrame& c = g.calls[n.aux];
                        wiped = std::min(wiped, c.wipes);
                        for (std::uint16_t r : c.writes)
                            want[r] = kNo;
                    } else if (writesFrame(n.op)) {
                        g.eachState(n, [&](std::uint16_t r, Id x) { if (r != kSlotReg) others.emplace_back(r, x); });
                    }
                }
            }
            for (const auto& [r, x] : others)
                if (auto it = want.find(r); it != want.end() && it->second != x)
                    it->second = kNo;
            List<Id> made;
            for (const auto& [r, v] : want) {
                if (v == kNo || r >= wiped || inLoop(g.nodes[v].block, h))
                    continue;
                const Id s = newNode(NOp::StFrame, pre, g.blocks[h].bc);
                g.nodes[s].aux = r;
                g.nodes[s].cond = !read[r];
                g.nodes[s].in[0] = v;
                made.push_back(s);
            }
            auto& code = g.blocks[pre].code;
            code.insert(code.end() - 1, made.begin(), made.end());
        }
        // What each slot holds: a value on every way (kNo: not known; kAll: no way here yet).
        constexpr Id kEvery = kNo - 1;
        List<List<Id>> out(nb, List<Id>(nr, kEvery));
        List<Id> heldNow(nr);
        auto start = [&](std::uint32_t b) {
            if (b == 0) {
                std::fill(heldNow.begin(), heldNow.end(), kNo);
                return;
            }
            std::fill(heldNow.begin(), heldNow.end(), kEvery);
            for (std::uint32_t p : g.blocks[b].preds)
                for (std::uint32_t r = 0; r < nr; ++r)
                    heldNow[r] = heldNow[r] == kEvery ? out[p][r] : out[p][r] == kEvery || out[p][r] == heldNow[r] ? heldNow[r] : kNo;
        };
        auto step = [&](const Node& n, Id v) {
            if (n.op == NOp::StFrame) {
                heldNow[n.aux] = n.in[0];
            } else if (n.op == NOp::LdFrame || n.op == NOp::Param) {
                heldNow[n.aux] = v;
            } else if (runs(n)) {
                const CallFrame& c = g.calls[n.aux];
                for (std::uint32_t r = c.wipes; r < nr; ++r)
                    heldNow[r] = kNo;
                for (std::uint16_t r : c.writes)
                    heldNow[r] = kNo;
            } else if (writesFrame(n.op)) {
                g.eachState(n, [&](std::uint16_t r, Id x) {
                    if (r != kSlotReg && heldNow[r] != x)
                        heldNow[r] = kNo;
                });
            }
        };
        Due due(nb);
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t b = 0; b < nb; ++b) {
                if (g.blocks[b].gone || !due.walk(b, g.blocks[b].preds))
                    continue;
                start(b);
                for (Id v : g.blocks[b].code)
                    step(g.nodes[v], v);
                if (heldNow != out[b]) {
                    out[b] = heldNow;
                    due.changed(b);
                    changed = true;
                }
            }
        }
        HashMap<std::uint64_t, std::uint8_t> read;  // what one left may be in the place of, that is not `onlyScanned`: slot and value
        for (std::uint32_t b = 0; b < nb; ++b) {
            if (g.blocks[b].gone)
                continue;
            start(b);
            for (Id v : g.blocks[b].code) {
                Node& n = g.nodes[v];
                if (n.op == NOp::StFrame && heldNow[n.aux] == n.in[0]) {
                    n.op = NOp::Dead;
                    if (!n.cond)
                        read[std::uint64_t(n.aux) << 32 | n.in[0]] = 1;
                    continue;
                }
                step(n, v);
            }
        }
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (Node& n = g.nodes[v]; onlyScanned(n) && read.count(std::uint64_t(n.aux) << 32 | n.in[0]))
                    n.cond = 0;
        // Stores no call reads.
        List<List<std::uint8_t>> need(nb, List<std::uint8_t>(nr, 0));
        List<std::uint8_t> now(nr);
        Due again(nb);
        for (int round = 0; round < 2; ++round)
            for (bool changed = true; changed;) {
                changed = false;
                for (std::uint32_t b = nb; b-- > 0;) {
                    if (g.blocks[b].gone || (!again.walk(b, g.blocks[b].succs) && round == 0))
                        continue;
                    std::fill(now.begin(), now.end(), 0);
                    for (std::uint32_t s : g.blocks[b].succs)
                        for (std::uint32_t r = 0; r < nr; ++r)
                            now[r] |= need[s][r];
                    for (std::size_t k = g.blocks[b].code.size(); k-- > 0;) {
                        Node& n = g.nodes[g.blocks[b].code[k]];
                        if (n.op == NOp::StFrame) {
                            if (round == 1 && !now[n.aux])
                                n.op = NOp::Dead;
                            now[n.aux] = 0;
                        } else if (n.op == NOp::LdFrame || n.op == NOp::Param) {
                            now[n.aux] = 1;
                        } else if (runs(n)) {
                            const CallFrame& c = g.calls[n.aux];
                            for (std::uint16_t r : c.writes)
                                now[r] = 0;
                            for (std::uint16_t r : c.reads)
                                now[r] = 1;
                        }
                    }
                    if (now != need[b]) {
                        need[b] = now;
                        again.changed(b);
                        changed = round == 0;
                    }
                }
            }
        settle();
        dead();
    }
};

}  // namespace

const char* verify(const Graph& g)
{
    static thread_local char why[160];
    auto dominates = [&](std::uint32_t a, std::uint32_t b) {
        while (b != kNo && b > a)
            b = g.blocks[b].idom;
        return a == b;
    };
    List<std::uint32_t> placed(g.nodes.size(), kNo);
    for (std::uint32_t b = 0; b < g.blocks.size(); ++b)
        for (std::uint32_t k = 0; k < g.blocks[b].code.size(); ++k)
            placed[g.blocks[b].code[k]] = k;
    for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
        const GBlock& bl = g.blocks[b];
        if (bl.gone)
            continue;
        if (bl.code.empty() || !(g.flags(bl.code.back()) & nf::Term)) {
            std::snprintf(why, sizeof why, "block %u has no end", b);
            return why;
        }
        for (std::uint32_t k = 0; k < bl.code.size(); ++k) {
            const Id v = bl.code[k];
            const Node& n = g.nodes[v];
            const char* bad = nullptr;
            Id which = kNo;
            auto check = [&](Id x, std::uint32_t at, std::uint32_t place) {
                const Node& d = g.nodes[x];
                if (d.op == NOp::Dead || placed[x] == kNo)
                    bad = "uses what is gone", which = x;
                else if (d.block == at ? placed[x] >= place : !dominates(d.block, at))
                    bad = "uses what is not there yet", which = x;
            };
            if (n.block != b)
                bad = "is in another block";
            if (n.op == NOp::UnboxNum && g.nodes[n.in[0]].rep == Rep::F64)
                bad = "unboxes a double", which = n.in[0];
            if (n.state != kNo) {
                const State& st = g.states[n.state];
                for (std::uint32_t j = st.made; j < st.made + st.makes; ++j)
                    if (const Unmade& u = g.unmade[j]; u.first + u.count > st.count)
                        bad = "makes an object of what is not in its state";
            }
            if (n.op == NOp::Phi) {
                if (g.lists[n.ext].size() != bl.preds.size())
                    bad = "has another number of inputs than ways";
                else
                    for (std::size_t p = 0; p < bl.preds.size(); ++p) {
                        check(g.lists[n.ext][p], bl.preds[p], kNo);
                        if (g.nodes[g.lists[n.ext][p]].rep != n.rep)
                            bad = "has an input held otherwise";
                    }
            } else {
                g.eachIn(n, [&](Id x) { check(x, b, k); });
                g.eachState(n, [&](std::uint16_t, Id x) { check(x, b, k); });
            }
            if (bad) {
                std::snprintf(why, sizeof why, "v%u (%s) in B%u %s (v%u)", v, kOps[int(n.op)].name, b, bad, which);
                return why;
            }
        }
    }
    return nullptr;
}

/// Which doubles may be a NaN of another kind than the canonical one: those a typed array gave, and what is made of them. The NaN
/// x86-64 makes of numbers is another: there it is what is computed, all but those that are a number for sure or come boxed.
static void oddNaNs(Graph& g)
{
#if defined(__x86_64__)
    const auto made = [&g](Id v, const Node& n) {
        return n.op != NOp::KF64 && n.op != NOp::I2F && n.op != NOp::U2F && n.op != NOp::UnboxNum && n.op != NOp::Phi && !(g.flags(v) & nf::Load);
    };
#else
    const auto made = [](Id, const Node&) { return false; };
#endif
    List<char> odd(g.nodes.size(), 0);
    auto each = [&](auto f) {
        for (const GBlock& b : g.blocks)
            if (!b.gone)
                for (Id v : b.code)
                    f(v, g.nodes[v]);
    };
    bool any = false;
    each([&](Id v, const Node& n) {
        if (n.rep == Rep::F64 && ((n.flag & kFDirty) || made(v, n)))
            any = true, odd[v] = 1;
    });
    for (bool more = any; more;) {
        more = false;
        each([&](Id v, const Node& n) {
            if (n.rep != Rep::F64 || odd[v] || (g.flags(v) & nf::Load) || n.op == NOp::UnboxNum)
                return;
            g.eachIn(n, [&](Id x) {
                if (g.nodes[x].rep == Rep::F64 && odd[x])
                    more = true, odd[v] = 1;
            });
        });
    }
    each([&](Id, const Node& c) {
        Node& n = const_cast<Node&>(c);
        const Id x = n.op == NOp::BoxF64 ? n.in[0] : n.op == NOp::StElemF || (n.op == NOp::PutElem && g.nodes[n.in[2]].rep == Rep::F64) ? n.in[2] : kNo;
        if (x != kNo)
            n.flag = std::uint8_t(odd[x] ? n.flag | kFDirty : n.flag & ~kFDirty);
    });
}

/// A double goes between memory and the registers of doubles without a way through the others: such a move takes as long there as
/// six additions. What a load gives becomes `Rep::Raw` when its block does nothing with it but take it for a number, with nothing in
/// between that may collect garbage (a cell in that form is known to nobody); a store takes the double itself.
static void floats(Graph& g)
{
    List<std::uint32_t> uses(g.nodes.size(), 0);  // but for those of states
    for (const GBlock& b : g.blocks)
        for (Id v : b.code)
            g.eachIn(g.nodes[v], [&](Id x) { ++uses[x]; });
    Id off = kNo;
    auto offset = [&] {
        if (off == kNo) {
            Node n;
            n.op = NOp::KF64;
            n.rep = Rep::F64;
            n.type = ty::Num;
            n.imm = kDoubleOffset;
            off = Id(g.nodes.size());
            g.nodes.push_back(n);
        }
        return off;
    };
    struct Open { Id load; std::uint32_t seen; };
    List<Open> open;
    List<Id> to(g.nodes.size(), kNo);  // of a boxed double no node wants: the double
    bool boxes = false;
    for (GBlock& b : g.blocks) {
        open.clear();
        for (Id v : b.code) {
            const NOp op = g.nodes[v].op;
            if (op == NOp::LdSlot || op == NOp::LdElem || op == NOp::LdBox || op == NOp::LdFrame) {
                open.push_back({v, 0});
                continue;
            }
            if (op == NOp::UnboxNum || op == NOp::CkNotBits) {
                const Id x = g.nodes[v].in[0];
                const auto o = std::find_if(open.begin(), open.end(), [&](const Open& p) { return p.load == x; });
                if (o != open.end() && ++o->seen == uses[x] && op == NOp::UnboxNum) {
                    const Id k = offset();
                    g.nodes[x].rep = Rep::Raw;
                    g.nodes[x].in[2] = k;
                }
            } else if (op == NOp::StSlot || op == NOp::StBox || op == NOp::StFrame) {
                const int at = op == NOp::StFrame ? 0 : 1;
                const Id x = g.nodes[v].in[at];
                if (g.nodes[x].op == NOp::BoxF64 && !(g.nodes[x].flag & (kFDirty | kFWhole))) {
                    const Id k = offset();
                    g.nodes[v].in[at] = g.nodes[x].in[0];
                    g.nodes[v].in[at + 1] = k;
                    if (!--uses[x])
                        to[x] = g.nodes[x].in[0], boxes = true;
                }
            }
            // (A C function in line may make a string; those of doubles alone make nothing.)
            if ((g.flags(v) & (nf::Call | nf::Cold | nf::JsCall)) || ((g.flags(v) & nf::CCall) && op != NOp::CallF1 && op != NOp::CallF2 && op != NOp::ModF))
                open.clear();
        }
    }
    if (off == kNo)
        return;
    g.blocks[0].code.insert(g.blocks[0].code.end() - 1, off);
    if (!boxes)
        return;
    for (auto& r : g.regs)
        if (!unmade(r.second) && r.second != kNo && to[r.second] != kNo)
            r.second = to[r.second];
    for (GBlock& b : g.blocks)
        b.code.erase(std::remove_if(b.code.begin(), b.code.end(), [&](Id v) { return v < to.size() && to[v] != kNo; }), b.code.end());
}

/// `text.match(/re/g)` of which the code only asks whether there is a match and how many: the call gives the number, and no
/// list is made. (`imm` of the call: the entry that counts.)
static void matchCounts(Graph& g)
{
    List<Id> calls;
    for (const GBlock& b : g.blocks)
        for (Id v : b.code)
            if (!b.gone && g.nodes[v].op == NOp::CallC && g.nodes[v].imm)
                calls.push_back(v);
    for (Id v : calls) {
        List<Id> users;
        bool only = true;
        const auto isLength = [&](const Node& n) { return n.op == NOp::LdLenAny && n.in[0] == v && g.nodes[n.in[1]].op == NOp::Proof; };
        for (const GBlock& b : g.blocks) {
            if (b.gone)
                continue;
            if (b.state != kNo)
                for (std::uint32_t k = g.states[b.state].first, e = k + g.states[b.state].count; k < e; ++k)
                    only = only && g.regs[k].second != v;
            for (Id x : b.code) {
                const Node& n = g.nodes[x];
                bool used = false, held = false;
                g.eachIn(n, [&](Id i) { used = used || i == v; });
                g.eachState(n, [&](std::uint16_t, Id i) { held = held || i == v; });
                if (used && (n.op == NOp::Truth || isLength(n)))
                    users.push_back(x);
                else
                    only = only && !used && (!held || x == v);
            }
        }
        if (!only)
            continue;
        Node& call = g.nodes[v];
        const CCallee counts{call.imm, g.callees[call.aux].args};
        call.aux = std::uint32_t(g.callees.size());
        g.callees.push_back(counts);
        call.type = ty::Int;
        for (Id x : users) {
            Node& n = g.nodes[x];
            if (n.op == NOp::Truth) {
                n.aux = ty::Int;
            } else {
                n.op = NOp::UntagI32;
                n.in[1] = kNo;
                n.state = kNo;
            }
        }
    }
}

void optimize(Graph& g, const std::vector<std::uint8_t>& notes)
{
    Pass p{g, notes, {}};
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const char* const off = std::getenv("GRAPH_OFF");  // letters of passes left out
    auto on = [&](char c) { return !off || !std::strchr(off, c); };
    static const bool check = std::getenv("GRAPH_CHECK") != nullptr;
    auto checked = [&](const char* pass) {
        if (const char* bad = check ? verify(g) : nullptr) {
            std::fprintf(stderr, "graph: after %s: %s\n%s", pass, bad, g.dump().c_str());
            std::abort();
        }
    };
#else
    auto on = [](char) { return true; };
    auto checked = [](const char*) {};
#endif
    p.settle();
    p.shape();
    p.phis();
    p.dead();
    checked("build");
    if (on('b'))
        p.builders();
    checked("builders");
    // (A third round finds next to nothing, nor do the kinds in the second: a tenth of what a compile takes.)
    bool over = false;
    for (int round = 0; round < 2; ++round) {
        p.types();
        if (on('v'))
            p.values();
        checked("values");
        if (on('A') && p.boxes()) {
            checked("boxes");
            p.types();
            p.values();
            checked("values after boxes");
        }
        // (The second time for the indexes that a length decides.)
        bool lits = false;
        for (int k = 0; k < 6 && on('p') && p.literals(); ++k) {
            lits = true;
            checked("literals");
            p.types();
            p.values();
            checked("values after literals");
        }
        const bool more = on('k') && round == 0 && p.kinds();
        checked("shapes known");
        const bool found = on('m') && p.memory();
        checked("memory");
        if (round == 0 && (found || more)) {
            p.compact();
            checked("compact");
        }
        // (Between the rounds: what they leave to find is what the second is for.)
        const bool shorter = round == 0 && on('j') && p.shortcuts();
        checked("shortcuts");
        const bool joined = round == 0 && on('O') && p.joinedObjects();
        if (joined)
            p.settle();
        checked("joined objects");
        const bool late = round == 0 && on('z') && p.lateObjects();
        checked("late objects");
        const bool puts = round == 0 && on('g') && p.storesOver();
        over = over || puts;
        checked("stores over");
        if (!found && !more && !shorter && !joined && !late && !puts && !lits)
            break;
    }
    for (Node& n : g.nodes)
        if (n.op == NOp::StLit)
            n.in[2] = kNo;  // (what `literals` has not used)
    if (on('w')) {
        p.wholeSums();
        checked("whole sums");
    }
    if (on('t'))
        lowSums(g);
    if (on('x') && nearIndexes(g)) {
        p.settle();
        checked("near indexes");
    }
    if (on('r')) {
        p.narrow();
        checked("ranges");
    }
    // (Before what a loop makes every time is taken out of the loop around it. That one, which has none in it then, may be next.)
    for (int round = 0; round < 3 && on('n') && p.unrollWhole(); ++round) {
        checked("whole loops");
        p.types();
        p.values();
        checked("values after whole loops");
        if (on('m') && p.memory())
            p.values();
        if (on('r'))
            p.narrow();
        p.values();
        checked("ranges after whole loops");
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool early = std::getenv("GRAPH_EARLY") != nullptr;
    p.early_ = early;
#endif
    if (on('h')) {
        p.hoist();
        checked("hoist");
        // (What one loop's checks were in the way of is seen once they are out of it.)
        for (int round = 0; round < 3 && on('u') && p.unswitch(); ++round) {
            checked("unswitch");
            p.types();
            if (on('v'))
                p.values();
            if (on('k'))
                p.kinds();
            if (on('m'))
                p.memory();
            checked("values after unswitch");
            p.hoist();
            checked("hoist after unswitch");
        }
        if (on('y'))
            p.carry();
        p.types();
        if (on('v'))
            p.values();
        checked("values after hoist");
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (early) {
            p.early();
            checked("early");
        }
#endif
        if (on('m') && p.memory())
            p.values();
        checked("memory after hoist");
        if (over && on('r')) {
            // (The length a loop goes to is seen to be that of the array it reads only now that its stores leave it.)
            p.narrow();
            p.values();
            checked("ranges after hoist");
        }
    }
    if (on('n') && p.unroll()) {
        checked("unroll");
        p.types();
        p.values();
        checked("values after unroll");
        if (on('m') && p.memory())
            p.values();
        if (on('r'))
            p.narrow();
        p.values();
        checked("ranges after unroll");
    }
    if (on('d')) {
        p.unboxedAround();
        checked("numbers around loops");
    }
    matchCounts(g);
    checked("counts of matches");
    p.sliceTests();
    checked("tests of parts");
    p.dead();
    if (on('e')) {
        p.births();
        checked("births");
    }
    if (on('f'))
        p.frame();
    checked("frame");
    if (on('o'))
        p.objects();
    // (Arrays that were in objects made nowhere now.)
    while (on('p') && p.literals()) {
        checked("literals after objects");
        p.types();
        p.values();
        checked("values after objects");
    }
    p.arrays();
    if (on('o'))
        p.closures();
    checked("objects");
    p.stores();
    p.dead();
    if (on('a')) {
        p.holes();
        checked("holes");
    }
    if (on('d')) {
        p.doublesAround();
        checked("doubles around loops");
        p.wordsAround();
        checked("words around loops");
    }
    p.sliceAppends();
    checked("parts appended");
    p.holeTests();
    checked("tests of holes");
    p.functionTests();
    checked("function tests");
    p.signs();
    checked("signs");
    if (on('C')) {
        p.negations();
        p.choices();
    }
    checked("choices");
    if (on('x')) {
        addresses(g);
        checked("addresses");
    }
    if (on('q')) {
        orderSums(g, notes);
        checked("sums");
    }
    if (on('t')) {
        lateSums(g, p.held_);
        checked("sums of ways out");
    }
    for (Node& n : g.nodes)
        if (n.op == NOp::StElemN)
            n.ext = kNo;  // (nothing asks any more what it leaves alone)
    p.fuse();
    checked("fuse");
    if (on('i')) {
        p.combine();
        checked("combine");
    }
    if (on('c')) {
        p.recurrences();
        checked("recurrences");
    }
    if (on('s')) {
        p.switches();
        checked("switches");
    }
    oddNaNs(g);
    if (on('l')) {
        floats(g);
        checked("floats");
    }
    p.pushes();
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("ESC")) {
        for (const GBlock& b : g.blocks)
            for (Id v : b.code)
                if (g.nodes[v].op == NOp::NewObj || g.nodes[v].op == NOp::NewArr || g.nodes[v].op == NOp::NewBox || g.nodes[v].op == NOp::NewClos) {
                    std::map<std::string, int> uses;
                    for (const GBlock& c : g.blocks)
                        for (Id w : c.code) {
                            const Node& n = g.nodes[w];
                            for (int k = 0; k < 4; ++k)
                                if (n.in[k] == v)
                                    ++uses[std::string(kOps[int(n.op)].name) + (n.op == NOp::Generic ? ":" + std::to_string(n.bc) : "") + (k ? "." + std::to_string(k) : "")];
                            if (n.ext != kNo)
                                for (Id x : g.lists[n.ext])
                                    if (x == v)
                                        ++uses[std::string(kOps[int(n.op)].name) + ".l"];
                            g.eachState(n, [&](std::uint16_t, Id x) { if (x == v) ++uses["state"]; });
                        }
                    std::string t;
                    for (auto& [k, c] : uses) t += " " + k + "x" + std::to_string(c);
                    std::fprintf(stderr, "ESC %s @%u%s\n", kOps[int(g.nodes[v].op)].name, g.nodes[v].bc, t.c_str());
                }
    }
#endif
}

void prepare(Graph& g)
{
    List<Id> is(g.nodes.size(), kNo);
    for (GBlock& b : g.blocks) {
        if (b.gone)
            continue;
        std::size_t keep = 0;
        for (Id v : b.code) {
            Node& n = g.nodes[v];
            if (n.op == NOp::UntagI32) {
                is[v] = n.in[0];
                n.op = NOp::Dead;
                continue;
            }
            if (n.op == NOp::UnboxI32) {
                is[v] = n.in[0];
                n.op = NOp::CkInt;
                n.rep = Rep::None;
            }
            b.code[keep++] = v;
        }
        b.code.resize(keep);
        std::stable_partition(b.code.begin(), b.code.end(), [&](Id v) { return g.nodes[v].op == NOp::Phi; });
    }
    auto real = [&](Id v) {
        while (v != kNo && is[v] != kNo)
            v = is[v];
        return v;
    };
    for (GBlock& b : g.blocks) {
        if (b.gone)
            continue;
        for (Id v : b.code) {
            Node& n = g.nodes[v];
            for (std::size_t k = 0; k < 4; ++k)
                if (n.in[k] != kNo && is[n.in[k]] != kNo) {
                    // (Named for the order alone: nothing to hold a register for.)
                    n.in[k] = real(n.in[k]);
                }
            if (n.ext != kNo)
                for (Id& x : g.lists[n.ext])
                    x = real(x);
        }
    }
    for (auto& r : g.regs)
        if (!unmade(r.second)) {
            r.second = real(r.second);
            if (r.second != kNo && g.nodes[r.second].op == NOp::Sum)
                for (Id& x : g.lists[g.nodes[r.second].ext])
                    x = real(x);
        }
    auto& c = g.blocks[0].code;
    std::stable_partition(c.begin(), c.end(), [&](Id v) { return g.nodes[v].op == NOp::Param; });
}

}  // namespace graph
}  // namespace vm
}  // namespace internal
}  // namespace script
