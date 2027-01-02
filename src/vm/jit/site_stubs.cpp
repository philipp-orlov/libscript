// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The calls and the element accesses of the baseline code, once for all functions. The code of such
// a site is more than a thousand bytes, which take longer to write than most sites run.

#include "baseline_internal.hpp"

#if defined(SCRIPT_VM_BASELINE)

namespace script {
namespace internal {
namespace vm {

/// The operations of `Site::Arith`.
constexpr Op kArithSites[] = {Op::Add, Op::Sub, Op::Mul, Op::Div, Op::Mod, Op::BitAnd, Op::BitOr, Op::BitXor, Op::Shl, Op::Shr,
                              Op::UShr, Op::AddI, Op::SubI, Op::MulI, Op::ModI, Op::BitAndI, Op::BitOrI, Op::BitXorI, Op::ShlI,
                              Op::ShrI, Op::UShrI, Op::Inc, Op::Dec};
static_assert(std::size(kArithSites) < 24);
/// The first eleven of these as they are done, for each of them.
static constexpr unsigned arithKind(unsigned k) noexcept { return k < 11 ? k : k < 14 ? k - 11 : k < 21 ? k - 10 : 0; }

constexpr HelperFn kSiteHelpers[] = {
    &helperThunk<jitGetProp>, &helperThunk<jitPutProp>, &helperThunk<jitStartStopped>, &helperThunk<jitArith>,
    &helperThunk<jitBinary>, &helperThunk<jitClosure>, &helperThunk<jitInitProp>, &helperThunk<jitGetGlobal>,
    &helperThunk<jitPromiseNew>, &helperThunk<jitToConcat>, &helperThunk<jitPromiseSettle>, &helperThunk<jitIterPair>,
    &helperThunk<jitDelegateCall>, &helperThunk<jitIterInit>, &helperThunk<jitGetSuperCtor>,
    &helperThunk<jitNewArray>, &helperThunk<jitBinaryImm>, &helperThunk<jitIn>, &helperThunk<jitToString>,
    &helperThunk<jitStrCat>, &helperThunk<jitAppendAll>, &helperThunk<jitToNumber>, &helperThunk<jitCopyBox>,
    &helperThunk<jitRestSlice>, &helperThunk<jitSpreadObj>, &helperThunk<jitSpreadArr>,
    &helperThunk<jitRestList>, &helperThunk<jitForInHas>, &helperThunk<jitAsyncEnd>, &helperThunk<jitIterNext>,
    &helperThunk<jitGenStep>, &helperThunk<jitAsyncGenNext>, &helperThunk<jitDelegateDone>,
    &helperThunk<jitGetIteratorObj>, &helperThunk<jitNewRegExp>, &helperThunk<jitSharedRegExp>,
    &helperThunk<jitEnvHas>, &helperThunk<jitArgMap>, &helperThunk<jitArgLoad>, &helperThunk<jitArgStore>,
    &helperThunk<jitDefPrivMethod>, &helperThunk<jitIterBegin>, &helperThunk<jitIterClose>, &helperThunk<jitUnary>,
    &helperThunk<jitFreshThisIfBound>, &helperThunk<jitNewThis>, &helperThunk<jitProxyPart>,
    &helperThunk<jitTrapResult>, &helperThunk<jitNewBox>, &helperThunk<jitNewObject>, &helperThunk<jitNewArrayFilled>,
    &helperThunk<jitArrayPush>, &helperThunk<jitAppend>, &helperThunk<jitStepOne>, &helperThunk<jitInstanceOf>,
    &helperThunk<jitKeysOf>, &helperThunk<jitGetSuperProp>, &helperThunk<jitGetElem>, &helperThunk<jitDefPrivate>,
    &helperThunk<jitPutElem>, &helperThunk<jitPutGlobal>, &helperThunk<jitGenOp>,
    &helperThunk<jitNewClass>, &helperThunk<jitDefMember>, &helperThunk<jitDelete>,
};
static_assert(std::size(kSiteHelpers) <= unsigned(Site::Step) - unsigned(Site::Helper));

/// The code of every `Site`, made once; null members where there is no room for it.
void* const* siteTable(VM& vm, CodeBlock* code)
{
    static const auto table = [&] {
        std::array<void*, unsigned(Site::Count)> t{};
        Baseline(vm, code).writeSites(t.data());
        return t;
    }();
    return table.data();
}

/// What an exit at instruction `i` would note, before there is one.
void noteAhead(CodeBlock& code, std::size_t i, std::uint8_t note) noexcept
{
    if (!code.tier1)
        return;
    auto& notes = code.tier1->graphNotes;
    try {
        if (notes.empty())
            notes.assign(code.code.size() + code.nregs, 0);
    } catch (...) {
        return;  // (no memory: the exit will say it)
    }
    notes[i] |= note;
}

/// The comparison `i` has met `a` and `b`, not both of them numbers.
static void noteOrder(CodeBlock& code, std::size_t i, JSValue a, JSValue b) noexcept
{
    noteAhead(code, i, graph::note::NotNum);
    if (i < code.prof.size())
        for (JSValue v : {a, b})
            if (isBigInt(v))
                code.prof[i] |= profBit(v);
}

/// `x < y`, `<=`, `>`, `>=` (`k`) of two strings, or of values that are numbers without a string being read or a script run
/// for it: 0 or 1; 2 for others, which the interpreter compares.
/// `fr`, `index`: the instruction that asks. What optimized code would learn there by failing it is told ahead, or it would be
/// made again for each such place after the other: at one in eight, as one odd value is not to make a place slow.
static SCRIPT_JIT_ABI std::uint64_t siteOrder(std::uint64_t x, std::uint64_t y, std::uint64_t k, Frame* fr, std::uint64_t index, VM* vm) noexcept
{
    const JSValue a = JSValue::raw(x), b = JSValue::raw(y);
    vm->orderSample = vm->orderSample * 1664525u + 1013904223u;
    if (!(vm->orderSample >> 29) && !((a.isNumber() || a.isBool()) && (b.isNumber() || b.isBool())))
        noteOrder(*fr->code, std::size_t(index), a, b);
    if (isString(a) && isString(b)) {
        const int c = compareStrings(a, b);
        return k == 0 ? c < 0 : k == 1 ? c <= 0 : k == 2 ? c > 0 : c >= 0;
    }
    if (a.isCell() || b.isCell() || a.isHole() || b.isHole())
        return 2;
    const auto number = [](JSValue v) { return v.isNumber() ? v.asNumber() : v.isUndefined() ? std::nan("") : v.isBool() ? double(v.asBool()) : 0.0; };
    const double p = number(a), q = number(b);
    return k == 0 ? p < q : k == 1 ? p <= q : k == 2 ? p > q : p >= q;
}

/// Whether the sites of the code made here call the shared code; with what that needs of the VM made.
bool Baseline::sitesReady(VM& vm, CodeBlock* code)
{
    if (!vm.siteCode[0]) {
        void* const* t = siteTable(vm, code);
        if (!t[0] || reinterpret_cast<const char*>(&vm.siteCode[unsigned(Site::Count)]) - reinterpret_cast<const char*>(&vm) > 32000 || !vm.megaTable())
            return false;
        std::copy_n(t, unsigned(Site::Count), vm.siteCode);
        for (unsigned k = 0; k < 8; ++k)
            vm::release(vm.typeofName(k));  // (kept by the VM)
        vm.siteHeap = vm.ctx.traced;
        vm.siteContext = &vm.ctx;
    }
    if (!vm.arrayRootShape)
        vm.arrayRootShape = vm.rootShapeFor(vm.protos.array, 0)->id;
    vm.holeStoreCell();
    return true;
}

/// The call of `s` for instruction `i`: what it could not finish here goes to `left_`.
void Baseline::site(Site s, std::uint32_t i)
{
    a_.movImm(RSI, i);
    siteCall(s);
    a_.jz32(RDX, left_, true);
}

void Baseline::siteCall(Site s)
{
    a_.callSite(unsigned(s));
    Label after;
    a_.bind(after);  // (what the assembler knew of the registers is gone)
}

/// The spread call `i` through the shared code, from code of any tier: its result in rax, or on at `exc`. False when there is none.
bool Baseline::spreadSite(std::uint32_t i, Label& exc)
{
    if (!vm_.siteCode[unsigned(Site::CallSpread)])
        return false;
    a_.movImm(RSI, i);
    siteCall(Site::CallSpread);
    a_.aluI32(7, RDX, 1);
    a_.jcc(CE, exc);
    a_.jcc(CA, tail_);
    return true;
}

/// The same for the call or the `new` `i`, whose profile has its tables (`needCallTables`).
bool Baseline::callSite(std::uint32_t i, Label& exc)
{
    const Ins& in = code_->code[i];
    const Site s = in.opcode() == Op::New ? Site::New : Site::Call;
    if (!vm_.siteCode[unsigned(s)])
        return false;
    if (s == Site::Call) {
        a_.mov(RAX, R(in.b));
        a_.lea(R9, R(in.b + 1u));
        a_.movImm(RDI, std::uint64_t(in.c) << 32 | in.a);
    }
    a_.movImm(RSI, i);
    siteCall(s);
    a_.aluI32(7, RDX, 1);
    a_.jcc(CE, exc);
    a_.jcc(CA, tail_);
    return true;
}

/// The site of `helper` to `s`; false when it has none.
bool Baseline::siteOf(HelperFn helper, Site& s)
{
    const auto at = std::find(std::begin(kSiteHelpers), std::end(kSiteHelpers), helper);
    s = Site(unsigned(Site::Helper) + unsigned(at - std::begin(kSiteHelpers)));
    return at != std::end(kSiteHelpers);
}

/// The operands of an instruction, in rax, rcx and r8; one of them may be what the last instruction made (`have_`).
void Baseline::operands(unsigned x, unsigned y, unsigned z)
{
    if (have_ != kNoReg && have_ == y)
        a_.mov(RCX, haveIn_);
    if (have_ != kNoReg && have_ == z)
        a_.mov(R8, haveIn_);
    if (have_ != x)
        a_.mov(RAX, R(x));
    else if (haveIn_ != RAX)
        a_.mov(RAX, haveIn_);
    if (y != kNoReg && have_ != y)
        a_.mov(RCX, R(y));
    if (z != kNoReg && have_ != z)
        a_.mov(R8, R(z));
}

/// What instruction `i` made, in `v`: to its register, and the next instruction may find it where it is.
void Baseline::result(unsigned dst, Reg v)
{
    a_.mov(R(dst), v);
    made_ = dst;
    madeIn_ = v;
}

/// Whether instruction `i` takes register `r` by `operands`.
bool Baseline::takes(std::uint32_t i, unsigned r) const
{
    const Ins& in = code_->code[i];
    switch (in.opcode()) {
    case Op::GetProp: case Op::TypeOf: case Op::Not: case Op::Mov: case Op::Inc: case Op::Dec: case Op::AddI: case Op::SubI:
    case Op::MulI: case Op::ModI: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI:
        return in.b == r;
    case Op::GetElem: case Op::InstanceOf: case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::Ne:
    case Op::StrictEq: case Op::StrictNe: case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::BitAnd:
    case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr:
        return in.b == r || in.c == r;
    case Op::PutElem: return in.a == r || in.b == r || in.c == r;
    case Op::PutProp: return in.a == r || in.c == r;
    case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe: case Op::JNotGt:
    case Op::JNotGe: case Op::JStrictNe: case Op::JStrictEq: case Op::JEq: case Op::JNe:
        return in.a == r || in.b == r;
    case Op::JLtI: case Op::JLeI: case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI:
    case Op::JNotGeI: case Op::JTrue: case Op::JFalse: case Op::Ret:
        return in.a == r;
    default: return false;
    }
}

/// Instruction `i` with the common case in line at most and the rest in the shared code; false when the general templates
/// are to make it.
bool Baseline::shortSite(std::uint32_t i, const Ins& in)
{
    const Op op = in.opcode();
    switch (op) {
    case Op::Call:
        needCallTables();
        if (code_->prof.empty())  // (code that nobody has interpreted yet)
            code_->prof.assign(code_->code.size() + code_->nparams + 2, 0);
        a_.mov(RAX, R(in.b));
        a_.lea(R9, R(in.b + 1u));
        a_.movImm(RDI, std::uint64_t(in.c) << 32 | in.a);
        site(Site::Call, i);
        result(in.a);
        return true;
    case Op::CallSpread:
        needCallTables();
        if (code_->elemProf.empty())
            code_->elemProf.assign(code_->code.size(), 0);
        site(Site::CallSpread, i);
        write(in.a, RAX);
        return true;
    case Op::New:
        needCallTables();
        site(Site::New, i);
        result(in.a);
        return true;
    case Op::GetElem: case Op::PutElem:
        if (code_->elemProf.empty())
            code_->elemProf.assign(code_->code.size(), 0);
        if (code_->elemKinds.empty())
            code_->elemKinds.assign(code_->code.size(), 0);
        if (code_->prof.empty())  // (code that nobody has interpreted yet)
            code_->prof.assign(code_->code.size() + code_->nparams + 2, 0);
        if (op == Op::GetElem)
            operands(in.b, in.c);
        else
            operands(in.a, in.b, in.c);
        if (shortElem(i, in) || shortPrivate(i, in))
            return true;
        site(op == Op::GetElem ? Site::GetElem : Site::PutElem, i);
        if (op == Op::GetElem)
            result(in.a);
        return true;
    case Op::GetGlobal: case Op::GetGlobalOrUndef:
        code_->ensureGlobalRecs();
        // (Read often in code that runs little else: the place's record is given, and its register written here.)
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(code_->globalRecAt(i)));
        if (const std::uint64_t word = *wordsAt(i)) {
            // Where it was when this was made, as long as the record says so.
            Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back();
            static_assert(offsetof(CodeBlock::GlobalRec, epoch) == 0 && offsetof(CodeBlock::GlobalRec, index) == 4);
            a_.mov32(RAX, mem(RCX, 0));
            a_.alu32(7, RAX, mem(R12, kVmGlobalEpoch));
            a_.jcc(CNE, other);
            a_.cmpI32(mem(RCX, 4), std::int32_t(word >> 32));
            a_.jcc(CNE, other);
            a_.mov(RDX, mem(R12, vmOffset(&vm_.global)));
            a_.mov(RDX, mem(RDX, kObjSlots));
            a_.mov(RAX, mem(RDX, std::int32_t(8 * (std::uint32_t(word) - 1))));
            a_.bind(done);
            result(in.a);
            cold_.push_back([this, i, &other, &done] {
                a_.bind(other);
                site(Site::GetGlobal, i);
                a_.jmp(done);
            });
            return true;
        }
        site(Site::GetGlobal, i);
        result(in.a);
        return true;
    case Op::GetProp: return shortGet(i, in);
    case Op::PutProp: return shortPut(i, in);
    case Op::TypeOf:
        operands(in.b);
        site(Site::TypeOf, i);
        result(in.a);
        return true;
    case Op::InstanceOf:
        operands(in.b, in.c);
        site(Site::InstanceOf, i);
        result(in.a);
        return true;
    case Op::Not: case Op::JTrue: case Op::JFalse: {
        // A boolean here; what is true of the rest there.
        Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back(), &yes = coldLabels_.emplace_back();
        operands(op == Op::Not ? in.b : in.a);
        if (op == Op::Not) {
            static_assert(kTrue == (kFalse ^ 1));
            a_.lea(RDX, mem(RAX, -std::int32_t(kFalse)));
            a_.cmpI(RDX, 1);
            a_.jcc(CA, other);
            a_.aluI(6, RAX, 1);
            a_.bind(done);
            result(in.a);
            cold_.push_back([this, &other, &done] {
                a_.bind(other);
                siteCall(Site::Truth);
                a_.aluI32(5, RAX, -std::int32_t(kFalse));
                a_.aluI(6, RAX, 1);
                a_.jmp(done);
            });
            return true;
        }
        const std::uint32_t target = i + 1 + std::uint32_t(in.jump());
        a_.cmpI(RAX, std::int32_t(op == Op::JTrue ? kFalse : kTrue));
        a_.jcc(CE, done);
        a_.cmpI(RAX, std::int32_t(op == Op::JTrue ? kTrue : kFalse));
        a_.jcc(CNE, other);
        a_.bind(yes);
        go(i, target);
        a_.bind(done);
        cold_.push_back([this, &other, &done, &yes, jumps = op == Op::JTrue] {
            a_.bind(other);
            siteCall(Site::Truth);
            a_.jz32(RAX, yes, jumps);
            a_.jmp(done);
        });
        return true;
    }
    case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe:
        return !big_ && shortCompare(i, in);
    case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe: case Op::JNotGt:
    case Op::JNotGe: case Op::JStrictNe: case Op::JStrictEq: case Op::JEq: case Op::JNe:
    case Op::JLtI: case Op::JLeI: case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI:
    case Op::JNotGeI:
        return !big_ && shortCompare(i, in);
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::BitAnd: case Op::BitOr: case Op::BitXor:
    case Op::Shl: case Op::Shr: case Op::UShr: case Op::AddI: case Op::SubI: case Op::MulI: case Op::ModI: case Op::BitAndI:
    case Op::BitOrI: case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::Inc: case Op::Dec:
        return !big_ && shortArith(i, in);
    default:
        return false;
    }
}

/// An element of the one kind of array the site has met so far, with the operands as `Site::GetElem` and `PutElem` have them.
bool Baseline::shortElem(std::uint32_t i, const Ins& in)
{
    using E = ElemKind;
    using namespace elemprof;
    const bool get = in.opcode() == Op::GetElem;
    const std::uint16_t met = elemProfAt(i);
    ObjClass cls = ObjClass::TypedArray;
    E kind = E::Count;
    switch (met) {
    case kArray: cls = ObjClass::Array; break;
    case kIntArray:
        if (!get)
            return false;
        cls = ObjClass::IntArray;
        break;
    case kFloat64: kind = E::Float64; break;
    case kInt32: kind = E::Int32; break;
    case kUint8: kind = E::Uint8; break;
    case kOtherTyped:
        for (const E k : {E::Int8, E::Uint8Clamped, E::Int16, E::Uint16, E::Float32})
            if (elemKindsAt(i) == 1u << std::uint8_t(k))
                kind = k;
        if (kind == E::Count || (!get && kind == E::Uint8Clamped))
            return false;
        break;
    default: return false;
    }
    Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back();
    needInt(RCX, other);
    a_.test(RAX, R15);
    a_.jcc(CNE, other);
    a_.movzx16(RDX, mem(RAX, kHdrCls));
    a_.aluI32(7, RDX, std::int32_t(kObjectKind << 8 | unsigned(cls)));
    a_.jcc(CNE, other);
    if (cls == ObjClass::TypedArray) {
        a_.cmpI8(mem(RAX, kTypedKind), std::uint8_t(kind));
        a_.jcc(CNE, other);
    }
    // (An index below zero is above every length.)
    a_.alu32(7, RCX, mem(RAX, cls == ObjClass::TypedArray ? kTypedLength : kArrayLength));
    a_.jcc(CAE, other);
    const bool fraction = kind == E::Float64 || kind == E::Float32;
    if (get)
        a_.mov(RDX, mem(RAX, cls == ObjClass::TypedArray ? kTypedData : kArrayElems));
    // (`other` finds the operands as they were.)
    a_.mov32(RDI, RCX);
    if (cls != ObjClass::TypedArray && get) {
        a_.mov(RDX, mem(RDX, RDI, 8));
        a_.cmpI(RDX, std::int32_t(kHole));
        a_.jcc(CE, other);
        a_.mov(RAX, RDX);
    } else if (get) {
        const Mem at = mem(RDX, RDI, int(kElemSize[std::size_t(kind)]));
        switch (kind) {
        case E::Float64: a_.movsdLoad(0, at); break;
        case E::Float32:
            a_.movssLoad(0, at);
            a_.cvtss2sd(0, 0);
            break;
        case E::Int32: a_.mov32(RAX, at); break;
        case E::Int8:
            a_.movsx8(RAX, at);
            a_.mov32(RAX, RAX);
            break;
        case E::Int16:
            a_.movsx16(RAX, at);
            a_.mov32(RAX, RAX);
            break;
        case E::Uint16: a_.movzx16(RAX, at); break;
        default: a_.movzx8(RAX, at); break;
        }
        if (fraction)
            boxDouble0();
        else
            a_.or_(RAX, R14);
    } else if (cls == ObjClass::Array) {
        a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
        a_.jcc(CNE, other);
        a_.mov(RDX, mem(RAX, kArrayElems));
        a_.lea(RDX, mem(RDX, RDI, 8));
        a_.cmpI(mem(RDX, 0), std::int32_t(kHole));
        a_.jcc(CE, other);
        Label number, stored;
        a_.test(R8, R14);
        a_.jcc(CNE, number);
        unpackAt(RAX, RDI);
        a_.jmp(stored);
        a_.bind(number);
        packAt(RAX, RDI);
        a_.bind(stored);
        a_.mov(mem(RDX, 0), R8);
        writeBarrier(RAX);
    } else {
        if (fraction) {
            needNumber(R8, other);
            loadNumber(0, R8, RDX);
        } else {
            needInt(R8, other);
        }
        a_.mov(RDX, mem(RAX, kTypedData));
        const Mem at = mem(RDX, RDI, int(kElemSize[std::size_t(kind)]));
        switch (kElemSize[std::size_t(kind)]) {
        case 8: a_.movsdStore(at, 0); break;
        case 4:
            if (fraction) {
                a_.cvtsd2ss(0, 0);
                a_.movssStore(at, 0);
            } else {
                a_.mov32(at, R8);
            }
            break;
        case 2: a_.mov16(at, R8); break;
        default: a_.mov8(at, R8); break;
        }
    }
    a_.bind(done);
    if (get)
        result(in.a);
    cold_.push_back([this, i, get, &other, &done] {
        a_.bind(other);
        site(get ? Site::GetElem : Site::PutElem, i);
        a_.jmp(done);
    });
    return true;
}

/// `base[#name]` in a function that names private members: where the site found it last here.
bool Baseline::shortPrivate(std::uint32_t i, const Ins& in)
{
    if (!privateSites())
        return false;
    const bool get = in.opcode() == Op::GetElem;
    Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back();
    privateSlot(i, other);
    if (get)
        a_.mov(RAX, mem(RDX, 0));
    else {
        a_.mov(mem(RDX, 0), R8);
        writeBarrier(RAX);
    }
    a_.bind(done);
    if (get)
        result(in.a);
    cold_.push_back([this, i, get, dst = in.a, &other, &done] {
        a_.bind(other);
        // Another name than the site's: the runtime learns it. (The shared code would find it without a word to the site.)
        Label shared;
        a_.test(RCX, R15);
        a_.jcc(CNE, shared);
        a_.cmp(RCX, mem(RDX, kPrivKey));
        a_.jcc(CE, shared);
        Site learns;
        siteOf(get ? &helperThunk<jitGetElem> : &helperThunk<jitPutElem>, learns);
        site(learns, i);
        if (get)
            a_.mov(RAX, R(dst));
        a_.jmp(done);
        a_.bind(shared);
        site(get ? Site::GetElem : Site::PutElem, i);
        a_.jmp(done);
    });
    return true;
}

/// `R[a] = R[b].name`: an object of the shape the site has found first here.
bool Baseline::shortGet(std::uint32_t i, const Ins& in)
{
    using Prop = CodeLook::Prop;
    const Prop p = propAt(i);
    if (p.kind == Prop::General || (p.kind == Prop::Accessor && p.mega))
        return false;
    // (A getter: by the site's cache as it is then. The object of a module gets a shape of its own once optimized code reads it.)
    // Up to five shapes, of which the first is in line and the others are behind the function's code.
    using Way = CodeLook::Way;
    const bool isLength = p.kind == Prop::Length;
    const unsigned n = p.n;
    operands(in.b);
    if ((!isLength && !n) || p.kind == Prop::Accessor) {
        const std::uint32_t cache = code_->code[i + 1].a;
        if (cache != kNoCache)
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&code_->caches[cache]));
        site(cache != kNoCache ? Site::GetPropAt : Site::GetProp, i);
        result(in.a);
        return true;
    }
    auto read = [this](const Way& w, Label& miss) {
        if (w.holder) {
            hold(w.validity);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(w.validity));
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, miss);
            holderRead(w.holder, w.index, std::uint32_t(w.aux));
        } else {
            a_.mov(RAX, slotMemOf(w.aux, w.index));
        }
    };
    Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back();
    needObject(RAX, other);
    if (isLength) {
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, other);
        a_.mov32(RDX, mem(RAX, kArrayLength));
        a_.test32(RDX, RDX);
        a_.jcc(CS, other);
        a_.mov(RAX, RDX);
        a_.or_(RAX, R14);
    } else {
        Label& more = n > 1 ? coldLabels_.emplace_back() : other;
        a_.mov32(RDI, mem(RAX, 0));
        a_.aluI32(7, RDI, std::int32_t(p.ways[0].shape));
        a_.jcc(CNE, more);
        read(p.ways[0], other);
        if (n > 1)
            cold_.push_back([this, p, n, read, &more, &other, &done] {
                a_.bind(more);
                for (unsigned k = 1; k < n; ++k) {
                    Label next;
                    a_.aluI32(7, RDI, std::int32_t(p.ways[k].shape));
                    a_.jcc(CNE, k + 1 < n ? next : other);
                    read(p.ways[k], other);
                    a_.jmp(done);
                    a_.bind(next);
                }
            });
    }
    a_.bind(done);
    result(in.a);
    cold_.push_back([this, i, &other, &done] {
        a_.bind(other);
        site(Site::GetProp, i);
        a_.jmp(done);
    });
    return true;
}

/// `R[a].name = R[c]`: a property the objects of the site's first shape have here.
bool Baseline::shortPut(std::uint32_t i, const Ins& in)
{
    using Prop = CodeLook::Prop;
    const Prop p = propAt(i);
    if (p.kind == Prop::General || p.kind == Prop::Accessor)
        return false;
    const CodeLook::Way& w = p.ways[0];
    operands(in.a, in.c);
    if (p.kind == Prop::Add) {
        // A property the site has added to objects of one shape.
        Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back();
        needObject(RAX, other);
        a_.cmpI32(mem(RAX, 0), std::int32_t(w.shape));
        a_.jcc(CNE, other);
        if (w.validity) {
            hold(w.validity);
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(w.validity));
            a_.cmpI32(mem(RDX, kValidityValid), 0);
            a_.jcc(CE, other);
        }
        a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kIsProto | cellflags::kNotExtensible));
        a_.jcc(CNE, other);
        addSlotOf(w.aux, w.index, other);
        storeSlot();
        a_.mov32(mem(RAX, 0), std::int32_t(p.next));
        a_.bind(done);
        cold_.push_back([this, i, &other, &done] {
            a_.bind(other);
            site(Site::PutProp, i);
            a_.jmp(done);
        });
        return true;
    }
    if (p.kind == Prop::Shared) {
        site(Site::PutProp, i);
        return true;
    }
    Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back();
    needObject(RAX, other);
    a_.cmpI32(mem(RAX, 0), std::int32_t(w.shape));
    a_.jcc(CNE, other);
    a_.lea(RDX, slotMemOf(w.aux, w.index));
    storeSlot();
    a_.bind(done);
    cold_.push_back([this, i, &other, &done] {
        a_.bind(other);
        site(Site::PutProp, i);
        a_.jmp(done);
    });
    return true;
}

/// A compare, or a compare and jump: two int32s here.
bool Baseline::shortCompare(std::uint32_t i, const Ins& in)
{
    const Op op = in.opcode();
    const bool imm = op >= Op::JLtI && op <= Op::JNotGeI;
    const bool jump = op >= Op::JLt;
    const bool loose = op == Op::Eq || op == Op::Ne || op == Op::JEq || op == Op::JNe;
    const bool strict = op == Op::StrictEq || op == Op::StrictNe || op == Op::JStrictEq || op == Op::JStrictNe;
    // What is asked of the shared code, and whether its answer is turned around.
    Site s;
    bool negated;
    if (loose || strict) {
        s = loose ? Site::Loose : Site::Strict;
        negated = op == Op::Ne || op == Op::JNe || op == Op::StrictNe || op == Op::JStrictNe;
    } else {
        const unsigned k = imm ? unsigned(op) - unsigned(Op::JLtI) : jump ? unsigned(op) - unsigned(Op::JLt) : unsigned(op) - unsigned(Op::Lt);
        static_assert(int(Op::JNotLt) == int(Op::JLt) + 4 && int(Op::JNotLtI) == int(Op::JLtI) + 4 && int(Op::Ge) == int(Op::Lt) + 3);
        s = Site(unsigned(Site::Lt) + k % 4);
        negated = k >= 4;
    }
    Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back();
    if (imm) {
        operands(in.a);
        needInt(RAX, other);
        a_.aluI32(7, RAX, std::int32_t(std::int16_t(in.b)));
    } else {
        operands(jump ? in.a : in.b, jump ? in.b : in.c);
        needInts(RAX, RCX, other);
        a_.alu32(7, RAX, RCX);
    }
    const Cond holds = relationOf(op).ic;
    // The rest, whose answer is in eax.
    auto ask = [this, i, s, imm, jump, &other, k = std::int16_t(in.b)] {
        a_.bind(other);
        if (imm)
            a_.movImm(RCX, kNumberTag | std::uint32_t(std::int32_t(k)));
        if (s != Site::Strict && s != Site::Loose)
            a_.movImm(R8, i);
        siteCall(s);
        if (s != Site::Strict) {
            a_.aluI32(7, RAX, 1);
            a_.jcc(CA, slow(i, jump ? nullptr : &helperThunk<jitBinary>));
        }
    };
    if (jump) {
        const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
        Label& yes = target > i ? at_[target] : coldLabels_.emplace_back();
        if (target > i) {
            a_.jcc(holds, yes);
        } else {
            a_.jcc(Cond(holds ^ 1), done);
            a_.bind(yes);
            go(i, target);
        }
        a_.bind(done);
        cold_.push_back([this, ask, negated, &yes, &done] {
            ask();
            a_.jz32(RAX, yes, !negated);
            a_.jmp(done);
        });
        return true;
    }
    a_.setccZx(holds, RAX);
    a_.bind(done);
    static_assert(kTrue == kFalse + 1);
    a_.aluI32(0, RAX, std::int32_t(kFalse));
    result(in.a);
    cold_.push_back([this, ask, negated, &done] {
        ask();
        if (negated)
            a_.aluI32(6, RAX, 1);
        a_.jmp(done);
    });
    return true;
}

/// Arithmetic: two int32s with an int32 answer here.
bool Baseline::shortArith(std::uint32_t i, const Ins& in)
{
    const Op op = in.opcode();
    const unsigned at = unsigned(std::find(std::begin(kArithSites), std::end(kArithSites), op) - std::begin(kArithSites));
    const bool step = op == Op::Inc || op == Op::Dec, imm = at >= 11;
    const std::int32_t k = step ? (op == Op::Inc ? 1 : -1) : imm ? std::int32_t(std::int16_t(in.c)) : 0;
    const Op kind = kArithSites[arithKind(at)];
    if (kind == Op::Mod && imm && k <= 0)
        return false;
    if (imm)
        operands(in.b);
    else
        operands(in.b, in.c);
    auto rest = [this, i, imm, k, at] {
        if (imm)
            a_.movImm(RCX, kNumberTag | std::uint32_t(k));
        site(Site(unsigned(Site::Arith) + at), i);
    };
    if (kind == Op::Div || (kind == Op::Mod && !(imm && (k & (k - 1)) == 0))) {
        rest();
        result(in.a);
        return true;
    }
    Label &other = coldLabels_.emplace_back(), &done = coldLabels_.emplace_back();
#if defined(__aarch64__)
    // Doubles only so far.
    const std::uint8_t made = i < code_->prof.size() ? profAt(i) : 0;
    const bool fraction = made & 2, sum = kind == Op::Add || kind == Op::Sub || kind == Op::Mul;
    auto doubles = [this, kind, imm, k](Label& no) {
        a_.needDoubles(RAX, imm ? RAX : RCX, RBP, R14, no);
        a_.mov(RDX, RAX);
        a_.sub(RDX, RBP);
        a_.movqToX(0, RDX);
        if (imm) {
            const double d = k;
            std::uint64_t bits;
            std::memcpy(&bits, &d, 8);
            a_.movImm(RDX, bits);
        } else {
            a_.mov(RDX, RCX);
            a_.sub(RDX, RBP);
        }
        a_.movqToX(1, RDX);
        if (kind == Op::Add)
            a_.addsd(0, 1);
        else if (kind == Op::Sub)
            a_.subsd(0, 1);
        else
            a_.mulsd(0, 1);
        boxDoubleTo(RDX, 0, true);  // (a NaN made of canonical ones is one)
    };
    if (fraction && sum && !(made & 1)) {
        doubles(other);
        a_.bind(done);
        result(in.a, RDX);
        cold_.push_back([this, rest, &other, &done] {
            a_.bind(other);
            rest();
            a_.mov(RDX, RAX);
            a_.jmp(done);
        });
        return true;
    }
#endif
    {
        if (imm)
            needInt(RAX, other);
        else
            needInts(RAX, RCX, other);
        // (`other` finds the operands as they were.)
        switch (kind) {
        case Op::Add: case Op::Sub:
            a_.mov32(RDX, RAX);
            if (imm)
                a_.aluI32(kind == Op::Add ? 0 : 5, RDX, k);
            else
                a_.alu32(kind == Op::Add ? 0 : 5, RDX, RCX);
            a_.jcc(CO, other);
            break;
        case Op::Mul:
            if (imm) {
                a_.imulI32(RDX, RAX, k);
            } else {
                a_.mov32(RDX, RAX);
                a_.imul32(RDX, RCX);
            }
            a_.jcc(CO, other);
            a_.test32(RDX, RDX);  // a zero may be a negative zero
            a_.jcc(CE, other);
            break;
        case Op::Mod:
            a_.test32(RAX, RAX);
            a_.jcc(CS, other);  // (its remainder may be -0)
            a_.mov32(RDX, RAX);
            a_.aluI32(4, RDX, k - 1);
            break;
        default: {
            const int alu = kind == Op::BitAnd ? 4 : kind == Op::BitOr ? 1 : kind == Op::BitXor ? 6 : 0;
            const int shift = kind == Op::Shl ? 4 : kind == Op::Shr ? 7 : 5;
            a_.mov32(RDX, RAX);
            if (alu) {
                if (imm)
                    a_.aluI32(alu, RDX, k);
                else
                    a_.alu32(alu, RDX, RCX);
            } else {
                if (imm)
                    a_.shiftI32(shift, RDX, k & 31);
                else
                    a_.shiftCl32(shift, RDX);
                if (kind == Op::UShr) {  // a result past int32 is a double
                    a_.test32(RDX, RDX);
                    a_.jcc(CS, other);
                }
            }
            break;
        }
        }
        a_.or_(RDX, R14);
    }
    a_.bind(done);
    result(in.a, RDX);
#if defined(__aarch64__)
    if (fraction && sum) {
        cold_.push_back([this, rest, doubles, &other, &done] {
            Label neither;
            a_.bind(other);
            doubles(neither);
            a_.jmp(done);
            a_.bind(neither);
            rest();
            a_.mov(RDX, RAX);
            a_.jmp(done);
        });
        return true;
    }
#endif
    cold_.push_back([this, rest, &other, &done] {
        a_.bind(other);
        rest();
        a_.mov(RDX, RAX);
        a_.jmp(done);
    });
    return true;
}

/// Where a shared piece of code did not finish an instruction (`Site`).
void Baseline::emitLeft()
{
    if (!left_.waited())
        return;
    a_.bind(left_);
    a_.aluI32(7, RDX, 1);
    a_.jcc(CNE, tail_);
    callShared(Site::Throw, throw_);
    a_.jmp(tail_);
}

/// The call of one of `Site::Step`, `Throw` and `Tier2`, whose argument is in rsi; `own` the function's own copy of it.
void Baseline::callShared(Site s, Label& own)
{
    if (sites_) {
        siteCall(s);
        return;
    }
    a_.mov(RDI, R12);
    a_.call(own);
}

void Baseline::writeSites(void** table)
{
    Asm& a = a_;
    sitesWritten_ = true;
    std::int32_t at[unsigned(Site::Count)] = {};
    auto begin = [&](Site s) {
        a.align(16);
        at[unsigned(s)] = a.here();
        a.siteEnter();
    };
    Label helper, step;  // the helper in rax, or the interpreter, for the instruction in rsi: how it ended to rdx
    auto toHelper = [&](HelperFn f) {
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(f));
        a.jmp(helper);
    };
    auto finished = [&] {
        a.movImm(RDX, 0);
        a.siteRet();
    };
    // The block in r10, and the address of the instruction in r11.
    auto instruction = [&] {
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(R11, mem(R10, kCbCode));
        a.lea(R11, mem(R11, RSI, 8));
    };
    static_assert(offsetof(Ins, a) == 2 && offsetof(Ins, b) == 4 && offsetof(Ins, c) == 6 && sizeof(Ins) == 8);
    auto operand = [&](Reg to, int field) {  // the register that field 1 (a), 2 (b) or 3 (c) names
        a.movzx16(to, mem(R11, 2 * field));
        a.mov(to, mem(RBX, to, 8));
    };
    // A helper that leaves its result in the instruction's register, for a site that writes it there itself: in rax.
    Label helperRead, stepRead;
    auto toHelperRead = [&](HelperFn f) {
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(f));
        a.jmp(helperRead);
    };
    // Slot `index` of the object in `o`, read into rax. Clobbers rdx and `index`.
    auto slotRead = [&](Reg o, Reg index) {
        Label out, have;
        a.movzx8(RDX, mem(o, kHdrAux));
        a.alu32(7, index, RDX);
        a.jcc(CAE, out);
        a.mov(RAX, mem(o, index, 8, kObjInline));
        a.jmp(have);
        a.bind(out);
        a.alu32(5, index, RDX);
        a.mov(RDX, mem(o, kObjSlots));
        a.mov(RAX, mem(RDX, index, 8));
        a.bind(have);
    };
    // The site's `InlineCache` into rcx (its number is in the word after the instruction). Clobbers rdx.
    auto cacheOf = [&](Label& none) {
        a.movzx16(RDX, mem(R11, 8 + 2));
        a.aluI32(7, RDX, std::int32_t(kNoCache));
        a.jcc(CE, none);
        a.imulI32(RDX, RDX, std::int32_t(sizeof(InlineCache)));
        a.mov(RCX, mem(R10, std::int32_t(offsetof(CodeBlock, caches))));
        a.add(RCX, RDX);
    };
    // The entries of its `PolyCache` into rdi, and their number into r8. Clobbers rdx.
    auto polyOf = [&](Label& none) {
        a.movzx16(RDX, mem(RCX, std::int32_t(offsetof(InlineCache, pad))));
        a.test32(RDX, RDX);
        a.jcc(CE, none);
        a.aluI32(5, RDX, 1);
        a.imulI32(RDX, RDX, std::int32_t(sizeof(PolyCache)));
        a.mov(RDI, mem(R10, std::int32_t(offsetof(CodeBlock, poly))));
        a.add(RDI, RDX);
        a.movzx8(R8, mem(RDI, std::int32_t(offsetof(PolyCache, n))));
        a.aluI32(7, R8, 0);
        a.jcc(CE, none);
    };
    auto valid = [&](const Mem& cell, Label& no) {
        a.mov(RDX, cell);
        a.cmpI32(mem(RDX, kValidityValid), 0);
        a.jcc(CE, no);
    };
    constexpr auto kEntry = [](std::size_t field) { return std::int32_t(field); };

    writeCallSite(at, stepRead, false);
    writeCallSite(at, stepRead, true);
    writeCallSite(at, stepRead, false, true);
    writeElemSites(at, helper, helperRead);

    {
        Label miss, poly, given, own, notObject, length, stringLength, inTable;
        // The same with the site's cache in rcx, for a place that had not run when its code was made.
        a.align(16);
        at[unsigned(Site::GetPropAt)] = a.here();
        Label byCache, else_, notCell, outside;
        a.test(RAX, R15);
        a.jcc(CNE, notCell);
        a.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a.jcc(CNE, notCell);
        a.mov32(RDX, mem(RCX, kIcShape));
        a.alu32(7, RDX, mem(RAX, 0));
        a.jcc(CNE, else_);
        a.cmpI32(mem(RCX, kIcNext), 0);
        a.jcc(CNE, else_);
        a.mov(R9, mem(RCX, kIcHolder));
        a.test(R9, R9);
        a.jcc(CNE, else_);
        a.mov32(R8, mem(RCX, kIcIndex));
        a.movzx8(RDX, mem(RAX, kHdrAux));
        a.alu32(7, R8, RDX);
        a.jcc(CAE, outside);
        static_assert(kObjInline % 8 == 0);
        a.aluI32(0, R8, kObjInline / 8);  // (no address that needs a register of the assembler's: x16 is the way back)
        a.mov(RAX, mem(RAX, R8, 8));
        a.movImm(RDX, 0);
        a.siteLeaf();
        a.bind(outside);
        a.alu32(5, R8, RDX);
        a.mov(RDX, mem(RAX, kObjSlots));
        a.mov(RAX, mem(RDX, R8, 8));
        a.movImm(RDX, 0);
        a.siteLeaf();
        a.bind(notCell);
        a.siteEnter();
        instruction();
        a.jmp(notObject);
        a.bind(else_);
        a.siteEnter();
        instruction();
        a.jmp(byCache);
        begin(Site::GetProp);
        instruction();
        needObject(RAX, notObject);
        cacheOf(miss);
        a.bind(byCache);
        a.mov32(RDX, mem(RCX, kIcShape));
        a.alu32(7, RDX, mem(RAX, 0));
        a.jcc(CNE, poly);
        a.cmpI32(mem(RCX, kIcNext), 0);
        a.jcc(CNE, miss);
        a.mov32(R8, mem(RCX, kIcIndex));
        a.mov(RDI, mem(RCX, kIcHolder));
        a.test(RDI, RDI);
        a.jcc(CE, own);
        valid(mem(RCX, std::int32_t(offsetof(InlineCache, validity))), miss);
        a.mov(RAX, RDI);
        a.bind(own);
        slotRead(RAX, R8);
        a.bind(given);
        finished();
        // Another shape: an array's length, an entry of the `PolyCache`, or the megamorphic table of a site marked for it.
        a.bind(poly);
        a.movzx16(RDX, mem(R11, 6));
        a.mov(RDI, mem(R10, std::int32_t(offsetof(CodeBlock, atoms))));
        a.mov(R9, mem(RDI, RDX, 8));
        a.cmp(R9, mem(R12, vmOffset(&vm_.atoms.length)));
        a.jcc(CE, length);
        a.testI8(mem(RCX, kIcFlags), InlineCache::kMegaSite);
        a.jcc(CNE, inTable);
        polyOf(miss);
        {
            Label next, found, prototype, absent, accessor, ownGetter;
            a.mov32(RDX, mem(RAX, 0));
            a.bind(next);
            a.alu32(7, RDX, mem(RDI, kEntry(offsetof(PolyEntry, shape))));
            a.jcc(CE, found);
            a.aluI(0, RDI, std::int32_t(sizeof(PolyEntry)));
            a.aluI32(5, R8, 1);
            a.jcc(CNE, next);
            a.jmp(miss);
            a.bind(found);
            a.mov32(R8, mem(RDI, kEntry(offsetof(PolyEntry, index))));
            a.cmpI8(mem(RDI, kEntry(offsetof(PolyEntry, kind))), std::uint8_t(PolyEntry::OwnData));
            a.jcc(CE, own);
            a.cmpI8(mem(RDI, kEntry(offsetof(PolyEntry, kind))), std::uint8_t(PolyEntry::ProtoData));
            a.jcc(CE, prototype);
            a.cmpI8(mem(RDI, kEntry(offsetof(PolyEntry, kind))), std::uint8_t(PolyEntry::Absent));
            a.jcc(CNE, accessor);
            a.mov(RDX, mem(RDI, kEntry(offsetof(PolyEntry, validity))));
            a.test(RDX, RDX);
            a.jcc(CE, absent);
            a.cmpI32(mem(RDX, kValidityValid), 0);
            a.jcc(CE, miss);
            a.bind(absent);
            a.movImm(RAX, kUndefined);
            a.jmp(given);
            a.bind(prototype);
            a.mov(RDX, mem(RDI, kEntry(offsetof(PolyEntry, validity))));
            a.test(RDX, RDX);
            a.jcc(CE, miss);
            a.cmpI32(mem(RDX, kValidityValid), 0);
            a.jcc(CE, miss);
            a.mov(RAX, mem(RDI, kEntry(offsetof(PolyEntry, holder))));
            a.jmp(own);
            // A getter that wants no more than its frame (`CodeBlock::kPlain`), called as `accessorCall` does, its frame above this
            // one's registers.
            a.bind(accessor);
            a.cmpI8(mem(RDI, kEntry(offsetof(PolyEntry, kind))), std::uint8_t(PolyEntry::OwnAccessor));
            a.jcc(CE, ownGetter);
            valid(mem(RDI, kEntry(offsetof(PolyEntry, validity))), miss);
            a.mov(RAX, mem(RDI, kEntry(offsetof(PolyEntry, holder))));
            a.bind(ownGetter);
            slotRead(RAX, R8);
            a.mov(RAX, mem(RAX, kGsGetter));
            needObject(RAX, miss);
            a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
            a.jcc(CNE, miss);
            a.mov(RCX, mem(RAX, kFnCode));
            a.jz(RCX, miss);
            a.mov32(RDX, mem(RCX, kCbFlags));
            Label runs;
            a.testI(RDX, CodeBlock::kGetsBox);
            a.jcc(CE, runs);
            a.mov(R8, mem(RAX, std::int32_t(sizeof(JSFunction))));
            a.mov(R8, mem(R8, std::int32_t(offsetof(Box, value))));
            a.cmpI(R8, std::int32_t(kUninit));
            a.jcc(CE, runs);
            a.mov(RAX, R8);
            a.jmp(given);
            a.bind(runs);
            a.testI(RDX, CodeBlock::kPlain);
            a.jcc(CE, miss);
            a.movI8(mem(RCX, kCbAge), 0);
            a.movzx16(RDI, mem(R11, 2));  // (the register of the result, and no arguments)
            operand(RDX, 2);              // (the receiver)
            a.mov32(R9, mem(R10, kCbNregs));
            a.lea(R9, mem(RBX, R9, 8));
            a.mov32(R8, mem(RCX, kCbNregs));
            a.lea(R8, mem(R9, R8, 8, 8));
            a.alu(7, R8, mem(R12, kVmStackInit));
            a.jcc(CA, miss);
            topFrame();
            a.alu(7, R11, mem(R12, kVmFrameLimit));
            a.jcc(CAE, miss);
            a.alu(7, RSP, mem(R12, kVmStackFloor));
            a.jcc(CB, miss);
            a.mov32(R8, mem(R12, kVmTicks));
            a.aluI32(5, R8, 1);
            a.jcc(CBE, miss);
            a.mov32(mem(R12, kVmTicks), R8);
            a.mov(mem(R9, 0), RDX);
            Label param, filled;
            a.movzx16(R8, mem(RCX, kCbNparams));
            a.bind(param);
            a.jz32(R8, filled);
            a.mov(mem(R9, R8, 8), std::int32_t(kUndefined));
            a.aluI32(5, R8, 1);
            a.jmp(param);
            a.bind(filled);
            a.mov(R8, mem(R10, kCbCode));
            a.lea(R8, mem(R8, RSI, 8, 16));
            a.mov(mem(R13, kFramePc), R8);
            a.lea(R8, mem(R11, std::int32_t(sizeof(Frame))));
            a.mov(mem(R12, kVmFrameTop), R8);
            a.mov(mem(R11, kFrameCode), RCX);
            a.mov(mem(R11, kFrameFn), RAX);
            a.mov(mem(R11, kFramePc), 0);
            a.mov(mem(R11, kFrameR), R9);
            a.mov(mem(R11, kFrameRetDst), RDI);
            a.mov(mem(R11, kFrameEntry - 1), 0x100);
            a.mov(mem(R11, kFrameNewTarget), std::int32_t(kUndefined));
            a.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
            a.push(RSI);
            a.mov(RDX, mem(RCX, kCbTier1));
            a.mov(RSI, R11);
            a.mov(RDI, R9);
            a.mov(RDX, mem(RDX, kTierEntry));
            a.callReg(RDX);
            a.pop(RSI);
            a.mov(R10, mem(R13, kFrameCode));
            a.mov32(R9, mem(R10, kCbNregs));
            a.mov(mem(RBX, R9, 8), std::int32_t(kUndefined));
            a.jz(RAX, given, true);
            a.movImm(RDX, 1);
            a.siteRet();
        }
        a.bind(inTable);
        if (readStubs().table) {
            a.push(RSI);
            a.mov(RDX, R9);
            a.movImm(R8, reinterpret_cast<std::uint64_t>(readStubs().table));
            a.callReg(R8);
            a.pop(RSI);
            a.test32(RDX, RDX);
            a.jcc(CNE, given);
        }
        a.bind(miss);
        toHelperRead(&helperThunk<jitGetProp>);
        a.bind(length);
        {
            Label isLength;
            a.movzx8(RDX, mem(RAX, kHdrCls));
            a.aluI32(7, RDX, std::int32_t(ObjClass::Array));
            a.jcc(CE, isLength);
            a.aluI32(7, RDX, std::int32_t(ObjClass::Arguments));
            a.jcc(CE, isLength);
            static_assert(ObjClass::NumArray > ObjClass::IntArray && ObjClass::IntArray > ObjClass::TypedArray, "");
            a.aluI32(7, RDX, std::int32_t(ObjClass::IntArray));
            a.jcc(CB, miss);
            a.bind(isLength);
            a.mov32(RAX, mem(RAX, kArrayLength));
            a.test32(RAX, RAX);
            a.jcc(CS, miss);
            a.or_(RAX, R14);
            a.jmp(given);
        }
        // A string: its length, or a method where the cache says that `String.prototype` has it.
        a.bind(notObject);
        needString(RAX, miss);
        a.movzx16(RDX, mem(R11, 6));
        a.mov(RDI, mem(R10, std::int32_t(offsetof(CodeBlock, atoms))));
        a.mov(R9, mem(RDI, RDX, 8));
        a.cmp(R9, mem(R12, vmOffset(&vm_.atoms.length)));
        a.jcc(CE, stringLength);
        cacheOf(miss);
        a.mov(RAX, mem(R12, vmOffset(&vm_.protos.string)));
        a.mov32(RDX, mem(RCX, kIcShape));
        a.alu32(7, RDX, mem(RAX, 0));
        a.jcc(CNE, miss);
        a.cmpI(mem(RCX, kIcHolder), 0);
        a.jcc(CNE, miss);
        a.cmpI32(mem(RCX, kIcNext), 0);
        a.jcc(CNE, miss);
        a.mov32(R8, mem(RCX, kIcIndex));
        a.jmp(own);
        a.bind(stringLength);
        a.mov32(RAX, mem(RAX, kStrLength));
        a.test32(RAX, RAX);
        a.jcc(CS, miss);
        a.or_(RAX, R14);
        a.jmp(given);
    }

    begin(Site::PutProp);
    {
        Label miss, poly, write, add, found, next, done, room, chain, inTable;
        instruction();
        needObject(RAX, miss);
        a.mov(RDI, RCX);
        cacheOf(miss);
        a.testI8(mem(RCX, kIcFlags), InlineCache::kMegaSite);
        a.jcc(CNE, inTable);
        a.mov(R11, RDI);  // the value
        a.cmpI(mem(RCX, kIcHolder), 0);
        a.jcc(CNE, miss);
        a.mov32(RDX, mem(RCX, kIcShape));
        a.alu32(7, RDX, mem(RAX, 0));
        a.jcc(CNE, poly);
        a.mov32(R8, mem(RCX, kIcIndex));
        a.mov32(R9, mem(RCX, kIcNext));
        a.mov(RDI, mem(RCX, std::int32_t(offsetof(InlineCache, validity))));
        a.bind(found);  // r8 the slot, r9 the shape after an add (0: a write), rdi what an add's prototypes hang on
        a.mov(RCX, R11);
        a.test32(R9, R9);
        a.jcc(CNE, add);
        a.movzx8(RDX, mem(RAX, kHdrAux));
        a.lea(RDI, mem(RAX, R8, 8, kObjInline));
        a.alu32(7, R8, RDX);
        a.jcc(CB, write);
        a.alu32(5, R8, RDX);
        a.mov(RDI, mem(RAX, kObjSlots));
        a.lea(RDI, mem(RDI, R8, 8));
        a.bind(write);
        a.mov(mem(RDI, 0), RCX);
        {
            Label logged;
            a.testI8(mem(RAX, kHdrGc), kLoggedGc);
            a.jcc(CNE, logged);
            a.mov(mem(R12, std::int32_t(offsetof(VM, loggedCell))), RAX);
            a.callBoxMoved(stubs().logCell);
            a.bind(logged);
        }
        finished();
        // An add: the prototypes as they were, an object that may grow, a slot it has.
        a.bind(add);
        a.test(RDI, RDI);
        a.jcc(CE, chain);
        a.cmpI32(mem(RDI, kValidityValid), 0);
        a.jcc(CE, miss);
        a.bind(chain);
        a.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kIsProto | cellflags::kNotExtensible));
        a.jcc(CNE, miss);
        a.movzx8(RDX, mem(RAX, kHdrAux));
        a.lea(RDI, mem(RAX, R8, 8, kObjInline));
        a.alu32(7, R8, RDX);
        a.jcc(CB, room);
        a.alu32(5, R8, RDX);
        a.mov(RDI, mem(RAX, kObjSlots));
        a.test(RDI, RDI);
        a.jcc(CE, miss);
        a.alu32(7, R8, mem(RDI, -8));
        a.jcc(CAE, miss);
        a.lea(RDI, mem(RDI, R8, 8));
        a.bind(room);
        a.mov(mem(RDI, 0), RCX);
        a.mov32(mem(RAX, 0), R9);
        {
            Label logged;
            a.testI8(mem(RAX, kHdrGc), kLoggedGc);
            a.jcc(CNE, logged);
            a.mov(mem(R12, std::int32_t(offsetof(VM, loggedCell))), RAX);
            a.callBoxMoved(stubs().logCell);
            a.bind(logged);
        }
        finished();
        a.bind(poly);
        polyOf(miss);
        a.mov32(RDX, mem(RAX, 0));
        a.bind(next);
        a.alu32(7, RDX, mem(RDI, kEntry(offsetof(PolyEntry, shape))));
        a.jcc(CE, done);
        a.aluI(0, RDI, std::int32_t(sizeof(PolyEntry)));
        a.aluI32(5, R8, 1);
        a.jcc(CNE, next);
        a.jmp(miss);
        a.bind(done);
        {
            Label isAdd;
            a.mov32(R8, mem(RDI, kEntry(offsetof(PolyEntry, index))));
            a.mov32(R9, mem(RDI, kEntry(offsetof(PolyEntry, next))));
            a.cmpI8(mem(RDI, kEntry(offsetof(PolyEntry, kind))), std::uint8_t(PolyEntry::Add));
            a.jcc(CE, isAdd);
            a.cmpI8(mem(RDI, kEntry(offsetof(PolyEntry, kind))), std::uint8_t(PolyEntry::Write));
            a.jcc(CNE, miss);
            a.movImm(R9, 0);
            a.bind(isAdd);
            a.mov(RDI, mem(RDI, kEntry(offsetof(PolyEntry, validity))));
            a.jmp(found);
        }
        a.bind(inTable);
        if (void* const store = storeStub()) {
            a.mov(RCX, RDI);
            a.movzx16(RDX, mem(R11, 4));
            a.mov(RDI, mem(R10, std::int32_t(offsetof(CodeBlock, atoms))));
            a.mov(RDX, mem(RDI, RDX, 8));
            a.push(RSI);
            a.movImm(RDI, reinterpret_cast<std::uint64_t>(store));
            a.callReg(RDI);
            a.pop(RSI);
            a.test32(RDX, RDX);
            a.jcc(CE, miss);
            finished();
        }
        a.bind(miss);
        toHelper(&helperThunk<jitPutProp>);
    }

    begin(Site::GetGlobal);
    {
        // Where the property is now is kept in a record the helper rewrites (`globalRecSlot`).
        Label miss;
        a.mov32(RAX, mem(RCX, 0));
        a.alu32(7, RAX, mem(R12, kVmGlobalEpoch));
        a.jcc(CNE, miss);
        a.mov32(R8, mem(RCX, 4));
        a.mov(RDI, mem(R12, vmOffset(&vm_.global)));
        slotRead(RDI, R8);
        finished();
        a.bind(miss);
        toHelperRead(&helperThunk<jitGetGlobal>);
    }

    begin(Site::TypeOf);
    {
        Label number, undef, object, boolean, string, function, cell, notObject, given;
        a.cmp(RAX, RBP);
        a.jcc(CAE, number);
        a.test(RAX, R15);
        a.jcc(CE, cell);
        a.cmpI(RAX, std::int32_t(kNull));
        a.jcc(CE, object);
        a.mov(RDX, RAX);
        a.aluI(4, RDX, -2);
        a.cmpI(RDX, std::int32_t(kFalse));
        a.jcc(CE, boolean);
        a.jmp(undef);  // undefined, a hole, uninitialized
        a.bind(cell);
        a.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a.jcc(CNE, notObject);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a.jcc(CE, function);
        a.jmp(object);
        a.bind(notObject);
        a.testI8(mem(RAX, 7), StringCell::kTag);
        a.jcc(CNE, string);
        a.jmp(stepRead);
        // What the place was asked of goes to its profile (`profBit`), as the general template has it.
        a.bind(number);
        a.movImm(RDX, 1);
        a.movImm(RDI, 3);
        a.cmp(RAX, R14);
        a.jcc(CAE, given);
        a.movImm(RDX, 2);
        a.jmp(given);
        for (const auto& [l, k] : {std::pair{&undef, 0u}, {&object, 1u}, {&boolean, 2u}, {&string, 4u}, {&function, 7u}}) {
            a.bind(*l);
            a.movImm(RDI, k);
            a.movImm(RDX, 8);
            if (k != 7)
                a.jmp(given);
        }
        a.bind(given);
        a.lea(RCX, mem(R12, vmOffset(&vm_.typeofNames[0])));
        a.mov(RAX, mem(RCX, RDI, 8));
        Label unnoted;
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(RCX, mem(R10, std::int32_t(offsetof(CodeBlock, prof))));
        a.test(RCX, RCX);
        a.jcc(CE, unnoted);
        a.movzx8(RDI, mem(RCX, RSI, 1));
        a.or_(RDI, RDX);
        a.mov8(mem(RCX, RSI, 1), RDI);
        a.bind(unnoted);
        finished();
    }

    begin(Site::InstanceOf);
    {
        // As `instanceOfOp`.
        Label miss, plain, prim, probe, no, store;
        needObject(RCX, miss);
        a.cmpI8(mem(RCX, kHdrCls), std::uint8_t(ObjClass::Function));
        a.jcc(CNE, miss);
        a.mov(R8, RSI);
        a.mov32(RDX, mem(RCX, kFnFlags));
        a.aluI32(4, RDX, std::int32_t(JSFunction::kNative | JSFunction::kLazyProps | JSFunction::kConstructor | JSFunction::kBound));
        a.aluI32(7, RDX, std::int32_t(JSFunction::kConstructor));
        a.jcc(CE, plain);
        a.testI32(mem(RCX, kFnFlags), JSFunction::kBound);
        a.jcc(CNE, miss);
        a.mov32(R9, mem(RCX, 0));
        a.aluI32(4, R9, std::int32_t(kShapeIndexMask));
        a.mov(RDI, mem(R12, vmOffset(vm_.shapeTableAt())));
        a.mov(R9, mem(RDI, R9, 8));
        a.testI8(mem(R9, kShapeFlags), Shape::kProtoAt2);
        a.jcc(CE, miss);
        a.testI8(mem(R9, kShapeFlags), Shape::kDictionary);
        a.jcc(CNE, miss);
        a.bind(plain);
        prototypeSlot();
        a.test(RAX, R15);
        a.jcc(CNE, prim);
        a.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a.jcc(CNE, prim);
        a.mov32(RDI, mem(RAX, 0));
        a.jmp(probe);
        a.bind(prim);
        a.movImm(RDI, 0);
        a.bind(probe);
        a.mov(RSI, RDX);
        a.shiftI32(5, RSI, 4);
        a.alu32(6, RSI, RDI);
        a.aluI32(4, RSI, std::int32_t(VM::kInstanceEntries - 1));
        a.shiftI32(4, RSI, 5);
        a.lea(RAX, mem(R12, vmOffset(&vm_.instanceCache[0])));
        a.lea(RAX, mem(RAX, RSI, 1, 0));
        a.mov(RSI, R8);
        a.cmp(RDX, mem(RAX, 8));
        a.jcc(CNE, miss);
        a.alu32(7, RDI, mem(RAX, 0));
        a.jcc(CNE, miss);
        a.mov32(RDX, mem(RCX, 0));
        a.alu32(7, RDX, mem(RAX, 4));
        a.jcc(CNE, miss);
        a.mov(RDI, mem(RAX, 16));
        a.test(RDI, RDI);
        a.jcc(CE, miss);
        a.cmpI32(mem(RDI, kValidityValid), 0);
        a.jcc(CE, miss);
        a.cmpI8(mem(RAX, 24), 0);
        a.jcc(CE, no);
        a.movImm(RAX, kTrue);
        a.jmp(store);
        a.bind(no);
        a.movImm(RAX, kFalse);
        a.bind(store);
        finished();
        a.bind(miss);
        toHelperRead(&helperThunk<jitInstanceOf>);
    }

    auto answers = [&](Label& yes, Label& no) {
        a.bind(yes);
        a.movImm(RAX, 1);
        a.siteRet();
        a.bind(no);
        a.movImm(RAX, 0);
        a.siteRet();
    };
    begin(Site::Truth);
    {
        Label yes, no;
        truth(RAX, yes, no);
        answers(yes, no);
    }
    for (const bool loose : {false, true}) {
        begin(loose ? Site::Loose : Site::Strict);
        Label yes, no, bad, asked;
        if (loose)
            looseCore(yes, no, bad);
        else
            strictCore(yes, no, bad);
        a.bind(bad);
        if (loose) {
            // Two strings: as `===` has them. Anything else may run the program's code.
            needString(RAX, asked);
            needString(RCX, asked);
        }
        a.push(RSI);
        a.mov(RDI, RAX);
        a.mov(RSI, RCX);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaStrictEquals));
        a.callC(RAX);
        a.pop(RSI);
        a.siteRet();
        a.bind(asked);
        a.movImm(RAX, 2);
        a.siteRet();
        answers(yes, no);
    }
    for (unsigned k = 0; k < 4; ++k) {
        // Two numbers, not both int32s.
        begin(Site(unsigned(Site::Lt) + k));
        const Relation rel = relationOf(Op(unsigned(Op::Lt) + k));
        Label bad;
        needNumber(RAX, bad);
        needNumber(RCX, bad);
        loadNumber(0, RAX, RDX);
        loadNumber(1, RCX, RDX);
        a.ucomisd(rel.swap ? 1 : 0, rel.swap ? 0 : 1);
        a.setccZx(rel.dc, RAX);
        a.siteRet();
        a.bind(bad);
        a.push(RSI);
        a.mov(RDI, RAX);
        a.mov(RSI, RCX);
        a.movImm(RDX, k);
        a.mov(RCX, R13);
        a.mov(R9, R12);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&siteOrder));
        a.callC(RAX);
        a.pop(RSI);
        a.siteRet();
    }
    for (unsigned k = 0; k < std::size(kArithSites); ++k) {
        begin(Site(unsigned(Site::Arith) + k));
        const Op op = kArithSites[k], kind = kArithSites[arithKind(k)];
        const bool step1 = op == Op::Inc || op == Op::Dec;
        Label bad, notNumber, fraction, store;
        const bool bitwise = unsigned(kind) >= unsigned(Op::BitAnd) && unsigned(kind) <= unsigned(Op::UShr);
        if (bitwise) {
            int32From(RAX, RAX, bad);
            int32From(RCX, RCX, bad);
            switch (kind) {
            case Op::BitAnd: a.alu32(4, RAX, RCX); break;
            case Op::BitOr: a.alu32(1, RAX, RCX); break;
            case Op::BitXor: a.alu32(6, RAX, RCX); break;
            case Op::Shl: a.shiftCl32(4, RAX); break;
            case Op::Shr: a.shiftCl32(7, RAX); break;
            default:
                a.shiftCl32(5, RAX);
                a.test32(RAX, RAX);
                a.jcc(CS, bad);
                break;
            }
            a.or_(RAX, R14);
        } else {
            needNumber(RAX, notNumber);
            needNumber(RCX, notNumber);
            if (kind == Op::Mod) {
                Label general;
                needInts(RAX, RCX, general);
                a.test32(RAX, RAX);
                a.jcc(CS, general);
                a.aluI32(7, RCX, 0);
                a.jcc(CLE, general);
                a.mov32(RAX, RAX);
                a.cdq();
                a.idiv32(RCX);
                a.mov32(RAX, RDX);
                a.or_(RAX, R14);
                a.jmp(store);
                a.bind(general);
            }
            loadNumber(0, RAX, RDX);
            loadNumber(1, RCX, RDX);
            switch (kind) {
            case Op::Add: a.addsd(0, 1); break;
            case Op::Sub: a.subsd(0, 1); break;
            case Op::Mul: a.mulsd(0, 1); break;
            case Op::Div: a.divsd(0, 1); break;
            default:
                if (Asm::kModInline) {
                    a.modsd(bad);
                } else {
                    a.push(RSI);
                    a.callAbs(reinterpret_cast<const void*>(&scriptVmJitMod));
                    a.pop(RSI);
                }
                break;
            }
            if (kind == Op::Div) {
                a.mov(RDX, RAX);
                a.and_(RDX, RCX);
                a.cmp(RDX, R14);
                a.jcc(CB, fraction);
                exactInt32(RDX, 0, fraction);
                a.mov32(RAX, RDX);
                a.or_(RAX, R14);
                a.jmp(store);
            }
            a.bind(fraction);
            if (kind == Op::Mul || kind == Op::Mod)
                boxNumber0();
            else
                boxDouble0();
            // A double goes to the profile (`profBit`): the interpreter has seen the first calls only, and optimized code for
            // int32s would be left at once.
            a.cmp(RAX, R14);
            a.jcc(CAE, store);
            a.mov(R10, mem(R13, kFrameCode));
            a.mov(RCX, mem(R10, std::int32_t(offsetof(CodeBlock, prof))));
            a.test(RCX, RCX);
            a.jcc(CE, store);
            a.lea(RCX, mem(RCX, RSI, 1));
            a.orI8(mem(RCX, 0), 2);
        }
        a.bind(store);
        finished();
        a.bind(notNumber);
        if (op == Op::Add) {
            // Two strings: joined by the runtime, called with them.
            needString(RAX, bad);
            needString(RCX, bad);
            a.push(RSI);
            a.mov(RDX, RAX);
            a.mov(RDI, R12);
            a.callAbs(reinterpret_cast<const void*>(&scriptVmJitConcat));
            a.pop(RSI);
            a.test(RAX, RAX);
            a.jcc(CNE, store);
            a.movImm(RDX, 1);
            a.siteRet();
        }
        a.bind(bad);
        toHelperRead(step1 ? &helperThunk<jitStepOne> : k >= 11 ? &helperThunk<jitBinaryImm> : &helperThunk<jitArith>);
    }

    for (unsigned k = 0; k < std::size(kSiteHelpers); ++k) {
        begin(Site(unsigned(Site::Helper) + k));
        toHelper(kSiteHelpers[k]);
    }
    {
        Label threw;
        a.bind(helperRead);
        a.push(RSI);
        a.mov(RDI, R12);
        a.callC(RAX);
        a.pop(RSI);
        a.movImm(RDX, 1);
        a.aluI32(7, RAX, 1);
        a.jcc(CNE, threw);
        instruction();
        operand(RAX, 1);
        a.movImm(RDX, 0);
        a.bind(threw);
        a.siteRet();
        a.bind(stepRead);
        a.push(RSI);
        a.mov(RDI, R12);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitStep));
        a.callC(RAX);
        a.pop(RSI);
        a.movImm(RDX, 2);
        a.cmpI(RAX, std::int32_t(kStepFall));
        a.jcc(CNE, threw);
        instruction();
        operand(RAX, 1);
        finished();
    }
    {
        Label fine;
        a.bind(helper);
        a.push(RSI);  // (and the stack is aligned as at a site)
        a.mov(RDI, R12);
        a.callC(RAX);
        a.pop(RSI);
        a.aluI32(7, RAX, 1);
        a.jcc(CE, fine);
        a.aluI32(7, RAX, 2);
        a.jcc(CE, step);
        a.movImm(RDX, 1);
        a.siteRet();
        a.bind(fine);
        finished();
        a.bind(step);
        a.push(RSI);
        a.mov(RDI, R12);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitStep));
        a.callC(RAX);
        a.pop(RSI);
        a.cmpI(RAX, std::int32_t(kStepFall));
        a.jcc(CE, fine);
        a.movImm(RDX, 2);
        a.siteRet();
    }
    for (const auto& [s, fn] : {std::pair{Site::Step, reinterpret_cast<std::uint64_t>(&scriptVmJitStep)},
                                {Site::Throw, reinterpret_cast<std::uint64_t>(&scriptVmJitThrow)},
                                {Site::Tier2, reinterpret_cast<std::uint64_t>(&scriptVmJitTier2)}}) {
        begin(s);
        a.push(RSI);
        a.mov(RDI, R12);
        a.movImm(RAX, fn);
        a.callC(RAX);
        a.pop(RSI);
        a.siteRet();
    }
    begin(Site::BoxWritten);
    a.aluI(5, RSP, 8);  // (the stack as in the function, for the call of a stub)
    watchedWrite(RAX);
    a.aluI(0, RSP, 8);
    a.siteRet();
    a.align(16);
    at[unsigned(Site::Tail)] = a.here();
    tailCode();
    at[unsigned(Site::RetNew)] = a.here();
    returnCode(true, false);
    at[unsigned(Site::Ret)] = a.here();
    returnCode(false, false);
    if (a.failed())
        return;
    const CodeSpan span = allocateCode(a.buf.size());
    if (!span)
        return;
    commitCode(span, a.buf.data(), a.buf.size());
    for (unsigned k = 0; k < unsigned(Site::Count); ++k)
        table[k] = at[k] || k == 0 ? span.rx + at[k] : nullptr;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* dir = std::getenv("SCRIPT_VM_CODEDUMP")) {
        char at2[32]; std::snprintf(at2, sizeof at2, "%p", static_cast<void*>(span.rx));
        if (std::FILE* f = std::fopen((std::string(dir) + "/sites@" + at2 + ".bin").c_str(), "wb")) {
            std::fwrite(span.rx, 1, a.buf.size(), f);
            std::fclose(f);
        }
    }
    if (std::getenv("SCRIPT_VM_PERFMAP")) {
        std::FILE* const map = std::fopen(("/tmp/perf-" + std::to_string(getpid()) + ".map").c_str(), "a");
        static constexpr const char* kNames[] = {"Call", "New", "GetElem", "PutElem", "GetProp", "PutProp", "GetGlobal", "TypeOf",
                                                 "InstanceOf", "Truth", "Strict", "Loose", "Lt", "Le", "Gt", "Ge", "CallSpread", "CallApply"};
        for (unsigned k = 0; map && k < unsigned(Site::Count); ++k) {
            if (!table[k])
                continue;
            std::int32_t end = std::int32_t(a.buf.size());
            for (unsigned j = 0; j < unsigned(Site::Count); ++j)
                end = at[j] > at[k] ? std::min(end, at[j]) : end;
            const std::string name = k < unsigned(Site::Arith) ? kNames[k] : k < unsigned(Site::Helper) ? opName(kArithSites[k - unsigned(Site::Arith)])
                                     : k >= unsigned(Site::Step) ? "leave" + std::to_string(k - unsigned(Site::Step))
                                                                                       : "helper" + std::to_string(k - unsigned(Site::Helper));
            std::fprintf(map, "%llx %x site:%s\n", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(table[k])),
                         unsigned(end - at[k]), name.c_str());
        }
        if (map)
            std::fclose(map);
    }
#endif
}

/// `Site::Call` and `Site::New`: the call run to its end, its callee and its result noted in the profile. Or, with `spread`,
/// `Site::CallSpread`: a few elements of a plain array put over the window, then the same call with their count. Or, with `apply`,
/// `Site::CallApply`: a call of `Function.prototype.apply` with two arguments, as the call of its `this` with the elements of the
/// second; rdx 2 with the window as it was when it is not one to do here.
void Baseline::writeCallSite(std::int32_t* at, Label& interpreter, bool spread, bool apply)
{
    Asm& a = a_;
    Label notScript, step, done, threw;
    // rax the callee, r9 its registers (its `this`; the function is in the register before), rdi the call's word (the number
    // of arguments above the register the result goes to), r10 the block.
    auto operands = [&] {
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(R11, mem(R10, kCbCode));
        a.lea(R11, mem(R11, RSI, 8));
        a.movzx16(R9, mem(R11, 4));
        a.lea(R9, mem(RBX, R9, 8, 8));
        a.movzx16(RDI, mem(R11, 6));
        a.shiftI(4, RDI, 32);
        a.movzx16(RDX, mem(R11, 2));
        a.or_(RDI, RDX);
        a.mov(RAX, mem(R9, -8));
    };
    // Room for the callee's frame (its block in rcx), else `step`; the parameters there is no argument for become undefined;
    // and this frame goes on after the call. Clobbers rsi, r8 (then the number of arguments) and r11.
    auto roomForFrame = [&] {
        // The frame and one past it filled: the stack is never filled closer than 8 to its end (`VM::fillStack`).
        a.mov32(R8, mem(RCX, kCbNregs));
        a.lea(R8, mem(R9, R8, 8, 8));
        a.alu(7, R8, mem(R12, kVmStackInit));
        a.jcc(CA, step);
        topFrame();
        a.alu(7, R11, mem(R12, kVmFrameLimit));
        a.jcc(CAE, step);
        a.cmpI32(mem(R12, kVmTicks), 1);
        a.jcc(CBE, step);
        a.alu(7, RSP, mem(R12, kVmStackFloor));
        a.jcc(CB, step);
        // The parameters there is no argument for become undefined (r8 the number of arguments).
        a.mov(R8, RDI);
        a.shiftI(5, R8, 32);
        {
            Label next, filled;
            a.movzx16(RSI, mem(RCX, kCbNparams));
            a.bind(next);
            a.alu32(7, RSI, R8);
            a.jcc(CBE, filled);
            a.mov(mem(R9, RSI, 8), std::int32_t(kUndefined));
            a.aluI32(5, RSI, 1);
            a.jmp(next);
            a.bind(filled);
        }
        // Where the frame goes on: the instruction after the call.
        a.mov(RSI, mem(RSP, 0));
        a.shiftI(4, RSI, 3);
        a.alu(0, RSI, mem(R10, kCbCode));
        a.aluI(0, RSI, 8);
        a.mov(mem(R13, kFramePc), RSI);
    };
    // The callee's frame (function in rax, block in rcx), a construction's or not, and what its code is entered with.
    auto pushFrame = [&](bool constructs) {
        a.dec32(mem(R12, kVmTicks));
        topFrame();
        a.lea(RSI, mem(R11, std::int32_t(sizeof(Frame))));
        a.mov(mem(R12, kVmFrameTop), RSI);
        a.mov(mem(R11, kFrameCode), RCX);
        a.mov(mem(R11, kFrameFn), RAX);
        a.mov(mem(R11, kFramePc), 0);
        a.mov(mem(R11, kFrameR), R9);
        a.mov(mem(R11, kFrameRetDst), RDI);
        a.mov(mem(R11, kFrameEntry - 1), constructs ? 0x101 : 0x100);
        if (constructs)
            a.mov(mem(R11, kFrameNewTarget), RAX);
        else
            a.mov(mem(R11, kFrameNewTarget), std::int32_t(kUndefined));
        a.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
        a.mov(RSI, R11);
        a.mov(RDI, R9);
    };
    // The array of a callee that has one of its arguments, before its frame: from `cap`, and on at `back`.
    auto capture = [&](Label& cap, Label& back) {
        a.bind(cap);
        a.push(R9);
        a.push(RDI);
        a.mov(RSI, RCX);
        a.mov(RCX, RDI);
        a.shiftI(5, RCX, 32);
        a.mov(RDX, R9);
        a.mov(RDI, R12);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitCaptureArgs));
        a.callC(RAX);
        a.pop(RDI);
        a.pop(R9);
        a.test(RAX, RAX);
        a.jcc(CE, done);
        a.mov(RAX, mem(R9, -8));
        a.mov(RCX, mem(RAX, kFnCode));
        a.mov(RDX, mem(RCX, kCbTier1));
        a.jmp(back);
    };
    a.align(16);
    at[unsigned(apply ? Site::CallApply : spread ? Site::CallSpread : Site::Call)] = a.here();
    if (!spread && !apply) {
        // A call of a function that wants no more than its frame (`CodeBlock::kPlain`), with rax, r9 and rdi as `operands` has
        // them. Whatever else it is starts anew below.
        Label general, other, known, someThis, thisOk, fewer, filled, next, isInt, out, failed;
        a.test(RAX, R15);
        a.jcc(CNE, general);
        static_assert(kHdrKind == kHdrCls + 1);
        a.movzx16(RDX, mem(RAX, kHdrCls));
        a.aluI32(7, RDX, std::int32_t(kObjectKind << 8 | unsigned(ObjClass::Function)));
        a.jcc(CNE, general);
        a.mov(RCX, mem(RAX, kFnCode));
        a.mov(R10, mem(R13, kFrameCode));
        a.jz(RCX, general);
        a.mov(R11, mem(R10, kCbCallProf));
        a.mov32(RDX, mem(RCX, kCbFlags));
        a.mov(R8, mem(RCX, kCbUid));
        a.testI(RDX, CodeBlock::kPlain);
        a.jcc(CE, general);
        a.cmp(R8, mem(R11, RSI, 8));
        a.jcc(CNE, other);
        a.bind(known);
        a.movI8(mem(RCX, kCbAge), 0);
        // Room, as `roomForFrame` asks for it.
        a.mov32(R8, mem(RCX, kCbNregs));
        a.lea(R8, mem(R9, R8, 8, 8));
        a.alu(7, R8, mem(R12, kVmStackInit));
        a.jcc(CA, general);
        topFrame();
        a.alu(7, R11, mem(R12, kVmFrameLimit));
        a.jcc(CAE, general);
        a.alu(7, RSP, mem(R12, kVmStackFloor));
        a.jcc(CB, general);
        a.testI(RDX, CodeBlock::kPlainThis);
        a.jcc(CNE, someThis);
        a.bind(thisOk);
        a.mov32(R8, mem(R12, kVmTicks));
        a.aluI32(5, R8, 1);
        a.jcc(CBE, general);
        a.mov32(mem(R12, kVmTicks), R8);
        a.mov(R8, RDI);
        a.shiftI(5, R8, 32);
        a.movzx16(RCX, mem(RCX, kCbNparams));
        a.alu32(7, RCX, R8);
        a.jcc(CA, fewer);
        a.bind(filled);
        a.mov(RCX, mem(RAX, kFnCode));
        a.mov(RDX, mem(RCX, kCbTier1));
        a.mov(R8, mem(R10, kCbCode));
        a.lea(R8, mem(R8, RSI, 8, 8));
        a.mov(mem(R13, kFramePc), R8);
        a.lea(R8, mem(R11, std::int32_t(sizeof(Frame))));
        a.mov(mem(R12, kVmFrameTop), R8);
        a.mov(mem(R11, kFrameCode), RCX);
        a.mov(mem(R11, kFrameFn), RAX);
        a.mov(mem(R11, kFramePc), 0);
        a.mov(mem(R11, kFrameR), R9);
        a.mov(mem(R11, kFrameRetDst), RDI);
        a.mov(mem(R11, kFrameEntry - 1), 0x100);
        a.mov(mem(R11, kFrameNewTarget), std::int32_t(kUndefined));
        a.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
        a.mov(RCX, RSI);
        a.mov(RSI, R11);
        a.mov(RDI, R9);
        a.mov(RDX, mem(RDX, kTierEntry));
        a.siteCallReg(RDX, RCX);
        a.jz(RAX, failed);
        // What it gave to the profile (`noteMade`).
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(R10, mem(R10, std::int32_t(offsetof(CodeBlock, prof))));
        a.movImm(RSI, 1);
        a.cmp(RAX, R14);
        a.jcc(CAE, isInt);
        a.movImm(RSI, 2);
        a.test(RAX, R14);
        a.jcc(CNE, isInt);
        a.movImm(RSI, 8);
        a.bind(isInt);
        a.movzx8(RDX, mem(R10, RCX, 1));
        a.test32(RDX, RSI);
        a.jcc(CNE, out);
        a.or_(RDX, RSI);
        a.mov8(mem(R10, RCX, 1), RDX);
        a.bind(out);
        a.movImm(RDX, 0);
        a.siteBack();
        a.bind(failed);
        a.mov(RSI, RCX);  // (which instruction threw)
        a.movImm(RDX, 1);
        a.siteBack();
        // `this` must be an object, as it nearly always is.
        a.bind(someThis);
        a.mov(R8, mem(R9, 0));
        needObject(R8, general);
        a.jmp(thisOk);
        // Another callee than the site's first: one call in four is counted (`noteCallee`), and the first.
        a.bind(other);
        a.cmpI(mem(R11, RSI, 8), 0);
        a.jcc(CE, general);
        a.testI32(mem(R12, kVmTicks), 3);
        a.jcc(CNE, known);
        a.jmp(general);
        a.bind(fewer);
        a.bind(next);
        a.mov(mem(R9, RCX, 8), std::int32_t(kUndefined));
        a.aluI32(5, RCX, 1);
        a.alu32(7, RCX, R8);
        a.jcc(CA, next);
        a.jmp(filled);
        a.bind(general);
    }
    a.siteEnter();
    operands();
    Label runtime, leave;
    if (spread) {
        // The list in rax, its register at r8 (behind the arguments before it: half of the count). (What is no function is
        // the interpreter's to name.)
        Label array, plain, next, copied;
        needObject(RAX, runtime);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a.jcc(CNE, runtime);
        a.mov(R11, RDI);
        a.shiftI(5, R11, 33);
        a.lea(R8, mem(R9, R11, 8, 8));
        a.mov(RAX, mem(R8, 0));
        needObject(RAX, runtime);
        a.mov32(RDX, mem(RAX, 0));
        a.alu32(7, RDX, mem(R12, vmOffset(&vm_.arrayRootShape)));
        a.jcc(CNE, runtime);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a.jcc(CE, array);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a.jcc(CNE, runtime);
        a.bind(array);
        // (An array the code made, an even count, is not iterated.)
        a.mov(RDX, RDI);
        a.shiftI(5, RDX, 32);
        a.aluI32(4, RDX, 1);
        a.jcc(CE, plain);
        a.mov32(RDX, mem(R12, kVmGlobalEpoch));
        a.alu32(7, RDX, mem(R12, kVmArrayIterEpoch));
        a.jcc(CNE, runtime);
        a.bind(plain);
        // Its elements, from the last: within this frame's registers, and no hole.
        a.mov32(RDX, mem(RAX, kArrayLength));
        a.aluI32(7, RDX, 15);
        a.jcc(CAE, runtime);
        a.lea(RCX, mem(R8, RDX, 8));
        a.mov32(R10, mem(R10, kCbNregs));
        a.lea(R10, mem(RBX, R10, 8));
        a.cmp(RCX, R10);
        a.jcc(CA, runtime);
        a.mov(RAX, mem(RAX, kArrayElems));
        a.add(R11, RDX);
        a.mov32(RDI, RDI);
        a.shiftI(4, R11, 32);
        a.or_(RDI, R11);  // the count of all of them
        // How many, to the site's profile (`CodeBlock::elemProf`).
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(R10, mem(R10, std::int32_t(offsetof(CodeBlock, elemProf))));
        a.lea(R10, mem(R10, RSI, 2));
        a.mov32(RCX, RDX);
        a.movImm(R11, 1);
        a.shiftCl32(4, R11);
        a.movzx16(RCX, mem(R10, 0));
        a.or_(RCX, R11);
        a.mov16(mem(R10, 0), RCX);
        a.bind(next);
        a.test32(RDX, RDX);
        a.jcc(CE, copied);
        a.aluI32(5, RDX, 1);
        a.mov(RCX, mem(RAX, RDX, 8));
        a.cmpI(RCX, std::int32_t(kHole));
        a.jcc(CE, runtime);
        a.mov(mem(R8, RDX, 8), RCX);
        a.jmp(next);
        a.bind(copied);
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(RAX, mem(R9, -8));
    }
    if (apply) {
        Label array, look, whole, next, copied;
        a.mov(RAX, mem(R9, 0));
        needObject(RAX, leave);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a.jcc(CNE, leave);
        a.mov32(RCX, mem(RAX, kFnFlags));
        a.aluI32(4, RCX, std::int32_t(JSFunction::kNative | JSFunction::kRealmMask));
        a.alu32(7, RCX, mem(R12, vmOffset(&vm_.realmBits)));
        a.jcc(CNE, leave);
        a.mov(R8, mem(R9, 16));
        needObject(R8, leave);
        a.cmpI8(mem(R8, kHdrCls), std::uint8_t(ObjClass::Array));
        a.jcc(CE, array);
        a.cmpI8(mem(R8, kHdrCls), std::uint8_t(ObjClass::Arguments));
        a.jcc(CE, array);
        a.cmpI8(mem(R8, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a.jcc(CNE, leave);
        a.bind(array);
        // Within this frame's registers, and no hole among them.
        a.mov32(RDX, mem(R8, kArrayLength));
        a.aluI32(7, RDX, 15);
        a.jcc(CAE, leave);
        a.lea(RCX, mem(R9, RDX, 8, 8));
        a.mov32(R11, mem(R10, kCbNregs));
        a.lea(R11, mem(RBX, R11, 8));
        a.cmp(RCX, R11);
        a.jcc(CA, leave);
        a.mov(R8, mem(R8, kArrayElems));
        a.mov32(R11, RDX);
        a.bind(look);
        a.test32(R11, R11);
        a.jcc(CE, whole);
        a.aluI32(5, R11, 1);
        a.mov(RCX, mem(R8, R11, 8));
        a.cmpI(RCX, std::int32_t(kHole));
        a.jcc(CNE, look);
        a.jmp(leave);
        a.bind(whole);
        // One register down: the function, the `this` it is given, and the elements from there on.
        a.mov(mem(R9, -8), RAX);
        a.mov(RCX, mem(R9, 8));
        a.mov(mem(R9, 0), RCX);
        a.mov32(RDI, RDI);
        a.mov32(RCX, RDX);
        a.shiftI(4, RCX, 32);
        a.or_(RDI, RCX);
        a.bind(next);
        a.test32(RDX, RDX);
        a.jcc(CE, copied);
        a.aluI32(5, RDX, 1);
        a.mov(RCX, mem(R8, RDX, 8));
        a.mov(mem(R9, RDX, 8, 8), RCX);
        a.jmp(next);
        a.bind(copied);
    }
    a.push(RSI);  // (and the stack is aligned as at a site)
    needObject(RAX, step);
    a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
    a.jcc(CNE, step);
    a.mov32(RCX, mem(RAX, kFnFlags));
    a.aluI32(4, RCX, std::int32_t(JSFunction::kNative | JSFunction::kRealmMask));
    a.alu32(7, RCX, mem(R12, vmOffset(&vm_.realmBits)));
    a.jcc(CNE, notScript);
    {
        Label same, first, cap, back;
        a.mov(RCX, mem(RAX, kFnCode));
        // The callee to the site's profile (`noteCalled`): of an `apply`, that is no matter.
        if (apply)
            a.jmp(same);
        a.mov(R11, mem(R10, kCbCallProf));
        a.mov(R8, mem(RCX, kCbUid));
        a.lea(R11, mem(R11, RSI, 8));
        a.cmp(R8, mem(R11, 0));
        a.jcc(CE, same);
        a.push(RDI);
        a.push(RSI);
        a.mov(RDI, R8);
        a.mov(RSI, mem(R10, kCbTargetAt));
        a.mov(RDX, mem(RSP, 0));
        a.mov32(RDX, mem(RSI, RDX, 4));
        a.mov(RSI, R11);
        a.test32(RDX, RDX);
        a.jcc(CE, first);
        // (Places are counted from one.)
        a.aluI32(5, RDX, 1);
        a.movImm(R8, sizeof(CodeBlock::CallTargets));
        a.imul64(RDX, R8);
        a.alu(0, RDX, mem(R10, kCbTargets));
        a.movImm(R8, reinterpret_cast<std::uint64_t>(stubs().noteCallee));
        a.callReg(R8);
        Label noted;
        a.jmp(noted);
        a.bind(first);
        a.mov(mem(RSI, 0), RDI);
        a.bind(noted);
        a.pop(RSI);
        a.pop(RDI);
        a.bind(same);
        a.mov(RDX, mem(RCX, kCbTier1));
        a.test(RDX, RDX);
        a.jcc(CE, step);
        a.movI8(mem(RCX, kCbAge), 0);
        a.testI32(mem(RCX, kCbFlags), CodeBlock::kClassConstructor | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen);
        a.jcc(CNE, step);
        roomForFrame();
        {
            // A sloppy function called with no `this` gets the global object; with a primitive one, an object of it, which the
            // long way makes.
            Label thisOk, someThis;
            a.testI32(mem(RCX, kCbFlags), CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis);
            a.jcc(CNE, thisOk);
            a.mov(RSI, mem(R9, 0));
            a.aluI(4, RSI, -9);
            a.cmpI(RSI, std::int32_t(kNull));
            a.jcc(CNE, someThis);
            a.mov(RSI, mem(R12, vmOffset(&vm_.global)));
            a.mov(mem(R9, 0), RSI);
            a.jmp(thisOk);
            a.bind(someThis);
            a.mov(RSI, mem(R9, 0));
            needObject(RSI, step);
            a.bind(thisOk);
        }
        // A callee with an `arguments` array or a rest parameter: made before its frame is pushed.
        a.testI32(mem(RCX, kCbFlags), std::int32_t(CodeBlock::kNeedsArgs | CodeBlock::kRestRegs));
        a.jcc(CNE, cap);
        a.bind(back);
        pushFrame(false);
        a.mov(RDX, mem(RDX, kTierEntry));
        a.callReg(RDX);
        a.jmp(done);
        capture(cap, back);
    }
    // A native, not bound and not `Function.prototype.call`: called here.
    a.bind(notScript);
    {
        Label trampoline, leaf;
        a.testI32(mem(RAX, kFnFlags), JSFunction::kNative);
        a.jcc(CE, step);
        a.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
        a.jcc(CE, step);
        a.mov(RCX, mem(RAX, kObjSlots));
        a.mov(RCX, mem(RCX, -16));
        a.cmpI(mem(RCX, kRareBoundTarget), std::int32_t(kUndefined));
        a.jcc(CNE, step);
        a.mov(RDX, mem(R12, vmOffset(&vm_.functionCallNative)));
        a.cmp(RDX, mem(RCX, kRareNative));
        a.jcc(CE, step);
        // Those done in place.
        a.mov(R8, mem(RCX, kRareNative));
        auto when = [&](FastNative native, Label& to) {
            a.movImm(RDX, reinterpret_cast<std::uint64_t>(native));
            a.cmp(R8, RDX);
            a.jcc(CE, to);
        };
        Label push, pop, charAt, fromChar, math, other;
        when(arrayPushNative(), push);
        when(arrayPopNative(), pop);
        when(stringCharNative(), charAt);
        when(stringFromCharCodeNative(), fromChar);
        when(mathUnaryNative(), math);
        a.bind(other);
        // What the runtime reads of this frame while it runs: where it is, and how far its registers go.
        a.shiftI(4, RSI, 3);
        a.alu(0, RSI, mem(R10, kCbCode));
        a.aluI(0, RSI, 8);
        a.mov(mem(R13, kFramePc), RSI);
        a.mov(RSI, mem(R13, kFrameCode));
        a.mov32(RSI, mem(RSI, kCbNregs));
        a.lea(RSI, mem(RBX, RSI, 8));
        a.mov(mem(R12, kVmStackTop), RSI);
        a.shiftI(5, RDI, 32);
        a.mov(RDX, RDI);
        a.testI32(mem(RAX, kFnFlags), std::int32_t(JSFunction::kRealmMask));
        a.jcc(CNE, trampoline);
        a.cmpI32(mem(R12, vmOffset(&vm_.realmBits)), 0);
        a.jcc(CNE, trampoline);
        a.mov(R8, mem(RCX, kRareDirect));
        a.test(R8, R8);
        a.jcc(CE, trampoline);
        a.push(R9);
        a.push(RDX);
        a.mov(RDI, R12);
        a.mov(RSI, R9);
        a.callC(R8);
        a.pop(RDX);
        a.pop(R9);
        a.test(RAX, RAX);
        a.jcc(CNE, done);
        a.mov(RAX, mem(R9, -8));
        a.mov(RCX, mem(RAX, kObjSlots));
        a.mov(RCX, mem(RCX, -16));
        a.bind(trampoline);
#if !defined(_WIN32)
        a.testI32(mem(RAX, kFnFlags), JSFunction::kLeaf);
        a.jcc(CE, leaf);
        // A leaf (`JSFunction::kLeaf`): with what the trampoline would give it.
        a.mov(R8, mem(RCX, kRareData));
        a.mov(RAX, mem(RCX, kRareNative));
        a.mov(RCX, RDX);
        a.mov(RDI, R12);
        a.mov(RSI, mem(R9, 0));
        a.lea(RDX, mem(R9, 8));
        a.callC(RAX);
        a.jmp(done);
        a.bind(leaf);
#endif
        a.mov(RCX, RDX);
        a.mov(RDI, R12);
        a.mov(RSI, RAX);
        a.mov(RDX, R9);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitNative));
        a.callC(RAX);
        a.jmp(done);
        // r8 the array of `push` or `pop`, rdx the number of arguments.
        Label again;
        for (const bool isPush : {true, false}) {
            a.bind(isPush ? push : pop);
            Label otherKind, stored, keep;
            a.mov(RDX, RDI);
            a.shiftI(5, RDX, 32);
            a.aluI32(7, RDX, isPush ? 1 : 0);
            a.jcc(CNE, again);
            a.mov(R8, mem(R9, 0));
            needObject(R8, again);
            if (isPush) {
                // A store behind the last element, which nothing of the prototypes intercepts (`VM::holeStoreCell`).
                a.mov(RCX, RAX);
                a.mov(RAX, R8);
                Label no, yes;
                plainHoles(RDX, no);
                a.jmp(yes);
                a.bind(no);
                a.mov(RAX, RCX);
                a.jmp(again);
                a.bind(yes);
                a.mov(RAX, RCX);
            }
            a.cmpI8(mem(R8, kHdrCls), std::uint8_t(ObjClass::Array));
            a.jcc(CNE, otherKind);
            a.testI8(mem(R8, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
            a.jcc(CNE, again);
            a.mov32(RCX, mem(R8, kArrayLength));
            a.mov(RDX, mem(R8, kArrayElems));
            if (isPush) {
                a.alu32(7, RCX, mem(R8, kArrayCapacity));
                a.jcc(CAE, again);
                a.aluI32(7, RCX, 0x7ffffffe);
                a.jcc(CA, again);
                a.mov(R11, mem(R9, 8));
                a.test(R11, R14);
                a.jcc(CE, stored);
                packAt(R8, RCX);
                a.bind(stored);
                a.mov(mem(RDX, RCX, 8), R11);
                a.aluI32(0, RCX, 1);
                a.mov32(mem(R8, kArrayLength), RCX);
                {
                    Label logged;
                    a.testI8(mem(R8, kHdrGc), kLoggedGc);
                    a.jcc(CNE, logged);
                    a.mov(mem(R12, std::int32_t(offsetof(VM, loggedCell))), R8);
                    a.callBoxMoved(stubs().logCell);
                    a.bind(logged);
                }
                a.mov32(RAX, RCX);
                a.or_(RAX, R14);
            } else {
                a.test32(RCX, RCX);
                a.jcc(CE, again);
                a.aluI32(5, RCX, 1);
                // At a length that is a multiple of 64 with a buffer of 64 or more, a quarter or less of it in use: the
                // native's way, which gives back what a burst left (`shrinkIfIdle`).
                a.mov32(R11, RCX);
                a.aluI32(4, R11, 63);
                a.jcc(CNE, keep);
                a.cmpI32(mem(R8, kArrayCapacity), 64);
                a.jcc(CB, keep);
                a.mov32(R11, RCX);
                a.shiftI32(4, R11, 2);
                a.alu32(7, R11, mem(R8, kArrayCapacity));
                a.jcc(CBE, again);
                a.bind(keep);
                a.mov(R11, mem(RDX, RCX, 8));
                a.cmpI(R11, std::int32_t(kHole));
                a.jcc(CE, again);
                a.mov(RAX, R11);
                a.mov32(mem(R8, kArrayLength), RCX);
                unpackAt(R8, RCX);
            }
            a.jmp(done);
            // An array of int32s or of doubles (never frozen, always extensible) takes and gives what it holds (`KindStubs`).
            a.bind(otherKind);
            if (!Asm::kStubs || !kindStubs().push) {
                a.jmp(again);
                continue;
            }
            a.push(RDI);
            a.push(R9);
            a.mov(RSI, R8);
            if (isPush)
                a.mov(RAX, mem(R9, 8));
            a.callStub(isPush ? kindStubs().push : kindStubs().pop);
            a.pop(R9);
            a.pop(RDI);
            a.test32(RDX, RDX);
            a.jcc(CNE, done);
        }
        // Not done after all: as any other native.
        a.bind(again);
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(RSI, mem(RSP, 0));
        a.mov(RAX, mem(R9, -8));
        a.mov(RCX, mem(RAX, kObjSlots));
        a.mov(RCX, mem(RCX, -16));
        a.jmp(other);
        // One argument, in r8.
        auto one = [&](Label& l) {
            a.bind(l);
            a.mov(RDX, RDI);
            a.shiftI(5, RDX, 32);
            a.aluI32(7, RDX, 1);
            a.jcc(CNE, again);
            a.mov(R8, mem(R9, 8));
        };
        one(charAt);
        a.cmpI(mem(RCX, kRareData), 1);
        a.jcc(CNE, again);
        needInt(R8, again);
        a.mov32(R8, R8);
        a.mov(R11, mem(R9, 0));
        needString(R11, again);
        a.alu32(7, R8, mem(R11, kStrLength));
        a.jcc(CAE, again);  // also a negative index
        stringChars(R11, RCX, again);
        a.movzx16(RAX, mem(RCX, R8, 2));
        a.or_(RAX, R14);
        a.jmp(done);
        one(fromChar);
        needInt(R8, again);
        a.aluI32(4, R8, 0xFFFF);
        a.aluI32(7, R8, 255);
        a.jcc(CA, again);
        a.lea(RCX, mem(R12, vmOffset(&vm_.smallStrings[0])));
        a.mov(RAX, mem(RCX, R8, 8));
        a.cmpI(RAX, std::int32_t(kUndefined));
        a.jcc(CNE, done);
        a.jmp(again);
        one(math);
        needNumber(R8, again);
        loadNumber(0, R8, RDX);
        a.mov(RAX, mem(RCX, kRareData));
        a.callC(RAX);
        boxNumber0();
        a.jmp(done);
    }
    // The result to the profile (`noteMade`).
    a.bind(done);
    {
        Label isInt, out;
        a.pop(RSI);
        a.test(RAX, RAX);
        a.jcc(CE, threw);
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(R10, mem(R10, std::int32_t(offsetof(CodeBlock, prof))));
        a.test(R10, R10);
        a.jcc(CE, out);
        a.movImm(RCX, 1);
        a.cmp(RAX, R14);
        a.jcc(CAE, isInt);
        a.movImm(RCX, 2);
        a.test(RAX, R14);
        a.jcc(CNE, isInt);
        a.movImm(RCX, 8);
        a.bind(isInt);
        a.movzx8(RDX, mem(R10, RSI, 1));
        a.or_(RDX, RCX);
        a.mov8(mem(R10, RSI, 1), RDX);
        a.bind(out);
        a.movImm(RDX, 0);
        a.siteRet();
        a.bind(threw);
        a.movImm(RDX, 1);
        a.siteRet();
    }
    // The long way (`callPrepare`): it makes the call itself, or a frame that is entered here, or it leaves the instruction to
    // the interpreter.
    a.bind(step);
    {
        Label left;
        if (spread || apply) {
            a.mov(RDX, RDI);
            a.shiftI(5, RDX, 32);
        }
        if (apply) {
            a.movImm(RCX, kOtherCall);
            a.or_(RDX, RCX);
        }
        a.mov(RDI, R12);
        a.mov(RSI, mem(RSP, 0));
        a.movImm(RAX, spread || apply ? reinterpret_cast<std::uint64_t>(&scriptVmJitCallWith) : reinterpret_cast<std::uint64_t>(&scriptVmJitCall));
        a.callC(RAX);
        a.cmpI(RDX, 1);
        a.jcc(CE, done);
        a.jcc(CB, left);
        a.mov(RSI, RAX);
        a.mov(RDI, mem(RAX, kFrameR));
        a.callReg(RDX);
        a.jmp(done);
        a.bind(left);
        a.pop(RSI);
        a.jmp(interpreter);
        if (apply) {
            a.bind(leave);
            a.movImm(RDX, 2);
            a.siteRet();
            return;
        }
        if (spread) {
            // The runtime spreads the list, and pushes the frame of a compiled script callee as above.
            Label over;
            a.bind(runtime);
            a.push(RSI);
            a.mov(RDI, R12);
            a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitCallSpread));
            a.callC(RAX);
            a.cmpI(RDX, 1);
            a.jcc(CE, over);
            a.jcc(CB, left);
            a.mov(RSI, RAX);
            a.mov(RDI, mem(RAX, kFrameR));
            a.callReg(RDX);
            a.bind(over);
            a.test(RAX, RAX);
            a.jcc(CE, done);
            // The arguments past this frame's registers, let go of now the call is over (`VM::argsHigh`).
            a.mov(RSI, mem(R13, kFrameCode));
            a.mov32(RSI, mem(RSI, kCbNregs));
            a.lea(RSI, mem(RBX, RSI, 8));
            a.cmp(RSI, mem(R12, kVmArgsHigh));
            a.jcc(CAE, done);
            a.push(RAX);
            a.push(RAX);
            a.mov(RDI, R12);
            a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitArgsDone));
            a.callC(RAX);
            a.pop(RAX);
            a.pop(RAX);
            a.jmp(done);
            return;
        }
    }
    // ---- `new`: of an ordinary compiled function here, `this` made in place when the function's `prototype` is one already ----
    a.align(16);
    at[unsigned(Site::New)] = a.here();
    a.siteEnter();
    {
        Label cap, back, viaRuntime, made;
        operands();
        a.push(RSI);
        needObject(RAX, step);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a.jcc(CNE, step);
        a.mov32(RCX, mem(RAX, kFnFlags));
        a.aluI32(4, RCX, std::int32_t(JSFunction::kNative | JSFunction::kRealmMask));
        a.alu32(7, RCX, mem(R12, vmOffset(&vm_.realmBits)));
        a.jcc(CNE, step);
        // `prototype` in slot 2 (an ordinary function, or a class whatever its statics), by the shape's flag.
        a.mov32(R8, mem(RAX, 0));
        a.aluI32(4, R8, std::int32_t(kShapeIndexMask));
        a.mov(RDX, mem(R12, vmOffset(vm_.shapeTableAt())));
        a.mov(R8, mem(RDX, R8, 8));
        a.testI8(mem(R8, kShapeFlags), Shape::kProtoAt2);
        a.jcc(CE, step);
        a.testI8(mem(R8, kShapeFlags), Shape::kDictionary);
        a.jcc(CNE, step);
        a.mov(RCX, mem(RAX, kFnCode));
        a.cmpI8(mem(RCX, kCbConstructor), 0);
        a.jcc(CE, step);
        // The last one, for the merging inliner.
        a.mov(R11, mem(R10, kCbCallProf));
        a.mov(R8, mem(RCX, kCbUid));
        a.mov(mem(R11, RSI, 8), R8);
        a.mov(RDX, mem(RCX, kCbTier1));
        a.test(RDX, RDX);
        a.jcc(CE, step);
        a.movI8(mem(RCX, kCbAge), 0);
        // (A class with no constructor of its own takes the long way, which runs the constructor it inherits.)
        a.testI32(mem(RCX, kCbFlags), CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kImplicit);
        a.jcc(CNE, step);
        roomForFrame();
        a.push(RDI);
        a.push(R9);
        // The first root of the objects with that prototype.
        a.mov(R8, mem(RAX, kObjSlots));
        a.test(R8, R8);
        a.jcc(CE, viaRuntime);
        a.mov(R8, mem(R8, 16));
        needObject(R8, viaRuntime);
        a.testI8(mem(R8, kHdrFlags), cellflags::kHasRare);
        a.jcc(CE, viaRuntime);
        a.mov(R8, mem(R8, kObjSlots));
        a.mov(R8, mem(R8, -16));
        a.mov(R10, mem(R8, kRareChildRoot));
        a.test(R10, R10);
        a.jcc(CE, viaRuntime);
        allocForHint(R10, viaRuntime);
        a.jmp(made);
        a.bind(viaRuntime);
        a.mov(R9, mem(RSP, 0));
        a.mov(RSI, mem(R9, -8));
        a.mov(RDI, R12);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitNewThis));
        a.callC(RAX);
        a.bind(made);
        a.pop(R9);
        a.pop(RDI);
        a.test(RAX, RAX);
        a.jcc(CE, done);
        a.mov(mem(R9, 0), RAX);
        a.mov(RAX, mem(R9, -8));
        a.mov(RCX, mem(RAX, kFnCode));
        a.mov(RDX, mem(RCX, kCbTier1));
        a.testI32(mem(RCX, kCbFlags), std::int32_t(CodeBlock::kNeedsArgs | CodeBlock::kRestRegs));
        a.jcc(CNE, cap);
        a.bind(back);
        pushFrame(true);
        a.mov(RDX, mem(RDX, kTierCtor));
        a.callReg(RDX);
        a.jmp(done);
        capture(cap, back);
    }
}

/// Of the array in rax: nothing is found at, or intercepts a store to, an index it has no element at (`VM::holeStoreCell`).
void Baseline::plainHoles(Reg tmp, Label& bad)
{
    a_.mov32(tmp, mem(RAX, 0));
    a_.alu32(7, tmp, mem(R12, vmOffset(&vm_.arrayRootShape)));
    a_.jcc(CNE, bad);
    a_.mov(tmp, mem(R12, vmOffset(&vm_.holeCell_)));
    a_.test(tmp, tmp);
    a_.jcc(CE, bad);
    a_.cmpI32(mem(tmp, kValidityValid), 0);
    a_.jcc(CE, bad);
    a_.cmpI8(mem(R12, vmOffset(&vm_.holePlain_)), 0);
    a_.jcc(CE, bad);
    a_.mov(tmp, mem(R12, vmOffset(&vm_.protos.array)));
    a_.cmpI32(mem(tmp, kArrayLength), 0);
    a_.jcc(CNE, bad);
}

/// `Site::GetElem` and `Site::PutElem`: rax the object, rcx the key, r8 the value to store. Both note what they met in `elemProf`.
void Baseline::writeElemSites(std::int32_t* at, Label& helper, Label& helperRead)
{
    using E = ElemKind;
    using namespace elemprof;
    Asm& a = a_;
    // The bits in rdi to the site's `elemProf`; clobbers r10, r11.
    auto note = [&] {
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(R10, mem(R10, std::int32_t(offsetof(CodeBlock, elemProf))));
        a.movzx16(R11, mem(R10, RSI, 2));
        a.or_(R11, RDI);
        a.mov16(mem(R10, RSI, 2), R11);
    };
    // The kind in rdx of a typed array that `kOtherTyped` stands for, to the site's `elemKinds`; clobbers rdi, r10, r11.
    auto noteKindOf = [&](ElemKind k) {
        a.mov(R10, mem(R13, kFrameCode));
        a.mov(R10, mem(R10, std::int32_t(offsetof(CodeBlock, elemKinds))));
        a.add(R10, RSI);
        a.orI8(mem(R10, 0), std::uint8_t(1u << std::uint8_t(k)));
        a.movImm(RDI, kOtherTyped);
    };
    auto runtime = [&](HelperFn f, Label& how) {
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(f));
        a.jmp(how);
    };
    {
        Label bad, notInt, typed, hole, given, doubles, noObject, dict;
        a.align(16);
        at[unsigned(Site::GetElem)] = a.here();
        a.siteEnter();
        needInt(RCX, notInt);
        a.test32(RCX, RCX);
        a.jcc(CS, bad);
        a.mov32(RCX, RCX);
        needObject(RAX, noObject);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a.jcc(CNE, typed);
        a.movImm(RDI, kArray);
        Label element;
        a.bind(element);
        a.alu32(7, RCX, mem(RAX, kArrayLength));
        a.jcc(CAE, hole);
        a.mov(RDX, mem(RAX, kArrayElems));
        a.mov(RDX, mem(RDX, RCX, 8));
        a.cmpI(RDX, std::int32_t(kHole));
        a.jcc(CE, hole);
        a.bind(given);
        note();
        Label written;
        a.bind(written);
        a.mov(RAX, RDX);
        a.movImm(RDX, 0);
        a.siteRet();
        a.bind(hole);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Arguments));
        a.jcc(CE, bad);
        plainHoles(RDX, bad);
        a.movImm(RDX, kUndefined);
        a.jmp(written);
        a.bind(typed);
        a.movzx8(RDX, mem(RAX, kHdrCls));
        a.movImm(RDI, kIntArray);
        a.aluI32(7, RDX, std::int32_t(ObjClass::IntArray));
        a.jcc(CE, element);
        a.movImm(RDI, kArguments);
        a.aluI32(7, RDX, std::int32_t(ObjClass::Arguments));
        a.jcc(CE, element);
        a.aluI32(7, RDX, std::int32_t(ObjClass::NumArray));
        a.jcc(CE, doubles);
        a.aluI32(7, RDX, std::int32_t(ObjClass::TypedArray));
        a.jcc(CNE, bad);
        a.alu32(7, RCX, mem(RAX, kTypedLength));
        a.jcc(CAE, bad);
        a.movzx8(RDX, mem(RAX, kTypedKind));
        a.mov(R8, mem(RAX, kTypedData));
        Label i32, u8, f32, i8, i16, u16, clamped, anInt, aDouble;
        for (const auto& [kind, to] : {std::pair{E::Int32, &i32}, {E::Uint8, &u8}, {E::Float32, &f32}, {E::Int8, &i8},
                                       {E::Int16, &i16}, {E::Uint16, &u16}, {E::Uint8Clamped, &clamped}}) {
            a.aluI32(7, RDX, int(kind));
            a.jcc(CE, *to);
        }
        a.aluI32(7, RDX, int(E::Float64));
        a.jcc(CNE, bad);
        a.movsdLoad(0, mem(R8, RCX, 8));
        a.movImm(RDI, kFloat64);
        a.bind(aDouble);
        boxDouble0();
        a.mov(RDX, RAX);
        a.jmp(given);
        a.bind(f32);
        noteKindOf(E::Float32);
        a.movssLoad(0, mem(R8, RCX, 4));
        a.cvtss2sd(0, 0);
        a.jmp(aDouble);
        a.bind(i32);
        a.movImm(RDI, kInt32);
        a.mov32(RDX, mem(R8, RCX, 4));
        a.bind(anInt);
        a.or_(RDX, R14);
        a.jmp(given);
        a.bind(u8);
        a.movImm(RDI, kUint8);
        a.movzx8(RDX, mem(R8, RCX, 1));
        a.jmp(anInt);
        a.bind(clamped);
        noteKindOf(E::Uint8Clamped);
        a.movzx8(RDX, mem(R8, RCX, 1));
        a.jmp(anInt);
        a.bind(i8);
        noteKindOf(E::Int8);
        a.movsx8(RDX, mem(R8, RCX, 1));
        a.mov32(RDX, RDX);
        a.jmp(anInt);
        a.bind(i16);
        noteKindOf(E::Int16);
        a.movsx16(RDX, mem(R8, RCX, 2));
        a.mov32(RDX, RDX);
        a.jmp(anInt);
        a.bind(u16);
        noteKindOf(E::Uint16);
        a.movzx16(RDX, mem(R8, RCX, 2));
        a.jmp(anInt);
        a.bind(doubles);
        if (Asm::kStubs && kindStubs().get) {
            Label some;
            a.mov(R8, RAX);
            a.push(RSI);
            a.callStub(kindStubs().get);
            a.pop(RSI);
            a.aluI32(7, RDX, 1);
            a.jcc(CE, bad);
            a.jcc(CA, some);
            a.mov(RAX, R8);  // (the bits of the hole are in rax)
            a.jmp(hole);
            a.bind(some);
            a.mov(RDI, RDX);
            a.mov(RDX, RAX);
            a.jmp(given);
        } else {
            a.jmp(bad);
        }
        // A character of a string, one the runtime keeps made.
        a.bind(noObject);
        needString(RAX, bad);
        a.alu32(7, RCX, mem(RAX, kStrLength));
        a.jcc(CAE, bad);
        stringChars(RAX, RDX, bad);
        a.movzx16(RCX, mem(RDX, RCX, 2));
        a.aluI32(7, RCX, 255);
        a.jcc(CA, bad);
        a.lea(RDX, mem(R12, vmOffset(&vm_.smallStrings[0])));
        a.mov(RDX, mem(RDX, RCX, 8));
        a.cmpI(RDX, std::int32_t(kUndefined));
        a.jcc(CE, bad);
        a.movImm(RDI, kString);
        a.jmp(given);
        // By a name or a symbol: where the table says objects of the shape find it (its keys are atoms, compared by address).
        a.bind(notInt);
        {
            Label isName;
            needObject(RAX, bad);
            a.cmpI(RCX, std::int32_t(kUndefined));
            a.jcc(CA, isName);
            a.lea(RDX, mem(R12, vmOffset(&vm_.wordNames[0])));
            a.mov(RCX, mem(RDX, RCX, 8));
            a.bind(isName);
            a.mov(R8, RSI);
            megaFind(dict);
            megaLoad(a_);
            a.mov(RDX, RAX);
            a.mov(RSI, R8);
            a.movImm(RDI, kNamed);
            a.jmp(given);
        }
        // Not there: an object of many names answers from its own table, before the general read.
        a.bind(dict);
        a.push(R8);
        a.mov(RDI, R12);
        a.mov(RSI, RAX);
        a.mov(RDX, RCX);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitDictRead));
        a.callC(RAX);
        a.pop(RSI);
        a.test(RAX, RAX);
        a.jcc(CE, bad);
        a.mov(RDX, RAX);
        a.movImm(RDI, kOther);
        a.jmp(given);
        a.bind(bad);
        runtime(&helperThunk<jitGetElem>, helperRead);
    }
    {
        Label bad, isNumber, typed, hole, arrayDone, done, stored, append, kinds;
        a.align(16);
        at[unsigned(Site::PutElem)] = a.here();
        a.siteEnter();
        needInt(RCX, bad);
        a.test32(RCX, RCX);
        a.jcc(CS, bad);
        a.mov32(RCX, RCX);
        needObject(RAX, bad);
        a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a.jcc(CNE, typed);
        a.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
        a.jcc(CNE, bad);
        a.alu32(7, RCX, mem(RAX, kArrayLength));
        a.jcc(CAE, append);
        a.mov(RDX, mem(RAX, kArrayElems));
        a.lea(RDX, mem(RDX, RCX, 8));
        a.cmpI(mem(RDX, 0), std::int32_t(kHole));
        a.jcc(CE, hole);
        a.test(R8, R14);
        a.jcc(CNE, isNumber);
        unpackAt(RAX, RCX);
        a.jmp(stored);
        a.bind(isNumber);
        packAt(RAX, RCX);
        a.bind(stored);
        a.mov(mem(RDX, 0), R8);
        a.movImm(RDI, kArray);
        a.bind(arrayDone);
        {
            Label logged;
            a.testI8(mem(RAX, kHdrGc), kLoggedGc);
            a.jcc(CNE, logged);
            a.mov(mem(R12, std::int32_t(offsetof(VM, loggedCell))), RAX);
            a.callBoxMoved(stubs().logCell);
            a.bind(logged);
        }
        a.bind(done);
        note();
        a.movImm(RDX, 0);
        a.siteRet();
        a.bind(hole);
        {
            Label noNumber;
            plainHoles(RDI, bad);
            a.test(R8, R14);
            a.jcc(CE, noNumber);
            packAt(RAX, RCX);
            a.bind(noNumber);
            a.mov(mem(RDX, 0), R8);
            a.movImm(RDI, kArray);
            a.jmp(arrayDone);
        }
        a.bind(append);
        {
            Label noNumber;
            a.jcc(CNE, bad);
            a.alu32(7, RCX, mem(RAX, kArrayCapacity));
            a.jcc(CAE, bad);
            plainHoles(RDI, bad);
            a.test(R8, R14);
            a.jcc(CE, noNumber);
            packAt(RAX, RCX);
            a.bind(noNumber);
            a.mov(RDX, mem(RAX, kArrayElems));
            a.mov(mem(RDX, RCX, 8), R8);
            a.inc32(mem(RAX, kArrayLength));
            a.movImm(RDI, kArray);
            a.jmp(arrayDone);
        }
        a.bind(typed);
        a.movzx8(RDX, mem(RAX, kHdrCls));
        a.aluI32(7, RDX, std::int32_t(ObjClass::IntArray));
        a.jcc(CE, kinds);
        a.aluI32(7, RDX, std::int32_t(ObjClass::NumArray));
        a.jcc(CE, kinds);
        a.aluI32(7, RDX, std::int32_t(ObjClass::TypedArray));
        a.jcc(CNE, bad);
        a.test(R8, R14);
        a.jcc(CE, bad);
        Label ignored;
        a.alu32(7, RCX, mem(RAX, kTypedLength));
        a.jcc(CAE, ignored);  // past its end
        a.movzx8(R9, mem(RAX, kTypedKind));
        Label f64, f32, i32, i8, i16;
        for (const auto& [kind, to] : {std::pair{E::Float64, &f64}, {E::Float32, &f32}, {E::Int32, &i32}, {E::Uint32, &i32},
                                       {E::Uint8, &i8}, {E::Int8, &i8}, {E::Int16, &i16}, {E::Uint16, &i16}}) {
            a.aluI32(7, R9, int(kind));
            a.jcc(CE, *to);
        }
        a.jmp(bad);
        // The kind in r9 to the profile, and back.
        Label kindDone;
        a.bind(kindDone);
        for (const auto& [kind, bit] : {std::pair{E::Float64, kFloat64}, {E::Int32, kInt32}, {E::Uint8, kUint8}}) {
            Label next;
            a.aluI32(7, R9, int(kind));
            a.jcc(CNE, next);
            a.movImm(RDI, bit);
            a.jmp(done);
            a.bind(next);
        }
        for (const E kind : {E::Float32, E::Uint32, E::Int8, E::Int16, E::Uint16}) {
            if (std::uint8_t(kind) >= 8)
                continue;
            Label next;
            a.aluI32(7, R9, int(kind));
            a.jcc(CNE, next);
            noteKindOf(kind);
            a.jmp(done);
            a.bind(next);
        }
        a.movImm(RDI, kOtherTyped);
        a.jmp(done);
        a.bind(ignored);
        a.movImm(RDX, 0);
        a.siteRet();
        a.bind(f64);
        a.mov(R10, mem(RAX, kTypedData));
        loadNumber(0, R8, RDX);
        a.movsdStore(mem(R10, RCX, 8), 0);
        a.jmp(kindDone);
        a.bind(f32);
        a.mov(R10, mem(RAX, kTypedData));
        loadNumber(0, R8, RDX);
        a.cvtsd2ss(0, 0);
        a.movssStore(mem(R10, RCX, 4), 0);
        a.jmp(kindDone);
        a.bind(i32);
        a.mov(R10, mem(RAX, kTypedData));
        int32From(RAX, R8, bad);
        a.mov32(mem(R10, RCX, 4), RAX);
        a.jmp(kindDone);
        a.bind(i8);
        a.mov(R10, mem(RAX, kTypedData));
        int32From(RAX, R8, bad);
        a.mov8(mem(R10, RCX, 1), RAX);
        a.jmp(kindDone);
        a.bind(i16);
        a.mov(R10, mem(RAX, kTypedData));
        int32From(RAX, R8, bad);
        a.mov16(mem(R10, RCX, 2), RAX);
        a.jmp(kindDone);
        // An array of int32s or of doubles (never frozen, always extensible) takes what it holds (`KindStubs`).
        a.bind(kinds);
        if (Asm::kStubs && kindStubs().put) {
            Label within;
            a.alu32(7, RCX, mem(RAX, kArrayLength));
            a.jcc(CB, within);
            plainHoles(RDX, bad);
            a.mov(R10, mem(R13, kFrameCode));
            a.mov(R10, mem(R10, std::int32_t(offsetof(CodeBlock, prof))));
            a.add(R10, RSI);
            a.orI8(mem(R10, 0), opt::kProfAppends);
            a.bind(within);
            a.push(RSI);
            a.mov(RSI, R8);
            a.callStub(kindStubs().put);
            a.pop(RSI);
            a.test32(RDX, RDX);
            a.jcc(CE, bad);
            a.mov(RDI, RDX);
            a.jmp(done);
        }
        a.bind(bad);
        runtime(&helperThunk<jitPutElem>, helper);
    }
}

}  // namespace vm
}  // namespace internal
}  // namespace script

#endif
