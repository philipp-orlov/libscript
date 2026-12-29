// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Calls of other functions run in place. A function that has turned hot gets a copy of its block in which a `Call` whose
// callee the baseline code saw (the uid in `callProf`) is followed by that callee's own instructions, behind a guard
// (`JNotCode`) that the register holds a function of that code; when it does not, the call is made as before. The callee's
// registers sit where its frame would have put them (`this` right after the callee's register, then the arguments), its
// constants and names are added to the copy's, and what the baseline code learned about each of its instructions comes
// along, so the optimizing compiler sees one body with the profile of both. The interpreter and both compilers see an
// ordinary block.

#include "graph.hpp"
#include "opt_analysis.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/census.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/vm.hpp"
#include "ssa.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <unordered_set>
#include <vector>

namespace script {
namespace internal {
namespace vm {

namespace {

constexpr std::uint32_t kMergeMaxCallee = 80;
constexpr std::uint32_t kMergeMaxAdded = 600;
constexpr std::uint32_t kMergeMaxLoop = 160;  ///< the loop of an array method (`arrayLoopAt`), whether it has run yet or not
constexpr unsigned kMergeMaxSites = 8;
constexpr unsigned kMergeMaxLevels = 3;  ///< with the SSA tier: calls in functions run in place, run in place
constexpr std::size_t kMergeMaxTotal = 1500;
constexpr std::uint32_t kMergeMaxLooping = 1000;
constexpr std::uint32_t kMergeTinyCallee = 28;    ///< with the SSA tier: a callee this small is taken in at more sites
constexpr unsigned kMergeMaxTinySites = 64;
constexpr std::uint32_t kMergeMaxTinyAdded = 2000;
constexpr std::size_t kMergeMaxTotalSsa = 8000;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
/// The callees `T2INL` has named as too large (debug builds only).
std::unordered_set<std::uint64_t>& refusedNoted()
{
    static std::unordered_set<std::uint64_t> s;
    return s;
}
#endif
constexpr std::uint32_t kMergeMaxStep = 200;  ///< a generator's step taken in by the loop that steps it (`stepMergeable`)
constexpr std::size_t kMergeMaxStepped = 200;  ///< a block that takes steps in (each loop of theirs is there twice)
constexpr std::uint32_t kMergeMaxListed = 8;  ///< parameters of a callee run in place of `f(...list)` or `f.apply(t, list)`

/// What instruction `j` reads and writes; those of a derived class's constructor only the graph's builder knows.
opt::Effects effectsIn(const CodeBlock& c, std::uint32_t j)
{
    opt::Effects e = opt::effectsOf(c, j);
    return e.ok ? e : ssa::effects(c, j);
}
/// Whether instruction `j` writes register `reg`.
bool writesIn(const CodeBlock& c, std::uint32_t j, unsigned reg)
{
    if (!(opt::opRegsOf(c, j) & opt::kListed))
        return opt::writesReg(c, j, reg);
    const opt::Effects e = effectsIn(c, j);
    return std::find(e.wr.begin(), e.wr.end(), std::uint16_t(reg)) != e.wr.end();
}

/// The instructions a callee run in place may hold: none looks at the frame beyond its registers (the closures and the home
/// object are the callee's own, which the copy has no way to name; `needsSelf` has those that take the function itself).
bool mergeOp(Op op)
{
    switch (op) {
    case Op::Nop: case Op::Cache: case Op::Mov: case Op::LoadK: case Op::LoadInt: case Op::LoadUndef: case Op::LoadNull:
    case Op::LoadTrue: case Op::LoadFalse: case Op::LoadHole: case Op::LoadUninit: case Op::CheckInit: case Op::GetGlobal:
    case Op::GetGlobalOrUndef: case Op::PutGlobal:
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::Exp: case Op::BitAnd: case Op::BitOr:
    case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr: case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge:
    case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe: case Op::In: case Op::InstanceOf:
    case Op::AddI: case Op::SubI: case Op::MulI: case Op::ModI: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI:
    case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::Neg: case Op::ToNumber: case Op::ToNumeric: case Op::ToString:
    case Op::ToConcat: case Op::StrCat: case Op::AppendAll:
    case Op::Not: case Op::BitNot: case Op::TypeOf: case Op::Inc: case Op::Dec: case Op::Append: case Op::Unshare:
    case Op::Jmp: case Op::JTrue: case Op::JFalse: case Op::JNullish: case Op::JNotNullish: case Op::JUndefined:
    case Op::JNotUndefined: case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe:
    case Op::JNotGt: case Op::JNotGe: case Op::JStrictNe: case Op::JStrictEq: case Op::JEq: case Op::JNe: case Op::JLtI: case Op::JLeI: case Op::JGtI:
    case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI: case Op::JNotGeI: case Op::JStrictNeI:
    case Op::JStrictEqI: case Op::JNotCode: case Op::JNotArrayIter:
    case Op::GetProp: case Op::PutProp: case Op::GetElem: case Op::PutElem: case Op::NewObject: case Op::NewArray:
    case Op::ArrayPush: case Op::InitProp: case Op::InitElem: case Op::Call: case Op::New: case Op::Ret: case Op::Throw:
    case Op::NewBox: case Op::GetBox: case Op::PutBox: case Op::Closure: case Op::FnBox:
    case Op::ProxyPart: case Op::TrapResult: case Op::ReflectRead: case Op::JHole: case Op::ArgCount: case Op::NewTarget: case Op::JNotGetter: case Op::JNotSetter: case Op::NewThis:
    // (What a derived class's constructor leaves in a copy that runs it in place.)
    case Op::GetSuperCtorOf: case Op::SetNewTarget: case Op::SuperCall: case Op::FreshThisIfBound: case Op::CheckBound:
    case Op::KeysOf: case Op::ForInHas: case Op::SpreadObj: case Op::SpreadArr: case Op::DelProp: case Op::DelElem:
    case Op::NewRegExp: case Op::SharedRegExp:
    case Op::CheckUnbound: case Op::CheckDerivedRet:
        return true;
    default:
        return false;
    }
}

/// What takes the function itself: its upvalues' boxes and the function are constants of the copy, whose guard then tests
/// for that function. Only where there is one function of the code.
bool needsSelf(Op op)
{
    return op == Op::GetUpval || op == Op::PutUpval || op == Op::LoadCallee;
}

/// What walks something iterable: a `for...of`, an array pattern.
bool iterOp(Op op)
{
    switch (op) {
    case Op::IterInit: case Op::IterNext: case Op::JNotPairs: case Op::IterPair: case Op::IterClose: case Op::JNotScriptFn:
    case Op::JNotPlainIter: case Op::CheckObject: case Op::IterBegin: case Op::GetIteratorObj:
        return true;
    default:
        return false;
    }
}

/// What a step (`stepBlock`) or a start (`startBlock`) has besides what `mergeOp` lets through.
bool stepOp(Op op)
{
    switch (op) {
    case Op::GenAt: case Op::GenGet: case Op::GenPut: case Op::GenRun: case Op::GenStop: case Op::GenRaw: case Op::GenEnd:
    case Op::GenFn: case Op::GenStep: case Op::JNotAwaited: case Op::AwaitVal: case Op::JNotGen: case Op::CallSpread: case Op::CopyBox: case Op::GenNew: case Op::AsyncStop: case Op::AsyncRet:
    case Op::AsyncFail: case Op::AsyncEnter: case Op::AsyncLeave: case Op::AsyncIterInit:
    case Op::AsyncGenNext:
        return true;
    default:
        return iterOp(op);
    }
}

/// Whether `C` is what a call of a generator or an async function runs (`startBlock`).
bool startsOther(const CodeBlock* C) { return C->gen && C->gen->starts; }

/// Whether `C`, the step of a generator (`stepBlock`), may run in place where a `for...of` or a `yield*` steps it: as `mergeOp`, with
/// what a step has and with its handlers, which the copy keeps.
bool stepMergeable(const CodeBlock* C)
{
    if ((C->flags & CodeBlock::kLazy) || !C->gen || !C->gen->of || C->code.size() > kMergeMaxStep || C->lines.size() != C->code.size() || C->nregs > 250)
        return false;
    for (std::uint32_t j = 0; j < C->code.size(); j = opt::nextOf(*C, j)) {
        const Op op = C->code[j].opcode();
        if (mergeOp(op) || needsSelf(op)) {
            if (op == Op::Closure && closureFn(C->code[j]) < 0)
                for (const UpvalDesc& d : C->children[C->code[j].b]->upvals)
                    if (!d.fromParentLocal)
                        return false;
            continue;
        }
        if (!stepOp(op))
            return false;
    }
    return true;
}

/// The share of `C` that runs, as far as its profile tells (with the SSA tier): its size scaled by how many of its
/// instructions that make a value have run. A large function whose calls take a short path (a check, then the common case)
/// counts as that short path, up to `kMergeMaxRunScale` times the limit; the copy takes the whole function, cold parts
/// included, and the budget of the caller counts all of it.
constexpr std::uint32_t kMergeMaxRunScale = 4;
std::uint32_t runSize(const CodeBlock* C)
{
    const std::uint32_t n = std::uint32_t(C->code.size());
    if (n <= kMergeMaxCallee || n > kMergeMaxCallee * kMergeMaxRunScale || ssaTierMode() < 2 || C->prof.size() < n)
        return n;
    std::uint32_t makers = 0, ran = 0;
    for (std::uint32_t q = 0; q < n; q = opt::nextOf(*C, q)) {
        const std::uint16_t regs = opt::opRegsOf(*C, q);
        if (regs & opt::kListed ? effectsIn(*C, q).wr.empty() : !(regs & opt::kWrites))
            continue;
        ++makers;
        ran += (C->prof[q] & 0x0B) ? 1u : 0u;
    }
    if (!makers || !ran)
        return n;  // nothing seen run: the profile does not tell
    return std::uint32_t((std::uint64_t(n) * ran + makers - 1) / makers);
}

/// Whether the register after `C`'s parameters holds the array of its rest parameter, made from the arguments past them,
/// and nothing else of its arguments is used.
bool restArray(const CodeBlock* C)
{
    return (C->flags & (CodeBlock::kNeedsArgs | CodeBlock::kRestOnly)) == (CodeBlock::kNeedsArgs | CodeBlock::kRestOnly);
}
/// Whether that register holds the function's `arguments` object instead: all its arguments (`captureArguments`).
bool argumentsObject(const CodeBlock* C)
{
    return (C->flags & (CodeBlock::kNeedsArgs | CodeBlock::kRestOnly)) == CodeBlock::kNeedsArgs;
}
/// Whether the arguments past `C`'s parameters have registers instead (`CodeBlock::kRestRegs`), to be handed on as they are: the
/// copy calls with as many as its call gave, with no test of their number (`JNotRest`).
bool restRegs(const CodeBlock* C)
{
    return (C->flags & CodeBlock::kRestRegs) != 0;
}
/// Whether a frame of `C` holds its arguments in one of these ways.
bool anyRest(const CodeBlock* C)
{
    return restArray(C) || argumentsObject(C) || restRegs(C);
}
/// Whether each `JNotRest` of `C` has its call right after it. (In a copy where such a call is run in place it has not, and
/// that code is for the count the test names.)
bool restCallsStand(const CodeBlock* C)
{
    for (std::uint32_t j = 0; j + 1 < C->code.size(); j = opt::nextOf(*C, j))
        if (const Op next = C->code[j + 1].opcode(); C->code[j].opcode() == Op::JNotRest && next != Op::Call && next != Op::New)
            return false;
    return true;
}
/// The instructions a copy of `C` adds, about: those that pass its arguments on by registers are left out of it.
std::uint32_t copySize(const CodeBlock* C)
{
    auto n = std::uint32_t(C->code.size());
    for (std::uint32_t j = 0; restRegs(C) && j < C->code.size(); j = opt::nextOf(*C, j))
        n -= C->code[j].opcode() == Op::JNotRest ? CodeBlock::kRestRoom + 4u : 0u;
    return n;
}
/// Whether the register that holds that array (`restArray`, `argumentsObject`) is read only for its `length` and its
/// elements (`a[i]`), and never written, in what `C` runs (`reached`): a copy then keeps the elements in registers of
/// their own and makes no array (`length` is their count; `a[i]` compares `i` with each position, and only another index
/// makes the array, to read it the usual way). Or it is handed on as it is, `f.apply(that, arguments)` and `f(...rest)`: the
/// copy calls `f` with those elements (`handsOn`).
bool pathAvoiding(const CodeBlock& c, std::int64_t from, std::uint32_t skip, std::uint32_t to, std::vector<std::uint8_t>& seen);
/// Whether instruction `m` of `C` puts that register, `R`, where the call right after it has its list.
bool handsOn(const CodeBlock& C, std::uint32_t m, std::uint16_t R)
{
    if (m + 1 >= C.code.size() || C.code[m].opcode() != Op::Mov || C.code[m].b != R)
        return false;
    const Ins& call = C.code[m + 1];
    return (call.opcode() == Op::Call && call.c == 2 && C.code[m].a == call.b + 3u) ||
           (call.opcode() == Op::CallSpread && call.c == 1 && C.code[m].a == call.b + 2u);
}
bool argsReadInPlace(VM& vm, const CodeBlock& C, const std::vector<bool>& reached, unsigned count)
{
    const auto R = std::uint16_t(1u + C.nparams);
    unsigned grown = 0;  // (each element read becomes 4 * count + 3 instructions: a bound, so the copy still fits)
    for (std::uint32_t m = 0; m < C.code.size(); m = opt::nextOf(C, m)) {
        if (m >= reached.size() || !reached[m])
            continue;
        const opt::Effects e = effectsIn(C, m);
        if (!e.ok)
            return false;
        if (std::find(e.wr.begin(), e.wr.end(), R) != e.wr.end())
            return false;
        if (std::find(e.rd.begin(), e.rd.end(), R) == e.rd.end())
            continue;
        const Ins& in = C.code[m];
        if (in.opcode() == Op::GetProp && in.b == R && in.a != R && in.c < C.atoms.size() && C.atoms[in.c] == vm.atoms.length &&
            opt::nextOf(C, m) == m + 2)
            continue;
        if (in.opcode() == Op::GetElem && in.b == R && in.a != R && in.c != R && opt::nextOf(C, m) == m + 1) {
            grown += 4 * count + 2;
            if (grown > 192)
                return false;
            continue;
        }
        if (handsOn(C, m, R)) {
            grown += 3 * count + 8;
            if (grown > 192)
                return false;
            for (std::uint32_t j = 0; j < C.code.size(); j = opt::nextOf(C, j))
                if (opt::jumpTarget(C, j) == std::int64_t(m + 1))
                    return false;
            continue;
        }
        return false;
    }
    return true;
}

/// Whether a register of [`lo`, `hi`) is read after the call at `k` of `c` before it is written again: a function run in
/// place there would have its registers over a value still wanted (the arguments one run in place around it keeps in
/// registers past its own, `argsReadInPlace`).
/// `live`: of `c`, for all the calls asked about.
struct LiveRegs
{
    std::vector<std::uint64_t> before;  ///< `opt::liveBefore`
    std::size_t words = 0;
    int known = 0;  ///< -1: it does not know these instructions
};
bool readAfterCall(const CodeBlock& c, std::uint32_t k, unsigned lo, unsigned hi, LiveRegs& live)
{
    if (lo >= c.nregs)
        return false;
    const std::uint32_t n = std::uint32_t(c.code.size());
    if (!live.known)
        live.known = opt::liveBefore(c, ssa::effects, live.before, live.words) ? 1 : -1;
    if (live.known > 0) {
        const auto read = [&](std::uint32_t at, int but) {
            for (unsigned r = lo; at < n && r < hi && r < c.nregs; ++r)
                if (int(r) != but && (live.before[live.words * at + r / 64] >> (r % 64) & 1))
                    return true;
            return false;
        };
        return read(opt::nextOf(c, k), -1) || std::any_of(c.handlers.begin(), c.handlers.end(), [&](const Handler& h) {
            return k >= h.start && k < h.end && read(h.target, int(h.reg));  // (the handler's register is written on the way there)
        });
    }
    std::vector<std::uint8_t> seen(n, 0);
    std::vector<std::uint32_t> work;
    std::vector<std::uint16_t> wanted;
    auto walk = [&](int reg) {
        // (With `reg` negative: every instruction after the call, and the registers of the range they read. Otherwise
        // whether one that reads `reg` is reached with none that writes it passed.)
        std::fill(seen.begin(), seen.end(), 0);
        work.clear();
        auto push = [&](std::int64_t t) {
            if (t >= 0 && t < std::int64_t(n) && !seen[std::size_t(t)]) {
                seen[std::size_t(t)] = 1;
                work.push_back(std::uint32_t(t));
            }
        };
        auto after = [&](std::uint32_t j) {
            if (c.code[j].opcode() != Op::Jmp)
                push(opt::nextOf(c, j));
            push(opt::jumpTarget(c, j));
            for (const Handler& h : c.handlers)
                if (j >= h.start && j < h.end && int(h.reg) != reg)  // (the handler's register is written on the way there)
                    push(h.target);
        };
        after(k);
        while (!work.empty()) {
            const std::uint32_t j = work.back();
            work.pop_back();
            const opt::Effects e = ssa::effects(c, j);
            if (!e.ok)
                return true;
            if (reg < 0) {
                for (std::uint16_t r : e.rd)
                    if (r >= lo && r < hi && std::find(wanted.begin(), wanted.end(), r) == wanted.end())
                        wanted.push_back(r);
            } else {
                if (std::find(e.rd.begin(), e.rd.end(), std::uint16_t(reg)) != e.rd.end())
                    return true;
                if (std::find(e.wr.begin(), e.wr.end(), std::uint16_t(reg)) != e.wr.end())
                    continue;
            }
            after(j);
        }
        return false;
    };
    if (walk(-1))
        return true;
    for (std::uint16_t r : wanted)
        if (walk(r))
            return true;
    return false;
}

/// Whether the return at `j` of a constructor gives the object `new` made: it returns `this`, or undefined just loaded (and
/// nothing jumps in between). A constructor that may return something else is not run in place of a `New`.
bool newResultIsThis(const CodeBlock& C, std::uint32_t j, const std::vector<bool>& into)
{
    const Ins& ret = C.code[j];
    if (ret.a == 0)
        return true;
    return j > 0 && !into[j] && C.code[j - 1].opcode() == Op::LoadUndef && C.code[j - 1].a == ret.a;
}

/// The same of a derived class's constructor, which tests what it returns before each `Ret`: undefined just loaded is all that
/// ever goes into the register it returns (`super()` answers the object `new` made, `superStands`).
bool derivedResultIsThis(const CodeBlock& C, std::uint32_t j, const std::vector<bool>& into)
{
    const std::uint16_t r = C.code[j].a;
    if (r == 0)
        return true;
    for (std::uint32_t k = 0; k < C.code.size(); k = opt::nextOf(C, k)) {
        if (!writesIn(C, k, r))
            continue;
        const Ins& in = C.code[k];
        if (in.opcode() != Op::LoadUndef &&
            !(in.opcode() == Op::Mov && k > 0 && !into[k] && C.code[k - 1].opcode() == Op::LoadUndef && C.code[k - 1].a == in.b))
            return false;
    }
    return true;
}

/// The function whose constructor `super(...)` in the derived class `f` runs, when a copy may run `f` in place of `new`: one of
/// script, or `Object` (which leaves the object as it is). Null for any other.
JSFunction* parentOf(VM& vm, JSFunction* f)
{
    JSObject* const p = f->proto(vm);
    if (!p || p->cls() != ObjClass::Function)
        return nullptr;
    auto* const s = static_cast<JSFunction*>(p);
    if (otherRealm(vm, s))
        return nullptr;
    if (s->flags & JSFunction::kNative)
        return s->rare() && s->rare()->native == objectCtorNative() ? s : nullptr;
    return s->code && s->code->constructor ? s : nullptr;
}

/// The field initialiser of the class `f`, fixed when the class was made, or undefined.
JSValue fieldInitOf(JSFunction* f)
{
    Rare* const r = f->rare();
    return r && isFunction(r->fieldInit) ? r->fieldInit : JSValue::undefined();
}

/// Whether `C` reads `new.target`, which a copy that runs a derived class's constructor in place writes (`SetNewTarget`).
bool readsNewTarget(const CodeBlock* C)
{
    return std::any_of(C->code.begin(), C->code.end(), [](const Ins& in) { return in.opcode() == Op::NewTarget; });
}
bool writesNewTarget(const CodeBlock* C)
{
    return std::any_of(C->code.begin(), C->code.end(), [](const Ins& in) { return in.opcode() == Op::SetNewTarget; });
}

/// A constructor whose body the optimizing tier runs in place of `new` itself (`ssaNewPlan`): it only stores arguments and
/// constants into `this` (after calling the class's field initialiser), by name or as `this.#x = v` (the private name
/// read from its variable right before). Merging it would make its stores the long way.
bool plainConstructor(const CodeBlock& C)
{
    int fieldInit = -1;  // the register of the field initialiser, whose call is the only one
    for (std::uint32_t j = 0; j < C.code.size(); j = opt::nextOf(C, j)) {
        const Ins& in = C.code[j];
        switch (in.opcode()) {
        case Op::FieldInit:
            fieldInit = in.a;
            break;
        case Op::Call:
            if (int(in.b) != fieldInit)
                return false;
            break;
        case Op::Nop: case Op::Cache: case Op::PutProp: case Op::LoadUndef: case Op::LoadInt: case Op::LoadK: case Op::LoadNull:
        case Op::LoadTrue: case Op::LoadFalse: case Op::Mov: case Op::Ret: case Op::JUndefined: case Op::DefPrivate:
            break;
        case Op::GetUpval: {
            const std::uint32_t k = opt::nextOf(C, j);
            if (!(C.flags & CodeBlock::kPrivate) || k >= C.code.size() || C.code[k].opcode() != Op::PutElem || C.code[k].a != 0 ||
                C.code[k].b != in.a)
                return false;
            j = k;  // (the store is passed over with the read)
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

/// Whether the function `C` may be run in place of a call with `argc` arguments. `extraArgs`: more arguments than `C` has
/// parameters are let through (a callback that gets the element, its index and the array and takes the element only; up to
/// 8 more at any call): they lie where the callee's other registers start, and it sets each of those before it reads it
/// (`readBeforeWritten` says which the copy must set first). A function whose only use of its arguments is a rest parameter (`kRestOnly`) takes
/// any number: the copy makes the array of those past its parameters (`restArray`), as its frame would have.
/// `upvals`: its variables are read and written through the boxes the caller's `Closure` took (`closureOf`), so a function
/// made anew for each call is run in place all the same; 2: through the function in the call's register (`FnBox`), so
/// one of several functions of the code is. `most`: the most instructions it may have, or have run. `self`: the function it is,
/// where that is known (the parent of a class). `fnThere`: the register before the callee's first has the function (`closureFn`).
bool mergeable(VM& vm, const CodeBlock* C, unsigned argc, bool extraArgs = false, bool forNew = false, int upvals = 0,
               std::uint32_t most = kMergeMaxCallee, JSFunction* self = nullptr, bool fnThere = false)
{
    if (C->flags & CodeBlock::kLazy)  // (a stub: it has its header only)
        return false;
    const std::uint32_t n = std::uint32_t(C->code.size());
    if (forNew && !C->constructor)
        return false;
    if (!self && C->made == 1 && C->only && C->only->code == C)
        self = C->only;
    const bool derived = forNew && (C->flags & CodeBlock::kDerived);
    if (derived && (!self || !parentOf(vm, self)))
        return false;
    if (derived && (C->flags & CodeBlock::kImplicit))  // (`implicitBody`)
        return argc <= 16 && C->lines.size() == n && !JSFunction::outOfLine(C->upvals.size()) && !(parentOf(vm, self)->flags & JSFunction::kNative);
    const bool rest = anyRest(C);
    extraArgs = extraArgs || rest || argc <= C->nparams + 8u;
    // (One with a loop of an iterator or a handler counts whole, and may have half as much again.)
    const bool small = copySize(C) <= most + most / 2;
    if (!n || (copySize(C) > most && runSize(C) > most) || (!small && !C->handlers.empty() && !startsOther(C)) || !C->evalScopes.empty() || C->lines.size() != n ||
        (C->prof.empty() && !(C->flags & CodeBlock::kBuiltin)) || (argc > C->nparams && !extraArgs) || C->uid > 0x7fffffffu ||
        C->inlinedFrom || JSFunction::outOfLine(C->upvals.size()))
        return false;
    if (C->flags & (CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | (rest ? 0u : std::uint32_t(CodeBlock::kNeedsArgs)) |
                    (forNew ? 0u : std::uint32_t(CodeBlock::kClassConstructor)) | CodeBlock::kProgram |
                    (forNew ? 0u : std::uint32_t(CodeBlock::kDerived))))
        return false;
    if (restRegs(C)) {
        if (argc > restFrom(C) + 16)
            return false;
        const std::uint32_t given = argc > restFrom(C) ? argc - restFrom(C) : 0;
        const bool stand = restCallsStand(C);
        for (std::uint32_t j = 0; !stand && j < n; j = opt::nextOf(*C, j))
            if (C->code[j].opcode() == Op::JNotRest && C->code[j].a != given)
                return false;
    }
    const auto restReg = std::uint16_t(1u + C->nparams);
    bool spreads = false;
    for (std::uint32_t j = 0; rest && !restRegs(C) && j < n; j = opt::nextOf(*C, j))
        spreads = spreads || C->code[j].opcode() == Op::CallSpread;
    if ((argumentsObject(C) && (C->flags & CodeBlock::kArgsCallee)) || spreads) {
        // An arguments object that is made has the function as its `callee`, which a copy of the code does not know:
        // only a function whose arguments are read in place runs in place.
        std::vector<bool> reached;
        readBeforeWritten(*C, reached);
        if (argc > 16 || !argsReadInPlace(vm, *C, reached, argc))
            return false;
    }
    std::vector<bool> into;
    if (forNew) {
        into.assign(n + 1, false);
        for (std::uint32_t j = 0; j < n; j = opt::nextOf(*C, j))
            if (const std::int64_t t = opt::jumpTarget(*C, j); t >= 0 && t <= std::int64_t(n))
                into[std::size_t(t)] = true;
    }
    for (std::uint32_t j = 0; j < n; j = opt::nextOf(*C, j)) {
        const Op op = C->code[j].opcode();
        if (forNew && op == Op::Ret && !(derived ? derivedResultIsThis(*C, j, into) : newResultIsThis(*C, j, into)))
            return false;
        if (upvals && (op == Op::GetUpval || op == Op::PutUpval)) {
            // (Through the caller's boxes.)
        } else if (upvals == 2 && op == Op::LoadCallee) {
            // (The function is in the call's register.)
        } else if (op == Op::CallSpread && rest && j > 0 && (handsOn(*C, j - 1, restReg) || C->code[j - 1].opcode() == Op::RestList)) {
            // (A call with those arguments.)
        } else if (op == Op::RestList || op == Op::JNotRest || (op == Op::JNotBuiltin && C->code[j].b == 1)) {
            // (The registers that have them, passed on.)
        } else if (derived && op == Op::GetSuperCtor) {
            // (Of the function in the call's register.)
        } else if (needsSelf(op) || (forNew && op == Op::FieldInit) ? !self : !mergeOp(op) && !(small && iterOp(op)) && !(startsOther(C) && stepOp(op))) {
            return false;
        }
        if (op != Op::RestList && op != Op::CallSpread && (opt::opRegsOf(*C, j) & opt::kListed) && !effectsIn(*C, j).ok)
            return false;
        // A function made in the callee: of its variables (`Closure`'s base names them in the copy's registers), and with
        // `fnThere` of the callee's own too.
        if (op == Op::Closure && closureFn(C->code[j]) < 0 && !fnThere) {
            const CodeBlock* child = C->children[C->code[j].b];
            for (const UpvalDesc& d : child->upvals)
                if (!d.fromParentLocal)
                    return false;
        }
        const std::int64_t t = opt::jumpTarget(*C, j);
        // (Without the SSA tier a loop is no small method: its own optimized code runs it better than a copy in each caller.)
        if (t > std::int64_t(n) || (t >= 0 && t <= std::int64_t(j) && ssaTierMode() < 2))
            return false;
    }
    return C->code[n - 1].opcode() == Op::Ret || C->code[n - 1].opcode() == Op::Throw;
}

/// Whether a call takes `C` in only once `C` is found hot there (`noteHot`): one with accessors or a constructor in place
/// itself makes the first copies long, and a program waits for their code.
bool comesLater(const CodeBlock* C)
{
    for (std::uint32_t j = 0; j < C->code.size(); j = opt::nextOf(*C, j))
        if (const Op op = C->code[j].opcode(); op == Op::NewThis ||
            // (An accessor of a function in place there is a small part of it.)
            ((op == Op::JNotGetter || op == Op::JNotSetter) &&
             std::none_of(C->inlineSites.begin(), C->inlineSites.end(), [&](const InlineSite& s) { return j >= s.start && j < s.end; })))
            return true;
    return false;
}

/// Whether `C` can run in a copy of `c`: not when one of them is the host's code (`CodeBlock::kHostScope`), the other the
/// program's, and `C` names a global: they may mean different ones.
bool sameGlobals(const CodeBlock& c, const CodeBlock& C)
{
    constexpr std::uint32_t kOwn = CodeBlock::kHostScope | CodeBlock::kBuiltin;
    if (!(c.flags & kOwn) == !(C.flags & kOwn))
        return true;
    for (std::uint32_t j = 0; j < C.code.size(); j = opt::nextOf(C, j)) {
        const Op op = C.code[j].opcode();
        if (op == Op::GetGlobal || op == Op::GetGlobalOrUndef || op == Op::PutGlobal || op == Op::DelGlobal || op == Op::Closure)
            return false;
    }
    return true;
}

/// Whether `C` takes the function it runs as (`needsSelf`).
bool takesSelf(const CodeBlock* C)
{
    for (std::uint32_t j = 0; j < C->code.size(); j = opt::nextOf(*C, j))
        if (needsSelf(C->code[j].opcode()))
            return true;
    return false;
}

/// Whether `C` reads or writes one of its variables (its upvalues).
bool usesUpvals(const CodeBlock* C)
{
    for (std::uint32_t j = 0; j < C->code.size(); j = opt::nextOf(*C, j))
        if (C->code[j].opcode() == Op::GetUpval || C->code[j].opcode() == Op::PutUpval)
            return true;
    return false;
}

/// Who writes each register of a function, for `closureOf`: the instructions that write register `r` are
/// `at[first[r]]` to `at[first[r + 1] - 1]`.
struct Writers
{
    std::vector<std::uint32_t> first;
    std::vector<std::uint32_t> at;
    bool ok = false;
};
Writers writersOf(const CodeBlock& c)
{
    Writers w;
    std::vector<std::pair<std::uint16_t, std::uint32_t>> all;
    for (std::uint32_t j = 0; j < c.code.size(); j = opt::nextOf(c, j)) {
        const auto wr = [&](std::uint16_t r) { all.emplace_back(r, j); };
        if (const std::uint16_t regs = opt::opRegsOf(c, j); !(regs & opt::kListed)) {
            opt::eachReg(c.code[j], regs & opt::kWrites, wr, wr);
            continue;
        }
        const opt::Effects e = effectsIn(c, j);
        if (!e.ok)
            return w;
        for (std::uint16_t r : e.wr)
            wr(r);
    }
    // (They stand in the order of the instructions: each goes behind the ones of its register before it.)
    w.first.assign(std::size_t(c.nregs) + 1, 0);
    for (const auto& [r, j] : all) {
        if (r >= c.nregs)
            return w;
        ++w.first[std::size_t(r) + 1];
    }
    for (std::size_t r = 0; r < c.nregs; ++r)
        w.first[r + 1] += w.first[r];
    std::vector<std::uint32_t> next(w.first.begin(), w.first.end() - 1);
    w.at.resize(all.size());
    for (const auto& [r, j] : all)
        w.at[next[r]++] = j;
    w.ok = true;
    return w;
}

/// Whether the value of register `r` before instruction `j` is, as far as the instructions stand in order, a parameter of `c`
/// or a function made in it. A guess.
bool handedIn(const CodeBlock& c, const Writers& w, std::uint32_t j, std::uint16_t r)
{
    for (unsigned steps = 0; steps < 6; ++steps) {
        const auto first = w.at.begin() + w.first[r], last = w.at.begin() + w.first[r + 1u];
        const auto next = std::lower_bound(first, last, j);
        if (next == first)
            return r >= 1 && r <= c.nparams;
        j = next[-1];
        if (c.code[j].opcode() != Op::Mov)
            return c.code[j].opcode() == Op::Closure;
        r = c.code[j].b;
    }
    return false;
}

/// Whether a path of `c` from the instructions after `from` (from the entry when `from` is negative) reaches `to` without
/// passing `skip`. (Every instruction but `Jmp` is taken to go on to the next as well as to where it jumps: more paths than
/// run, never fewer.)
bool pathAvoiding(const CodeBlock& c, std::int64_t from, std::uint32_t skip, std::uint32_t to, std::vector<std::uint8_t>& seen)
{
    const std::uint32_t n = std::uint32_t(c.code.size());
    seen.assign(n + 1, 0);
    std::vector<std::uint32_t> work;
    auto push = [&](std::int64_t t) {
        if (t >= 0 && t < std::int64_t(n) && t != skip && !seen[std::size_t(t)]) {
            seen[std::size_t(t)] = 1;
            work.push_back(std::uint32_t(t));
        }
    };
    auto next = [&](std::uint32_t j) {
        if (c.code[j].opcode() != Op::Jmp)
            push(opt::nextOf(c, j));
        push(opt::jumpTarget(c, j));
    };
    if (from < 0)
        push(0);
    else
        next(std::uint32_t(from));
    while (!work.empty()) {
        const std::uint32_t j = work.back();
        work.pop_back();
        if (j == to)
            return true;
        next(j);
    }
    return false;
}

/// The instruction of `c` that wrote the value register `reg` holds at `reader`, when one surely did: it comes before
/// `reader` on every path, and no path from another that writes the register reaches `reader` without passing it.
/// Else -1.
std::int64_t soleWriter(const CodeBlock& c, const Writers& w, std::uint16_t reg, std::uint32_t reader, std::vector<std::uint8_t>& seen)
{
    if (reg >= c.nregs)
        return -1;
    const std::uint32_t lo = w.first[reg], hi = w.first[std::size_t(reg) + 1];
    if (hi - lo > 16)
        return -1;
    for (std::uint32_t q = lo; q < hi; ++q) {
        const std::uint32_t k = w.at[q];
        if (k == reader || pathAvoiding(c, -1, k, reader, seen))
            continue;
        bool sole = true;
        for (std::uint32_t o = lo; o < hi && sole; ++o)
            sole = o == q || !pathAvoiding(c, std::int64_t(w.at[o]), k, reader, seen);
        if (sole)
            return std::int64_t(k);
    }
    return -1;
}

/// The `Closure` of `c` whose function the call at `at` surely takes from
/// register `reg`, or -1: the register's value at the call comes from it (`soleWriter`), or from a `Mov` of a register
/// whose value comes from it, and so on, and no path from one of those reaches the call without passing the next; and no
/// path from an instruction that writes the box of one of its variables reaches the call without passing it. The copy
/// of `C` then reads and writes those boxes from their registers (`GetBox`, `PutBox`).
std::int64_t closureOf(const CodeBlock& c, const Writers& w, std::uint32_t at, std::uint16_t reg, const CodeBlock* C)
{
    if (!w.ok || !c.handlers.empty() || !c.evalScopes.empty())
        return -1;
    std::vector<std::uint8_t> seen;
    std::uint32_t reader = at;
    for (int hops = 0; hops < 8; ++hops) {
        const std::int64_t found = soleWriter(c, w, reg, reader, seen);
        if (found < 0)
            return -1;
        const auto k = std::uint32_t(found);
        if (reader != at && pathAvoiding(c, std::int64_t(k), reader, at, seen))
            return -1;
        const Ins& in = c.code[k];
        if (in.opcode() == Op::Mov) {
            reg = in.b;
            reader = k;
            continue;
        }
        if (in.opcode() != Op::Closure || in.a != reg || in.b >= c.children.size() || c.children[in.b] != C)
            return -1;
        for (const UpvalDesc& d : C->upvals) {
            if (!d.fromParentLocal) {
                if (closureFn(in) >= 0)
                    return -1;  // (a variable around the function that runs in place, not around this one)
                continue;
            }
            const std::uint32_t box = d.index + closureBase(in);
            if (box >= c.nregs)
                return -1;
            for (std::uint32_t q = w.first[box]; q < w.first[box + 1]; ++q)
                if (w.at[q] == k || pathAvoiding(c, std::int64_t(w.at[q]), k, at, seen))
                    return -1;
        }
        return std::int64_t(k);
    }
    return -1;
}

/// `C`, or an older block of it where the calls run in place in `C` have made it too large to take in: those are taken in one by one
/// then, as far as there is room. Only where the call is found hot (`noteHot`): the functions of a program would take each
/// other in until nothing is left of the room, and it would wait for their code.
/// One that loops, or is very large by now, is left as it is: next to what it does the call is nothing.
CodeBlock* smallerBody(CodeBlock* C)
{
    if (copySize(C) <= kMergeMaxCallee || runSize(C) <= kMergeMaxCallee || C->code.size() > kMergeMaxCallee * kMergeMaxRunScale)
        return C;
    for (std::uint32_t j = 0; j < C->code.size(); j = opt::nextOf(*C, j))
        if (const std::int64_t t = opt::jumpTarget(*C, j); t >= 0 && t <= std::int64_t(j))
            return C;
    for (CodeBlock* b = C; b; b = b->mergedFrom)
        if (copySize(b) <= kMergeMaxCallee || runSize(b) <= kMergeMaxCallee)
            return b;
    return C;
}

/// The copy that runs in the place of `c`, or will as soon as a helper has written its baseline code (`copyLater`); null: none.
CodeBlock* copyOf(const CodeBlock& c) noexcept
{
    if (c.mergedCopy || !c.tier1)
        return c.mergedCopy;
    CodeBlock* const d = c.tier1->copyAhead;
    return d && (c.tier1->copyLooks || !d->tier1) ? d : nullptr;
}

/// The block `uid`, or what runs in its place now: the copy that its one function has, what a call of a generator runs, a
/// generator's step.
CodeBlock* blockNow(VM& vm, std::uint64_t uid)
{
    CodeBlock* C = uid ? vm.codeByUid(uid) : nullptr;
    if (C && C->gen && C->gen->start)
        C = C->gen->start;
    while (C && copyOf(*C) && C->made == 1)
        C = copyOf(*C);
    if (C && C->gen && C->gen->of)
        C = C->gen->of->gen->step;
    return C;
}

/// Adds `C` to the blocks a call has met. Of two blocks of one function it is the one that functions made from now on run: a copy
/// takes the place of its block for those only, and one that was given up (`VM::dropCopies`) for none.
void addMet(std::vector<CodeBlock*>& met, CodeBlock* C)
{
    const auto same = std::find_if(met.begin(), met.end(), [&](const CodeBlock* o) { return o->rootUid == C->rootUid; });
    if (same == met.end()) {
        met.push_back(C);
    } else if (*same != C) {
        while (C->mergedFrom)
            C = C->mergedFrom;
        while (C->mergedCopy)
            C = C->mergedCopy;
        *same = C;
    }
}

/// The functions the call at `at` has called, as far as that is few: as their blocks are now.
std::vector<CodeBlock*> calleesAt(VM& vm, const CodeBlock& c, std::uint32_t at)
{
    std::vector<CodeBlock*> out;
    auto add = [&](std::uint64_t uid) {
        if (CodeBlock* C = blockNow(vm, uid))
            addMet(out, C);
    };
    if (ssaTierMode() >= 2 && at < c.callTargetAt.size() && c.callTargetAt[at]) {
        const CodeBlock::CallTargets& t = c.callTargets[c.callTargetAt[at] - 1];
        if (t.more)
            return out;
        for (std::uint64_t uid : t.uid)
            add(uid);
        if (!out.empty())
            return out;
    }
    add(c.callProf[at]);
    return out;
}

/// Whether the function run in place at `s` of `c` runs for one function alone, the only one of its code then, and there are more by now.
bool servesOne(const CodeBlock& c, const InlineSite& s) noexcept
{
    const Ins& test = c.code[s.site];
    if (test.opcode() != Op::JNotCode || c.consts[test.b].isInt32())
        return false;
    const JSFunction* f = static_cast<JSFunction*>(asObject(c.consts[test.b]));
    return f->code->made != 1 || f->code->only != f;
}

/// Whether the call at `at`, left behind functions run in place, is one that `C` is not among; `last`: and that calls no other
/// than `C` besides those.
bool leftFor(VM& vm, const CodeBlock& c, std::uint32_t at, const CodeBlock* C, bool last)
{
    std::vector<CodeBlock*> left = last ? calleesAt(vm, c, at) : std::vector<CodeBlock*>{};
    std::uint32_t end = at;
    for (std::size_t k = c.inlineSites.size(); k-- > 0;) {
        const InlineSite& s = c.inlineSites[k];
        if (c.leftBehind(s) != end)
            continue;
        if (!s.callee || (s.callee->rootUid == C->rootUid && !servesOne(c, s)))
            return false;
        left.erase(std::remove_if(left.begin(), left.end(), [&](const CodeBlock* b) { return b->rootUid == s.callee->rootUid; }), left.end());
        end = s.site;  // (the one before it ends where this one's test begins)
        k = c.inlineSites.size();
    }
    return end == at || left.size() <= 1;
}

/// The function that most calls at `at` run by now, when there is one (`noteHot`).
std::vector<CodeBlock*> hotCallee(VM& vm, const CodeBlock& c, std::uint32_t at)
{
    const CodeBlock::CallTargets* t = at < c.callTargetAt.size() && c.callTargetAt[at] ? &c.callTargets[c.callTargetAt[at] - 1] : nullptr;
    CodeBlock* C = t && t->hits >= 4 ? blockNow(vm, t->hot) : nullptr;
    return C ? std::vector<CodeBlock*>{C} : std::vector<CodeBlock*>{};
}

/// The functions `f.call(...)` at `at` has run, when they were few (of an `f.apply`: the one): as their blocks are now.
std::vector<CodeBlock*> viaCallee(VM& vm, const CodeBlock& c, std::uint32_t at)
{
    std::vector<CodeBlock*> out;
    const CodeBlock::CallTargets& t = c.callTargets[c.callTargetAt[at] - 1];
    if (t.viaUid == ~std::uint64_t(0))
        return out;
    for (const std::uint64_t uid : {t.viaUid, t.viaMore[0], t.viaMore[1], t.viaMore[2]}) {
        CodeBlock* C = uid ? vm.codeByUid(uid) : nullptr;
        while (C && copyOf(*C) && C->made == 1)
            C = copyOf(*C);
        if (C)
            addMet(out, C);
    }
    return out;
}

/// The script function a read at `at` (a `GetProp` and its cache word) calls: the one getter its cache has found, on a
/// prototype while the chain to it is as it was (`getterIs` tests the same), or on the object itself when its code has made
/// one function only, into `fn`; with the block it runs. `set`: the
/// setter a store (a `PutProp`) calls.
CodeBlock* getterAt(VM& vm, const CodeBlock& c, std::uint32_t at, JSValue* fn, bool set = false)
{
    const std::uint16_t id = c.code[at + 1].a;
    if (id == kNoCache || id >= c.caches.size())
        return nullptr;
    const InlineCache& ic = c.caches[id];
    if (ic.shape || !ic.pad || ic.pad > c.poly.size() || !c.poly[ic.pad - 1].n)
        return nullptr;
    const PolyCache& pc = c.poly[ic.pad - 1];
    const PolyEntry& e = pc.e[0];
    // (Of one object, which may have had other shapes before.)
    if (e.kind == PolyEntry::OwnAccessor && e.next &&
        std::all_of(pc.e, pc.e + pc.n, [&](const PolyEntry& x) { return x.kind == PolyEntry::OwnAccessor && x.next == e.next; })) {
        CodeBlock* own = vm.codeByUid(e.next);
        if (!own || !own->only)
            return nullptr;
        *fn = toJSValue(own->only);
        return own;
    }
    // (Objects of several shapes: when it is the same function for all.)
    JSValue getter = JSValue::undefined();
    for (std::uint8_t k = 0; k < pc.n; ++k) {
        const PolyEntry& x = pc.e[k];
        if (x.kind != PolyEntry::ProtoAccessor || !x.validity || !x.validity->valid || !x.holder)
            return nullptr;
        const auto* gs = reinterpret_cast<const GetterSetter*>(x.holder->slotAt(x.index)[0].asCell());
        const JSValue now = set ? gs->setter : gs->getter;
        if (!isFunction(now) || (k && now != getter))
            return nullptr;
        Key name;
        JSValue value;
        if ((ic.flags & InlineCache::kMegaSite) && !set && plainGetter(vm, x.holder->slotAt(x.index)[0], &name, &value))
            return nullptr;  // (the megamorphic table answers for it)
        getter = now;
    }
    auto* f = static_cast<JSFunction*>(asObject(getter));
    if ((f->flags & JSFunction::kNative) || !f->code)
        return nullptr;
    if ((ic.flags & InlineCache::kMegaSite) && at < c.callProf.size() && c.callProf[at] && c.callProf[at] != f->code->uid)
        return nullptr;  // (shapes past those have others)
    *fn = getter;
    return f->code;
}

/// The instruction before `at` that writes register `reg`, or -1.
std::int64_t writerBefore(const CodeBlock& c, std::uint32_t at, unsigned reg)
{
    for (std::uint32_t q = at; q-- > 0;) {
        if (c.code[q].opcode() == Op::Cache)
            continue;
        if (writesIn(c, q, reg))
            return q;
    }
    return -1;
}

JSValue heldAt(VM& vm, const CodeBlock& c, std::uint32_t at, unsigned reg, unsigned depth = 0);

/// The box of a variable that register `reg` holds before `at`, as `heldAt` finds it, or null.
const Box* boxAt(VM& vm, const CodeBlock& c, std::uint32_t at, unsigned reg, unsigned depth)
{
    const std::int64_t w = writerBefore(c, at, reg);
    if (w < 0)
        return nullptr;
    const Ins& in = c.code[std::size_t(w)];
    if (in.opcode() == Op::LoadK && c.consts[in.kIndex()].isCell() && kindOf(c.consts[in.kIndex()].asCell()) == Kind::Box)
        return reinterpret_cast<const Box*>(c.consts[in.kIndex()].asCell());
    if (in.opcode() == Op::FnBox)
        if (const JSValue f = heldAt(vm, c, std::uint32_t(w), in.b, depth); isFunction(f))
            if (auto* const fn = static_cast<JSFunction*>(asObject(f)); !(fn->flags & JSFunction::kNative) && in.c < fn->nUpvals())
                return fn->upvals()[in.c];
    return nullptr;
}

/// The object that register `reg` holds before `at` when it comes from constants, variables of known functions and properties of
/// such objects, as they are now; else undefined. A guess, as all of the profile is.
JSValue heldAt(VM& vm, const CodeBlock& c, std::uint32_t at, unsigned reg, unsigned depth)
{
    const std::int64_t w = depth < 12 ? writerBefore(c, at, reg) : -1;
    if (w < 0)
        return JSValue::undefined();
    const Ins& in = c.code[std::size_t(w)];
    const std::uint32_t before = std::uint32_t(w);
    JSValue v = JSValue::undefined();
    switch (in.opcode()) {
    case Op::Mov: return heldAt(vm, c, before, in.b, depth + 1);
    case Op::LoadK: v = c.consts[in.kIndex()]; break;
    case Op::GetBox:
        if (const Box* const box = boxAt(vm, c, before, in.b, depth + 1))
            v = box->value;
        break;
    case Op::GetUpval:
        if (c.made == 1 && c.only && in.b < c.only->nUpvals())
            v = c.only->upvals()[in.b]->value;
        break;
    case Op::GetGlobal: {
        std::uint8_t attrs = 0;
        if (const JSValue* const slot = vm.globalVar(c, c.atoms[in.b], &attrs); slot && !(attrs & attr::kAccessor))
            v = *slot;
        break;
    }
    case Op::GetProp:
        v = heldAt(vm, c, before, in.b, depth + 1);
        for (JSObject* o = isObject(v) ? asObject(v) : nullptr; o; o = o->proto(vm)) {
            std::uint8_t attrs = 0;
            if (o->cls() != ObjClass::Plain && (o->cls() != ObjClass::Function || (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps)))
                break;
            if (const JSValue* const slot = o->findOwn(vm, c.atoms[in.c], &attrs))
                return !(attrs & attr::kAccessor) && isObject(*slot) ? *slot : JSValue::undefined();
        }
        return JSValue::undefined();
    default: break;
    }
    return isObject(v) ? v : JSValue::undefined();
}

/// The functions of the call at `at`: the one that its register holds, when that is known and is one of those the call has met or
/// it has met many; else those it has met.
std::vector<CodeBlock*> calleesNow(VM& vm, const CodeBlock& c, std::uint32_t at)
{
    std::vector<CodeBlock*> met = calleesAt(vm, c, at);
    if (met.size() == 1)
        return met;
    const JSValue f = heldAt(vm, c, at, c.code[at].b);
    if (!isFunction(f) || (static_cast<JSFunction*>(asObject(f))->flags & JSFunction::kNative) || !static_cast<JSFunction*>(asObject(f))->code)
        return met;
    CodeBlock* const C = blockNow(vm, static_cast<JSFunction*>(asObject(f))->code->uid);
    if (C && (met.empty() || std::any_of(met.begin(), met.end(), [&](const CodeBlock* m) { return m->rootUid == C->rootUid; })))
        return {C};
    return met;
}

/// `Reflect.get(o, k)` or `Reflect.get(o, k, receiver)` at `at`, the callee read right before: the native as made, else undefined.
JSValue reflectGetAt(VM& vm, const CodeBlock& c, std::uint32_t at)
{
    const Ins& in = c.code[at];
    if (in.opcode() != Op::Call || (in.c != 2 && in.c != 3) || opt::afterReflectRead(c, at))
        return JSValue::undefined();
    const std::int64_t w = writerBefore(c, at, in.b);
    if (w < 0 || c.code[std::size_t(w)].opcode() != Op::GetProp)
        return JSValue::undefined();
    const std::int64_t g = writerBefore(c, std::uint32_t(w), c.code[std::size_t(w)].b);
    if (g < 0 || c.code[std::size_t(g)].opcode() != Op::GetGlobal)
        return JSValue::undefined();
    std::uint8_t attrs = 0;
    const JSValue* const object = vm.globalVar(c, c.atoms[c.code[std::size_t(g)].b], &attrs);
    if (!object || (attrs & attr::kAccessor) || !isObject(*object))
        return JSValue::undefined();
    const JSValue* const f = asObject(*object)->findOwn(vm, c.atoms[c.code[std::size_t(w)].c], &attrs);
    if (!f || (attrs & attr::kAccessor) || !isFunction(*f))
        return JSValue::undefined();
    const Rare* const r = static_cast<JSFunction*>(asObject(*f))->rare();
    return r && r->native == reflectOpNative() && !r->nativeData ? *f : JSValue::undefined();
}

/// A call of a method of arrays, typed arrays, Maps or Sets that calls back (`a.map(f)`), where the method's read has found the
/// native method on a prototype, or of `Array.from` with an object written there: the loop written in JavaScript that stands for
/// it (builtins_array.cpp), compiled, with the native function in `native`. Null when the call is not one. The guess is tested
/// where the copy runs: the guard is on that native function.
CodeBlock* arrayLoopAt(VM& vm, const CodeBlock& c, std::uint32_t at, JSValue* native)
{
    const Ins& in = c.code[at];
    const std::int64_t w = writerBefore(c, at, in.b);
    if (w < 0 || !vm.protos.array)
        return nullptr;
    const Ins& read = c.code[std::size_t(w)];
    if (read.opcode() != Op::GetProp || read.a != in.b || std::size_t(w) + 1 >= c.code.size() ||
        c.code[std::size_t(w) + 1].opcode() != Op::Cache || c.code[std::size_t(w) + 1].a == kNoCache)
        return nullptr;
    const InlineCache& ic = c.caches[c.code[std::size_t(w) + 1].a];
    // `Array.from({ length: n }, f)`: a property of `Array`, and an object written there.
    const bool from = in.c == 2 && !ic.holder && isObject(vm.arrayConstructor) && ic.shape == asObject(vm.arrayConstructor)->h.shape && !ic.next;
    if (from) {
        std::int64_t made = writerBefore(c, at, in.b + 2u);
        if (made >= 0 && c.code[std::size_t(made)].opcode() == Op::Mov)
            made = writerBefore(c, std::uint32_t(made), c.code[std::size_t(made)].b);
        if (made < 0 || c.code[std::size_t(made)].opcode() != Op::NewObject)
            return nullptr;
    } else if ((ic.holder != vm.protos.array && ic.holder != vm.protos.typedArray && ic.holder != vm.protos.map && ic.holder != vm.protos.set) || !ic.validity || !ic.validity->valid || ic.shape == 0) {
        return nullptr;
    }
    const JSValue method = *(from ? asObject(vm.arrayConstructor) : const_cast<JSObject*>(ic.holder))->slotAt(ic.index);
    JSFunction* loop = arrayScriptLoop(vm, method, in.c);
    if (!loop || !vm.ensureCompiled(loop)) {
        vm.clearException();
        return nullptr;
    }
    *native = method;
    return loop->code;
}

/// The bound function the call at `at` makes, when the caller reads it from a global, a variable or a constant right before (the
/// common `var f = g.bind(o, x)` then `f(...)`): a script function as its target, at most four bound arguments, and a
/// `this` the target takes as it is. Undefined otherwise. (A bound function's target, `this` and arguments never change,
/// so a copy guarded by the function itself can hold them as constants.)
JSValue boundAt(VM& vm, const CodeBlock& c, std::uint32_t at, unsigned* nbound)
{
    const std::int64_t w = writerBefore(c, at, c.code[at].b);
    if (w < 0)
        return JSValue::undefined();
    const Ins& made = c.code[std::size_t(w)];
    JSValue v = JSValue::undefined();
    if (made.opcode() == Op::GetGlobal && made.b < c.atoms.size()) {
        std::uint8_t attrs = 0;
        const JSValue* slot = vm.globalVar(c, c.atoms[made.b], &attrs);
        if (!slot || (attrs & attr::kAccessor))
            return JSValue::undefined();
        v = *slot;
    } else if (made.opcode() == Op::LoadK && made.kIndex() < c.consts.size()) {
        v = c.consts[made.kIndex()];
    } else if (made.opcode() == Op::GetUpval && c.made == 1 && c.only && made.b < c.only->nUpvals()) {
        v = c.only->upvals()[made.b]->value;
    }
    if (!isFunction(v))
        return JSValue::undefined();
    auto* f = static_cast<JSFunction*>(asObject(v));
    const Rare* r = (f->flags & JSFunction::kNative) ? f->rare() : nullptr;
    if (!r || !isFunction(r->boundTarget))
        return JSValue::undefined();
    auto* t = static_cast<JSFunction*>(asObject(r->boundTarget));
    if ((t->flags & JSFunction::kNative) || otherRealm(vm, t) || !t->code)
        return JSValue::undefined();
    const unsigned k = r->boundArgs ? r->boundArgs->length : 0;
    if (k > 4 || (!(t->code->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis)) && !isObject(r->boundThis)))
        return JSValue::undefined();
    *nbound = k;
    return v;
}

/// The code of the function the caller gives a call at `at` as its first argument, when the caller makes it right there
/// (`a.map(function (v) { ... })`), or the function a global or a variable around the caller holds now (`a.reduce(add, 0)`;
/// a guess, as all of the profile is: the copy tests the function's code). 0 when it is not known.
std::uint64_t callbackGiven(VM& vm, const CodeBlock& c, std::uint32_t at)
{
    const Ins& in = c.code[at];
    if (in.c == 0)
        return 0;
    const std::int64_t w = writerBefore(c, at, in.b + 2u);
    if (w < 0)
        return 0;
    const Ins* made = &c.code[std::size_t(w)];
    if (made->opcode() == Op::Mov) {
        const std::int64_t w2 = writerBefore(c, std::uint32_t(w), made->b);
        if (w2 < 0)
            return 0;
        made = &c.code[std::size_t(w2)];
    }
    JSValue held = JSValue::undefined();
    if (made->opcode() == Op::GetGlobal && made->b < c.atoms.size()) {
        std::uint8_t attrs = 0;
        const JSValue* slot = vm.globalVar(c, c.atoms[made->b], &attrs);
        if (slot && !(attrs & attr::kAccessor))
            held = *slot;
    } else if (made->opcode() == Op::GetUpval && c.made == 1 && c.only && made->b < c.only->nUpvals()) {
        held = c.only->upvals()[made->b]->value;
    }
    if (isFunction(held)) {
        const auto* f = static_cast<JSFunction*>(asObject(held));
        return (f->flags & JSFunction::kNative) || !f->code || otherRealm(vm, f) ? 0 : vm.fullCode(f->code)->uid;
    }
    if (made->opcode() != Op::Closure || made->b >= c.children.size())
        return 0;
    return vm.fullCode(c.children[made->b])->uid;
}

/// The array a copy makes of a merged callee's arguments (its rest parameter, its `arguments`: `NewArray` and one
/// `ArrayPush` per element) when nothing but `length`, element reads at constant indexes and an `apply` list test of its
/// own length read it, within a run of instructions nothing jumps into: each element goes into a register of its own
/// instead, each read becomes a copy of that register (or the length), and the array is not made. A jump out of the run
/// (a guard's way to the call the long way) goes through a stub at the end that makes the array then, from those
/// registers, in each register that held it. The code reads the same values the array would have given: no one else saw
/// it. `append(ins, line)` adds an instruction at the end; `jumpTo` and `fits16` are `mergeOnce`'s.
template <class Append, class JumpTo, class Fits>
void forwardFreshArrays(VM& vm, CodeBlock& d, Append&& append, JumpTo&& jumpTo, Fits&& fits16)
{
    const std::uint32_t n = std::uint32_t(d.code.size());
    std::vector<bool> into;
    bool intoMade = false;
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(d, i)) {
        const Ins at = d.code[i];
        if (at.opcode() != Op::NewArray || (at.c != 0 && at.c != 2) || at.b > 16 || i + at.b >= n)
            continue;
        const std::uint32_t count = at.b;
        bool pushes = true;
        for (std::uint32_t k = 0; k < count && pushes; ++k)
            pushes = d.code[i + 1 + k].opcode() == Op::ArrayPush && d.code[i + 1 + k].a == at.a;
        if (!pushes || d.nregs + count > 0xFFF0)
            continue;
        if (!intoMade) {
            into.assign(std::size_t(n) + 1, false);
            for (std::uint32_t j = 0; j < n; j = opt::nextOf(d, j))
                if (const std::int64_t t = opt::jumpTarget(d, j); t >= 0 && t <= std::int64_t(n))
                    into[std::size_t(t)] = true;
            intoMade = true;
        }
        // Forward from the last push: the registers that hold the array, and those that hold a known int32.
        std::vector<std::uint16_t> alias{at.a};
        std::vector<std::pair<std::uint16_t, std::int32_t>> ints;
        struct Edit { std::uint32_t j; Ins ins; };
        std::vector<Edit> edits;
        struct Exit { std::uint32_t j, target; std::vector<std::uint16_t> held; };
        std::vector<Exit> exits;
        auto isAlias = [&](std::uint16_t r) { return std::find(alias.begin(), alias.end(), r) != alias.end(); };
        auto dropAlias = [&](std::uint16_t r) { alias.erase(std::remove(alias.begin(), alias.end(), r), alias.end()); };
        auto intOf = [&](std::uint16_t r, std::int32_t* v) {
            for (const auto& e : ints)
                if (e.first == r) {
                    *v = e.second;
                    return true;
                }
            return false;
        };
        auto dropInt = [&](std::uint16_t r) {
            ints.erase(std::remove_if(ints.begin(), ints.end(), [&](const auto& e) { return e.first == r; }), ints.end());
        };
        const std::uint16_t save = std::uint16_t(d.nregs);
        bool ok = false;
        // `fastEnd`: a `Jmp` over the call the long way that the exits lead to, followed to where both ways meet; past
        // that, the array is the call's on the one way and was never made on the other: nothing reads it there.
        std::uint32_t fastEnd = 0;
        bool joined = false;
        std::uint32_t j = i + 1 + count;
        for (std::uint32_t steps = 0; j < n && steps < 128; ++steps) {
            if (into[j]) {
                if (!fastEnd)
                    break;
                joined = true;
                ints.clear();
            }
            const Ins in = d.code[j];
            const Op op = in.opcode();
            if (op == Op::Ret || op == Op::Throw)
                break;
            if (op == Op::Jmp) {
                const std::int64_t t = opt::jumpTarget(d, j);
                if (fastEnd || joined || t <= std::int64_t(j) || t > std::int64_t(n))
                    break;
                fastEnd = j;
                j = std::uint32_t(t);
                continue;
            }
            const opt::Effects e = effectsIn(d, j);
            if (!e.ok)
                break;
            // (A call's frame runs over every register past its own, the elements' too: the array is still wanted then.)
            if (op == Op::Call || op == Op::New || op == Op::SuperCall || op == Op::CallSpread || op == Op::NewSpread ||
                op == Op::SuperSpread)
                break;
            bool reads = false;
            for (std::uint16_t r : e.rd)
                reads = reads || isAlias(r);
            if (reads) {
                if (joined)
                    break;
                std::int32_t k = 0;
                if (op == Op::Mov && isAlias(in.b)) {
                    dropInt(in.a);
                    if (!isAlias(in.a))
                        alias.push_back(in.a);
                    j = opt::nextOf(d, j);
                    continue;
                }
                bool done = false;
                if (op == Op::GetProp && isAlias(in.b) && in.c < d.atoms.size() && d.atoms[in.c] == vm.atoms.length) {
                    edits.push_back({j, Ins::make(Op::LoadInt, in.a, std::uint16_t(count))});
                    edits.push_back({j + 1, Ins::make(Op::Nop)});
                    dropAlias(in.a);
                    dropInt(in.a);
                    ints.emplace_back(in.a, std::int32_t(count));
                    done = true;
                } else if (op == Op::GetElem && isAlias(in.b) && !isAlias(in.c) && intOf(in.c, &k) && k >= 0 && std::uint32_t(k) < count &&
                           opt::nextOf(d, j) == j + 1) {
                    edits.push_back({j, Ins::make(Op::Mov, in.a, std::uint16_t(save + k))});
                    dropAlias(in.a);
                    dropInt(in.a);
                    done = true;
                } else if (op == Op::JNotArgs && isAlias(in.a) && !(in.b & 0x8000u) && in.b == count) {
                    edits.push_back({j, Ins::make(Op::Nop)});
                    done = true;
                }
                if (!done)
                    break;  // some other use: the array is wanted
                if (alias.empty()) {
                    ok = true;
                    break;
                }
                j = opt::nextOf(d, j);
                continue;
            }
            if (const std::int64_t t = opt::jumpTarget(d, j); t >= 0) {
                // A guard's way out, forward: the array is made on it.
                if (joined || t <= std::int64_t(j) || t > std::int64_t(n))
                    break;
                exits.push_back({j, std::uint32_t(t), alias});
            }
            for (std::uint16_t r : e.wr) {
                dropAlias(r);
                dropInt(r);
            }
            if (op == Op::LoadInt)
                ints.emplace_back(in.a, std::int32_t(in.imm()));
            if (alias.empty()) {
                ok = true;
                break;
            }
            j = opt::nextOf(d, j);
        }
        // (No handler over any of it: one would find the array's registers as they were.) An exit may not lead into the
        // part that no longer has the array: only to the way over which `fastEnd` jumps, or past.
        for (const Handler& h : d.handlers)
            ok = ok && (h.end <= i || h.start > j);
        for (const Exit& x : exits)
            ok = ok && (fastEnd ? x.target > fastEnd : x.target > j);
        if (!ok)
            continue;
        // The stubs, at the end (each a fixed size: the distances are known before they are made).
        std::uint32_t end = std::uint32_t(d.code.size());
        for (const Exit& x : exits) {
            const std::uint32_t size = 1 + count + std::uint32_t(x.held.size() - 1) + 1;
            if (!fits16(x.j, end) || !fits16(end + size - 1, x.target)) {
                ok = false;
                break;
            }
            end += size;
        }
        if (!ok)
            continue;
        const std::uint32_t line = d.lines[i];
        for (const Exit& x : exits) {
            const std::uint32_t stub = append(Ins::make(Op::NewArray, x.held[0], std::uint16_t(count), at.c), line);
            for (std::uint32_t k = 0; k < count; ++k)
                append(Ins::make(Op::ArrayPush, x.held[0], std::uint16_t(save + k)), line);
            for (std::size_t h = 1; h < x.held.size(); ++h)
                append(Ins::make(Op::Mov, x.held[h], x.held[0]), line);
            jumpTo(append(Ins::make(Op::Jmp), line), x.target);
            jumpTo(x.j, stub);
        }
        d.code[i] = Ins::make(Op::LoadUndef, at.a);
        for (std::uint32_t k = 0; k < count; ++k)
            d.code[i + 1 + k] = Ins::make(Op::Mov, std::uint16_t(save + k), d.code[i + 1 + k].b);
        for (const Edit& ed : edits)
            d.code[ed.j] = ed.ins;
        d.nregs += count;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("T2INL"))
            std::fprintf(stderr, "fresh array at %u: %u elements, %zu reads forwarded, %zu exits\n", i, count, edits.size(), exits.size());
#endif
    }
}

/// A copy of `c` with its calls of small functions run in place; with `deeper`, the calls in what `c` itself already runs in
/// place; with `hot`, only those whose callee was found hot (`noteHot`), anywhere; with `more`, those of the loop at `loop`
/// (~0: of all the block) that are in no function run in place already. Null when there are none; `elsewhere`: there are, but not
/// in the loop.
CodeBlock* mergeOnce(VM& vm, CodeBlock* c, std::uint32_t loop, bool deeper, bool hot = false, bool more = false, bool* elsewhere = nullptr,
                     bool onlyMark = false)
{
    const std::uint32_t n = std::uint32_t(c->code.size());
    // (A block with no call has no call profile yet; its reads of getters may still be taken in. Compiled code holds the
    // address of a profile only once it is made, so making it now moves nothing.)
    if (n && c->callProf.empty() && ssaTierMode() >= 2)
        c->callProf.assign(n, 0);
    if (!n || c->callProf.size() != n || c->prof.empty() || c->lines.size() != n || !c->evalScopes.empty() ||
        c->inlinedFrom || (!hot && !more && (c->mergedFrom || (deeper && c->inlineSites.empty()))))
        return nullptr;
    // (A method of the engine written in JavaScript calls what every program gives it: no one callee to take in, unless each
    // call has met one only.)
    if ((c->flags & CodeBlock::kBuiltin) &&
        (c->callTargets.empty() || std::any_of(c->callTargets.begin(), c->callTargets.end(), [](const CodeBlock::CallTargets& t) { return t.uid[1] || t.more; })))
        return nullptr;
    // (A program is merged as a function is: it runs as the function `runProgram` makes for it, which takes the copy, and
    // its loop moves there as it runs, `enterCopiedLoop`. Its global declarations are kept as they are.)
    // A generator (an async function too) goes on after a stop in the block it stopped in (`GenState::resumeCode`): one that
    // has started keeps the block it has.
    if (c->flags & (CodeBlock::kNeedsArgs | CodeBlock::kClassConstructor | CodeBlock::kDerived |
                    CodeBlock::kLazy))
        return nullptr;

    // The calls to take in: their callee, and what it adds.
    struct Site
    {
        std::uint32_t at;
        CodeBlock* callee;
        JSValue native = JSValue::undefined();  ///< a loop of the engine for this native method: the guard is on it
        std::int64_t hand = -1;  ///< the callee's `Mov` that hands the call's RegExp literal on (`literals` below), or -1
        /// `f.call(that, ...)`: the call's callee is `Function.prototype.call` (the guard's first test), the register after it
        /// holds the function run in place, and its window starts one register later.
        bool viaCall = false;
        /// The last arguments come from a list (`JNotArgs` tests its length, then they are its elements): 1 `f(a, ...list)`
        /// (a `CallSpread`), 2 `f.apply(that, list)` (as `viaCall`, with `apply` the call's callee). `listed` arguments in all.
        std::uint8_t list = 0, listed = 0;
        /// `o.name` whose cache has found one inherited getter, the script function `getterFn`: `JNotGetter` tests it,
        /// `this` is the receiver.
        bool getter = false;
        bool setter = false;  ///< (with `getter`) `o.name = v` of a setter: `v` its argument, its result let go
        /// `p.name` of a proxy: its `get` trap, called as `trap.call(handler, target, "name", p)` would be in a window past the
        /// caller's registers (`ProxyPart` fills it), its answer checked (`TrapResult`).
        bool trap = false;
        /// `new f(...)`: `NewThis` makes `this` first, and every return gives it (`newResultIsThis`).
        bool construct = false;
        /// `super(...)` in such a constructor run in place: as `new`, on the `this` it has. `self`: the parent.
        JSFunction* self = nullptr;
        JSValue getterFn = JSValue::undefined();
        /// A bound function (`boundAt`): the guard is on it; its `this` and arguments are constants of the copy.
        JSValue bound = JSValue::undefined();
        unsigned nbound = 0;
        /// The caller's `Closure` that made the callee (`closureOf`): its variables are the boxes that took.
        std::int64_t closureAt = -1;
        /// One of several functions of its code: its variables are read through the function in the call's register
        /// (`FnBox`), which the copy leaves as it is until it returns.
        bool viaFn = false;
        /// A step of `for...of` or `yield*` along a generator: the callee is the generator's step (`stepBlock`), which `JNotGen`
        /// tests for.
        bool step = false;
        /// A loose function that reads its `this`, called with undefined for sure: the global object stands there until the guard fails.
        bool ofGlobal = false;
        std::uint32_t cost = 0;  ///< of one that needs room (0: a tiny one, or a step, which has its room)
    };
    std::vector<Site> sites;
    Writers writers;  // (for `closureOf`, made at the first callback that needs it)
    bool writersTried = false;
    std::uint32_t added = 0, addedTiny = 0;
    unsigned normal = 0;
    LiveRegs live;
    // With the SSA tier, which inlines nothing itself, a tiny callee (`uint` in compiled C) is taken in at many more sites.
    const bool ssaTier = ssaTierMode() >= 2;
    auto tiny = [&](const CodeBlock* C) { return ssaTier && copySize(C) <= kMergeTinyCallee; };
    // A callee left out for the size of the copy is not to come in later, when it is found hot (`noteHot`).
    auto leftOut = [&](std::uint32_t at, const CodeBlock* C) {
        if (at < c->callTargetAt.size() && c->callTargetAt[at])
            c->callTargets[c->callTargetAt[at] - 1].refused = C->uid;
    };
    // `Function.prototype.call` as the engine made it, for the `f.call(...)` sites: the first test of their guard.
    JSValue callNative = JSValue::undefined();
    if (ssaTier && vm.protos.function) {
        const JSValue* slot = vm.protos.function->findOwn(vm, vm.ctx.intern(StringView(u"call")));
        if (slot && isFunction(*slot)) {
            auto* f = static_cast<JSFunction*>(asObject(*slot));
            if ((f->flags & JSFunction::kNative) && f->rare() && f->rare()->native == vm.functionCallNative)
                callNative = *slot;
        }
    }
    // `Function.prototype.apply` as made, for the `f.apply(that, list)` sites; and the shape a list must have made now
    // (`argsListIs`), which the compiled test reads as a constant.
    JSValue applyNative = JSValue::undefined();
    if (ssaTier && vm.protos.function) {
        const JSValue* slot = vm.protos.function->findOwn(vm, vm.ctx.intern(StringView(u"apply")));
        if (slot && isFunction(*slot)) {
            auto* f = static_cast<JSFunction*>(asObject(*slot));
            if ((f->flags & JSFunction::kNative) && f->rare() && f->rare()->native == vm.functionApplyNative)
                applyNative = *slot;
        }
        argsListIs(vm, JSValue::undefined(), 0);
    }
    // Once more (`mergeAgain`): the calls of the loop that turned hot, but none in a function run in place already, nor the
    // long way of one.
    std::int64_t loopEnd = -1;
    for (std::uint32_t j = loop; more && j < n; j = opt::nextOf(*c, j))
        if (opt::jumpTarget(*c, j) == std::int64_t(loop))
            loopEnd = j;
    const bool part = more && loop != ~0u;  // (else the whole block: every call that has turned hot)
    for (std::uint32_t j = part ? loop : 0; j < (part ? std::uint32_t(loopEnd + 1) : n); j = opt::nextOf(*c, j)) {
        const Ins& in = c->code[j];
        const Op op = in.opcode();
        if (op != Op::Call && op != Op::CallSpread && op != Op::New && op != Op::SuperCall && op != Op::GetProp && op != Op::PutProp && op != Op::IterNext && op != Op::GenStep)
            continue;
        if (more && std::any_of(c->inlineSites.begin(), c->inlineSites.end(), [&](const InlineSite& s) {
                return (j >= s.start && j < s.end) || c->leftBehind(s) == j;
            }))
            continue;
        // `o.name` of a getter the site's cache has found on a prototype: its body run in place behind a test of the receiver.
        // A store to a setter's property likewise, the value its argument.
        if (ssaTier && !hot && (in.opcode() == Op::GetProp || in.opcode() == Op::PutProp) && j + 1 < n &&
            c->code[j + 1].opcode() == Op::Cache) {
            const bool set = in.opcode() == Op::PutProp;
            JSValue fn = JSValue::undefined();
            CodeBlock* C = getterAt(vm, *c, j, &fn, set);
            if (C && otherRealm(vm, static_cast<JSFunction*>(asObject(fn))))
                C = nullptr;
            if (C && deeper) {
                // (As for a call: in a function run in place, and none it is in is this one.)
                auto same = [&](const CodeBlock* b) { return b == C || (b->source == C->source && b->srcStart == C->srcStart && b->srcEnd == C->srcEnd); };
                bool within = false, again = same(c);
                for (const InlineSite& s : c->inlineSites) {
                    again = again || s.end == j;
                    if (j >= s.start && j < s.end)
                        within = true, again = again || (s.callee && same(s.callee));
                }
                // (Nor one of objects of many shapes, where the test is a call.)
                if (!within || again || (c->caches[c->code[j + 1].a].flags & InlineCache::kMegaSite))
                    continue;
            }
            const std::uint32_t cost = C ? copySize(C) + C->nregs + 6 : 0;
            if (C && C != c && sameGlobals(*c, *C) && mergeable(vm, C, set ? 1u : 0u)) {
                if (!tiny(C) || (sites.size() < kMergeMaxTinySites && addedTiny + cost <= kMergeMaxTinyAdded)) {
                    addedTiny += tiny(C) ? cost : 0;
                    sites.push_back(Site{j, C});
                    sites.back().cost = tiny(C) ? 0 : cost;
                    sites.back().getter = true;
                    sites.back().setter = set;
                    sites.back().getterFn = fn;
                }
            }
            if (!C && !set && !deeper && c->callProf[j] && !(c->code[j + 1].a < c->caches.size() && (c->caches[c->code[j + 1].a].flags & InlineCache::kMegaSite))) {
                const std::vector<CodeBlock*> traps = calleesAt(vm, *c, j);
                CodeBlock* T = traps.size() == 1 ? traps[0] : nullptr;
                const bool viaFn = T && (T->made != 1 || !T->only || T->only->code != T) && !anyRest(T) && takesSelf(T);
                const std::uint32_t size = T ? std::uint32_t(T->code.size()) + T->nregs + 14 : 0;
                if (T && T != c && sameGlobals(*c, *T) && mergeable(vm, T, 3u, true, false, viaFn ? 2 : 0)) {
                    sites.push_back(Site{j, T});
                    sites.back().cost = size;
                    sites.back().trap = true;
                    sites.back().viaFn = viaFn;
                }
            }
            continue;
        }
        // The generator a `for...of` or a `yield*` steps: its step in place.
        if (ssaTier && (in.opcode() == Op::IterNext || in.opcode() == Op::GenStep)) {
            std::vector<CodeBlock*> steps = hot ? hotCallee(vm, *c, j) : calleesAt(vm, *c, j);
            // (A generator's code from before its calls were taken in place serves only those that began then.)
            if (steps.size() > 1)
                steps.erase(std::remove_if(steps.begin(), steps.end(), [](const CodeBlock* C) { return C->gen && C->gen->of && C->gen->of->mergedCopy; }),
                            steps.end());
            // One generator only: with several at each site, the copies at the next level multiply.
            if (steps.size() != 1)
                continue;
            for (CodeBlock* C : steps) {
                auto same = [&](const CodeBlock* b) { return b->source == C->source && b->srcStart == C->srcStart && b->srcEnd == C->srcEnd; };
                if (!stepMergeable(C) || !sameGlobals(*c, *C) || same(c))
                    continue;
                if (deeper || hot) {
                    bool within = hot, again = false;
                    for (const InlineSite& s : c->inlineSites)
                        if (j >= s.start && j < s.end) {
                            within = true;
                            again = again || (s.callee && same(s.callee));
                        }
                    if (!within || again)
                        continue;
                }
                const std::uint32_t cost = std::uint32_t(C->code.size()) + 8;
                if (normal >= kMergeMaxSites || added + cost > kMergeMaxAdded || c->code.size() + added + cost > (hot ? 3 * kMergeMaxStepped : kMergeMaxStepped))
                    continue;
                added += cost;
                ++normal;
                sites.push_back(Site{j, C});
                sites.back().step = true;
                sites.back().viaFn = takesSelf(C);
            }
            continue;
        }
        // `super(...)` of a constructor run in place here (`SetNewTarget` before it names the parent).
        if (in.opcode() == Op::SuperCall) {
            if (!deeper || !j || c->code[j - 1].opcode() != Op::SetNewTarget || !c->code[j - 1].c || in.a > in.b)
                continue;
            JSFunction* const P = static_cast<JSFunction*>(asObject(c->consts[c->code[j - 1].b]));
            CodeBlock* const C = P->flags & JSFunction::kNative ? nullptr : P->code;
            if (!C || !sameGlobals(*c, *C) || !mergeable(vm, C, in.c, false, true, 0, kMergeMaxCallee, P))
                continue;
            bool again = false;
            for (const InlineSite& s : c->inlineSites)
                again = again || s.end + 1 == j || (j >= s.start && j < s.end && s.callee == C);
            const std::uint32_t cost = copySize(C) + C->nregs + 5;
            if (again)
                continue;
            sites.push_back(Site{j, C});
            sites.back().cost = cost;
            sites.back().construct = true;
            sites.back().self = P;
            continue;
        }
        // `new f(...)` of a constructor the optimizing tier does not run in place itself.
        if (ssaTier && !hot && in.opcode() == Op::New && in.a <= in.b && c->callProf[j] &&
            !(j < c->prof.size() && (c->prof[j] & opt::kProfFailed))) {
            for (CodeBlock* C : calleesAt(vm, *c, j)) {
                if (C == c || !sameGlobals(*c, *C) || !mergeable(vm, C, in.c, false, true) || plainConstructor(*C) ||
                    ((C->flags & CodeBlock::kDerived) && readsNewTarget(c)))
                    continue;
                if (deeper) {
                    // (As for a call: in a function run in place, and none it is in is this one.)
                    auto same = [&](const CodeBlock* b) { return b == C || (b->source == C->source && b->srcStart == C->srcStart && b->srcEnd == C->srcEnd); };
                    bool within = false, again = same(c);
                    for (const InlineSite& s : c->inlineSites) {
                        again = again || s.end == j;
                        if (j >= s.start && j < s.end) {
                            within = true;
                            again = again || (s.callee && same(s.callee));
                        }
                    }
                    if (!within || again)
                        continue;
                    if (readAfterCall(*c, j, in.b + 1u + in.c, in.b + 2u + in.c + C->nregs + 32u, live))
                        continue;
                }
                const std::uint32_t cost = copySize(C) + C->nregs + 5;
                sites.push_back(Site{j, C});
                sites.back().cost = cost;
                sites.back().construct = true;
            }
            continue;
        }
        // `f(a, ...list)`: the source itself (an odd count) or an array the code made (count 0) after the arguments before it.
        const bool spread = ssaTier && in.opcode() == Op::CallSpread;
        if ((in.opcode() != Op::Call && !spread) || in.a > in.b)
            continue;
        if ((spread && !c->callProf[j]) || (hot && in.opcode() != Op::Call))
            continue;
        const CodeBlock::CallTargets* targets =
            !spread && j < c->callTargetAt.size() && c->callTargetAt[j] ? &c->callTargets[c->callTargetAt[j] - 1] : nullptr;
        // The long way met `f.call(...)` of a script function here: the function `call` ran. Or `f.apply(that, list)` with a
        // plain array: the function `apply` ran.
        const bool via = isFunction(callNative) && in.c >= 1 && targets && targets->viaCall;
        const bool apply = !via && isFunction(applyNative) && in.c == 2 && targets && targets->viaApply;
        const std::uint8_t list = spread ? 1 : apply ? 2 : 0;
        // (The arguments that have no registers: a caller that takes this function in calls with all of them instead.)
        if (list && j > 0 && c->code[j - 1].opcode() == Op::RestList)
            continue;
        // A bound function was called here: the profile names its target, which a guard on the code of the function at the
        // site never finds (and whose copy would lack the bound arguments). The call's own bound path runs it.
        JSValue bound = JSValue::undefined();
        unsigned nbound = 0;
        if (!via && !apply && targets && targets->viaBound) {
            if (spread || deeper || hot)
                continue;
            bound = boundAt(vm, *c, j, &nbound);
            if (bound.isUndefined() || targets->viaBound != nbound + 1)
                continue;
        }
        if (!c->callProf[j] && !via && !apply) {
            // No script callee seen: a native array method that calls back, whose loop in JavaScript is run in place.
            JSValue native = JSValue::undefined();
            CodeBlock* C = ssaTier && !hot ? arrayLoopAt(vm, *c, j, &native) : nullptr;
            if (C && deeper) {
                // (As for a call of a script function: in one run in place, and not in this loop.)
                bool within = false, again = false;
                for (const InlineSite& s : c->inlineSites) {
                    again = again || s.end == j;
                    if (j >= s.start && j < s.end)
                        within = true, again = again || s.callee == C;
                }
                if (!within || again || readAfterCall(*c, j, in.b + 2u + in.c, in.b + 2u + in.c + C->nregs + 32u, live))
                    continue;
            }
            const std::uint32_t cost = C ? std::uint32_t(C->code.size()) + C->nregs + 4 : 0;
            if (C && sameGlobals(*c, *C) && mergeable(vm, C, in.c, false, false, 0, kMergeMaxLoop)) {
                sites.push_back(Site{j, C, native});
                sites.back().cost = cost;
            }
            continue;
        }
        // (A call in a loop of the engine run in place here: the callback, with the three arguments every callback gets.)
        bool inEngineLoop = false;
        if (deeper || hot)
            for (const InlineSite& s : c->inlineSites)
                inEngineLoop = inEngineLoop || (j >= s.start && j < s.end && s.callee && (s.callee->flags & CodeBlock::kBuiltin));
        // The one or two numbers of elements a spread list has had: a copy for each.
        std::vector<std::uint8_t> lengths;
        const unsigned met = spread && j < c->elemProf.size() ? c->elemProf[j] : 0u;
        for (unsigned k = 0; k < 15 && __builtin_popcount(met) <= 2; ++k)
            if (met >> k & 1)
                lengths.push_back(std::uint8_t(k));
        if (!spread)
            lengths.push_back(0);
        for (CodeBlock* C : hot ? hotCallee(vm, *c, j) : via || apply ? viaCallee(vm, *c, j) : calleesNow(vm, *c, j))
        for (const std::uint8_t length : lengths) {
            if (CodeBlock* const smaller = ssaTier ? smallerBody(C) : C; smaller != C) {
                if (hot)
                    C = smaller;
                else if (j < c->callTargetAt.size() && c->callTargetAt[j])
                    c->callTargets[c->callTargetAt[j] - 1].later = CodeBlock::CallTargets::kMuchLater;
            }
            // (Of a list that `apply` takes: as many as the callee's parameters.)
            const unsigned listed = apply ? C->nparams : (in.c >> 1) + length;
            if (list && (listed > kMergeMaxListed || inEngineLoop))
                continue;
            if ((inEngineLoop && anyRest(C)) || (list && restRegs(C)))
                continue;
            if (!bound.isUndefined()) {
                // The bound function's target, with the bound and the given arguments as its parameters.
                const CodeBlock* T = static_cast<JSFunction*>(asObject(static_cast<JSFunction*>(asObject(bound))->rare()->boundTarget))->code;
                if ((T != C && T->mergedCopy != C) || anyRest(C) || in.c + nbound > C->nparams)
                    continue;
            }
            // A callback made for the call, of the variables around it: run in place through their boxes.
            std::int64_t closureAt = -1;
            if (inEngineLoop && !list && !via && bound.isUndefined() && C != c && (C->made != 1 || !C->only) && usesUpvals(C)) {
                if (!writers.ok && !writersTried) {
                    writers = writersOf(*c);
                    writersTried = true;
                }
                closureAt = closureOf(*c, writers, j, in.b, C);
            }
            // One of several functions of its code that reads its variables: through the function the call names. So is one that
            // was handed in, the only one so far: the next call may hand in another.
            bool viaFn = ssaTier && closureAt < 0 && !inEngineLoop && bound.isUndefined() && C != c && takesSelf(C);
            if (viaFn && C->made == 1 && C->only && C->only->code == C) {
                if (hasGraphTier() && !writers.ok && !writersTried) {
                    writers = writersOf(*c);
                    writersTried = true;
                }
                viaFn = hasGraphTier() && writers.ok && handedIn(*c, writers, j, in.b);
            }
            if (C == c || !sameGlobals(*c, *C) || (writesNewTarget(C) && readsNewTarget(c)) || !mergeable(vm, C, list ? listed : in.c - (via ? 1u : 0u) + nbound, ssaTier, false,
                                     closureAt >= 0 ? 1 : viaFn ? 2 : 0, kMergeMaxCallee, nullptr, !list && bound.isUndefined() && !anyRest(C))) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                // The audit of callees too large to run in place (docs/jit.md, "Inlining"): each named once.
                if (C != c && runSize(C) > kMergeMaxCallee && std::getenv("T2INL") && refusedNoted().insert(C->uid).second) {
                    // Of the instructions that make a value, how many the profile has seen run: a small share is a short hot
                    // path in a large function, worth a split into a head and the rest.
                    unsigned makers = 0, ran = 0;
                    for (std::uint32_t q = 0; q < C->code.size(); q = opt::nextOf(*C, q)) {
                        const opt::Effects qe = effectsIn(*C, q);
                        if (qe.wr.empty())
                            continue;
                        ++makers;
                        ran += q < C->prof.size() && (C->prof[q] & 0x0B) ? 1u : 0u;
                    }
                    std::fprintf(stderr, "refused: %s%s line %u size %zu > %u, ran %u of %u (called from %s)\n",
                                 (C->flags & CodeBlock::kBuiltin) ? "builtin " : "",
                                 C->name ? toUtf8(static_cast<StringCell*>(C->name)->text()).c_str() : "anon",
                                 C->lines.empty() ? 0u : unsigned(positionLine(C->lines[0])), C->code.size(), kMergeMaxCallee,
                                 ran, makers, c->name ? toUtf8(static_cast<StringCell*>(c->name)->text()).c_str() : "anon");
                }
#endif
                continue;
            }
            if (hot && (via || apply))
                continue;
            if (ssaTier && !hot && comesLater(C)) {
                if (j < c->callTargetAt.size() && c->callTargetAt[j])
                    c->callTargets[c->callTargetAt[j] - 1].later = CodeBlock::CallTargets::kLater;
                continue;
            }
            if (deeper || hot) {
                // In a function run in place, and none it is in is that function (whose block may be another by now).
                auto same = [&](const CodeBlock* b) { return b == C || (b->source == C->source && b->srcStart == C->srcStart && b->srcEnd == C->srcEnd); };
                // (A call left behind functions run in place goes when the last function it still calls is taken in. Of several,
                // taking in more is work that leaves it there.)
                bool within = hot, again = same(c) || !leftFor(vm, *c, j, C, !hot);
                for (const InlineSite& s : c->inlineSites) {
                    // The long way of one run in place, after the literal it makes for itself.
                    again = again || (c->leftBehind(s) == j && c->code[j - 1].opcode() == Op::NewRegExp);
                    if (j >= s.start && j < s.end) {
                        within = true;
                        again = again || (s.callee && same(s.callee));
                    }
                }
                if (!within || again)
                    continue;
                // (Its registers would lie past the call's, where the one around it may keep its arguments.)
                if (readAfterCall(*c, j, in.b + 2u + in.c, in.b + 2u + in.c + C->nregs + 32u, live))
                    continue;
            }
            if (onlyMark) {
                if (j < c->callTargetAt.size() && c->callTargetAt[j])
                    c->callTargets[c->callTargetAt[j] - 1].later = CodeBlock::CallTargets::kMuchLater;
                continue;
            }
            const std::uint32_t cost = copySize(C) + C->nregs + 4;
            if (tiny(C)) {
                if (sites.size() >= kMergeMaxTinySites || addedTiny + cost > kMergeMaxTinyAdded) {
                    leftOut(j, C);
                    continue;
                }
                addedTiny += cost;
                sites.push_back(Site{j, C});
                sites.back().viaCall = via;
                sites.back().list = list;
                sites.back().listed = std::uint8_t(listed);
                sites.back().bound = bound;
                sites.back().nbound = nbound;
                sites.back().closureAt = closureAt, sites.back().viaFn = viaFn;
                continue;
            }
            sites.push_back(Site{j, C});
            sites.back().cost = cost;
            sites.back().viaCall = via;
            sites.back().list = list;
            sites.back().listed = std::uint8_t(listed);
            sites.back().bound = bound;
            sites.back().nbound = nbound;
            sites.back().closureAt = closureAt, sites.back().viaFn = viaFn;
        }
    }
    // The room goes to the callees in the deepest loops first, and of those of one depth to the smallest. (The loop of an array
    // method is one more itself.)
    std::map<std::int64_t, std::uint32_t> loops;  // (the head of each, and its last jump back)
    for (std::uint32_t j = 0; j < n; j = opt::nextOf(*c, j))
        if (const std::int64_t to = opt::jumpTarget(*c, j); to >= 0 && to <= std::int64_t(j))
            loops[to] = j;
    std::vector<std::uint16_t> depth(n, 0);
    for (const auto& [head, end] : loops)
        for (std::int64_t k = head; k <= std::int64_t(end); ++k)
            ++depth[k];
    std::vector<Site*> wanting;
    for (Site& s : sites)
        if (s.cost)
            wanting.push_back(&s);
    const auto level = [&](const Site* s) { return depth[s->at] + !s->native.isUndefined(); };
    std::stable_sort(wanting.begin(), wanting.end(), [&](const Site* a, const Site* b) {
        return level(a) != level(b) ? level(a) > level(b) : a->cost < b->cost;
    });
    for (Site* s : wanting) {
        if (normal < kMergeMaxSites && added + s->cost <= kMergeMaxAdded) {
            added += s->cost;
            ++normal;
            continue;
        }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("T2INL"))
            std::fprintf(stderr, "no room: %s at %u of %s (%u sites, %u added, cost %u)\n",
                         s->callee->name ? toUtf8(static_cast<StringCell*>(s->callee->name)->text()).c_str() : "anon", s->at,
                         c->name ? toUtf8(static_cast<StringCell*>(c->name)->text()).c_str() : "anon", normal, added, s->cost);
#endif
        if (!s->construct && !s->getter && !s->trap && s->native.isUndefined())
            leftOut(s->at, s->callee);
        s->callee = nullptr;
    }
    sites.erase(std::remove_if(sites.begin(), sites.end(), [](const Site& s) { return !s.callee; }), sites.end());
    // A large function is not copied, compiled again and warmed up again for little.
    const bool worth = hot && std::any_of(sites.begin(), sites.end(), [&](const Site& s) {
        return s.at < c->callTargetAt.size() && c->callTargetAt[s.at] && c->callTargets[c->callTargetAt[s.at] - 1].later == CodeBlock::CallTargets::kMuchLater;
    });
    if (onlyMark || sites.empty() || (n > kMergeLarge && (added + addedTiny) < n / 16 && !worth))
        return nullptr;
    if (loop != ~0u) {
        // A large function that loops is copied and compiled again for little: only small ones, or (with the SSA tier)
        // only its calls of tiny callees.
        if (n > kMergeMaxLooping) {
            if (!ssaTier)
                return nullptr;
            // (A loop of the engine stays: the native call it stands for costs several times as much.)
            sites.erase(std::remove_if(sites.begin(), sites.end(),
                                       [&](const Site& s) { return !tiny(s.callee) && s.native.isUndefined(); }),
                        sites.end());
            if (sites.empty())
                return nullptr;
        }
        // The loop runs from its header to its last back edge.
        std::int64_t end = -1;
        for (std::uint32_t j = 0; j < n; j = opt::nextOf(*c, j))
            if (opt::jumpTarget(*c, j) == std::int64_t(loop))
                end = std::max<std::int64_t>(end, j);
        bool inLoop = false;
        for (const Site& s : sites)
            inLoop = inLoop || (s.at >= loop && std::int64_t(s.at) <= end);
        if (!inLoop) {
            if (elsewhere)
                *elsewhere = true;
            return nullptr;
        }
    }

    if (ssaTier)
        for (Site& s : sites) {  // (`ofGlobal`)
            const std::uint16_t self = std::uint16_t(c->code[s.at].b + 1u + (s.viaCall || s.list == 2 ? 1u : 0u));
            const Op op = c->code[s.at].opcode();
            if ((op != Op::Call && op != Op::CallSpread) || s.getter || s.step || !s.bound.isUndefined() || !s.native.isUndefined() ||
                (s.callee->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis)))
                continue;
            // (Its baseline code would say so, but a helper may still be making that.)
            bool readsThis = false;
            entryUndefs(*s.callee, &readsThis);
            if (!readsThis) {
                s.callee->flags |= CodeBlock::kNoThis;
                continue;
            }
            const std::int64_t w = writerBefore(*c, s.at, self);
            if (w < 0 || c->code[std::size_t(w)].opcode() != Op::LoadUndef)
                continue;
            if (!writers.ok && !writersTried) {
                writers = writersOf(*c);
                writersTried = true;
            }
            std::vector<std::uint8_t> seen;
            s.ofGlobal = writers.ok && soleWriter(*c, writers, self, s.at, seen) == w;
        }

    CodeBlock* d = vm.newCodeBlock(c->name, c->length, c->constructor);
    d->flags = c->flags & ~std::uint32_t(CodeBlock::kOrphan);  // (that `c` is in the list, not `d`)
    // A function that names `#x` keeps a `PrivateCache` for each instruction: the copy has those of its instructions,
    // from the block each came from (a cache holds no count).
    bool hasPriv = (c->flags & CodeBlock::kPrivate) != 0;
    for (const Site& s : sites)
        hasPriv = hasPriv || (s.callee->flags & CodeBlock::kPrivate) != 0;
    if (hasPriv)
        d->flags |= CodeBlock::kPrivate;
    d->nparams = c->nparams;
    d->nregs = c->nregs;
    d->thisSlots = c->thisSlots;
    d->file = c->file;
    d->source = c->source;
    d->srcStart = c->srcStart;
    d->srcEnd = c->srcEnd;
    d->upvals = c->upvals;
    d->evalHome = c->evalHome;
    d->consts.reserve(c->consts.size());
    for (JSValue v : c->consts) {
        retain(v);
        d->consts.push_back(v);
    }
    d->atoms.reserve(c->atoms.size());
    for (Key k : c->atoms) {
        detail::incRef(k);
        d->atoms.push_back(k);
    }
    for (std::size_t i = 0; i < c->children.size(); ++i) {
        CodeBlock* child = vm.fullCode(c->children[i]);  // two blocks name it from here on: no stub, which has one place
        ++child->refs;
        d->children.push_back(child);
    }

    // (A table the caller has not made yet is kept all the same when a callee has it: what the callee's sites noted.)
    auto has = [&](auto table) {
        return (c->*table).size() == n ||
               std::any_of(sites.begin(), sites.end(), [&](const Site& s) { return !(s.callee->*table).empty(); });
    };
    const bool hasElemProf = has(&CodeBlock::elemProf), hasElemKinds = has(&CodeBlock::elemKinds),
               hasGlobalRecs = has(&CodeBlock::globalRecs), hasElemSite = has(&CodeBlock::elemSite);
    // (Room for what the sites add at most, so that the tables do not move as they grow.)
    const std::size_t room = n + added + addedTiny;
    d->code.reserve(room);
    d->lines.reserve(room);
    d->prof.reserve(room + c->nparams + 2);
    d->callProf.reserve(room);
    d->callTargetAt.reserve(room);
    if (hasElemProf)
        d->elemProf.reserve(room);
    if (hasElemKinds)
        d->elemKinds.reserve(room);
    if (hasGlobalRecs)
        d->globalRecs.reserve(room);
    if (hasElemSite)
        d->elemSite.reserve(room);
    std::size_t caches = c->caches.size(), targets = c->callTargets.size();
    for (const Site& s : sites) {
        caches += s.callee->caches.size();
        targets += s.callee->callTargets.size() + 1;
    }
    d->caches.reserve(caches);
    d->callTargets.reserve(targets);
    const auto noteOf = [&](const CodeBlock& from, std::uint32_t at) {
        static const LeanVec<std::uint8_t> none;
        const auto& notes = from.tier1 ? from.tier1->graphNotes : vm.copyNotes.of == from.uid ? vm.copyNotes.notes : none;
        // (Not whether a check may leave the callee's loop, nor what overflowed: with this caller's values they may do well.)
        return at < notes.size() ? std::uint8_t(notes[at] & ~(graph::note::NoHoist | graph::note::Overflow)) : std::uint8_t(0);
    };
    LeanVec<std::uint8_t> notes;
    notes.reserve(room + c->nregs);
    // The side tables are kept one entry to an instruction as the code grows.
    auto putSide = [&](const CodeBlock& from, std::uint32_t at, bool call) {
        notes.push_back(noteOf(from, at));
        d->prof.push_back(at < from.prof.size() ? from.prof[at] : std::uint8_t(0));
        d->callProf.push_back(at < from.callProf.size() ? from.callProf[at] : 0);
        std::uint32_t targets = 0;
        if (call) {
            const bool had = at < from.callTargetAt.size() && from.callTargetAt[at];
            d->callTargets.push_back(had ? from.callTargets[from.callTargetAt[at] - 1] : CodeBlock::CallTargets{});
            targets = std::uint32_t(d->callTargets.size());
        }
        d->callTargetAt.push_back(targets);
        if (hasElemProf)
            d->elemProf.push_back(at < from.elemProf.size() ? from.elemProf[at] : std::uint16_t(0));
        if (hasElemKinds)
            d->elemKinds.push_back(at < from.elemKinds.size() ? from.elemKinds[at] : std::uint8_t(0));
        if (hasGlobalRecs)
            d->globalRecs.push_back(at < from.globalRecs.size() ? from.globalRecs[at] : CodeBlock::GlobalRec{});
        std::uint32_t site = 0;
        if (at < from.elemSite.size() && from.elemSite[at]) {
            const std::uint32_t first = from.elemSite[at] - 1;
            site = std::uint32_t(d->elemCaches.size()) + 1;
            for (std::uint32_t w = 0; w < ElemCache::kWays; ++w) {
                ElemCache e = from.elemCaches[first + w];
                if (e.validity)
                    ++e.validity->refs;
                if (e.key)
                    detail::incRef(e.key);
                d->elemCaches.push_back(e);
            }
        }
        if (hasElemSite)
            d->elemSite.push_back(site);
        if (hasPriv)
            d->privCaches.push_back(at < from.privCaches.size() ? from.privCaches[at] : PrivateCache{});
    };
    auto putCache = [&](const CodeBlock& from, std::uint16_t id) -> std::uint16_t {
        if (id == kNoCache || id >= from.caches.size())
            return kNoCache;
        InlineCache ic = from.caches[id];
        if (ic.validity)
            ++ic.validity->refs;
        if (ic.pad && ic.pad <= from.poly.size()) {
            PolyCache pc = from.poly[ic.pad - 1];
            for (std::uint8_t k = 0; k < pc.n; ++k)
                if (pc.e[k].validity)
                    ++pc.e[k].validity->refs;
            d->poly.push_back(pc);
            ic.pad = std::uint16_t(d->poly.size());
        } else {
            ic.pad = 0;
        }
        d->caches.push_back(ic);
        return std::uint16_t(d->caches.size() - 1);
    };
    auto put = [&](Ins in, std::uint32_t line, const CodeBlock& from, std::uint32_t at) {
        d->code.push_back(in);
        d->lines.push_back(line);
        putSide(from, at, in.opcode() == Op::Call || in.opcode() == Op::IterNext || in.opcode() == Op::GenStep);
        return std::uint32_t(d->code.size() - 1);
    };
    auto jumpTo = [&](std::uint32_t from, std::uint32_t to) {
        Ins& in = d->code[from];
        const char* kinds = opKinds(in.opcode());
        if (kinds[1] != '-' && kinds[1] != 'J' && kinds[2] == 'J')  // two operands: 16 bits in c
            in.c = std::uint16_t(std::int16_t(std::int32_t(to) - std::int32_t(from) - 1));
        else
            in.setJump(std::int32_t(to) - std::int32_t(from) - 1);
    };
    bool tooFar = false;
    auto fits16 = [&](std::uint32_t from, std::uint32_t to) {
        const std::int64_t delta = std::int64_t(to) - std::int64_t(from) - 1;
        return delta >= -32768 && delta <= 32767;
    };
    // A callee's function made in place: the callee's child, a child of the copy too (after the caller's own).
    std::map<std::pair<const CodeBlock*, std::uint32_t>, std::uint16_t> childOf;
    auto childFor = [&](const CodeBlock& from, std::uint32_t k) {
        auto it = childOf.find({&from, k});
        if (it != childOf.end())
            return it->second;
        CodeBlock* child = vm.fullCode(from.children[k]);  // two blocks name it from here on: no stub
        ++child->refs;
        d->children.push_back(child);
        const auto at = std::uint16_t(d->children.size() - 1);
        childOf.emplace(std::make_pair(&from, k), at);
        return at;
    };
    std::map<std::pair<const CodeBlock*, std::uint32_t>, std::uint32_t> constOf;
    auto constFor = [&](const CodeBlock& from, std::uint32_t k) {
        auto it = constOf.find({&from, k});
        if (it != constOf.end())
            return it->second;
        retain(from.consts[k]);
        d->consts.push_back(from.consts[k]);
        return constOf[{&from, k}] = std::uint32_t(d->consts.size() - 1);
    };
    std::map<std::pair<const CodeBlock*, std::uint32_t>, std::uint32_t> atomOf;
    auto atomFor = [&](const CodeBlock& from, std::uint32_t k) {
        auto it = atomOf.find({&from, k});
        if (it != atomOf.end())
            return it->second;
        detail::incRef(from.atoms[k]);
        d->atoms.push_back(from.atoms[k]);
        return atomOf[{&from, k}] = std::uint32_t(d->atoms.size() - 1);
    };

    // A RegExp literal that is an argument of a call run in place, where the callee only hands it on as the first argument
    // of a call of its own (`scan(s, /^a/)` with `return s.match(re)`): it is made right before that call, where
    // `NewRegExp` sees the callee and gives the site's one object to the original `match` (`bi::argRegExpLiteral`). A callee
    // of the site that does anything else with it gets it made where its code starts, and so does the call the long way.
    struct Literal
    {
        std::uint32_t at;   ///< the caller's `NewRegExp`
        std::uint16_t reg;  ///< the argument's register
    };
    std::map<std::uint32_t, Literal> literals;  // by the call's index
    std::vector<bool> literalMoved(n, false);
    if (ssaTier) {
        std::vector<bool> target(n + 1, false);
        std::vector<std::uint32_t> starts;
        for (std::uint32_t j = 0; j < n; j = opt::nextOf(*c, j)) {
            starts.push_back(j);
            if (const std::int64_t t = opt::jumpTarget(*c, j); t >= 0)
                target[std::size_t(t)] = true;
        }
        for (const Handler& h : c->handlers)
            target[h.start] = target[h.end] = target[h.target] = true;
        // The one read of the callee's register `p`: a `Mov` to the first argument of the call that follows it.
        auto handsOn = [&](const CodeBlock& C, unsigned p) -> std::int64_t {
            std::vector<bool> reached;
            readBeforeWritten(C, reached);
            const std::uint32_t cn = std::uint32_t(C.code.size());
            std::vector<bool> into(cn + 1, false);
            for (std::uint32_t m = 0; m < cn; m = opt::nextOf(C, m))
                if (const std::int64_t t = opt::jumpTarget(C, m); t >= 0)
                    into[std::size_t(t)] = true;
            std::int64_t at = -1;
            for (std::uint32_t m = 0; m < cn; m = opt::nextOf(C, m)) {
                if (!reached[m])
                    continue;
                const opt::Effects e = effectsIn(C, m);
                if (!e.ok || std::find(e.wr.begin(), e.wr.end(), std::uint16_t(p)) != e.wr.end())
                    return -1;
                if (std::find(e.rd.begin(), e.rd.end(), std::uint16_t(p)) == e.rd.end())
                    continue;
                const Ins& mv = C.code[m];
                if (at >= 0 || mv.opcode() != Op::Mov || mv.b != p || m + 1 >= cn || into[m + 1])
                    return -1;
                const Ins& call = C.code[m + 1];
                if (call.opcode() != Op::Call || call.b + 2u != mv.a || call.c < 1)
                    return -1;
                at = m;
            }
            return at;
        };
        for (std::size_t s = 0; s < sites.size(); ++s) {
            const std::uint32_t k = sites[s].at;
            if (literals.count(k) || !sites[s].native.isUndefined() || sites[s].viaCall || sites[s].list || sites[s].getter ||
                sites[s].construct)
                continue;
            const Ins& call = c->code[k];
            const std::size_t pos = std::size_t(std::lower_bound(starts.begin(), starts.end(), k) - starts.begin());
            for (unsigned j = 0; j < call.c && !literals.count(k); ++j) {
                const std::uint16_t reg = std::uint16_t(call.b + 2u + j);
                // Its writer, with straight code from there to the call that does not name the register.
                std::int64_t made = -1;
                for (std::size_t q = pos; q-- > 0 && !target[starts[q + 1]];) {
                    const std::uint32_t w = starts[q];
                    const opt::Effects e = effectsIn(*c, w);
                    if (!e.ok || opt::jumpTarget(*c, w) >= 0 || std::find(e.rd.begin(), e.rd.end(), reg) != e.rd.end())
                        break;
                    if (std::find(e.wr.begin(), e.wr.end(), reg) != e.wr.end()) {
                        if (c->code[w].opcode() == Op::NewRegExp)
                            made = w;
                        break;
                    }
                    const Op op = c->code[w].opcode();
                    if (op == Op::Ret || op == Op::Throw)
                        break;
                }
                if (made < 0)
                    continue;
                bool any = false;
                for (std::size_t t = s; t < sites.size() && sites[t].at == k; ++t) {
                    sites[t].hand = handsOn(*sites[t].callee, 1u + j);
                    any = any || sites[t].hand >= 0;
                }
                if (any) {
                    literals[k] = Literal{std::uint32_t(made), reg};
                    literalMoved[std::size_t(made)] = true;
                } else {
                    for (std::size_t t = s; t < sites.size() && sites[t].at == k; ++t)
                        sites[t].hand = -1;
                }
            }
        }
    }

    // The caller's instruction `k` (and its cache word) as it was, its registers, names and constants its own.
    std::vector<std::uint32_t> moved(n + 1, 0);
    std::vector<VM::KeyPair> keyPairs;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ownJumps;  // (new index, old target)
    std::vector<Handler> handlers;  // (of what runs in place: before the caller's)
    std::map<std::string_view, std::uint16_t> nameOf;
    auto nameFor = [&](std::string_view text) {
        auto [it, fresh] = nameOf.emplace(text, std::uint16_t(d->atoms.size()));
        if (fresh)
            d->atoms.push_back(vm.internKey(text));
        return it->second;
    };
    for (std::uint32_t k = 0; k < n;) {
        moved[k] = std::uint32_t(d->code.size());
        Ins in = c->code[k];
        const std::uint32_t len = opt::nextOf(*c, k) - k;
        if (in.opcode() == Op::SetNewTarget && std::any_of(sites.begin(), sites.end(), [&](const Site& s) { return s.at == k + 1; })) {
            ++k;  // (`super(...)` run in place needs it on the long way only)
            continue;
        }
        auto site = std::find_if(sites.begin(), sites.end(), [&](const Site& s) { return s.at == k; });
        if (site != sites.end()) {
            const std::uint32_t line = c->lines[k];
            std::vector<std::uint32_t> outs;
            // The caller tests the result right after the call (`if (o.m())`): each return gets its own copy of the test,
            // so no value has to join the returns first. A return that a test of the same register jumps to (`a || b`)
            // gets copies that know the answer and go straight to where the caller's test would.
            std::uint32_t testAt = k + len;
            // (A step's: whether it gave the last value.)
            while (site->step && testAt < n && c->code[testAt].opcode() == Op::Nop)
                ++testAt;
            const bool lastTested = site->step && testAt < n &&
                                    (in.opcode() == Op::GenStep ? c->code[testAt].opcode() == Op::JStrictEqI && c->code[testAt].a == in.c + 1 && c->code[testAt].b == 1
                                                                : c->code[testAt].opcode() == Op::JHole && c->code[testAt].a == in.a);
            const bool tested = ssaTier && testAt < n && !site->step && !site->setter && !site->construct && !site->trap &&
                                (c->code[testAt].opcode() == Op::JTrue || c->code[testAt].opcode() == Op::JFalse) &&
                                c->code[testAt].a == in.a;
            const std::uint32_t testTaken = tested || lastTested ? std::uint32_t(opt::jumpTarget(*c, testAt)) : 0;
            const std::uint32_t testNext = tested || lastTested ? opt::nextOf(*c, testAt) : 0;
            const std::uint16_t proxy = in.b, trapName = in.c;
            if (site->trap)  // (the one site here: the call it stands for)
                in = Ins::make(Op::Call, in.a, std::uint16_t(c->nregs + 1), 3);
            for (; site != sites.end() && site->at == k; ++site) {
                CodeBlock* C = site->callee;
                const unsigned via = site->viaCall || site->list == 2 ? 1u : 0u;
                // (A getter's frame goes past the caller's registers, the receiver as its `this` in its first.)
                // (A step's too, with the generator's function before them: a call in the step takes the registers past its own.)
                const unsigned given = site->step ? c->nregs + 1u : site->getter ? c->nregs : in.b + 1u + via;
                const auto fnReg = std::uint16_t(site->step ? c->nregs : in.b + via);
                const unsigned argc = site->step ? 1u : site->setter ? 1u : site->getter ? 0u : site->list ? site->listed : in.c - via + site->nbound;
                // (A store's receiver is its first operand, the value its third.)
                const std::uint16_t recv = site->setter ? in.a : in.b;
                // (A list is held in the two registers past the callee's while its elements are taken, with their index.)
                // (And the rest parameter's array while it is made, past those.)
                const bool regs = restRegs(C), args = argumentsObject(C) || (regs && !(C->flags & CodeBlock::kRestOnly)), rest = anyRest(C);
                const unsigned params = regs ? vm::restFrom(C) : C->nparams;
                const auto restReg = std::uint16_t(regs ? C->nparams : 1u + C->nparams);
                const unsigned past = (site->list ? 2u : 0u) + (rest ? 1u : 0u);
                SCRIPT_VM_CENSUS(MergedSites);
                std::vector<bool> reached;
                const std::vector<bool> needInit = readBeforeWritten(*C, reached);
                // (The array's elements in registers of their own: where the caller put them, with the callee's registers past
                // them, so that no call it makes has its frame there.)
                const unsigned restFrom = args ? 0u : params;
                const unsigned restCount = argc > restFrom ? argc - restFrom : 0u;
                const bool inPlace = rest && restCount <= 16 && (regs || argsReadInPlace(vm, *C, reached, restCount));
                const auto saveAt = std::uint16_t(given + 1 + restFrom);
                const unsigned inner = inPlace ? given + argc + 1 : given;
                // (All of that is past the arguments too: there may be more of them than the callee has registers.)
                const unsigned beyond = inner + std::max<unsigned>(C->nregs, argc + 1);
                const std::uint16_t restAt = std::uint16_t(beyond + (site->list ? 2u : 0u));
                const unsigned scratch = site->bound.isUndefined() ? 0u : 1u;  // (the bound function, for its guard)
                const unsigned top = beyond + 1 + past + scratch;
                d->nregs = std::max<std::uint32_t>(d->nregs, top);
                if (top > 0xFFF0)
                    tooFar = true;
                // `f.call(...)`: first that the callee is `call` itself (on a function: the register after it).
                std::int64_t guardCall = -1;
                if (via) {
                    const JSValue native = site->list == 2 ? applyNative : callNative;
                    guardCall = put(Ins::make(Op::JNotCode, in.b, std::uint16_t(0), 0), line, *c, k);
                    d->callProf.back() = 0;  // (of a test, how often it failed: `ssa::guardExits`)
                    retain(native);
                    d->consts.push_back(native);
                    d->code[std::size_t(guardCall)].b = std::uint16_t(d->consts.size() - 1);
                }
                if (site->trap) {
                    put(Ins::make(Op::ProxyPart, in.b, proxy, 0), line, *c, n);
                    put(Ins::make(Op::ProxyPart, std::uint16_t(given), proxy, 1), line, *c, n);
                }
                std::uint32_t guard;
                if (site->step) {
                    guard = put(Ins::make(Op::JNotGen, in.b, std::uint16_t(d->consts.size()), 0), line, *c, n);
                    d->consts.push_back(JSValue::int32(std::int32_t(C->gen->of->uid)));
                    if (d->consts.size() > 0xFFFF)
                        tooFar = true;
                    if (site->viaFn)
                        put(Ins::make(Op::GenFn, fnReg, in.b), line, *c, n);
                    put(Ins::make(Op::Mov, std::uint16_t(inner), in.b), line, *c, n);
                    if (in.opcode() == Op::GenStep)
                        put(Ins::make(Op::Mov, std::uint16_t(inner + 1), in.c), line, *c, n);
                    else
                        put(Ins::make(Op::LoadUndef, std::uint16_t(inner + 1)), line, *c, n);
                } else if (site->getter) {
                    // The receiver of the one shape, the chain and the getter as the read's cache found them; that cache
                    // (a copy) next to the test.
                    guard = put(Ins::make(site->setter ? Op::JNotSetter : Op::JNotGetter, recv, std::uint16_t(0), 0), line, *c, n);
                    retain(site->getterFn);
                    d->consts.push_back(site->getterFn);
                    d->code[guard].b = std::uint16_t(d->consts.size() - 1);
                    if (d->consts.size() > 0xFFFF)
                        tooFar = true;
                    put(Ins::make(Op::Cache, putCache(*c, c->code[k + 1].a)), line, *c, n);
                    put(Ins::make(Op::Mov, std::uint16_t(given), recv), line, *c, n);
                    if (site->setter)
                        put(Ins::make(Op::Mov, std::uint16_t(given + 1), in.c), line, *c, n);
                } else {
                // (`JNotCode` wants a `this` a sloppy function takes as it is: for `new`, the function itself stands in until
                // `NewThis` makes it. The call the long way sets the register itself.)
                if (site->construct && !site->self)
                    put(Ins::make(Op::Mov, std::uint16_t(given), in.b), line, *c, n);
                auto konst = [&](JSValue v, std::uint16_t reg) {
                    retain(v);
                    d->consts.push_back(v);
                    Ins load = Ins::make(Op::LoadK, reg);
                    load.b = std::uint16_t((d->consts.size() - 1) & 0xFFFF);
                    load.c = std::uint16_t((d->consts.size() - 1) >> 16);
                    put(load, line, *c, n);
                    if (d->consts.size() > 0xFFFFFFu)
                        tooFar = true;
                };
                if (!site->bound.isUndefined()) {
                    // That bound function itself, then its `this` and arguments before the call's own (moved up first).
                    const auto held = std::uint16_t(beyond + 1 + past);
                    konst(site->bound, held);
                    guard = put(Ins::make(Op::JStrictNe, in.b, held, 0), line, *c, k);
                    put(Ins::make(Op::LoadUndef, held), line, *c, n);
                    const Rare* br = static_cast<JSFunction*>(asObject(site->bound))->rare();
                    for (unsigned p = in.c; p-- > 0;)
                        put(Ins::make(Op::Mov, std::uint16_t(given + 1 + site->nbound + p), std::uint16_t(given + 1 + p)), line, *c, n);
                    for (unsigned p = 0; p < site->nbound; ++p)
                        konst(br->boundArgs->vals()[p], std::uint16_t(given + 1 + p));
                    konst(br->boundThis, std::uint16_t(given));
                } else {
                if (site->ofGlobal)
                    konst(toJSValue(vm.global), std::uint16_t(given));
                guard = put(Ins::make(Op::JNotCode, std::uint16_t(in.b + via), std::uint16_t(0), 0), line, *c, k);
                d->callProf.back() = 0;  // (not the callee)
                {
                    JSValue what = JSValue::int32(std::int32_t(C->uid));
                    for (std::uint32_t m = 0; m < C->code.size(); m = opt::nextOf(*C, m))
                        if (reached[m] && (needsSelf(C->code[m].opcode()) || C->code[m].opcode() == Op::FieldInit) && site->closureAt < 0 && !site->viaFn)
                            what = toJSValue(C->only);
                    if (!site->native.isUndefined())
                        what = site->native;
                    if (site->self)
                        what = toJSValue(site->self);
                    else if (C->flags & CodeBlock::kDerived)
                        what = toJSValue(C->only);
                    retain(what);
                    d->consts.push_back(what);
                    d->code[guard].b = std::uint16_t(d->consts.size() - 1);
                    if (d->consts.size() > 0xFFFF)
                        tooFar = true;
                }
                }
                }
                if (site->trap) {
                    const JSValue name = JSValue::cell(c->atoms[trapName]);
                    retain(name);
                    d->consts.push_back(name);
                    Ins load = Ins::make(Op::LoadK, std::uint16_t(given + 2));
                    load.b = std::uint16_t((d->consts.size() - 1) & 0xFFFF);
                    load.c = std::uint16_t((d->consts.size() - 1) >> 16);
                    put(Ins::make(Op::ProxyPart, std::uint16_t(given + 1), proxy, 2), line, *c, n);
                    put(load, line, *c, n);
                    put(Ins::make(Op::Mov, std::uint16_t(given + 3), proxy), line, *c, n);
                    if (d->consts.size() > 0xFFFFFFu)
                        tooFar = true;
                }
                // `this`, as `new` makes it, in the callee's first register.
                if (site->construct && !site->self)
                    put(Ins::make(Op::NewThis, std::uint16_t(given), in.b), line, *c, n);
                JSFunction* const self = site->self ? site->self : C->only;
                // What `super(...)` in it runs, after the instruction that says so and gives `new.target` to a call of it.
                const auto newTarget = [&] {
                    JSFunction* const P = parentOf(vm, self);
                    retain(toJSValue(P));
                    d->consts.push_back(toJSValue(P));
                    if (d->consts.size() > 0xFFFF)
                        tooFar = true;
                    put(Ins::make(Op::SetNewTarget, site->self ? c->code[k - 1].a : in.b, std::uint16_t(d->consts.size() - 1), 1), line, *c, n);
                };
                if (site->construct && (C->flags & CodeBlock::kImplicit)) {
                    // The constructor of a class without one: `super(...args)` with the arguments there are, then the fields.
                    const std::uint32_t cl = C->lines[0], body = std::uint32_t(d->code.size());
                    const auto base = std::uint16_t(given + argc + 1);
                    d->nregs = std::max<std::uint32_t>(d->nregs, base + argc + 3u);
                    put(Ins::make(Op::GetSuperCtorOf, base, fnReg), cl, *C, ~0u);
                    put(Ins::make(Op::Mov, std::uint16_t(base + 1), std::uint16_t(given)), cl, *C, ~0u);
                    for (unsigned p = 0; p < argc; ++p)
                        put(Ins::make(Op::Mov, std::uint16_t(base + 2 + p), std::uint16_t(given + 1 + p)), cl, *C, ~0u);
                    newTarget();
                    put(Ins::make(Op::SuperCall, base, base, std::uint16_t(argc)), cl, *C, ~0u);
                    put(Ins::make(Op::Mov, std::uint16_t(given), base), cl, *C, ~0u);
                    if (const JSValue init = fieldInitOf(self); isFunction(init)) {
                        retain(init);
                        d->consts.push_back(init);
                        Ins load = Ins::make(Op::LoadK, base);
                        load.b = std::uint16_t((d->consts.size() - 1) & 0xFFFF);
                        load.c = std::uint16_t((d->consts.size() - 1) >> 16);
                        put(load, cl, *C, ~0u);
                        put(Ins::make(Op::Mov, std::uint16_t(base + 1), std::uint16_t(given)), cl, *C, ~0u);
                        const std::uint32_t at = put(Ins::make(Op::Call, base, base, 0), cl, *C, ~0u);
                        d->callProf[at] = static_cast<JSFunction*>(asObject(init))->code->uid;
                    }
                    put(Ins::make(Op::Mov, in.a, std::uint16_t(given)), cl, *C, ~0u);
                    for (unsigned r = 0; r < 2 * argc + 3; ++r)
                        if (given + r != in.a)
                            put(Ins::make(Op::LoadUndef, std::uint16_t(given + r)), cl, *C, ~0u);
                    outs.push_back(put(Ins::make(Op::Jmp), cl, *C, ~0u));
                    d->inlineSites.push_back(InlineSite{body, std::uint32_t(d->code.size()), guard, C});
                    ++C->refs;
                    if (fits16(guard, std::uint32_t(d->code.size())))
                        jumpTo(guard, std::uint32_t(d->code.size()));
                    else
                        tooFar = true;
                    continue;
                }
                // The list (behind the arguments before it): of the length this copy is for, then each element in its
                // parameter's register, read as `list[k]` is. (These instructions have no profile of their own yet.)
                std::int64_t guardList = -1;
                if (site->list) {
                    const unsigned before = site->list == 1 ? in.c >> 1 : 0u;
                    const auto list = std::uint16_t(given + 1 + before), held = std::uint16_t(beyond), at = std::uint16_t(held + 1);
                    const std::uint16_t want = std::uint16_t((argc - before) | (site->list == 1 && (in.c & 1) ? 0x8000u : 0u));
                    guardList = put(Ins::make(Op::JNotArgs, list, want, 0), line, *c, n);
                    put(Ins::make(Op::Mov, held, list), line, *c, n);
                    for (unsigned p = before; p < argc; ++p) {
                        put(Ins::make(Op::LoadInt, at, std::uint16_t(p - before)), line, *c, n);
                        put(Ins::make(Op::GetElem, std::uint16_t(given + 1 + p), held, at), line, *c, n);
                    }
                    put(Ins::make(Op::LoadUndef, held), line, *c, n);
                    put(Ins::make(Op::LoadUndef, at), line, *c, n);
                }
                const auto literal = literals.find(k);
                if (literal != literals.end() && site->hand < 0) {
                    const Ins& lit = c->code[literal->second.at];
                    put(Ins::make(Op::NewRegExp, literal->second.reg, lit.b, lit.c), line, *c, literal->second.at);
                }
                // The arguments past the parameters, into the rest parameter's array before the callee's registers they lie
                // in are set.
                // (Or all of them, into its `arguments` object: `NewArray` with c 2 makes one.)
                if (rest && inPlace) {
                    for (unsigned p = 0; p <= std::min(argc, params); ++p)
                        put(Ins::make(Op::Mov, std::uint16_t(inner + p), std::uint16_t(given + p)), line, *c, n);
                } else if (rest) {
                    put(Ins::make(Op::NewArray, restAt, std::uint16_t(restCount), args ? 2 : 0), line, *c, n);
                    for (unsigned p = restFrom; p < argc; ++p)
                        put(Ins::make(Op::ArrayPush, restAt, std::uint16_t(inner + 1 + p)), line, *c, n);
                }
                for (unsigned p = argc; p < params; ++p)
                    put(Ins::make(Op::LoadUndef, std::uint16_t(inner + 1 + p)), line, *c, k);
                for (unsigned r = 1u + C->nparams; r < C->nregs; ++r)
                    if (needInit[r])
                        put(Ins::make(Op::LoadUndef, std::uint16_t(inner + r)), line, *c, k);
                if (rest && inPlace) {
                    put(Ins::make(Op::LoadUndef, std::uint16_t(inner + restReg)), line, *c, n);
                } else if (rest) {
                    put(Ins::make(Op::Mov, std::uint16_t(inner + restReg), restAt), line, *c, n);
                    put(Ins::make(Op::LoadUndef, restAt), line, *c, n);
                }
                const unsigned used = std::max(C->nregs, 1u + argc);  // (more arguments than it takes lie past its registers)
                const std::uint32_t body = std::uint32_t(d->code.size());
                const std::uint32_t cn = std::uint32_t(C->code.size());
                std::vector<std::uint32_t> cmoved(cn + 1, 0);
                std::vector<std::pair<std::uint32_t, std::uint32_t>> calleeJumps;
                // Per instruction of the callee: a test (1 `JTrue`, 2 `JFalse`) of a register that jumps to the return of
                // that register; with 4, the register holds a boolean there (a compare right before made it, and nothing
                // else jumps to the test). `known`: where the copies of a return are, by the test (its kind and register).
                std::vector<std::uint8_t> toRet(cn, 0);
                std::vector<std::uint32_t> retOf(cn, 0);
                std::map<std::pair<std::uint32_t, unsigned>, std::uint32_t> known;
                std::vector<std::pair<std::uint32_t, std::pair<std::uint32_t, unsigned>>> knownJumps;
                if (tested) {
                    std::vector<bool> target(cn + 1, false);
                    for (std::uint32_t m = 0; m < cn; m = opt::nextOf(*C, m))
                        if (const std::int64_t t = opt::jumpTarget(*C, m); t >= 0)
                            target[std::size_t(t)] = true;
                    std::uint32_t prev = cn;
                    for (std::uint32_t m = 0; m < cn; prev = m, m = opt::nextOf(*C, m)) {
                        const Ins& j = C->code[m];
                        const std::int64_t t = opt::jumpTarget(*C, m);
                        if (!reached[m] || (j.opcode() != Op::JTrue && j.opcode() != Op::JFalse) || t < 0 || t >= cn)
                            continue;
                        // The return, or a move into the register it returns.
                        std::uint32_t ret = std::uint32_t(t);
                        std::uint16_t reg = j.a;
                        if (C->code[ret].opcode() == Op::Mov && C->code[ret].b == reg && ret + 1 < cn) {
                            reg = C->code[ret].a;
                            ++ret;
                        }
                        if (C->code[ret].opcode() != Op::Ret || C->code[ret].a != reg)
                            continue;
                        retOf[m] = ret;
                        toRet[m] = j.opcode() == Op::JTrue ? 1 : 2;
                        if (prev < cn && !target[m] && C->code[prev].a == j.a) {
                            switch (C->code[prev].opcode()) {
                            case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::Ne: case Op::StrictEq:
                            case Op::StrictNe: case Op::Not: case Op::In: case Op::InstanceOf:
                                toRet[m] |= 4;
                                break;
                            default:
                                break;
                            }
                        }
                    }
                }
                // (The elements' registers let go with the callee's.)
                auto releaseSaved = [&](std::uint32_t m) {
                    if (inPlace)
                        for (unsigned q = 0; q <= argc; ++q)
                            put(Ins::make(Op::LoadUndef, std::uint16_t(given + q)), C->lines[m], *C, m);
                };
                const bool stand = regs && restCallsStand(C);
                const bool awaited = in.opcode() == Op::Call && k + len < n && awaitsResult(&c->code[k + len], in.a);
                bool lengthRead = false;
                for (std::uint32_t m = 0; m < cn; ++m) {
                    cmoved[m] = std::uint32_t(d->code.size());
                    Ins ci = C->code[m];
                    const Op op = ci.opcode();
                    const bool live = op == Op::Cache ? m > 0 && reached[m - 1] : reached[m];
                    if (!live) {
                        put(Ins::make(Op::Nop), C->lines[m], *C, m);
                        continue;
                    }
                    if (op == Op::Cache && lengthRead) {
                        lengthRead = false;
                        put(Ins::make(Op::Nop), C->lines[m], *C, m);
                        continue;
                    }
                    if (regs && op == Op::JNotRest)
                        continue;
                    if (op == Op::ArgCount) {
                        put(Ins::make(Op::LoadInt, std::uint16_t(ci.a + inner), std::uint16_t(argc)), C->lines[m], *C, m);
                        continue;
                    }
                    if (op == Op::NewTarget) {
                        // The constructor that `new` names (of `super(...)` what the one around it has), undefined in a call.
                        put(site->construct ? Ins::make(Op::Mov, std::uint16_t(ci.a + inner), site->self ? c->code[k - 1].a : in.b)
                                            : Ins::make(Op::LoadUndef, std::uint16_t(ci.a + inner)), C->lines[m], *C, m);
                        continue;
                    }
                    if (regs && op == Op::Mov && ci.b > params && ci.b < restReg) {
                        // (Not needed where the call itself takes the arguments from where they are.)
                        const unsigned q = ci.b - params - 1u;
                        if (!stand)
                            put(q < restCount ? Ins::make(Op::Mov, std::uint16_t(ci.a + inner), std::uint16_t(saveAt + q))
                                              : Ins::make(Op::LoadUndef, std::uint16_t(ci.a + inner)), C->lines[m], *C, m);
                        continue;
                    }
                    if (stand && m > 0 && C->code[m - 1].opcode() == Op::JNotRest) {
                        const std::uint32_t lead = ci.c - C->code[m - 1].a, at = ci.b + inner + 2u + lead;
                        for (unsigned q = 0; q < restCount; ++q)
                            put(Ins::make(Op::Mov, std::uint16_t(at + q), std::uint16_t(saveAt + q)), C->lines[m], *C, ~0u);
                        put(Ins::make(op, std::uint16_t(ci.a + inner), std::uint16_t(ci.b + inner), std::uint16_t(lead + restCount)), C->lines[m], *C, m);
                        d->nregs = std::max<std::uint32_t>(d->nregs, at + restCount + 1);
                        continue;
                    }
                    if (regs && op == Op::JNotBuiltin) {
                        retain(vm.functionApplyFn);
                        d->consts.push_back(vm.functionApplyFn);
                        calleeJumps.emplace_back(put(Ins::make(Op::JNotCode, std::uint16_t(ci.a + inner), std::uint16_t(d->consts.size() - 1), 0), C->lines[m], *C, ~0u),
                                                 std::uint32_t(opt::jumpTarget(*C, m)));
                        if (d->consts.size() > 0xFFFF)
                            tooFar = true;
                        continue;
                    }
                    if (regs && op == Op::RestList) {
                        // The array of them (one, however often it is asked for): the arguments object goes on as it is, and what
                        // the array of a rest parameter iterates goes behind the arguments before it.
                        const auto own = std::uint16_t(inner + restReg), to = std::uint16_t(ci.b + inner);
                        const std::uint32_t made = put(Ins::make(Op::JNotUndefined, own), C->lines[m], *C, ~0u);
                        put(Ins::make(Op::NewArray, own, std::uint16_t(restCount), args ? 2 : 0), C->lines[m], *C, ~0u);
                        for (unsigned q = 0; q < restCount; ++q)
                            put(Ins::make(Op::ArrayPush, own, std::uint16_t(saveAt + q)), C->lines[m], *C, ~0u);
                        if (args && (C->flags & CodeBlock::kArgsCallee)) {
                            detail::incRef(vm.atoms.callee);
                            d->atoms.push_back(vm.atoms.callee);
                            put(Ins::make(Op::DefMethod, own, std::uint16_t(d->atoms.size() - 1), std::uint16_t(in.b + via)), C->lines[m], *C, ~0u);
                            if (d->atoms.size() > 0xFFFF)
                                tooFar = true;
                        }
                        jumpTo(made, std::uint32_t(d->code.size()));
                        if (args || ci.c == CodeBlock::kRestItself) {
                            put(Ins::make(Op::Mov, to, own), C->lines[m], *C, ~0u);
                            continue;
                        }
                        const auto list = std::uint16_t(to + ci.c), it = std::uint16_t(list + 1), v = std::uint16_t(it + 2);
                        put(Ins::make(Op::NewArray, list, 0), C->lines[m], *C, ~0u);
                        for (unsigned q = 0; q < ci.c; ++q)
                            put(Ins::make(Op::ArrayPush, list, std::uint16_t(to + q)), C->lines[m], *C, ~0u);
                        put(Ins::make(Op::IterInit, it, own), C->lines[m], *C, ~0u);
                        const std::uint32_t next = put(Ins::make(Op::IterNext, v, it, 0), C->lines[m], *C, ~0u);
                        const std::uint32_t end = put(Ins::make(Op::JHole, v), C->lines[m], *C, ~0u);
                        put(Ins::make(Op::ArrayPush, list, v), C->lines[m], *C, ~0u);
                        jumpTo(put(Ins::make(Op::Jmp), C->lines[m], *C, ~0u), next);
                        jumpTo(end, std::uint32_t(d->code.size()));
                        put(Ins::make(Op::Mov, to, list), C->lines[m], *C, ~0u);
                        d->nregs = std::max<std::uint32_t>(d->nregs, v + 1u);
                        continue;
                    }
                    if (inPlace && !regs && op == Op::GetProp && ci.b == restReg) {
                        // (`argsReadInPlace`: its `length`.)
                        put(Ins::make(Op::LoadInt, std::uint16_t(ci.a + inner), std::uint16_t(restCount)), C->lines[m], *C, m);
                        lengthRead = true;
                        continue;
                    }
                    if (inPlace && op == Op::GetElem && ci.b == restReg) {
                        // Its element: the index compared with each position (3 instructions each), else the array made
                        // and read (count + 3), then on.
                        const auto dst = std::uint16_t(ci.a + inner), idx = std::uint16_t(ci.c + inner);
                        const auto made = restAt;
                        const std::uint32_t end = std::uint32_t(d->code.size()) + 3 * restCount + restCount + 3;
                        for (unsigned q = 0; q < restCount; ++q) {
                            Ins test = Ins::make(Op::JStrictNeI, idx, std::uint16_t(q));
                            test.c = 2;
                            put(test, C->lines[m], *C, ~0u);
                            put(Ins::make(Op::Mov, dst, std::uint16_t(saveAt + q)), C->lines[m], *C, ~0u);
                            const std::uint32_t j = put(Ins::make(Op::Jmp), C->lines[m], *C, ~0u);
                            d->code[j].setJump(std::int32_t(end) - std::int32_t(j) - 1);
                        }
                        put(Ins::make(Op::NewArray, made, std::uint16_t(restCount), args ? 2 : 0), C->lines[m], *C, ~0u);
                        for (unsigned q = 0; q < restCount; ++q)
                            put(Ins::make(Op::ArrayPush, made, std::uint16_t(saveAt + q)), C->lines[m], *C, ~0u);
                        put(Ins::make(Op::GetElem, dst, made, idx), C->lines[m], *C, m);
                        put(Ins::make(Op::LoadUndef, made), C->lines[m], *C, ~0u);
                        continue;
                    }
                    if (inPlace && op == Op::Mov && ci.b == restReg) {
                        // (`argsReadInPlace`: it is the list of the call right after.)
                        put(Ins::make(Op::LoadUndef, std::uint16_t(ci.a + inner)), C->lines[m], *C, m);
                        continue;
                    }
                    if (inPlace && !regs && (op == Op::Call || op == Op::CallSpread) && m > 0 && handsOn(*C, m - 1, restReg)) {
                        // `f.apply(that, list)` with `apply` as made (`f(...list)` with the iteration of arrays as made): `f`
                        // called with the elements. Otherwise the list is made, and the call is as it was.
                        const bool apply = op == Op::Call;
                        const auto fn = std::uint16_t(ci.b + inner + (apply ? 1 : 0)), at = std::uint16_t(fn + 2);
                        std::uint32_t other;
                        if (apply) {
                            other = put(Ins::make(Op::JNotCode, std::uint16_t(ci.b + inner), std::uint16_t(0), 0), C->lines[m], *C, ~0u);
                            retain(vm.functionApplyFn);
                            d->consts.push_back(vm.functionApplyFn);
                            d->code[other].b = std::uint16_t(d->consts.size() - 1);
                            if (d->consts.size() > 0xFFFF)
                                tooFar = true;
                        } else {
                            other = put(Ins::make(Op::JNotArrayIter), C->lines[m], *C, ~0u);
                        }
                        for (unsigned q = 0; q < restCount; ++q)
                            put(Ins::make(Op::Mov, std::uint16_t(at + q), std::uint16_t(saveAt + q)), C->lines[m], *C, ~0u);
                        const std::uint32_t plain = put(Ins::make(Op::Call, std::uint16_t(ci.a + inner), fn, std::uint16_t(restCount)), C->lines[m], *C, m);
                        if (apply) {
                            CodeBlock::CallTargets& t = d->callTargets[d->callTargetAt[plain] - 1];
                            d->callProf[plain] = t.viaApply && t.viaUid != ~std::uint64_t(0) ? t.viaUid : 0;
                            t = CodeBlock::CallTargets{};
                        }
                        const std::uint32_t done = put(Ins::make(Op::Jmp), C->lines[m], *C, ~0u);
                        jumpTo(other, std::uint32_t(d->code.size()));
                        put(Ins::make(Op::NewArray, at, std::uint16_t(restCount), args ? 2 : 0), C->lines[m], *C, ~0u);
                        for (unsigned q = 0; q < restCount; ++q)
                            put(Ins::make(Op::ArrayPush, at, std::uint16_t(saveAt + q)), C->lines[m], *C, ~0u);
                        if (args && (C->flags & CodeBlock::kArgsCallee)) {
                            detail::incRef(vm.atoms.callee);
                            d->atoms.push_back(vm.atoms.callee);
                            put(Ins::make(Op::DefMethod, at, std::uint16_t(d->atoms.size() - 1), std::uint16_t(in.b + via)), C->lines[m], *C, ~0u);
                            if (d->atoms.size() > 0xFFFF)
                                tooFar = true;
                        }
                        put(Ins::make(op, std::uint16_t(ci.a + inner), std::uint16_t(ci.b + inner), ci.c), C->lines[m], *C, ~0u);
                        jumpTo(done, std::uint32_t(d->code.size()));
                        d->nregs = std::max<std::uint32_t>(d->nregs, at + restCount + 1);
                        continue;
                    }
                    if (literal != literals.end() && std::int64_t(m) == site->hand) {
                        const Ins& lit = c->code[literal->second.at];
                        put(Ins::make(Op::NewRegExp, std::uint16_t(ci.a + inner), lit.b, lit.c), C->lines[m], *C, m);
                        continue;
                    }
                    if (site->step && op == Op::GenRaw)  // (told by the register it names, below)
                        continue;
                    if (site->step && op == Op::Ret) {
                        // A step comes back with a value, or with an inner iterator's result, or done (`GenEnd` before it).
                        const std::uint32_t cl = C->lines[m];
                        const bool last = C->code[m - 1].opcode() == Op::GenEnd;
                        const bool raw = !last && m >= 2 && C->code[m - 2].opcode() == Op::GenRaw;
                        const auto rawReg = std::uint16_t(raw ? C->code[m - 2].b + inner : 0);
                        const auto from = std::uint16_t(ci.a + inner);
                        auto leave = [&](bool isLast) {
                            const std::uint32_t at = put(Ins::make(Op::Jmp), cl, *C, cn);
                            if (lastTested)
                                ownJumps.emplace_back(at, isLast ? testTaken : testNext);
                            else
                                outs.push_back(at);
                        };
                        auto end = [&] {
                            put(Ins::make(Op::LoadUndef, std::uint16_t(in.b + 1u)), cl, *C, cn);
                            put(Ins::make(in.c ? Op::LoadUndef : Op::LoadHole, in.a), cl, *C, cn);
                            leave(true);
                        };
                        const auto t = std::uint16_t(inner + 2);
                        auto read = [&](std::uint16_t to, std::string_view name) {
                            put(Ins::make(Op::GetProp, to, from, nameFor(name)), cl, *C, cn);
                            d->caches.emplace_back();
                            put(Ins::make(Op::Cache, std::uint16_t(d->caches.size() - 1)), cl, *C, cn);
                        };
                        if (in.opcode() == Op::GenStep) {
                            const auto what = std::uint16_t(in.c + 1u);
                            put(raw ? Ins::make(Op::Mov, what, rawReg) : Ins::make(Op::LoadInt, what, last ? 1 : 0), cl, *C, cn);
                            if (raw) {
                                // The inner iterator's result object says to each `yield*` whether it is done.
                                const std::uint32_t test = put(Ins::make(Op::JStrictNeI, what, 2), cl, *C, cn);
                                read(t, "done");
                                const std::uint32_t more = put(Ins::make(Op::JFalse, t), cl, *C, cn);
                                read(in.a, "value");
                                put(Ins::make(Op::LoadInt, what, 1), cl, *C, cn);
                                leave(true);
                                jumpTo(test, std::uint32_t(d->code.size()));
                                jumpTo(more, std::uint32_t(d->code.size()));
                            }
                            put(Ins::make(Op::Mov, in.a, from), cl, *C, cn);
                            leave(last);
                        } else if (last) {
                            end();
                        } else {
                            if (raw) {
                                // The result object's `done` and `value`, as the loop reads them of any iterator's.
                                const std::uint32_t test = put(Ins::make(Op::JStrictNeI, rawReg, 2), cl, *C, cn);
                                read(t, "done");
                                const std::uint32_t more = put(Ins::make(Op::JFalse, t), cl, *C, cn);
                                end();
                                jumpTo(more, std::uint32_t(d->code.size()));
                                read(in.a, "value");
                                leave(false);
                                jumpTo(test, std::uint32_t(d->code.size()));
                            }
                            put(Ins::make(Op::Mov, in.a, from), cl, *C, cn);
                            leave(false);
                        }
                        continue;
                    }
                    if (op == Op::Ret) {
                        // The value to the call's destination, the registers let go as the frame of a call would have on its
                        // way out, then on after the call.
                        // (A trap's answer is checked first: the proxy is in the caller's register, which the result may
                        // take. A register past the window would not do: a call that the trap makes has its frame there.)
                        if (site->trap)
                            put(Ins::make(Op::TrapResult, std::uint16_t(ci.a + inner), proxy, trapName), C->lines[m], *C, m);
                        if (!site->setter)
                            put(Ins::make(Op::Mov, in.a, std::uint16_t((site->construct ? 0 : ci.a) + inner)), C->lines[m], *C, m);
                        for (unsigned r = 0; r < used; ++r)
                            put(Ins::make(Op::LoadUndef, std::uint16_t(inner + r)), C->lines[m], *C, m);
                        releaseSaved(m);
                        if (site->trap)
                            put(Ins::make(Op::LoadUndef, in.b), C->lines[m], *C, m);
                        if (!tested) {
                            outs.push_back(put(Ins::make(Op::Jmp), C->lines[m], *C, m));
                            continue;
                        }
                        ownJumps.emplace_back(put(c->code[testAt], c->lines[testAt], *c, testAt), testTaken);
                        ownJumps.emplace_back(put(Ins::make(Op::Jmp), C->lines[m], *C, m), testNext);
                        for (std::uint32_t j = 0; j < cn; j = opt::nextOf(*C, j)) {
                            const unsigned what = unsigned(toRet[j]) | unsigned(C->code[j].a) << 8;
                            if (!toRet[j] || retOf[j] != m || known.count({m, what}))
                                continue;
                            // The register is true-like (`JTrue` jumped) or false-like here.
                            const bool truthy = (toRet[j] & 3) == 1;
                            known[{m, what}] = std::uint32_t(d->code.size());
                            if (toRet[j] & 4)
                                put(Ins::make(truthy ? Op::LoadTrue : Op::LoadFalse, in.a), C->lines[m], *C, m);
                            else
                                put(Ins::make(Op::Mov, in.a, std::uint16_t(C->code[j].a + inner)), C->lines[m], *C, m);
                            for (unsigned r = 0; r < used; ++r)
                                put(Ins::make(Op::LoadUndef, std::uint16_t(inner + r)), C->lines[m], *C, m);
                            releaseSaved(m);
                            const bool taken = truthy == (c->code[testAt].opcode() == Op::JTrue);
                            ownJumps.emplace_back(put(Ins::make(Op::Jmp), C->lines[m], *C, m), taken ? testTaken : testNext);
                        }
                        continue;
                    }
                    if (startsOther(C) && (op == Op::AsyncEnter || op == Op::AsyncLeave)) {
                        // (Its frame is the caller's: the job's when the caller's is.)
                        put(Ins::make(Op::Nop), C->lines[m], *C, m);
                        continue;
                    }
                    if (startsOther(C) && op == Op::JNotAwaited && !awaited) {
                        // The caller goes on after the call: no `await` in it goes on at once.
                        calleeJumps.emplace_back(put(Ins::make(Op::Jmp), C->lines[m], *C, m), std::uint32_t(opt::jumpTarget(*C, m)));
                        continue;
                    }
                    if (op == Op::AsyncRet && ci.c == 2)
                        ci.c = awaited;
                    if (op == Op::FieldInit) {
                        // Fixed when the class was made: the one function of this code has it, or none.
                        const JSValue init = fieldInitOf(self);
                        if (init.isUndefined()) {
                            put(Ins::make(Op::LoadUndef, std::uint16_t(ci.a + inner)), C->lines[m], *C, m);
                        } else {
                            retain(init);
                            d->consts.push_back(init);
                            Ins load = Ins::make(Op::LoadK, std::uint16_t(ci.a + inner));
                            load.b = std::uint16_t((d->consts.size() - 1) & 0xFFFF);
                            load.c = std::uint16_t((d->consts.size() - 1) >> 16);
                            put(load, C->lines[m], *C, m);
                            if (d->consts.size() > 0xFFFFFFu)
                                tooFar = true;
                        }
                        continue;
                    }
                    if (site->closureAt >= 0 && (op == Op::GetUpval || op == Op::PutUpval)) {
                        // Through the box the caller's `Closure` took, or the caller's own variable.
                        const Ins& made = c->code[std::size_t(site->closureAt)];
                        const bool store = op == Op::PutUpval;
                        const UpvalDesc& ud = C->upvals[store ? ci.a : ci.b];
                        if (ud.fromParentLocal) {
                            const auto box = std::uint16_t(ud.index + closureBase(made));
                            put(store ? Ins::make(Op::PutBox, box, std::uint16_t(ci.b + inner))
                                      : Ins::make(Op::GetBox, std::uint16_t(ci.a + inner), box),
                                C->lines[m], *C, m);
                        } else {
                            put(store ? Ins::make(Op::PutUpval, ud.index, std::uint16_t(ci.b + inner))
                                      : Ins::make(Op::GetUpval, std::uint16_t(ci.a + inner), ud.index),
                                C->lines[m], *C, m);
                        }
                        continue;
                    }
                    if (site->viaFn && needsSelf(op)) {
                        // Through the function in the call's register.
                        if (op == Op::LoadCallee) {
                            put(Ins::make(Op::Mov, std::uint16_t(ci.a + inner), fnReg), C->lines[m], *C, m);
                        } else if (op == Op::GetUpval) {
                            const auto reg = std::uint16_t(ci.a + inner);
                            put(Ins::make(Op::FnBox, reg, fnReg, ci.b), C->lines[m], *C, m);
                            put(Ins::make(Op::GetBox, reg, reg), C->lines[m], *C, m);
                        } else {
                            const auto reg = std::uint16_t(inner + C->nregs);
                            put(Ins::make(Op::FnBox, reg, fnReg, ci.a), C->lines[m], *C, m);
                            put(Ins::make(Op::PutBox, reg, std::uint16_t(ci.b + inner)), C->lines[m], *C, m);
                            put(Ins::make(Op::LoadUndef, reg), C->lines[m], *C, m);
                        }
                        continue;
                    }
                    if (needsSelf(op)) {
                        const bool store = op == Op::PutUpval;
                        const std::uint32_t upval = store ? ci.a : ci.b;
                        const std::uint16_t reg = std::uint16_t(inner + (store ? C->nregs : ci.a));
                        const JSValue kv = op == Op::LoadCallee ? toJSValue(self) : JSValue::cell(reinterpret_cast<CellPtr>(self->upvals()[upval]));
                        retain(kv);
                        d->consts.push_back(kv);
                        Ins load = Ins::make(Op::LoadK, reg);
                        load.b = std::uint16_t((d->consts.size() - 1) & 0xFFFF);
                        load.c = std::uint16_t((d->consts.size() - 1) >> 16);
                        put(load, C->lines[m], *C, m);
                        if (op == Op::GetUpval)
                            put(Ins::make(Op::GetBox, reg, reg), C->lines[m], *C, m);
                        if (store) {
                            put(Ins::make(Op::PutBox, reg, std::uint16_t(ci.b + inner)), C->lines[m], *C, m);
                            put(Ins::make(Op::LoadUndef, reg), C->lines[m], *C, m);
                        }
                        if (d->consts.size() > 0xFFFFFFu)
                            tooFar = true;
                        continue;
                    }
                    if (site->construct && op == Op::GetSuperCtor) {
                        put(Ins::make(Op::GetSuperCtorOf, std::uint16_t(ci.a + inner), fnReg), C->lines[m], *C, m);
                        continue;
                    }
                    if (site->construct && op == Op::SuperCall && (C->flags & CodeBlock::kDerived))
                        newTarget();
                    if (op == Op::SetNewTarget && ci.c) {
                        ci.a = std::uint16_t(ci.a + inner);
                        ci.b = std::uint16_t(constFor(*C, ci.b));
                        if (d->consts.size() > 0xFFFF)
                            tooFar = true;
                    } else if (op == Op::Cache) {
                        ci.a = putCache(*C, ci.a);
                    } else if (op == Op::Closure) {
                        ci.a = std::uint16_t(ci.a + inner);
                        ci.b = childFor(*C, ci.b);
                        const auto& up = d->children[ci.b]->upvals;
                        if (std::any_of(up.begin(), up.end(), [](const UpvalDesc& u) { return !u.fromParentLocal; }))
                            ci.c |= kClosureOfFn;
                        ci.c = std::uint16_t(ci.c + inner);
                        if (d->children.size() > 0xFFFF || inner + C->nregs >= kClosureOfFn)
                            tooFar = true;
                    } else {
                        const char* kinds = opKinds(op);
                        std::uint16_t* fields[3] = {&ci.a, &ci.b, &ci.c};
                        for (int f = 0; f < 3; ++f) {
                            if (kinds[f] == 'R') {
                                *fields[f] = std::uint16_t(*fields[f] + inner);
                            } else if (kinds[f] == 'A') {
                                *fields[f] = std::uint16_t(atomFor(*C, *fields[f]));
                            } else if (kinds[f] == 'K') {
                                if (op == Op::LoadK) {
                                    const std::uint32_t idx = constFor(*C, ci.kIndex());
                                    ci.b = std::uint16_t(idx & 0xFFFF);
                                    ci.c = std::uint16_t(idx >> 16);
                                } else {
                                    *fields[f] = std::uint16_t(constFor(*C, *fields[f]));
                                }
                            }
                        }
                        if (d->atoms.size() > 0xFFFF || d->consts.size() > 0xFFFFFFu)
                            tooFar = true;
                    }
                    const std::uint32_t at = put(ci, C->lines[m], *C, m);
                    if (op == Op::Call && !site->native.isUndefined()) {
                        // What the shared loop has seen its callback be says nothing of this caller's: the function the
                        // caller makes for the call, when it makes one there, else nothing (this copy learns its own).
                        const std::int64_t w = writerBefore(*C, m, C->code[m].b);
                        if (w >= 0 && C->code[std::size_t(w)].opcode() == Op::Mov && C->code[std::size_t(w)].b == 1) {
                            d->callProf[at] = callbackGiven(vm, *c, k);
                            if (d->callTargetAt[at])
                                d->callTargets[d->callTargetAt[at] - 1] = CodeBlock::CallTargets{};
                        }
                    }
                    const std::int64_t t = op == Op::Cache ? -1 : opt::jumpTarget(*C, m);
                    if (t >= 0 && toRet[m])
                        knownJumps.emplace_back(at, std::make_pair(retOf[m], unsigned(toRet[m]) | unsigned(C->code[m].a) << 8));
                    else if (t >= 0)
                        calleeJumps.emplace_back(at, std::uint32_t(t));
                }
                cmoved[cn] = std::uint32_t(d->code.size());
                vm.copyKeyPairs(C, cmoved, keyPairs);
                for (const auto& [at, t] : calleeJumps) {
                    const char* kinds = opKinds(d->code[at].opcode());
                    if (kinds[1] != '-' && kinds[1] != 'J' && kinds[2] == 'J' && !fits16(at, cmoved[t]))
                        tooFar = true;
                    else
                        jumpTo(at, cmoved[t]);
                }
                for (const auto& [at, t] : knownJumps)
                    jumpTo(at, known.at(t));
                d->inlineSites.push_back(InlineSite{body, std::uint32_t(d->code.size()), guard, C});
                ++C->refs;
                // A step's own handlers, and one around all of it: a generator that throws is done.
                for (const Handler& h : C->handlers)
                    handlers.push_back(Handler{cmoved[h.start], cmoved[h.end], cmoved[h.target], std::uint16_t(h.reg + inner), h.isCatch});
                if (site->step) {
                    const auto thrown = std::uint16_t(inner + 2);
                    handlers.push_back(Handler{body, std::uint32_t(d->code.size()), std::uint32_t(d->code.size()), thrown});
                    put(Ins::make(Op::GenEnd, in.b, std::uint16_t(C->gen->of->suspendMax)), line, *c, n);
                    if (in.opcode() == Op::IterNext)
                        put(Ins::make(Op::LoadUndef, std::uint16_t(in.b + 1u)), line, *c, n);
                    put(Ins::make(Op::Throw, thrown), line, *c, n);
                }
                // A callee that is itself a merged copy brings the calls it runs in place.
                for (const InlineSite& s : C->inlineSites) {
                    d->inlineSites.push_back(InlineSite{cmoved[s.start], cmoved[s.end], cmoved[s.site], s.callee});
                    if (s.callee)
                        ++s.callee->refs;
                }
                // The guard's miss goes to the next one's, or to the call the long way, which falls through to what follows.
                if (!fits16(guard, std::uint32_t(d->code.size())) ||
                    (guardCall >= 0 && !fits16(std::uint32_t(guardCall), std::uint32_t(d->code.size()))) ||
                    (guardList >= 0 && !fits16(std::uint32_t(guardList), std::uint32_t(d->code.size()))))
                    tooFar = true;
                else {
                    jumpTo(guard, std::uint32_t(d->code.size()));
                    if (guardCall >= 0)
                        jumpTo(std::uint32_t(guardCall), std::uint32_t(d->code.size()));
                    if (guardList >= 0)
                        jumpTo(std::uint32_t(guardList), std::uint32_t(d->code.size()));
                }
                if (site->ofGlobal)
                    put(Ins::make(Op::LoadUndef, std::uint16_t(given)), line, *c, n);
            }
            if (const auto literal = literals.find(k); literal != literals.end()) {
                const Ins& lit = c->code[literal->second.at];
                put(Ins::make(Op::NewRegExp, literal->second.reg, lit.b, lit.c), c->lines[k], *c, literal->second.at);
            }
            if (in.opcode() == Op::SuperCall)
                put(c->code[k - 1], c->lines[k - 1], *c, k - 1);
            // The call and its cache word, as they were.
            for (std::uint32_t m = 0; m < len; ++m) {
                Ins x = c->code[k + m];
                if (x.opcode() == Op::Cache)
                    x.a = putCache(*c, x.a);
                put(x, c->lines[k + m], *c, k + m);
            }
            for (std::uint32_t at : outs)
                jumpTo(at, std::uint32_t(d->code.size()));
            k += len;
            continue;
        }
        std::int64_t out = -1;
        if (const JSValue reflectGet = ssaTier ? reflectGetAt(vm, *c, k) : JSValue::undefined(); !reflectGet.isUndefined()) {
            // The read of a data property without the call, which is the long way for what a getter answers.
            const auto got = std::uint16_t(c->nregs);
            d->nregs = std::max<std::uint32_t>(d->nregs, c->nregs + 1u);
            retain(reflectGet);
            d->consts.push_back(reflectGet);
            if (d->consts.size() > 0xFFFF)
                tooFar = true;
            const std::uint32_t line = c->lines[k];
            const std::uint32_t guard = put(Ins::make(Op::JNotCode, in.b, std::uint16_t(d->consts.size() - 1), 0), line, *c, n);
            put(Ins::make(Op::ReflectRead, got, std::uint16_t(in.b + 2), std::uint16_t(in.b + 3)), line, *c, n);
            const std::uint32_t none = put(Ins::make(Op::JHole, got), line, *c, n);
            put(Ins::make(Op::Mov, in.a, got), line, *c, n);
            out = put(Ins::make(Op::Jmp), line, *c, n);
            jumpTo(guard, std::uint32_t(d->code.size()));
            jumpTo(none, std::uint32_t(d->code.size()));
        }
        for (std::uint32_t m = 0; m < len; ++m) {
            Ins x = c->code[k + m];
            if (x.opcode() == Op::Cache)
                x.a = putCache(*c, x.a);
            if (literalMoved[k + m])
                x = Ins::make(Op::LoadUndef, x.a);
            const std::uint32_t at = put(x, c->lines[k + m], *c, k + m);
            const std::int64_t t = x.opcode() == Op::Cache ? -1 : opt::jumpTarget(*c, k + m);
            if (t >= 0)
                ownJumps.emplace_back(at, std::uint32_t(t));
        }
        if (out >= 0)
            jumpTo(std::uint32_t(out), std::uint32_t(d->code.size()));
        k += len;
    }
    moved[n] = std::uint32_t(d->code.size());
    for (const auto& [at, t] : ownJumps) {
        const char* kinds = opKinds(d->code[at].opcode());
        if (kinds[1] != '-' && kinds[1] != 'J' && kinds[2] == 'J' && !fits16(at, moved[t]))
            tooFar = true;
        else
            jumpTo(at, moved[t]);
    }
    for (const Handler& h : handlers)
        d->handlers.push_back(h);
    for (const Handler& h : c->handlers) {
        Handler g = h;
        g.start = moved[h.start];
        g.end = moved[h.end];
        g.target = moved[h.target];
        d->handlers.push_back(g);
    }
    if (!tooFar)
        forwardFreshArrays(vm, *d, [&](Ins in, std::uint32_t line) { return put(in, line, *d, ~0u); }, jumpTo, fits16);
    // The parameters' feedback, past the instructions'.
    for (std::uint32_t p = 0; p < c->nparams + 2u; ++p)
        d->prof.push_back(n + p < c->prof.size() ? c->prof[n + p] : std::uint8_t(0));
    for (std::uint32_t r = 0; r < d->nregs; ++r)
        notes.push_back(r < c->nregs ? noteOf(*c, n + r) : std::uint8_t(0));
    vm.copyNotes.of = d->uid;
    vm.copyNotes.notes = std::move(notes);
    if (tooFar || d->code.size() > (ssaTier ? kMergeMaxTotalSsa : kMergeMaxTotal)) {
        vm.dropCopy(d);
        return nullptr;
    }
    vm.copyKeyPairs(c, moved, keyPairs);
    if (!keyPairs.empty())
        vm.keyPairs[d] = std::move(keyPairs);
    for (const InlineSite& s : c->inlineSites) {
        d->inlineSites.push_back(InlineSite{moved[s.start], moved[s.end], moved[s.site], s.callee});
        if (s.callee)
            ++s.callee->refs;
    }
    for (const InlineSite& s : d->inlineSites)
        d->tries.mixedStrict = d->tries.mixedStrict || (s.callee && ((s.callee->flags ^ d->flags) & CodeBlock::kStrict));
    // The loop heads of the first block, where they are now (`CodeBlock::loopHeads` of a copy): through `c`'s own pairs
    // when `c` is a copy already. (A step's code has functions run in place too, and is the first block.)
    if (deeper || c->mergedFrom) {
        for (std::size_t k = 0; k + 1 < c->loopHeads.size(); k += 2) {
            d->loopHeads.push_back(c->loopHeads[k]);
            d->loopHeads.push_back(moved[c->loopHeads[k + 1]]);
        }
    } else {
        for (std::uint32_t j = 0; j < n; j = opt::nextOf(*c, j)) {
            const std::int64_t t = opt::jumpTarget(*c, j);
            if (t < 0 || t > std::int64_t(j))
                continue;
            bool seen = false;
            for (std::size_t k = 0; k < d->loopHeads.size(); k += 2)
                seen = seen || d->loopHeads[k] == std::uint32_t(t);
            if (!seen) {
                d->loopHeads.push_back(std::uint32_t(t));
                d->loopHeads.push_back(moved[std::size_t(t)]);
            }
        }
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("T2INL")) {
        auto nm = [](const CodeBlock* b) { return b->name ? toUtf8(static_cast<StringCell*>(b->name)->text()) : std::string("anon"); };
        std::fprintf(stderr, "merge%s %s line %u: %zu -> %zu instructions, sites:", hot ? " (hot)" : more ? " (loop)" : "", nm(c).c_str(),
                     c->lines.empty() ? 0u : unsigned(positionLine(c->lines[0])), c->code.size(), d->code.size());
        for (const Site& s : sites)
            std::fprintf(stderr, " %s:%u@%u", nm(s.callee).c_str(), s.callee->lines.empty() ? 0u : unsigned(positionLine(s.callee->lines[0])), s.at);
        std::fprintf(stderr, "\n");
        if (std::getenv("T2INL")[0] == '2')
            std::fputs(dump(*d).c_str(), stderr);
    }
#endif
    return d;
}

/// `d`, a copy of `c` with calls run in place, with the calls in those run in place too, or null for null.
CodeBlock* mergeLevels(VM& vm, CodeBlock* c, CodeBlock* d)
{
    for (unsigned level = 1; d && level < kMergeMaxLevels && ssaTierMode() >= 2; ++level) {
        CodeBlock* e = mergeOnce(vm, d, ~0u, true);
        if (!e)
            break;
        vm.dropCopy(d);
        d = e;
    }
    // (The calls that one more level would take in: each when it is found hot.)
    if (d && ssaTierMode() >= 2)
        mergeOnce(vm, d, ~0u, true, false, false, nullptr, true);
    if (d) {
        d->mergedFrom = c;
        d->mergeTried = true;
        d->rootUid = c->rootUid;
        for (CodeBlock::CallTargets& t : d->callTargets)
            t.hot = 0, t.hits = 0;  // (what `noteHot` finds in the copy is what the copy has not in place)
        // (Of a function made later, the code run in place for the first one is not: its call is looked at when it is hot.)
        for (const InlineSite& s : d->inlineSites)
            if (const std::uint32_t at = d->leftBehind(s);
                d->code[s.site].opcode() == Op::JNotCode && !d->consts[d->code[s.site].b].isInt32() && at < d->callTargetAt.size() && d->callTargetAt[at])
                if (std::uint8_t& later = d->callTargets[d->callTargetAt[at] - 1].later; !later)
                    later = CodeBlock::CallTargets::kLater;
        if (c->gen && (c->gen->of || c->gen->starts)) {
            d->gen = new GenPlan;
            d->gen->of = c->gen->of;
            d->gen->starts = c->gen->starts;
            if (d->gen->of)
                ++d->gen->of->refs;
            if (d->gen->starts)
                ++d->gen->starts->refs;
        }
    }
    return d;
}

}  // namespace

CodeBlock* mergeInline(VM& vm, CodeBlock* c, std::uint32_t loop, bool* elsewhere)
{
    if (c->mergeTried)
        return nullptr;
    c->mergeTried = true;
    const VM::NoCollect noCollect(vm.ctx);
    return mergeLevels(vm, c, mergeOnce(vm, c, loop, false, false, false, elsewhere));
}

CodeBlock* mergeAgain(VM& vm, CodeBlock* c, std::uint32_t loop, bool all)
{
    const VM::NoCollect noCollect(vm.ctx);
    CodeBlock* d = mergeLevels(vm, c, mergeOnce(vm, c, loop, false, !all && loop == ~0u, all || loop != ~0u));
    if (d)
        d->merges.again = std::uint8_t(c->merges.again + 1);
    return d;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
