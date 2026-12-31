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

}  // namespace ssa
}  // namespace vm
}  // namespace internal
}  // namespace script
