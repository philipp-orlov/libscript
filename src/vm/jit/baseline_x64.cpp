// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The baseline compiler (x86-64 / Linux). Frame state is the interpreter's at every instruction boundary; see jit.hpp.
//
// Fixed registers while compiled code runs (callee-saved, so calls into the runtime keep them):
//   rbx  the frame's registers (R)     r12  the VM     r13  the Frame
//   r14  kNumberTag                    r15  kNotCellMask       rbp  kDoubleOffset
//
// Every instruction either has a template with the interpreter's fast path in machine code, whose failure cases jump to
// a stub that runs the whole instruction in the interpreter (`stepInstruction`), or is run that way from the start.
// A template changes nothing before it knows it will not fall back.
#include "baseline_internal.hpp"

namespace script {
namespace internal {
namespace vm {

#if defined(SCRIPT_VM_BASELINE)

extern "C" SCRIPT_JIT_ABI void scriptVmJitBoxMoved(VM* vm)
{
    vm->epochMoved(std::exchange(vm->movedBox, nullptr));
}

/// A function's way in: the frame in rsi, its registers (the frame's `R`) in rdi, so that nothing waits on the frame's
/// store of them.
void emitPrologue(Asm& a)
{
    a.enter(RBX, R13, 8);
    a.mov(R13, RSI);
    a.mov(RBX, RDI);
}

const Stubs& stubs()
{
    static Stubs result = [] {
        Stubs st;
        Asm a;
        a.hostEnter();
        a.mov(R12, RDI);
        a.movImm(R14, kNumberTag);
        a.movImm(R15, kNotCellMask);
        a.movImm(RBP, kDoubleOffset);
        a.mov(RAX, RCX);
        a.mov(RDI, mem(RSI, std::int32_t(offsetof(Frame, R))));
        a.hostCall(RAX);
        a.hostLeave();
        a.ret();
        a.align(16);
        const std::int32_t osr = a.here();
        emitPrologue(a);
        a.mov(mem(RSP, 0), 0);  // (no word of the frame is left as it was: a loop may run long, and an old pointer keeps objects alive)
        a.jmp(RDX);
        a.align(16);
        const std::int32_t note = a.here();
        a.mov(mem(RSI, 0), RDI);
        Label out, put[4];
        for (std::int32_t k = 0; k < 4; ++k) {
            a.mov(RSI, mem(RDX, 8 * k));
            a.cmp(RSI, RDI);
            a.jcc(CE, out);
            a.test(RSI, RSI);
            a.jcc(CE, put[k]);
        }
        a.mov(mem(RDX, 32), 1);
        a.bind(out);
        a.ret();
        for (std::int32_t k = 0; k < 4; ++k) {
            a.bind(put[k]);
            a.mov(mem(RDX, 8 * k), RDI);
            a.ret();
        }
        a.align(16);
        const std::int32_t moved = a.here();
        const Reg kept[] = {RAX, RCX, RDX, RSI, RDI, R8, R9, R10, R11};
        for (Reg r : kept)
            a.push(r);
        for (int k = 0; k < Asm::kExtraGpr + int(Asm::kSsaGpr23); ++k)
            a.push(Reg(16 + k));
        const int doubles = 16 + Asm::kExtraXmm;
        // (With the pushes and the return address, a multiple of sixteen bytes.)
        const std::int32_t room = 8 * doubles + (((doubles + 10 + Asm::kExtraGpr + int(Asm::kSsaGpr23)) & 1) ? 8 : 0);
        a.aluI(5, RSP, room);
        for (int k = 0; k < doubles; ++k)
            a.movsdStore(mem(RSP, 8 * k), k);
        a.mov(RDI, R12);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitBoxMoved));
        a.callC(RAX);
        for (int k = 0; k < doubles; ++k)
            a.movsdLoad(k, mem(RSP, 8 * k));
        a.aluI(0, RSP, room);
        for (int k = Asm::kExtraGpr + int(Asm::kSsaGpr23); k-- > 0;)
            a.pop(Reg(16 + k));
        for (int k = 9; k-- > 0;)
            a.pop(kept[k]);
        a.ret();
        CodeSpan span = allocateCode(a.buf.size());
        if (!span)
            return st;
        commitCode(span, a.buf.data(), a.buf.size());
        st.boxMoved = span.rx + moved;
        st.run = reinterpret_cast<Stub>(span.rx);
        st.osrEnter = span.rx + osr;
        st.noteCallee = span.rx + note;
        perfMapStub(span.rx, a.buf.size(), "run");
        return st;
    }();
    return result;
}

static Stub entryStub()
{
    return stubs().run;
}

/// Where compiled code goes on after a handler or a jump the interpreter took: the top frame's pc.
extern "C" SCRIPT_JIT_ABI void* scriptVmJitTarget(VM* vm)
{
    Frame* fr = vm->frameTop - 1;
    return fr->code->tier1->addressFor(std::uint32_t(fr->pc - fr->code->code.data()));
}

/// A C++ exception cannot cross compiled frames (they carry no unwind information): it is parked here and the compiled
/// code leaves with the exception sentinel, as it does for a script exception; every frame that sees the sentinel
/// finds the parked exception and goes on leaving, and `enterTier1` throws it again.
thread_local std::exception_ptr pendingException;

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
/// SCRIPT_VM_STEPS=1: at exit, how often compiled code ran each opcode in the interpreter.
static std::uint64_t stepCounts[std::size_t(Op::Count)];
static std::map<std::pair<CodeBlock*, std::uint32_t>, std::uint64_t> stepSites;
const bool stepCensus = [] {
    if (!std::getenv("SCRIPT_VM_STEPS"))
        return false;
    std::atexit([] {
        for (std::size_t k = 0; k < std::size_t(Op::Count); ++k)
            if (stepCounts[k])
                std::fprintf(stderr, "step %-20s %14llu\n", opName(Op(k)), static_cast<unsigned long long>(stepCounts[k]));
        for (auto& e : stepSites)
            if (e.second > 100000)
                std::fprintf(stderr, "site %s line %u %s: %llu\n", e.first.first->name ? "fn" : "anon",
                             e.first.first->lines.size() > e.first.second ? positionLine(e.first.first->lines[e.first.second]) : 0,
                             opName(Op(e.first.first->code[e.first.second].op)), static_cast<unsigned long long>(e.second));
    });
    return true;
}();
#endif

/// Whether the comparing jump `op` (`JLt` to `JNotGeI`, or `JStrictEq` and its kin) jumps for these two values: 1 or 0, or
/// -1 when that takes more than a look at them (an object, a symbol, a BigInt and a string). Nothing runs and nothing throws.
int compareJump(VM& vm, Op op, JSValue a, JSValue b)
{
    Op base;
    bool negated = false;
    switch (op) {
    case Op::JLt: case Op::JLtI: base = Op::Lt; break;
    case Op::JLe: case Op::JLeI: base = Op::Le; break;
    case Op::JGt: case Op::JGtI: base = Op::Gt; break;
    case Op::JGe: case Op::JGeI: base = Op::Ge; break;
    case Op::JNotLt: case Op::JNotLtI: base = Op::Lt; negated = true; break;
    case Op::JNotLe: case Op::JNotLeI: base = Op::Le; negated = true; break;
    case Op::JNotGt: case Op::JNotGtI: base = Op::Gt; negated = true; break;
    case Op::JNotGe: case Op::JNotGeI: base = Op::Ge; negated = true; break;
    case Op::JStrictEq: return strictEquals(a, b);
    case Op::JStrictNe: return !strictEquals(a, b);
    default: return -1;
    }
    auto number = [](JSValue v, double* out) {
        if (v.isCell())
            return false;
        *out = v.isNumber() ? v.asNumber() : v.isUndefined() ? std::numeric_limits<double>::quiet_NaN() : v.isBool() && v.asBool() ? 1.0 : 0.0;
        return true;
    };
    double x = 0, y = 0;
    const bool numberA = number(a, &x), numberB = number(b, &y);
    bool holds;
    if (!numberA && !numberB && isBigInt(a) && isBigInt(b)) {
        const int c = bigintOrder(a, b);
        holds = base == Op::Lt ? c < 0 : base == Op::Le ? c <= 0 : base == Op::Gt ? c > 0 : c >= 0;
    } else if (!numberA && b.isInt32() && isBigInt(a)) {
        const int c = bigintOrderInt(a, b.asInt32());
        holds = base == Op::Lt ? c < 0 : base == Op::Le ? c <= 0 : base == Op::Gt ? c > 0 : c >= 0;
    } else if (numberA && numberB) {
        holds = base == Op::Lt ? x < y : base == Op::Le ? x <= y : base == Op::Gt ? x > y : x >= y;
    } else if (isString(a) && isString(b)) {
        const int c = compareStrings(a, b);
        holds = base == Op::Lt ? c < 0 : base == Op::Le ? c <= 0 : base == Op::Gt ? c > 0 : c >= 0;
    } else if ((numberA || isBigInt(a)) && (numberB || isBigInt(b))) {
        const int r = relational(vm, base, a, b);
        if (r < 0)
            return -1;
        holds = r != 0;
    } else {
        const int r = objectOrder(vm, base, a, b);
        if (r < 0)
            return -1;
        holds = r != 0;
    }
    return holds != negated;
}
/// Which comparing jumps are taken by how the two compare (bit 0 less, 1 the same, 2 greater): JLt, JLe, JGt, JGe, then those
/// negated. `JLtI` to `JNotGeI` lie in the same order.
constexpr std::uint8_t kTakenByOrder[8] = {1, 3, 4, 6, 6, 4, 3, 1};
static_assert(int(Op::JLe) == int(Op::JLt) + 1 && int(Op::JGt) == int(Op::JLt) + 2 && int(Op::JGe) == int(Op::JLt) + 3 &&
              int(Op::JNotLt) == int(Op::JLt) + 4 && int(Op::JNotGe) == int(Op::JLt) + 7 && int(Op::JNotGeI) == int(Op::JLtI) + 7 &&
              int(Op::JNotGe) < int(Op::JStrictEq) && int(Op::JNotGe) < int(Op::JStrictNe));
/// `compareJump` for the SSA tier: `kStepJump`, `kStepFall`, or 0.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaCompareJump(VM* vm, std::uint64_t a, std::uint64_t b, std::uint32_t op)
{
    if (isString(JSValue::raw(a)) && isString(JSValue::raw(b)) && Op(op) >= Op::JLt && Op(op) <= Op::JNotGe) {
        const int c = compareStrings(JSValue::raw(a), JSValue::raw(b));
        const std::uint64_t taken = kTakenByOrder[op - std::uint32_t(Op::JLt)] >> (c + 1) & 1u;  // (`c` is -1, 0 or 1)
        return kStepFall ^ ((kStepFall ^ kStepJump) & (0 - taken));
    }
    const int taken = compareJump(*vm, Op(op), JSValue::raw(a), JSValue::raw(b));
    return taken < 0 ? 0 : taken ? kStepJump : kStepFall;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitStep(VM* vm, std::uint32_t index)
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (stepCensus) {
        Frame* fr = vm->frameTop - 1;
        ++stepCounts[fr->code->code[index].op];
        if (std::getenv("SCRIPT_VM_STEPS")[0] == '2')
            ++stepSites[{fr->code, index}];
    }
#endif
    {
        // A forward jump on two values compared that are no objects: the interpreter is not needed.
        Frame* fr = vm->frameTop - 1;
        const Ins& in = fr->code->code[index];
        const Op op = in.opcode();
        // (A back edge counts here as in compiled code; when a count is up, the interpreter takes it.)
        CodeBlock* const code = fr->code;
        const bool back = in.jump16() < 0;
        if (op >= Op::JLt && op <= Op::JNotGeI && (!back || (vm->ticks > 1 && code->tier2Counter > 1))) {
            const bool imm = op >= Op::JLtI;
            const JSValue a = fr->R[in.a], b = imm ? JSValue::int32(std::int16_t(in.b)) : fr->R[in.b];
            int taken;
            if (isBigInt(a) && (imm || (op <= Op::JNotGe && isBigInt(b))))
                taken = kTakenByOrder[int(op) - int(imm ? Op::JLtI : Op::JLt)] >> ((b.isInt32() ? bigintOrderInt(a, b.asInt32()) : bigintOrder(a, b)) + 1) & 1;
            else
                taken = compareJump(*vm, op, a, b);
            if (taken >= 0) {
                if (back && taken) {
                    --vm->ticks;
                    code->tier2Counter -= 1;
                }
                fr->pc = &in + 1 + (taken ? in.jump16() : 0);  // where the baseline code goes on, as the interpreter leaves it
                return taken ? kStepJump : kStepFall;
            }
        }
    }
    try {
        return handOverStep(*vm, stepInstruction(*vm, index));
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

extern "C" SCRIPT_JIT_ABI double scriptVmJitPower(double x, double y) noexcept { return power(x, y); }
extern "C" SCRIPT_JIT_ABI double scriptVmJitMod(double x, double y) noexcept { return remainderOf(x, y); }

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitSuspend(VM* vm, std::uint32_t index)
{
    try {
        const std::uint64_t bits = jitSuspend(*vm, index).bits;
        return bits == kStepFall ? bits : handOver(*vm, bits);  // (`kStepFall`: an `await` that went on in place)
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitGenLeave(VM* vm, std::uint32_t index, std::uint64_t bits)
{
    if (!bits && pendingException)
        return 0;
    try {
        return std::uint64_t(jitGenLeave(*vm, index, bits));
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

/// A call made from compiled code came back with the exception sentinel.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitThrow(VM* vm, std::uint32_t index)
{
    if (pendingException)
        return 0;
    try {
        return handOverStep(*vm, stepThrow(*vm, index));
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

/// A back edge in optimized code: the interpreter's interrupt check, without the jump. 1 when it threw.
extern "C" SCRIPT_JIT_ABI int scriptVmJitTick(VM* vm)
{
    vm->ticks = 4096;
    if (vm->ctx.interruptAsked()) {
        vm->throwError(ErrorCode::Interrupted, "execution was interrupted");
        return 1;
    }
    return 0;
}

/// The entries and back edges to wait before the optimizing compiler is asked again: the threshold, doubled for each time
/// optimized code has been taken out of use or could not be made, so that a function it cannot settle on is looked at ever
/// more rarely, and never after the sixteenth.
static std::int32_t tier2Backoff(const VM& vm, const CodeBlock* code) noexcept
{
    if (vm.tier2Threshold <= 0 || code->tier2Tries >= 16)
        return 0x40000000;
    const int shift = code->tier2Tries > 10 ? 10 : (code->tier2Tries > 0 ? code->tier2Tries - 1 : 0);
    const std::int64_t wait = std::int64_t(vm.tier2Threshold) << shift;
    return wait > 0x3fffffff ? 0x3fffffff : std::int32_t(wait);
}

/// Where the baseline code of a generator goes on after each stop: in the optimized code in use, if there is one.
static void setResumes(CodeBlock* code) noexcept
{
    Tier1Code* t1 = code->tier1;
    const Tier2Code* t2 = code->tier2;
    if (t1)
        for (std::size_t k = 0; k < t1->resumes.size(); ++k)
            t1->resumes[k] = t2 && !t2->retired ? t2->osrAddress(t1->resumeIndex[k]) : nullptr;
}

/// Whether the frame on top is of `code` and no other frame is.
static bool onlyFrameOnTop(const VM& vm, const CodeBlock* code) noexcept
{
    if (vm.frameTop == vm.frameBase || (vm.frameTop - 1)->code != code)
        return false;
    for (const Frame* f = vm.frameBase; f + 1 < vm.frameTop; ++f)
        if (f->code == code)
            return false;
    return true;
}

/// Take optimized code out of use for new calls and entries: what it was told is no longer true. Frames already in it
/// finish there.
void retireTier2(VM& vm, CodeBlock* code) noexcept
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("GRAPH_EXITS"))
        std::fprintf(stderr, "%.2f retired line %u\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(), code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])));
#endif
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SCRIPT_VM_COMPILETIME"))
        std::fprintf(stderr, "retire block %llu, budget %d exits %u\n", static_cast<unsigned long long>(code->uid), code->tier2Budget, code->optExits);
#endif
    if (code->tier1 && code->tier2 && code->tier1->entry == code->tier2->entry)
        code->tier1->entry = code->tier1->ctorEntry = code->argsEntry = code->tier1->rx;
    if (code->tier2 && !code->tier2->retired) {
        code->tier2->retired = true;
        // Retired on the way out of it (each caller is an exit of the frame on top): with no other frame of the block on
        // the stack, none is in it, nor can enter it again.
        code->tier2->frameless = onlyFrameOnTop(vm, code);
        setResumes(code);
    }
    if (code->tier2)
        vm.noteRetiredCode(code);
    if (code->tier2Tries < 255)
        ++code->tier2Tries;
    code->tier2Counter = tier2Backoff(vm, code);
}

/// How often optimized code of `code` may leave at one instruction before it makes way for a new compile. An exit costs a
/// microsecond or a few, a compile about one for each instruction: a large function leaves more often first, and what its
/// baseline code learns in the meantime goes into the same compile.
static unsigned exitsAllowed(const CodeBlock& code) noexcept
{
    return unsigned(std::min<std::size_t>(120, std::max<std::size_t>(3, code.code.size() / 64)));
}

/// The back edges the baseline code runs after such an exit, before a loop goes back into the optimized code.
static std::int32_t exitWait(const CodeBlock& code) noexcept
{
    return std::max<std::int32_t>(20, std::int32_t(900 / exitsAllowed(code)));
}

/// Counts an exit of the code in use at `index`. Whether it was the last one allowed there; else the code stays.
static bool lastExitAt(CodeBlock* code, std::uint32_t index)
{
    Tier2Code* t = code->tier2;
    if (!t)
        return false;
    if (t->siteExits.size() < code->code.size())
        t->siteExits.resize(code->code.size(), 0);
    if (index < t->siteExits.size() && (t->siteExits[index] & 127) < 127 && (++t->siteExits[index] & 127) >= exitsAllowed(*code))
        return true;
    if (code->tier2Counter > exitWait(*code))
        code->tier2Counter = exitWait(*code);
    return false;
}

/// The shapes a read site's cache holds (its inline cache and its four more), when all four more are taken; 0 otherwise.
static unsigned fullReadShapes(const CodeBlock& code, std::uint32_t j, std::uint32_t (&out)[5]) noexcept
{
    if (code.code[j].opcode() != Op::GetProp || j + 1 >= code.code.size() || code.code[j + 1].opcode() != Op::Cache)
        return 0;
    const std::uint16_t id = code.code[j + 1].a;
    if (id == kNoCache || id >= code.caches.size())
        return 0;
    const InlineCache& ic = code.caches[id];
    if (!ic.pad || ic.pad > code.poly.size() || code.poly[ic.pad - 1].n < 4)
        return 0;
    const PolyCache& pc = code.poly[ic.pad - 1];
    out[0] = ic.shape;
    for (unsigned k = 0; k < 4; ++k)
        out[1 + k] = pc.e[k].shape;
    return 5;
}

/// A read with a full cache keeps leaving for a shape it has not got: the other reads with full caches that share a shape
/// with it read the same objects, and would leave for that shape too, each after its own compile. They are made to fail
/// now, so that the next compile reads them through the runtime as well.
static void failFullReads(CodeBlock& code, std::uint32_t index, const JSValue* R) noexcept
{
    std::uint32_t mine[5], theirs[5];
    if (!fullReadShapes(code, index, mine) || !isObject(R[code.code[index].b]))
        return;
    const std::uint32_t met = asObject(R[code.code[index].b])->h.shape;
    for (std::uint32_t j = 0; j < code.code.size() && j < code.prof.size(); j = opt::nextOf(code, j)) {
        if (j == index || (code.prof[j] & opt::kProfFailed) ||
            !fullReadShapes(code, j, theirs))
            continue;
        bool shares = false, has = false;
        for (std::uint32_t s : theirs) {
            has = has || s == met;
            for (std::uint32_t t : mine)
                shares = shares || (s != 0 && s == t);
        }
        if (shares && !has)
            code.prof[j] |= opt::kProfFailed;
    }
}

/// The element read at `index` learned that its result can be of kind `bits` (`profBit`). When three reads through the same
/// register have, the others through it learn it as well: each would leave for it after a compile of its own.
static void spreadElemKind(CodeBlock& code, std::uint32_t index, std::uint8_t bits) noexcept
{
    auto each = [&](auto&& f) {
        for (std::uint32_t j = 0; j < code.code.size() && j < code.prof.size(); j = opt::nextOf(code, j))
            if (code.code[j].opcode() == Op::GetElem && code.code[j].b == code.code[index].b)
                f(code.prof[j]);
    };
    unsigned have = 0;
    each([&](std::uint8_t p) { have += (p & bits) == bits; });
    if (have >= 3)
        each([&](std::uint8_t& p) { p |= p & 11 ? bits : 0; });  // (not where nothing has run)
}

/// A guard of optimized code failed at instruction `index` (kind 0: it has not run, kind 1: it has). Records that, so that
/// the next compile does not guess there, and (kind 0) runs it in the interpreter.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmOptExit(VM* vm, std::uint32_t index, int kind)
{
    try {
        Frame* fr = vm->frameTop - 1;
        CodeBlock* code = fr->code;
        const LeavingTier2 leaving(code);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (kind != 0 && std::getenv("T2EXITS"))
            std::fprintf(stderr, "tier2 leave %s @%u %s kind %d prof %d elem %d (n=%zu tries %d)\n",
                         code->name ? toUtf8(asStringCell(code->name)->text()).c_str() : "anon", index, opName(code->code[index].opcode()),
                         kind, index < code->prof.size() ? int(code->prof[index]) : -1, index < code->elemKinds.size() ? int(code->elemKinds[index]) : -1,
                         code->code.size(), int(code->tier2Tries));
#endif
        // An element access the code was made for before the site had run, guessing an array, meets something else: the
        // site now knows what it indexes, and a new compile will (no failure, as below).
        // The same when it meets a plain array of a kind the site had not met (`JSArray`).
        if (kind == 0 && index < code->elemProf.size()) {
            const Ins& at = code->code[index];
            if (at.opcode() == Op::GetElem || at.opcode() == Op::PutElem) {
                const std::uint16_t before = code->elemProf[index];
                const JSValue base = fr->R[at.opcode() == Op::GetElem ? at.b : at.a];
                if (before == 0 || (isObject(base) && asObject(base)->cls() == ObjClass::Array)) {
                    noteElemBase(code, index, base);
                    if (before == 0 || code->elemProf[index] != before)
                        kind = 2;
                }
            }
        }
        if (kind == 7 || kind == 8) {
            // An array is of another kind than a loop of this code checked for on its way in (7), or the runtime has
            // changed the kind of one under such a loop (8: the instruction is done). No site has failed: the places
            // that read the array note its kind in the baseline code, for the next compile.
            if (tier2Current(code))
                retireTier2(*vm, code);
            if (kind == 8)
                return kStepFall;
            return handOverStep(*vm, stepInstruction(*vm, index));
        }
        if (kind == 6) {
            // A call's result was not what its profile said (no failure): the result is in its register; the code goes on
            // after the call in the baseline code, and the next compile takes such a result for a number, or boxed.
            if (index < code->prof.size()) {
                if ((code->prof[index] & 11) == 1)
                    code->prof[index] |= 2 | opt::kProfWidened;
                else
                    code->prof[index] |= opt::kProfNoSpec;
            }
            if (tier2Current(code))
                retireTier2(*vm, code);
            return kStepFall;
        }
        if (kind == 4 && code->code[index].opcode() == Op::GetElem && index < code->prof.size() && !(code->prof[index] & 8)) {
            // An element read whose code took a number met a hole, the end or another value: it notes that, and the next
            // compile keeps the result boxed. When it learns nothing new, that calls the runtime instead (below).
            retireTier2(*vm, code);
            if (code->tier2Tries)
                --code->tier2Tries;
            const std::uint8_t before = code->prof[index];
            const std::uint64_t r = stepInstruction(*vm, index);
            const std::uint8_t found = r == kStepFall ? profBit(fr->R[code->code[index].a]) : before;
            if (before & found) {
                code->prof[index] |= opt::kProfNoSpec;
            } else {
                code->prof[index] |= found;
                spreadElemKind(*code, index, found);
            }
            return handOverStep(*vm, r);
        }
        if (kind == 4) {
            // A loaded value was not what its profile said (no failure). The step below notes what it is, so a value taken
            // for an int32 is taken for a number next; one taken for a number is kept boxed.
            if (index < code->prof.size() && ((code->prof[index] & 11) != 1 || code->code[index].opcode() == Op::GetElem)) {
                code->prof[index] |= opt::kProfNoSpec;  // (an element read: calls the runtime on a miss next)
            } else if (index < code->prof.size()) {
                // Taken for a number next. When the loads of this function keep doing that (their notes are older than
                // their values), the rest of those noted as int32s only stay boxed, so that they do not leave one at a time.
                code->prof[index] |= opt::kProfWidened;
                unsigned widened = 0;
                for (std::uint32_t j = 0; j < code->code.size() && j < code->prof.size(); j = opt::nextOf(*code, j))
                    widened += (code->prof[j] & opt::kProfWidened) ? 1 : 0;
                if (widened >= 3)
                    for (std::uint32_t j = 0; j < code->code.size() && j < code->prof.size(); j = opt::nextOf(*code, j)) {
                        const Op o = code->code[j].opcode();
                        if ((o == Op::GetProp || o == Op::GetUpval || o == Op::GetBox || o == Op::GetGlobal) && (code->prof[j] & 11) == 1 &&
                            !(code->prof[j] & opt::kProfWidened))
                            code->prof[j] |= opt::kProfNoSpec;
                    }
            }
            kind = 2;
        }
        if (kind == 0 && code->tier2 && code->tier2->outdated(vm->globalEpoch)) {
            // Something it took for constant has changed: no site is to blame, and the next compile takes it in.
            retireTier2(*vm, code);
            return handOverStep(*vm, stepInstruction(*vm, index));
        }
        if (kind == 2) {
            // Sites this code knew nothing of have run long enough: a new compile will know them (not a failure: no try
            // is used up).
            retireTier2(*vm, code);
            if (code->tier2Tries)
                --code->tier2Tries;
            return handOverStep(*vm, stepInstruction(*vm, index));
        }
        // A global read or write leaves when the global object has changed since the code was made, which the next compile
        // takes in; it is marked as one that cannot be guarded only when that keeps happening.
        const bool globalAccess = code->code[index].opcode() == Op::GetGlobal || code->code[index].opcode() == Op::GetGlobalOrUndef ||
                                  code->code[index].opcode() == Op::PutGlobal;
        // (A remainder that has failed before is one whose code for numbers has left now: the template from here on.)
        if (index < code->prof.size() && code->code[index].opcode() == Op::Mod && (code->prof[index] & opt::kProfFailed))
            code->prof[index] |= opt::kProfNoSpec;
        // (Nor one whose value of a kind new to it has been noted, below: the code in use does not know it yet.)
        const bool learned = code->tier2 && index < code->tier2->siteExits.size() && (code->tier2->siteExits[index] & 128);
        if (index < code->prof.size() && (!globalAccess || code->tier2Tries >= 2) && !learned)
            code->prof[index] |= opt::kProfFailed;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("T2EXITS"))
        {
            std::string what;
            const Ins& at = code->code[index];
            if (at.opcode() == Op::GetProp && index + 1 < code->code.size() && code->code[index + 1].a != kNoCache) {
                const JSValue o = fr->R[at.b];
                const InlineCache& ic = code->caches[code->code[index + 1].a];
                char buf[160];
                std::snprintf(buf, sizeof buf, " recv %s shape %u aux %d; ic shape %u aux %d holder %d poly %d",
                              isObject(o) ? "obj" : "other", isObject(o) ? asObject(o)->h.shape : 0u,
                              isObject(o) ? int(asObject(o)->h.aux) : -1, ic.shape, int(ic.aux) - 1, ic.holder != nullptr,
                              ic.pad ? int(code->poly[ic.pad - 1].n) : 0);
                what = buf;
            } else if (at.opcode() == Op::GetElem || at.opcode() == Op::PutElem) {
                const JSValue o = fr->R[at.opcode() == Op::GetElem ? at.b : at.a];
                const JSValue x = fr->R[at.opcode() == Op::GetElem ? at.c : at.b];
                char buf[160];
                std::snprintf(buf, sizeof buf, " base %s cls %d index %s %lld ep %d kinds %d", isObject(o) ? "obj" : o.isUndefined() ? "undef" : "other",
                              isObject(o) ? int(asObject(o)->cls()) : -1, x.isInt32() ? "int" : x.isDouble() ? "dbl" : "other",
                              x.isInt32() ? (long long)x.asInt32() : x.isDouble() ? (long long)x.asDouble() : 0LL,
                              index < code->elemProf.size() ? int(code->elemProf[index]) : -1,
                              index < code->elemKinds.size() ? int(code->elemKinds[index]) : -1);
                what = buf;
                if (fr > vm->frameBase && fr[-1].code && fr[-1].pc) {
                    const Frame& up = fr[-1];
                    std::snprintf(buf, sizeof buf, " from %s @%ld",
                                  up.code->name ? toUtf8(asStringCell(up.code->name)->text()).c_str() : "anon",
                                  long(up.pc - up.code->code.data()));
                    what += buf;
                }
            } else if (at.opcode() == Op::Call) {
                const JSValue f = fr->R[at.b];
                if (isFunction(f)) {
                    const JSValue name = getProperty(*vm, f, vm->atoms.name);
                    what = " of " + (isString(name) ? toUtf8(asString(name)->text()) : std::string("?")) +
                           ((static_cast<JSFunction*>(asObject(f))->flags & JSFunction::kNative) ? " (native)" : "");
                    release(name);
                }
                for (unsigned k = 0; k < at.c; ++k) {
                    char buf[24];
                    std::snprintf(buf, sizeof buf, " %016llx", static_cast<unsigned long long>(fr->R[at.b + 2u + k].bits));
                    what += buf;
                }
            } else {
                const JSValue x = fr->R[at.b], y = fr->R[at.c < code->nregs ? at.c : 0];
                char buf[96];
                std::snprintf(buf, sizeof buf, " b %s %g c %s %g", x.isInt32() ? "int" : x.isDouble() ? "dbl" : "other",
                              x.isNumber() ? x.asNumber() : 0.0, y.isInt32() ? "int" : y.isDouble() ? "dbl" : "other",
                              y.isNumber() ? y.asNumber() : 0.0);
                what = buf;
            }
            std::fprintf(stderr, "tier2 exit %s @%u %s kind %d (n=%zu tries %d)%s\n", code->name ? toUtf8(asStringCell(code->name)->text()).c_str() : "anon", index,
                         opName(code->code[index].opcode()), kind, code->code.size(), int(code->tier2Tries), what.c_str());
        }
#endif
        SCRIPT_VM_CENSUS(Tier2Exit);
        // A guard that keeps failing in one place: the code was made for something that no longer happens there.
        const bool again = lastExitAt(code, index);
        // Only while the code is still the function's entry: frames still in code already taken out of use (a loop that
        // keeps running there) do not take it out again, and use up no more tries.
        const bool active = tier2Current(code);
        if (again && active && !learned) {
            failFullReads(*code, index, fr->R);
        }
        if ((++code->optExits > std::max(40u, 2 * exitsAllowed(*code)) || again) && active) {
            retireTier2(*vm, code);
            if (learned && code->tier2Tries)
                --code->tier2Tries;
        }
        if (kind == 1)
            return kStepFall;
        // A value of a kind the site had not made before (an int32 field that now holds a double): the profile has
        // learned it, and the code is made again with it now (no try is used up), not after more exits at each such site.
        // A chain of reads (`a.b.c`) leaves from its first read whichever link failed: the reads after it run in the
        // interpreter as well, so that the one that failed learns what it found.
        bool widened = false;
        std::uint64_t r = 0;
        const std::uint32_t firstIndex = index;
        for (int steps = 0;; ++steps) {
            const std::uint8_t before = index < code->prof.size() ? code->prof[index] : 0;
            r = stepInstruction(*vm, index);
            if (index < code->prof.size() && (code->prof[index] & ~before & ~opt::kProfFailed)) {
                // What the site made is of a kind new to it: that, not a guard that keeps failing, made the code leave.
                widened = true;
                code->prof[index] &= std::uint8_t(~opt::kProfFailed);
                if (code->tier2 && index < code->tier2->siteExits.size())
                    code->tier2->siteExits[index] |= 128;
            }
            if (r != kStepFall || vm->frameTop - 1 != fr || steps >= 3)
                break;
            const std::uint32_t next = opt::nextOf(*code, index);
            if (next >= code->code.size() || code->code[next].opcode() != Op::GetProp)
                break;
            index = next;
            fr->pc = code->code.data() + index;
        }
        if (r == kStepFall && fr->pc != code->code.data() + opt::nextOf(*code, firstIndex))
            r = kStepJump;  // more than one ran: the frame's pc is where to go on
        // (A large one after as many exits as it is allowed. A remainder that leaves twice is taken for one that cannot be
        // done in place.)
        if (widened && tier2Current(code) && (exitsAllowed(*code) <= 3 || code->code[firstIndex].opcode() == Op::Mod)) {
            retireTier2(*vm, code);
            if (code->tier2Tries)
                --code->tier2Tries;
        }
        return handOverStep(*vm, r);
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

/// A guard of SSA code failed: writes the frame as the record at `block + at` says, then `scriptVmOptExit`. A record is
/// a word (the instruction, the kind, how many slots), the address of the baseline code after the instruction, and a word
/// for each slot: the register, where its value is (0 to 2: a general register holding a boxed value or an int32, a
/// double register; 3 to 5: the same in the code's own slots; 6: a constant, in the next word), whether the value and
/// what the slot held may be cells, and the register's number or the slot's offset. `block[0]` is the baseline code,
/// the records start at `block[1]`. Returns the step's result and where to go on (null: the tail).
extern "C" SCRIPT_JIT_ABI CallResult scriptVmSsaExit(VM* vm, std::uint64_t at, const std::uint64_t* saved, const std::uint64_t* block)
{
    const std::uint64_t* rec = block + at;
    const std::uint32_t index = std::uint32_t(rec[0]);
    const int kind = int((rec[0] >> 32) & 0xFF);
    const std::uint32_t count = std::uint32_t((rec[0] >> 40) & 0xFFFF);
    const std::uint64_t after = rec[1];
    JSValue* const R = (vm->frameTop - 1)->R;
    const char* const sp = reinterpret_cast<const char*>(saved) + kSsaExitSave;
    // (The record's place is passed by value and stepped by `wordsOf`: one build read the register's number after a
    // helper that stepped the place itself, and wrote the value to another register.)
    auto wordsOf = [](const std::uint64_t* p) noexcept {
        const unsigned where = unsigned((*p >> 16) & 0xFF);
        if (where < 7)
            return where >= 6 ? 2u : 1u;
        // An object never made (7): its shape and size, its site and value, then a word (two for a constant) per slot.
        // A box (8): its value, then what it holds. A function (9): its code, its value, then for each variable the
        // value of its box and what that holds.
        const std::uint32_t n = std::uint32_t(*p >> 32);
        const std::uint64_t* q = p + (where == 8 ? 2 : 3);
        for (std::uint32_t k = 0; k < n; ++k) {
            q += where == 9 ? 1 : 0;
            q += ((*q >> 16) & 0xFF) >= 6 ? 2 : 1;
        }
        return std::uint32_t(q - p);
    };
    auto isVirtual = [](const std::uint64_t* p) noexcept { return ((*p >> 16) & 0xFF) >= 7; };
    auto valueOf = [&](const std::uint64_t* p) noexcept {
        const std::uint64_t w = *p;
        const std::uint32_t loc = std::uint32_t(w >> 32);
        std::uint64_t bits = 0;
        switch ((w >> 16) & 0xFF) {
        case 0: return JSValue::raw(saved[loc]);
        case 1: return JSValue::int32(std::int32_t(std::uint32_t(saved[loc])));
        case 2: bits = saved[24 + loc]; break;
        case 3: std::memcpy(&bits, sp + loc, 8); return JSValue::raw(bits);
        case 4: {
            std::uint32_t low;
            std::memcpy(&low, sp + loc, 4);
            return JSValue::int32(std::int32_t(low));
        }
        case 5: std::memcpy(&bits, sp + loc, 8); break;
        default: return JSValue::raw(p[1]);
        }
        // A double: every NaN becomes the canonical one.
        double d;
        std::memcpy(&d, &bits, 8);
        return JSValue::raw((d != d ? kCanonicalNaN : bits) + kDoubleOffset);
    };
    const std::uint64_t* p = rec + 2;
    bool virtuals = false;
    for (std::uint32_t k = 0; k < count; ++k, p += wordsOf(p))
        if (isVirtual(p))
            virtuals = true;
        else
            R[*p & 0xFFFF] = valueOf(p);
    if (virtuals) {
        // The objects the code never made, made now that every other value is in its slot (what they hold is no cell):
        // one per value, the first register it is in owning it, any other counted.
        // (A box is owned by the function that took it, else by the first register it is in.)
        constexpr std::uint32_t kMost = 16;
        std::uint32_t madeOf[kMost];
        CellPtr made[kMost];
        bool mine[kMost];  // the count it was made with is still this routine's
        std::uint32_t nMade = 0;
        auto madeAt = [&](std::uint32_t value) noexcept {
            for (std::uint32_t m = 0; m < nMade; ++m)
                if (madeOf[m] == value)
                    return int(m);
            return -1;
        };
        auto note = [&](std::uint32_t value, CellPtr c) noexcept {
            if (nMade == kMost)
                return -1;
            madeOf[nMade] = value;
            made[nMade] = c;
            mine[nMade] = true;
            return int(nMade++);
        };
        auto boxOf = [&](std::uint32_t value, const std::uint64_t* held) {
            int m = madeAt(value);
            if (m < 0)
                m = note(value, reinterpret_cast<CellPtr>(vm->newBox(valueOf(held))));  // (what it holds is no cell)
            return m;
        };
        p = rec + 2;
        try {
            for (std::uint32_t k = 0; k < count; ++k, p += wordsOf(p)) {
                if (!isVirtual(p))
                    continue;
                const unsigned where = unsigned((*p >> 16) & 0xFF);
                const std::uint32_t r = std::uint32_t(*p & 0xFFFF);
                const std::uint32_t value = std::uint32_t(where == 8 ? p[1] : where == 9 ? p[2] : p[2] >> 32);
                int m = madeAt(value);
                if (m < 0 && where == 8) {
                    m = boxOf(value, p + 2);
                } else if (m < 0 && where == 9) {
                    const std::uint32_t n = std::uint32_t(*p >> 32);
                    Box* boxes[8];
                    const std::uint64_t* q = p + 3;
                    for (std::uint32_t u = 0; u < n; ++u) {
                        const int bm = boxOf(std::uint32_t(*q), q + 1);
                        if (bm < 0 || u >= 8)
                            throw Error(ErrorCode::RangeError, "a closure captures too many variables");
                        boxes[u] = reinterpret_cast<Box*>(made[bm]);
                        q += 1 + wordsOf(q + 1);
                    }
                    m = note(value, reinterpret_cast<CellPtr>(vm->newFunction(vm->protos.function, reinterpret_cast<CodeBlock*>(p[1]), boxes, n)));
                } else if (m < 0) {
                    const std::uint32_t aux = std::uint32_t(p[1] >> 32);
                    auto* o = static_cast<JSObject*>(vm->allocCell(JSObject::bytesFor(std::uint8_t(aux)), Kind::Object, ObjClass::Plain,
                                                                   std::uint8_t(aux)));
                    o->h.shape = std::uint32_t(p[1]);
                    o->slots = nullptr;
                    JSValue* inl = o->inl();
                    for (std::uint32_t s = 0; s < aux; ++s)
                        inl[s] = JSValue::undefined();
                    const std::uint32_t n = std::uint32_t(*p >> 32);
                    const std::uint64_t* q = p + 3;
                    for (std::uint32_t f = 0; f < n; ++f, q += wordsOf(q))
                        inl[*q & 0xFFFF] = valueOf(q);
                    m = note(value, reinterpret_cast<CellPtr>(o));
                }
                if (m < 0)
                    throw Error(ErrorCode::RangeError, "too many objects to make at once");
                const JSValue ov = JSValue::cell(made[m]);
                R[r] = ov;
            }
        } catch (...) {
            pendingException = std::current_exception();
            for (std::uint32_t m = 0; m < nMade; ++m)
                if (mine[m])
                    handOver(*vm, JSValue::cell(made[m]).bits);
            return CallResult{0, 0};
        }
        // What no register took over: let go of (a box its function holds lives on; a deferred frame's slots count nothing).
        for (std::uint32_t m = 0; m < nMade; ++m)
            if (mine[m])
                handOver(*vm, JSValue::cell(made[m]).bits);
    }
    const std::uint64_t step = scriptVmOptExit(vm, index, kind);
    return CallResult{step, step == kStepFall ? after : 0};
}

/// Register `r` held a value of kind `bit` (`profBit`) at loop head `h` that the optimized code did not take there: the
/// instructions that write it take the kind into their profile (the baseline code writes none, so a value that changed
/// kind while it ran, a sum that left int32, is learned only here). Those in the loop, else those before it; a copy
/// stands for what wrote its source last before it. True when a profile changed.
static bool blameWriters(CodeBlock& code, std::uint32_t h, unsigned r, std::uint8_t bit)
{
    const std::uint32_t n = std::uint32_t(std::min(code.code.size(), code.prof.size()));
    if (h >= n)
        return false;
    std::vector<std::uint32_t> at;
    std::uint32_t last = h;
    for (std::uint32_t i = 0; i < n; i = opt::nextOf(code, i)) {
        at.push_back(i);
        if (i >= h && opt::jumpTarget(code, i) == std::int64_t(h))
            last = i;
    }
    auto writes = [&](std::uint32_t i, unsigned reg) {
        return opt::writesReg(code, i, reg);
    };
    bool changed = false;
    auto note = [&](std::size_t k) {
        // Through copies, a few deep: the instruction that made the value.
        for (unsigned depth = 0; depth < 4 && code.code[at[k]].opcode() == Op::Mov; ++depth) {
            const unsigned src = code.code[at[k]].b;
            std::size_t j = k;
            while (j > 0 && !writes(at[j - 1], src))
                --j;
            if (j == 0)
                return;
            k = j - 1;
        }
        const std::uint32_t i = at[k];
        if (code.code[i].opcode() != Op::Mov && (code.prof[i] & bit) != bit) {
            code.prof[i] = std::uint8_t(code.prof[i] | bit);
            changed = true;
        }
    };
    bool inLoop = false;
    for (std::size_t k = 0; k < at.size(); ++k)
        if (at[k] >= h && at[k] <= last && writes(at[k], r)) {
            inLoop = true;
            note(k);
        }
    if (!inLoop)
        for (std::size_t k = 0; k < at.size() && at[k] < h; ++k)
            if (writes(at[k], r))
                note(k);
    return changed;
}

/// The same for an array: the loop at `h` took register `r` for an array of one kind (`LoopGuards::kinds`), and `v` is of
/// another. The loop's accesses through that register have not noted it, so they do now; those before the loop that have
/// noted nothing do too (what they are taken to have met holds in the loop). True when one was new.
static bool noteLoopElems(CodeBlock* code, std::uint32_t h, unsigned r, JSValue v)
{
    if (!isObject(v) || asObject(v)->cls() != ObjClass::Array)
        return false;
    const std::uint32_t n = std::uint32_t(std::min(code->code.size(), code->elemProf.size()));
    std::uint32_t last = h;
    for (std::uint32_t i = h; i < n; i = opt::nextOf(*code, i))
        if (opt::jumpTarget(*code, i) == std::int64_t(h))
            last = i;
    bool changed = false;
    for (std::uint32_t i = 0; i < n && i <= last; i = opt::nextOf(*code, i)) {
        const Ins& in = code->code[i];
        if ((in.opcode() != Op::GetElem || in.b != r) && (in.opcode() != Op::PutElem || in.a != r))
            continue;
        if (i < h && code->elemProf[i])
            continue;
        // (Nothing noted is taken for an array of values, `Baseline::ssaElemKinds`.)
        const std::uint16_t before = code->elemProf[i];
        noteElemBase(code, i, v);
        changed = changed || code->elemProf[i] != before;
    }
    return changed;
}

/// The optimized code was entered (from a call, or into a loop) with a value of a kind it was not made for. The profile of
/// the parameters is written only while there is no baseline code, and that of the instructions not by the baseline code
/// at all, so this is where it learns: with a kind new to it, the code is taken out of use to be made again (no try is
/// used up); with nothing new, it counts as an exit. `header` is the loop head's instruction when the way in was into a
/// loop and `VM::entryBlame` names the register that was not taken (`blameWriters`), else 0xFFFFFFFF.
static void optEntryFail(VM* vm, std::uint32_t header)
{
    Frame* fr = vm->frameTop - 1;
    CodeBlock* code = fr->code;
    bool widened = false;
    const std::size_t at = code->code.size();
    if (code->prof.size() >= at + code->nparams)
        for (std::uint32_t k = 0; k < code->nparams; ++k) {
            const std::uint8_t bit = profBit(fr->R[1 + k]);
            if ((code->prof[at + k] & bit) != bit) {
                code->prof[at + k] = std::uint8_t(code->prof[at + k] | bit);
                widened = true;
            }
        }
    const std::uint64_t blame = vm->entryBlame;
    vm->entryBlame = 0;
    // A value the profile already knows of that kind (the baseline code noted a call's result): the code is older than
    // what the profile says, and is made again now, which uses up a try.
    bool stale = false;
    if (blame && header != 0xFFFFFFFFu && blame - 1 < code->nregs) {
        try {
            const bool learned = blameWriters(*code, header, unsigned(blame - 1), profBit(fr->R[blame - 1])) |
                                 noteLoopElems(code, header, unsigned(blame - 1), fr->R[blame - 1]);
            // Every kind was known: the object is of another shape than the loop's code takes as checked. From now on this
            // function's loops check shapes where they use them.
            const bool shapes = !learned && !code->tries.loopShapesVary && isObject(fr->R[blame - 1]);
            code->tries.loopShapesVary = code->tries.loopShapesVary || shapes;
            widened = widened || learned || shapes;
            stale = !learned && !shapes;
        } catch (...) {
        }
    }
    SCRIPT_VM_CENSUS(Tier2Exit);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("T2EXITS"))
        std::fprintf(stderr, "tier2 entry fail %s pc %ld header %d reg %d widened %d exits %u\n",
                     code->name ? toUtf8(asStringCell(code->name)->text()).c_str() : "anon",
                     fr->pc ? long(fr->pc - code->code.data()) : -1L, int(header), int(blame) - 1, int(widened),
                     unsigned(code->optExits));
#endif
    if (widened) {
        retireTier2(*vm, code);
        if (code->tier2Tries)
            --code->tier2Tries;
    } else if (++code->optExits > 40 || (stale && tier2Current(code))) {
        retireTier2(*vm, code);
    }
}

extern "C" SCRIPT_JIT_ABI void scriptVmOptLoopEntryFail(VM* vm, std::uint32_t header)
{
    optEntryFail(vm, header);
}

Tier2Code* compileOptimizedCode(VM& vm, CodeBlock* code, const WaitingFrame& frame);

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
/// SCRIPT_VM_PERFMAP=1: name the code for `perf report` in /tmp/perf-<pid>.map (`tier` is js for the baseline code,
/// js2 for the optimized code).
void perfMapNote(const void* rx, std::size_t bytes, const CodeBlock* code, const char* tier)
{
    static std::FILE* map = std::getenv("SCRIPT_VM_PERFMAP")
                                ? std::fopen(("/tmp/perf-" + std::to_string(getpid()) + ".map").c_str(), "a")
                                : nullptr;
    if (!map)
        return;
    std::fprintf(map, "%llx %zx %s:%s:%u\n", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(rx)), bytes,
                 tier, code->name ? toUtf8(asStringCell(code->name)->text()).c_str() : "anon",
                 code->lines.empty() ? 0u : positionLine(code->lines[0]));
    std::fflush(map);
}
#endif

/// The same for code that all functions share.
void perfMapStub([[maybe_unused]] const void* rx, [[maybe_unused]] std::size_t bytes, [[maybe_unused]] const char* name)
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (!std::getenv("SCRIPT_VM_PERFMAP"))
        return;
    if (std::FILE* const map = std::fopen(("/tmp/perf-" + std::to_string(getpid()) + ".map").c_str(), "a")) {
        std::fprintf(map, "%llx %zx site:%s\n", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(rx)), bytes, name);
        std::fclose(map);
    }
#endif
}

/// The name of `code` for the instruction maps (T1MAP, T2MAP): no spaces.
std::string mapName(const CodeBlock* code)
{
    std::string nm = code->name ? toUtf8(asStringCell(code->name)->text()) : std::string("anon");
    if (nm.empty())
        nm = "anon";
    for (char& c : nm)
        if (c == ' ' || c == '\n' || c == '\t')
            c = '_';
    return nm;
}

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
static int tier2Compiles = 0;

/// SCRIPT_VM_COMPILETIME=1: what each compile took, as it ends, and when that was.
struct CompileTime
{
    const char* what;
    const CodeBlock* code;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    CompileTime(const char* w, const CodeBlock* c) : what(w), code(c) {}
    ~CompileTime()
    {
        static const bool on = std::getenv("SCRIPT_VM_COMPILETIME") != nullptr;
        if (!on)
            return;
        const auto now = std::chrono::steady_clock::now();
        std::fprintf(stderr, "%10.4f ms at %10.2f  %s %s, %zu instructions, block %llu tries %d matured %d\n", std::chrono::duration<double, std::milli>(now - start).count(),
                     std::chrono::duration<double, std::milli>(now.time_since_epoch()).count(), what, mapName(code).c_str(), code->code.size(),
                     static_cast<unsigned long long>(code->uid), int(code->tier2Tries), int(code->tier2Matured));
    }
};
#endif

/// Compile `code`'s optimized code and make it the function's entry; false when it could not be made, or (`later`) is not made yet.
bool installTier2(VM* vm, CodeBlock* code, const WaitingFrame& frame, bool* later)
{
    const VM::CodeWork busy(*vm);
    const std::uint32_t epoch = vm->globalEpoch;
    const CodeLimit within(vm->ctx.options.jit.codeCacheLimit);
    if (vm->ctx.options.helperThreads)
        prepareCode();
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    const CompileTime timed("optimize", code);
#endif
    Vec<const void*> rests;
    rests.push_back(code);  // (it has one function, or none of its variables is a constant)
    const std::size_t since = vm->compileSince = vm->compileBegins();
    vm->compileRests = &rests;
    Tier2Code* t = nullptr;
    try {
        t = compileOptimizedCode(*vm, code, frame);
    } catch (...) {
        vm->compileRests = nullptr;
        vm->compileEnds(rests, since);
        throw;
    }
    vm->compileRests = nullptr;
    std::sort(rests.begin(), rests.end(), std::less<const void*>());
    rests.erase(std::unique(rests.begin(), rests.end()), rests.end());
    const bool holds = vm->compileEnds(rests, since);
    *later = t == kCompileLater;
    if (!t || *later)
        return false;
    if (!holds) {
        releaseTier2(t, vm);
        return false;
    }
    t->epoch = epoch;
    t->rests = std::move(rests);
    if (!t->epochSites.empty()) {
        try {
            vm->epochCodes.push_back(t);
        } catch (...) {
            releaseTier2(t, vm);
            return false;
        }
        t->listed = vm;
    }
    if (!t->pollSites.empty()) {
        try {
            vm->pollCodes.push_back(t);
        } catch (...) {
            releaseTier2(t, vm);
            return false;
        }
        t->pollListed = vm;
    }
    // (The frame that waits runs the baseline code: with no other of the block, none is in the version replaced.)
    if (code->tier2 && !code->tier2->retired && onlyFrameOnTop(*vm, code))
        code->tier2->frameless = true;
    t->older = code->tier2;
    code->tier2 = t;
    if (t->older)
        vm->noteRetiredCode(code);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    ++tier2Compiles;
    if (std::getenv("T2MAX") && std::getenv("T2DBG"))
        std::fprintf(stderr, "tier2 compiled #%d\n", tier2Compiles);
    if (const char* dir = std::getenv("SCRIPT_VM_CODEDUMP")) {
        static int serial2 = 0;
        const std::string nm = code->name ? toUtf8(asStringCell(code->name)->text()) : std::string("anon");
        char at[32]; std::snprintf(at, sizeof at, "%p", static_cast<void*>(t->rx)); const std::string path = std::string(dir) + "/t2-" + std::to_string(++serial2) + "-" + nm + "@" + at + ".bin";
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(t->rx, 1, t->bytes, f);
            std::fclose(f);
        }
    }
#endif
    setResumes(code);
    code->tier1->entry = t->entry;
    code->argsEntry = t->argsEntry ? t->argsEntry : t->entry;
    code->tier1->ctorEntry = t->ctor ? t->entry : code->tier1->rx;
    code->optExits = 0;
    // Optimized code may have been made before parts of the function had run: it makes way after those have run
    // a while, a few times, each given longer.
    // (A larger one longer: its compile costs more.)
    code->tier2Budget = code->tier2Matured < 4 ? std::max(20000, 64 * std::int32_t(code->code.size())) << (2 * code->tier2Matured) : 0x7fffffff;
    if (code->tier2Matured < 4)
        ++code->tier2Matured;
    SCRIPT_VM_CENSUS(Tier2Compiled);
    SCRIPT_VM_CENSUS_ADD(Tier2Bytes, t->bytes);
    return true;
}

/// Where the block is named that the calls like the one of frame `fr`, which runs `code`, run: in its function, or for a generator's
/// step in the generator's plan.
static CodeBlock** codeOwner(Frame* fr, CodeBlock* code) noexcept
{
    if (code->gen && code->gen->of)
        return &code->gen->of->gen->step;
    return fr->fn ? &fr->fn->code : nullptr;
}

/// How many calls or rounds a block goes on in its own code until it looks whether its copy's baseline code is there, and how
/// often it does until it makes that itself.
constexpr std::int32_t kCopyLook = 40;
constexpr std::uint8_t kCopyLooks = 8;

/// A helper writes the baseline code of `d`, which merging made from `code`, and `code` goes on in its own for now
/// (`Tier1Code::copyAhead`). False when it is to be made here.
static bool copyLater(VM& vm, CodeBlock* code, CodeBlock* d)
{
    if (vm.tier2Threshold < 8 * kCopyLook || code->tier1->copyAhead || !writeCopy(vm, d))
        return false;
    ++code->refs;    // (as in `readyCopy`)
    vm.releaseCode(d);
    code->tier1->copyAhead = d;
    code->tier1->copyLooks = 0;
    code->tier2Counter = kCopyLook;
    return true;
}

/// Makes the baseline code of `d`, which merging made from `code`. False when that failed; `d` is gone then.
static bool readyCopy(VM& vm, CodeBlock* code, CodeBlock* d)
{
    compileTier1(vm, d);
    ++code->refs;    // `d->mergedFrom`
    vm.releaseCode(d);  // (no count of its own: `code` keeps it, and the functions that run it)
    if (!d->tier1)
        return false;
    if (vm.copyNotes.of == d->uid) {
        d->tier1->graphNotes = std::move(vm.copyNotes.notes);
        vm.copyNotes = {};
    }
    return true;
}

/// Puts `d`, a copy of `code` that is ready, in the place of `code` where `owner` names it (`codeOwner` of the frame `fr`).
static void useCopy(VM& vm, Frame* fr, CodeBlock* code, CodeBlock** owner, CodeBlock* d)
{
    if (fr->fn && owner == &fr->fn->code) {
        if (code->only == fr->fn)
            code->only = nullptr;
        // (Where each run of the code around it makes a function anew, this one is not the only one for long either.)
        d->made = code->made == 2 ? 2 : d->made;
        vm.functionMade(d, fr->fn);
    }
    code->mergedCopy = d;
    vm.copiesMade = true;
    *owner = d;
}

/// The calls and rounds after which a copy is optimized: it has the profile of what was hot already, a small one most of what it needs.
static std::int32_t copyWait(const VM& vm, const CodeBlock& d) noexcept { return vm.tier2Threshold / (d.code.size() <= 200 ? 8 : 5) + 1; }

/// The same, and says when the copy is optimized.
static void startCopy(VM& vm, Frame* fr, CodeBlock* code, CodeBlock** owner, CodeBlock* d)
{
    useCopy(vm, fr, code, owner, d);
    if (vm.tier2Threshold > 0)
        d->tier2Counter = copyWait(vm, *d);
}

/// Both. False when `d` could not be compiled.
static bool runCopy(VM& vm, Frame* fr, CodeBlock* code, CodeBlock** owner, CodeBlock* d)
{
    if (!readyCopy(vm, code, d))
        return false;
    startCopy(vm, fr, code, owner, d);
    return true;
}

constexpr unsigned kMergeAgain = 3;  // how often a block takes in calls found worth it later (`mergeAgain`)
constexpr unsigned kMergeSteps = 12;  // the same of a generator's step

/// A frame goes into the optimized code at `header` (`Tier1Code::graphUses`).
static void noteLoopEntered(Tier1Code& t, std::uint32_t header) noexcept
{
    for (std::size_t k = 0; k < t.graphHeads.size() && k < 2; ++k)
        t.graphUses[k] += t.graphHeads[k] == header;
}

/// `scriptVmJitTier2` at loop head `header` of `code`, which frame `fr` runs while its function runs `code`'s copy
/// (`mergedCopy`): the frame made the copy's (its registers past `code`'s undefined, as they are past a frame's own), the
/// copy's optimized code made if it is not there; the way into it at that loop head, or null to stay.
static void* enterCopiedLoop(VM* vm, Frame* fr, CodeBlock* code, std::uint32_t header, bool* later)
{
    CodeBlock* const d = code->mergedCopy;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("T2COPY"))
        std::fprintf(stderr, "copy loop %u: copy %d tier1 %d fn %d heads %zu\n", header, d != nullptr, d && d->tier1 != nullptr,
                     d && fr->fn && fr->fn->code == d, d ? d->loopHeads.size() / 2 : 0);
#endif
    // (Handlers are found by the frame's code and pc: the copy has each of the block's, moved as its code was.)
    CodeBlock** const owner = codeOwner(fr, code);
    if (!d || !d->tier1 || fr->construct || !owner || *owner != d || d->handlers.size() < code->handlers.size() ||
        d->nregs < code->nregs || !generatorTakes(*vm, fr, d))
        return nullptr;
    // (A copy's loops are named by where they are in the first block.)
    std::uint32_t at = ~0u, first = code->mergedFrom ? ~0u : header;
    for (std::size_t k = 0; code->mergedFrom && k + 1 < code->loopHeads.size(); k += 2)
        if (code->loopHeads[k + 1] == header)
            first = code->loopHeads[k];
    for (std::size_t k = 0; k + 1 < d->loopHeads.size(); k += 2)
        if (d->loopHeads[k] == first)
            at = d->loopHeads[k + 1];
    if (at == ~0u || fr->R + d->nregs + 16 > vm->stackEnd)
        return nullptr;
    if (!d->tier2 || d->tier2->retired) {
        if (d->tier2Tries >= 16 || !installTier2(vm, d, {fr->R, at}, later)) {
            if (d->tier2Tries < 255 && !*later)
                ++d->tier2Tries;
            return nullptr;
        }
    }
    void* const to = d->tier2->osrAddress(at);
    if (!to)
        return nullptr;
    noteLoopEntered(*d->tier1, at);
    vm->fillStack(fr->R + d->nregs);
    for (JSValue* r = fr->R + code->nregs; r < fr->R + d->nregs; ++r)
        *r = JSValue::undefined();
    fr->code = d;
    fr->pc = &d->code[at];
    if (vm->stackTop < fr->R + d->nregs)
        vm->stackTop = fr->R + d->nregs;
    return to;
}

/// How many calls and rounds until `code` looks whether a helper is done with its optimized code, if the helper's own word was lost
/// (`GraphJob::callFor`). A long block gets there seldom, and each time is worth more of them.
static std::int32_t lookAgain(const VM& vm, const CodeBlock& code) noexcept
{
    return std::min(std::max(1, vm.tier2Threshold), std::max(3, 256000 / std::int32_t(code.code.size() + 1)));
}

#if defined(__aarch64__)
/// What the optimizing tier may take of the program's own thread. A large program that starts turns hundreds of functions hot at
/// once, and most of them have no more than a few thousand calls to go: a function's first optimized code is put off by as many calls again while
/// the compiles of late have taken more than `kShare` of the time, and `kAtOnce` microseconds.
struct CompileBudget
{
    static constexpr double kShare = 0.3, kAtOnce = 1000;
    static constexpr std::uint8_t kPutOff = 6;
    using Clock = std::chrono::steady_clock;
    static double micros(Clock::duration d) noexcept { return std::chrono::duration<double, std::micro>(d).count(); }

    VM& vm;
    Clock::time_point begun = Clock::now();

    explicit CompileBudget(VM& v) : vm(v) { vm.compileDebt = std::max(0.0, vm.compileDebt - kShare * micros(begun - vm.compiledAt)); }
    CompileBudget(const CompileBudget&) = delete;
    CompileBudget& operator=(const CompileBudget&) = delete;
    ~CompileBudget()
    {
        vm.compiledAt = Clock::now();
        vm.compileDebt += micros(vm.compiledAt - begun);
    }
    /// Whether `code` waits. (Not when all of a compile is done here, nor when code is compiled almost at once: tests.)
    bool putsOff(CodeBlock& code) const noexcept
    {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        static const bool never = std::getenv("GRAPH_SYNC") || std::getenv("GRAPH_CHECK") || std::getenv("GRAPH_MAX") || std::getenv("GRAPH_MIN") || std::getenv("GRAPH_DUMP");
        if (never)
            return false;
#endif
        if (vm.compileDebt <= kAtOnce || code.tier2 || code.tier2Tries || code.tier1->graphJob || code.tier1->putOff >= kPutOff ||
            !vm.ctx.options.helperThreads || vm.tier2Threshold < 1000)
            return false;
        ++code.tier1->putOff;
        return true;
    }
};
#endif

/// The baseline code's counter ran out at the function's entry (`header` is ~0u) or a loop's back edge: compile the
/// optimizing tier if it is not there, and return the way into it from the loop, if there is one.
extern "C" SCRIPT_JIT_ABI void* scriptVmJitTier2(VM* vm, std::uint32_t header)
{
    SCRIPT_VM_CENSUS_TIME(Tier2Nanos);
    try {
        Frame* fr = vm->frameTop - 1;
        CodeBlock* code = fr->code;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        const CompileTime timed("tier 2 in all", code);
#endif
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("T2TRIG"))
            std::fprintf(stderr, "%.2f tier2 trigger %s line %u n=%zu tries %d header %d\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                         code->name ? toUtf8(asStringCell(code->name)->text()).c_str() : "anon",
                         code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])), code->code.size(), int(code->tier2Tries), int(header));
#endif
        if (!code->tier1 || code->tier2Tries >= 16) {
            code->tier2Counter = 0x40000000;
            return nullptr;
        }
        // A block that has a copy with its calls run in place (`mergeInline`, made when one of its functions turned hot):
        // the functions made before the copy still have this block. Each takes the copy at its next call that comes
        // here, as the functions made since have it (`newFunction`, the `Closure` template). This block's own optimized
        // code is entered at its loops only, so that the function's entry keeps counting and each of those functions
        // comes here.
        CodeBlock* const copy = code->mergedCopy;
        // (A generator's step has its place in the generator's plan, which `mergeInline` gave the copy already.)
        CodeBlock** const owner = codeOwner(fr, code);
        const bool copied = copy && copy->tier1;
        if (CodeBlock* const d = code->tier1->copyAhead; d && !d->tier1 && !copied) {
            if (!copyWritten(*vm, d, ++code->tier1->copyLooks > kCopyLooks)) {
                code->tier2Counter = kCopyLook;
                return nullptr;
            }
            if (!d->tier1)
                code->tier1->copyAhead = nullptr;
        }
        if (CodeBlock* const d = code->tier1->copyAhead; d && code->tier1->copyLooks && !copied && !fr->construct && owner && *owner == code) {
            code->tier1->copyAhead = nullptr;
            code->tier1->copyLooks = 0;
            startCopy(*vm, fr, code, owner, d);
            if (header == 0xFFFFFFFFu) {
                code->tier2Counter = vm->tier2Threshold;
                return nullptr;
            }
        } else if (copied) {
            bool taken = false;
            if (!fr->construct && fr->fn && fr->fn->code == code) {
                if (code->only == fr->fn)
                    code->only = nullptr;
                fr->fn->setCode(copy);
                vm->functionMade(copy, fr->fn);
                taken = true;
            }
            if (header == 0xFFFFFFFFu) {
                code->tier2Counter = taken ? 1 : (vm->tier2Threshold > 0 ? vm->tier2Threshold : 0x40000000);
                return nullptr;
            }
        }
        // (Code of the graph tier has a way in at the loops asked for: one more is made for a loop that turns out hot.)
        const bool wanted = code->tier2 && code->tier2->graph && header != 0xFFFFFFFFu && !code->tier2->osrAddress(header);
#if defined(__aarch64__)
        const bool madeReady = !copied && code->tier1->graphJob && (graphJobDone(code->tier1->graphJob) || graphJobHere(code->tier1->graphJob));
#else
        constexpr bool madeReady = false;
#endif
        // It has to have run for as long as a compile takes, more so with each made.
        if (wanted && !code->tier2->retired && !madeReady) {
            constexpr std::uint32_t kRounds = kBackAfter;
            // (The rounds of one loop, which those of others take from, so that it has to have a fifth of them all: a call goes
            // round many short loops once.)
            constexpr std::uint32_t kOthers = kRounds / 4;
            Tier1Code& t = *code->tier1;
            if (t.waitHead == header) {
                t.graphWait += kRounds;
            } else if (t.graphWait > kOthers) {
                t.graphWait -= kOthers;
            } else {
                t.waitHead = header;
                t.graphWait = kRounds;
            }
            if (t.waitHead != header || t.graphWait < 4 * code->code.size() * (t.graphHeads.size() + 1)) {
                code->tier2Counter = kRounds;
                code->hotness = std::min(code->hotness, 0x10000000u) + kRounds;  // (`Entered`)
                return nullptr;
            }
        }
        // A call that has gone round its loops a few times only soon ends: optimized code is made for the calls after it, with
        // no way in at this loop (a graph of its own each).
#if defined(__aarch64__)
        constexpr std::int32_t kBriefRounds = 200;
        const bool brief = graphTierOn() && header != 0xFFFFFFFFu && !(code->flags & CodeBlock::kGenerator) && std::int32_t(code->hotness) < kBriefRounds && vm->tier2Threshold > kBriefRounds;
#else
        constexpr bool brief = false;  // (no graph tier)
#endif
        struct Entered  // (`hotness` at the next time here: the rounds of this call, with those before now)
        {
            CodeBlock* code;
            std::uint32_t before;
            ~Entered() { code->hotness = before + std::uint32_t(std::max<std::int32_t>(0, code->tier2Counter)); }
        } const entered{code, header == 0xFFFFFFFFu ? 0 : std::min(code->hotness, 0x10000000u)};
#if defined(__aarch64__)
        if (!copied && code->tier1->graphJob && !madeReady) {
            code->tier2Counter = lookAgain(*vm, *code);
            // (What is being made takes the place of code that is good for all but a few ways out: a loop goes on in that.)
            if (header != 0xFFFFFFFFu && tier2Current(code) && code->tier2->graph && !(fr->construct && !code->tier2->ctor)) {
                code->tier2Counter = std::min<std::int32_t>(code->tier2Counter, kBackAfter);
                return code->tier2->osrAddress(header);
            }
            return nullptr;
        }
#endif
        const bool active = code->tier2 && !code->tier2->retired && !wanted && !code->tier1->graphJob && (copied || code->tier1->entry == code->tier2->entry);
        code->constructed = code->constructed || fr->construct;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (!active && std::getenv("T2MAX") && tier2Compiles >= std::atoi(std::getenv("T2MAX"))) {
            code->tier2Counter = 0x40000000;
            return nullptr;
        }
        if (!active && std::getenv("T2ONLY")) {
            const std::string nm = code->name ? toUtf8(asStringCell(code->name)->text()) : std::string("anon");
            if (nm != std::getenv("T2ONLY")) {
                code->tier2Counter = 0x40000000;
                return nullptr;
            }
        }
#endif
#if defined(__aarch64__)
        const CompileBudget budget(*vm);
        if (!active && budget.putsOff(*code)) {
            code->tier2Counter = vm->tier2Threshold;
            return nullptr;
        }
#endif
        // A function turning hot for the first time takes in the code of the functions its calls reached; its function runs
        // the new block from its next call on. Entered hot, this call finishes in the baseline code it is in; a loop that
        // turned hot is compiled below for this call as usual.
        if (!active && vm->mergeInlining && !code->mergeTried && !code->tier2 && !fr->construct && owner &&
            *owner == code) {
            const bool atStop = header != 0xFFFFFFFFu && (code->flags & CodeBlock::kGenerator) && header > 0 &&
                                ssa::stops(code->code[header - 1].opcode());
            // (A call that soon leaves a loop with no calls: the others are looked at from the function's start, or from another
            // loop, whichever comes next. One that is seen at neither for long is entered seldom: it keeps its calls, whose
            // code is made already.)
            constexpr std::uint8_t kMergeWaits = 8;
            bool elsewhere = false;
            if (CodeBlock* d = mergeInline(*vm, code, atStop ? 0xFFFFFFFFu : header, brief && code->merges.waits < kMergeWaits ? &elsewhere : nullptr)) {
                if (copyLater(*vm, code, d))
                    return nullptr;
                if (runCopy(*vm, fr, code, owner, d) && header == 0xFFFFFFFFu) {
                    code->tier2Counter = vm->tier2Threshold > 0 ? vm->tier2Threshold : 0x40000000;
                    return nullptr;
                }
            } else if (elsewhere) {
                ++code->merges.waits;
                code->mergeTried = false;
                code->tier2Counter = vm->tier2Threshold / 16;
                return nullptr;
            }
        }
        // A loop that turns hot when its block was looked at already, for another loop or before the calls in it had run: its
        // own calls are taken in.
        if (!active && vm->mergeInlining && header != 0xFFFFFFFFu && code->mergeTried && !code->mergedCopy && code->merges.again < kMergeAgain && !code->tier1->graphJob &&
            ssaTierMode() >= 2 && !fr->construct && owner && *owner == code && !(code->flags & CodeBlock::kGenerator))
            if (CodeBlock* d = mergeAgain(*vm, code, header)) {
                if (copyLater(*vm, code, d))
                    return nullptr;
                runCopy(*vm, fr, code, owner, d);
            }
        // An async function that many calls run at once turns hot from one `await` to the next: the step of its generator takes
        // in the calls that have run since, each time its code is made again.
        if (!active && vm->mergeInlining && header == 0xFFFFFFFFu && code->mergeTried && !code->mergedCopy && code->tier2Matured &&
            code->gen && code->gen->of && code->merges.again < kMergeSteps && ssaTierMode() >= 2 && owner && *owner == code)
            if (CodeBlock* d = mergeAgain(*vm, code, ~0u, true); d && runCopy(*vm, fr, code, owner, d)) {
                if (vm->tier2Threshold > 0)
                    d->tier2Counter = vm->tier2Threshold / 8 + 1;
                code->tier2Counter = vm->tier2Threshold > 0 ? vm->tier2Threshold : 0x40000000;
                return nullptr;
            }
        // A loop of a block whose function runs a copy with its calls in place by now: this frame moves to the copy and
        // goes on in the copy's optimized code at the same loop head, so that a loop that runs long (a program's main
        // loop) runs the calls in place too.
        bool later = false;
        if (brief && code->mergedCopy && code->mergedCopy->tier1) {
            code->tier2Counter = vm->tier2Threshold;
            return nullptr;
        }
        if (header != 0xFFFFFFFFu)
            if (void* to = enterCopiedLoop(vm, fr, code, header, &later))
                return to;
        const bool failed = !later && !active && !installTier2(vm, code, {fr->R, header, fr->argc, brief}, &later);
        if (later) {
            code->tier2Counter = lookAgain(*vm, code->mergedCopy ? *code->mergedCopy : *code);
            return nullptr;
        }
        if (failed) {
            // No room now, or a branch out of reach, or something it does not model: not for good, but each time later.
            if (code->tier2Tries < 255)
                ++code->tier2Tries;
            code->tier2Counter = tier2Backoff(*vm, code);
            return nullptr;
        }
        if (code->mergedCopy) {
            // The block has a copy (above): its optimized code serves this loop, and its entry stays the baseline code's.
            code->tier1->entry = code->tier1->ctorEntry = code->argsEntry = code->tier1->rx;
            void* const to = fr->construct && !code->tier2->ctor ? nullptr : code->tier2->osrAddress(header);
            code->tier2Counter = to ? 1 : 1000;  // (without a way into this loop, each round would come here)
            return to;
        }
        // A frame `new` made stays in the baseline code, unless the optimized code was made for those too.
        void* const to = header == 0xFFFFFFFFu || (fr->construct && !code->tier2->ctor) ? nullptr : code->tier2->osrAddress(header);
        if (to)
            noteLoopEntered(*code->tier1, header);
        // A generator may go on in the baseline code (a guard failed, or it threw): a loop is entered again after a few rounds.
        code->tier2Counter = code->tier2->graph ? kBackAfter : !(code->flags & CodeBlock::kGenerator) ? 0x40000000 : to ? 3 : 1000;
        return to;
    } catch (...) {
        return nullptr;
    }
}

/// Whether the call at `index` of `code` is one `mergeInline` had too many callees to choose from or left for later, and `noteHot` may find
/// block `uid` the hot one: the call counts then, to be looked at.
bool mayMergeLater(const CodeBlock* code, std::uint32_t index, std::uint64_t uid) noexcept
{
    if (index >= code->callTargetAt.size() || !code->callTargetAt[index] || code->merges.again >= kMergeAgain || !code->mergeTried)
        return false;
    const CodeBlock::CallTargets& t = code->callTargets[code->callTargetAt[index] - 1];
    return (t.more || t.later) && t.refused != uid;
}

/// Puts `code`'s copy that waits (`Tier1Code::copyAhead`) in its place: when `optimized`, once a helper has made its optimized code.
static void takeCopyAhead(VM& vm, Frame* fr, CodeBlock* code, CodeBlock** owner, bool optimized = true)
{
    CodeBlock* const d = code->tier1->copyAhead;
    if (!code->mergedCopy) {
        bool later = false;
        if (optimized && !(d->tier2 && !d->tier2->retired))
            installTier2(&vm, d, {nullptr, ~0u, fr->argc, false}, &later);
        if (later)
            return;
        useCopy(vm, fr, code, owner, d);
        if (!d->tier2 && vm.tier2Threshold > 0)
            d->tier2Counter = copyWait(vm, *d);
        // Its other functions take the copy at their next call (`scriptVmJitTier2`).
        code->tier1->entry = code->tier1->ctorEntry = code->argsEntry = code->tier1->rx;
        code->tier2Counter = 1;
    }
    code->tier1->copyAhead = nullptr;
}

/// One call in 4096 of compiled code comes through the runtime (`VM::ticks`): the one of instruction `index` of `code`, which
/// the top frame runs, ran block `uid`. Where most of these are of one block at a site that has met too many for
/// `mergeInline` to choose, or met this one later, the block takes that callee in: its next calls run a copy (`mergeAgain`).
///
/// For a call left for much later, the copy's optimized code is made first, while `code` goes on in its own: the copy has its
/// profile already. What the call finds here later, when that is done, is `Tier1Code::copyAhead`. Other copies run in
/// baseline code first and learn from the calls they took in.
static void noteHotCallee(VM& vm, CodeBlock* code, std::uint32_t index, std::uint64_t uid)
{
    if (code->tier1 && code->tier1->copyAhead) {
        Frame* const fr = vm.frameTop - 1;
        CodeBlock** const owner = codeOwner(fr, code);
        if (!fr->construct && owner && *owner == code && code->tier1->copyAhead->tier1)
            takeCopyAhead(vm, fr, code, owner);
        return;
    }
    if (index >= code->callTargetAt.size() || !code->callTargetAt[index] || !vm.mergeInlining)
        return;
    CodeBlock::CallTargets& t = code->callTargets[code->callTargetAt[index] - 1];
    if (t.hot != uid && t.hits) {
        --t.hits;
        return;
    }
    t.hot = uid;
    const bool muchLater = t.later == CodeBlock::CallTargets::kMuchLater;
    std::size_t enough = 12;
    if (muchLater) {
        const CodeBlock* const C = vm.codeByUid(uid);  // (its calls come with it)
        enough = std::clamp<std::size_t>((code->code.size() + (C ? C->code.size() : 0)) / 8, 12, 250);
    }
    if (uid == t.refused || ++t.hits < enough)
        return;
    Frame* fr = vm.frameTop - 1;
    CodeBlock** const owner = codeOwner(fr, code);
    if (!code->mergeTried || code->mergedCopy || !code->tier1 || code->merges.again >= kMergeAgain || fr->construct || !owner || *owner != code ||
        (code->flags & CodeBlock::kGenerator)) {
        t.hits = 0;
        return;
    }
    CodeBlock* d = mergeAgain(vm, code, ~0u);
    if (!d && !muchLater && code->code.size() > kMergeLarge) {
        t.later = CodeBlock::CallTargets::kMuchLater;  // (too little for a copy of so much, unless it runs more than this)
        return;
    }
    t.hits = 0;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("T2INL") && !d) {
        const CodeBlock* C = vm.codeByUid(uid);
        std::fprintf(stderr, "refused: hot line %u at line %u @%u\n", C ? unsigned(positionLine(C->lines[0])) : 0u, unsigned(positionLine(code->lines[0])), index);
    }
#endif
    if (!d || !readyCopy(vm, code, d)) {
        t.refused = uid;
    } else {
        code->tier1->copyAhead = d;
        takeCopyAhead(vm, fr, code, owner, muchLater);
    }
}

/// The block function `f` is to run: the copy with its calls run in place when another function of its block has one.
static CodeBlock* mergedBlock(VM& vm, JSFunction* f) noexcept
{
    CodeBlock* c = f->code;
    CodeBlock* d = c;
    while (d->mergedCopy)
        d = d->mergedCopy;
    if (d == c)
        return c;
    if (c->only == f)
        c->only = nullptr;
    f->setCode(d);
    vm.functionMade(d, f);
    return d;
}

/// A `Call` from compiled code. {0, 0}: not handled here, nothing changed; run the instruction in the interpreter.
/// {result, 1}: a native function ran; the result is owned, or 0 for an exception. {frame, code}: a script function,
/// its frame pushed and ready; enter `code` with it.
namespace {
CallResult callPrepareIn(VM& vm, std::uint32_t index, std::uint32_t& base, std::uint32_t& argc, bool& grew, bool other = false);
}

static CallResult callPrepare(VM& vm, std::uint32_t index)
{
    Frame* fr = vm.frameTop - 1;
    const Ins* ins = fr->code->code.data() + index;
    std::uint32_t base = ins->b, argc = ins->c;
    bool grew = false;
    const CallResult r = callPrepareIn(vm, index, base, argc, grew);
    if (grew && r.a == 0 && r.b == 0) [[unlikely]] {
        // The window was rewritten for a bound function's arguments, so the interpreter cannot run the instruction again:
        // the call runs from here (the window may reach past the frame's registers: keep it).
        JSValue* R = fr->R;
        fr->pc = ins + 1;
        vm.stackTop = std::max(R + fr->code->nregs, R + base + 2 + argc);
        const JSValue res = vm.call(R[base], R[base + 1], &R[base + 2], argc);
        return {handOver(vm, res.bits), 1};
    }
    return r;
}

namespace {
/// Whether the constructor `f` of a class without `extends` leaves the object as it is: no fields, no parameters, no statements.
bool doesNothing(JSFunction* f) noexcept
{
    const CodeBlock* c = f->code;
    if ((c->flags & (CodeBlock::kLazy | CodeBlock::kDerived)) || c->nparams || c->code.size() < 3 || c->code[0].opcode() != Op::FieldInit ||
        c->code[1].opcode() != Op::JUndefined)
        return false;
    if (Rare* r = f->rare(); r && isFunction(r->fieldInit))
        return false;
    return std::all_of(c->code.begin() + 2 + c->code[1].jump(), c->code.end(),
                       [](const Ins& in) { return in.opcode() == Op::LoadUndef || in.opcode() == Op::Ret; });
}

/// `other`: the window holds another call than the program wrote there (`scriptVmJitCallThrough`), of which the profiles hear nothing.
CallResult callPrepareIn(VM& vm, std::uint32_t index, std::uint32_t& base, std::uint32_t& argc, bool& grew, bool other)
{
    Frame* fr = vm.frameTop - 1;
    CodeBlock* code = fr->code;
    const Ins* ins = code->code.data() + index;
    JSValue* R = fr->R;
    if (vm.ticks <= 1) [[unlikely]] {
        // The calls compiled code makes in place count down to here and stop there; optimized loops ask `interruptSet`
        // instead of counting, so nothing else would count again, and every call from such a loop would come this way.
        vm.ticks = 4096;
        if (vm.ctx.interruptAsked()) {
            fr->pc = ins + 1;
            vm.throwError(ErrorCode::Interrupted, "execution was interrupted");
            return {0, 1};
        }
        if (ins->opcode() == Op::Call && isFunction(R[ins->b]))
            if (const CodeBlock* c = static_cast<JSFunction*>(asObject(R[ins->b]))->code)
                noteHotCallee(vm, code, index, c->uid);
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool callDbg = std::getenv("CALLDBG") != nullptr;
    if (callDbg) {
        static std::map<std::string, long>* counts = nullptr;
        if (!counts) {
            counts = new std::map<std::string, long>;
            std::atexit([] {
                std::vector<std::pair<long, std::string>> v;
                for (auto& [k, n] : *counts)
                    v.emplace_back(n, k);
                std::sort(v.rbegin(), v.rend());
                for (std::size_t k = 0; k < v.size() && k < 25; ++k)
                    std::fprintf(stderr, "calldbg %8ld %s\n", v[k].first, v[k].second.c_str());
            });
        }
        const JSValue cv = R[base];
        std::string what = "other";
        if (isFunction(cv)) {
            auto* f = static_cast<JSFunction*>(asObject(cv));
            if (f->flags & JSFunction::kNative)
                what = f->rare() && !f->rare()->boundTarget.isUndefined() ? "bound" : "native";
            else
                what = std::string("js ") + (f->code->tier1 ? "t1 " : "no-t1 ") + "np" + std::to_string(f->code->nparams) +
                       " flags" + std::to_string(f->code->flags) + " nregs" + std::to_string(f->code->nregs);
        }
        char buf[64];
        std::snprintf(buf, sizeof buf, " @%u %s argc%u t2%d", index, opName(ins->opcode()), argc, code->tier2 != nullptr);
        (*counts)[(code->name ? toUtf8(asStringCell(code->name)->text()) : std::string("anon")) + buf + " -> " + what]++;
    }
#endif
    // (A native callee only: `Function.prototype.call`, a bound function.)
    bool shifted = false;
    if (!other && ins->opcode() == Op::Call && isFunction(R[base]) && (static_cast<JSFunction*>(asObject(R[base]))->flags & JSFunction::kNative)) {
        shifted = jitUnwrapCall(vm, R, &base, &argc);
        if (shifted && index < code->callTargetAt.size() && code->callTargetAt[index])
            code->callTargets[code->callTargetAt[index] - 1].viaCall = 1;
        const std::uint32_t before = argc;
        if (index < code->callTargetAt.size() && code->callTargetAt[index]) {
            auto* bf = static_cast<JSFunction*>(asObject(R[base]));
            Rare* br = bf->rare();
            if (br && isFunction(br->boundTarget) && !(static_cast<JSFunction*>(asObject(br->boundTarget))->flags & JSFunction::kNative)) {
                const std::uint32_t k = br->boundArgs ? br->boundArgs->length : 0;
                std::uint8_t& seen = code->callTargets[code->callTargetAt[index] - 1].viaBound;
                const std::uint8_t now = k <= 4 ? std::uint8_t(k + 1) : 0xFF;
                seen = seen == 0 || seen == now ? now : 0xFF;
            }
        }
        jitUnwrapBound(vm, R, base, &argc);
        grew = argc != before;
    }
    const JSValue callee = R[base];
    const bool isNew = ins->opcode() == Op::New || ins->opcode() == Op::NewSpread;
    const bool isSuper = ins->opcode() == Op::SuperCall;  // the parent's constructor, on the `this` the derived one holds
    const bool construct = isNew || isSuper;
    if (!isFunction(callee))
        return {0, 0};
    auto* f = static_cast<JSFunction*>(asObject(callee));
    if (otherRealm(vm, f)) [[unlikely]]
        return {0, 0};  // the interpreter's call changes the realm
    if (isNew && argc == 2 && (f->flags & JSFunction::kNative) && f->rare()->native == proxyCtorNative()) {
        fr->pc = ins + 1;
        vm.stackTop = R + code->nregs;
        return {handOver(vm, makeProxy(vm, R[base + 2], R[base + 3]).bits), 1};
    }
    if (isNew && !vm.prototypeAt2(f))
        return {0, 0};
    if (isNew && ((f->flags & JSFunction::kNative) ? !(f->flags & JSFunction::kConstructor) : !f->code->constructor))
        return {0, 0};
    if (isSuper && !(f->flags & JSFunction::kNative) && (f->code->flags & CodeBlock::kImplicit))
        if (JSFunction* builtin = builtinUnderImplicit(vm, f))
            f = builtin;
    // (A block whose only calls are `new` has no profile yet: one is made here, which no compiled code names yet.)
    if (isNew && code->callProf.empty() && !(f->flags & JSFunction::kNative))
        code->callProf.assign(code->code.size(), 0);
    if (!(f->flags & JSFunction::kNative) && index < code->callProf.size() && !shifted && !other)
        noteCallee(code, index, f->code->uid);
    if (shifted && !(f->flags & JSFunction::kNative) && index < code->callTargetAt.size() && code->callTargetAt[index]) {
        CodeBlock::CallTargets& t = code->callTargets[code->callTargetAt[index] - 1];
        // (A function has another block once calls run in place in it: the last one is kept.)
        auto fits = [&](std::uint64_t uid) {
            if (uid == 0 || uid == f->code->uid)
                return true;
            const CodeBlock* had = uid == ~std::uint64_t(0) ? nullptr : vm.codeByUid(uid);
            return had && had->rootUid == f->code->rootUid;
        };
        std::uint64_t* const to = fits(t.viaUid) ? &t.viaUid : fits(t.viaMore[0]) ? &t.viaMore[0] : fits(t.viaMore[1]) ? &t.viaMore[1]
                                  : fits(t.viaMore[2]) ? &t.viaMore[2] : nullptr;
        if (to && t.viaUid != ~std::uint64_t(0))
            *to = f->code->uid;
        else
            t.viaUid = ~std::uint64_t(0);
    }
    if (isNew && !(f->flags & JSFunction::kNative) && (f->code->flags & CodeBlock::kImplicit)) {
        // `new` of a class with no constructor of its own over a typed array's (a Buffer): the typed array, with the
        // class's prototype, without the constructors that only pass their arguments on.
        JSFunction* typed = builtinUnderImplicit(vm, f);
        const JSValue pv = *f->slotAt(2);
        if (typed && (typed->flags & JSFunction::kTypedCtor) && isObject(pv)) {
            fr->pc = ins + 1;
            vm.stackTop = R + code->nregs;
            Rare* r = typed->rare();
            if (const JSValue made = newTypedQuick(vm, asObject(pv), typed, &R[base + 2], argc); !made.isHole())
                return {handOver(vm, made.bits), 1};
            const JSValue saved = vm.newTarget;
            vm.newTarget = callee;
            vm.nativeCallee = typed;
            const JSValue res = r->native(vm, JSValue::undefined(), &R[base + 2], argc, r->nativeData);
            vm.newTarget = saved;  // (what it made has the class's prototype: the constructor takes it from the new target)
            return {handOver(vm, res.bits), 1};
        }
    }
    if (f->flags & JSFunction::kNative) {
        fr->pc = ins + 1;
        if (!isSuper && callee.bits == vm.arrayConstructor.bits &&
            (argc == 0 || (argc == 1 && R[base + 2].isInt32() && std::uint32_t(R[base + 2].asInt32()) <= JSArray::kMaxDenseGap))) {
            // `new Array(n)`: the array, without the object that `this` would be.
            vm.stackTop = R + code->nregs;
            const std::uint32_t n = argc ? std::uint32_t(R[base + 2].asInt32()) : 0;
            return {handOver(vm, toJSValue(vm.newFreshArray(code, index, n)).bits), 1};
        }
        if (isSuper && toJSValue(f).bits == vm.arrayConstructor.bits && isObject(R[base + 1]) &&
            (argc == 0 || (argc == 1 && R[base + 2].isInt32() && std::uint32_t(R[base + 2].asInt32()) <= JSArray::kMaxDenseGap))) {
            // `super(n)` of a class of arrays: the array at once, with the prototype `this` was made with.
            vm.stackTop = R + code->nregs;
            JSObject* proto = asObject(R[base + 1])->proto(vm);
            JSArray* a = vm.newFreshArray(code, index, argc ? std::uint32_t(R[base + 2].asInt32()) : 0);
            if (proto && proto != vm.protos.array)
                a->h.shape = vm.rootShapeFor(proto, 0)->id;
            return {handOver(vm, toJSValue(a).bits), 1};
        }
        Rare* r = f->rare();
        if (isNew && (f->flags & JSFunction::kTypedCtor)) {
            // The usual typed array, without the call of its constructor.
            vm.stackTop = R + code->nregs;
            if (const JSValue made = newTypedQuick(vm, asObject(*f->slotAt(2)), f, &R[base + 2], argc); !made.isHole())
                return {handOver(vm, made.bits), 1};
        }
        if (isNew && (callee.bits == vm.promiseCtor.bits || (f->flags & JSFunction::kTypedCtor))) {
            setRegister(vm, R[base + 1], JSValue::undefined());  // `new Promise` makes its promise itself
        } else if (isNew) {
            // As the interpreter's `new` of a native: `this` inherits from its `prototype`, and an answer that is no object
            // is that `this`.
            const JSValue pv = *f->slotAt(2);
            Shape* root = vm.rootShapeFor(isObject(pv) ? asObject(pv) : vm.protos.object, 3);
            JSObject* made = newNativeThis(vm, f, root);
            setRegister(vm, R[base + 1], toJSValue(made));
        }
        vm.stackTop = R + code->nregs;
        const JSValue saved = vm.newTarget;
        vm.newTarget = isNew ? callee : isSuper ? fr->newTarget : JSValue::undefined();
        vm.nativeCallee = f;
        JSValue res = r->native(vm, R[base + 1], &R[base + 2], argc, r->nativeData);
        vm.newTarget = saved;
        if (construct && !res.isException()) {
            if (!isObject(res)) {
                release(res);
                res = R[base + 1];
                retain(res);
            } else if (isSuper && res != R[base + 1] && isObject(R[base + 1]) && !asObject(res)->isProto()) {
                // A built-in that makes its own object: it gets the prototype of the class being constructed.
                asObject(res)->setProto(vm, asObject(R[base + 1])->proto(vm));
            }
        }
        return {handOver(vm, res.bits), 1};
    }
    JSFunction* const runs = construct && (f->code->flags & CodeBlock::kImplicit) ? constructorToRun(vm, f) : f;
    CodeBlock* c = runs->code;
    if (isSuper && runs != f && doesNothing(runs)) {
        // `super()` of classes with no constructor of their own, down to one that has nothing to do: `this` as it is.
        vm.emptySupers[VM::superSlot(code->uid, index)] = f;
        fr->pc = ins + 1;
        vm.stackTop = R + code->nregs;
        retain(R[base + 1]);
        return {handOver(vm, R[base + 1].bits), 1};
    }
    if (c->mergedCopy && !construct) [[unlikely]]
        c = mergedBlock(vm, f);
    if (c->flags & CodeBlock::kLazy)
        return {0, 0};  // the interpreter compiles it
    if ((c->flags & CodeBlock::kClassConstructor) && !construct)
        return {0, 0};
    if (c->flags & CodeBlock::kGenerator) {
        if (construct || vm.ticks <= 1 || vm.frameTop >= vm.frameLimit)
            return {0, 0};
        --vm.ticks;
        fr->pc = ins + 1;
        vm.stackTop = R + code->nregs;
        return {handOver(vm, vm.makeGenerator(f, R[base + 1], &R[base + 2], argc, awaitsResult(fr->pc, ins->a)).bits), 1};
    }
    if (!c->tier1) {
        if (c->tier1Failed || !c->callsNear(vm.tier1Threshold))
            return {0, 0};
        if (tierUpBlock(vm, runs, c) != c)
            return {0, 0};
        if (c->flags & CodeBlock::kRestRegs)
            learnRest(vm, c, argc);
        compileTier1(vm, c, When::Calls);
        if (!c->tier1)
            return {0, 0};
    }
    JSValue* newR = R + base + 1;
    if (vm.ticks <= 1 || vm.frameTop >= vm.frameLimit || newR + c->nregs + 8 > vm.stackEnd || nativeStackLow())
        return {0, 0};
    c->codeAge = 0;
    fr->pc = ins + 1;
    --vm.ticks;
    if (isNew) {
        const JSValue pv = *f->slotAt(2);
        Shape* root = vm.rootShapeFor(isObject(pv) ? asObject(pv) : vm.protos.object, 3);
        JSObject* made = vm.newThis(f, root);
        setRegister(vm, R[base + 1], toJSValue(made));
    }
    if (!(c->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis)) && !isObject(newR[0])) {
        if (newR[0].isNullish())
            copyRegister(vm, newR[0], toJSValue(vm.global));
        else
            setRegister(vm, newR[0], toObject(vm, newR[0]));  // a primitive `this`: an object of it
    }
    const std::uint32_t keep = 1 + (argc < c->nparams ? argc : c->nparams);
    JSArray* argsArray = capturesArgs(c, argc) ? jitCaptureArguments(vm, c, newR + 1, argc) : nullptr;
    if (newR + c->nregs + 1 > vm.stackInit) [[unlikely]]
        vm.fillStack(newR + c->nregs + 1);  // one past: compiled code's test of the stack wants it
    {
        // What the frame sits on may be the caller's dead temporaries, or arguments the callee has no parameter for.
        // All of the caller's registers above the arguments (as the compiled call sequence clears them): a call the new
        // frame makes in turn may reach past its end into them.
        // (A deferred frame: the parameters there is no argument for. The callee's code sees to its other registers.)
        for (std::uint32_t i = keep; i < 1u + c->nparams; ++i)
            clearRegister(vm, newR[i]);
    }
    if (argsArray) {
        // In the register after the parameters, which the clearing above left empty.
        if (newR + 1 + c->nparams >= vm.stackInit)
            vm.fillStack(newR + 2 + c->nparams);
        setRegister(vm, newR[capturedAt(c)], toJSValue(argsArray));
    }
    *vm.frameTop++ =
        Frame{c, runs, nullptr, newR, std::uint16_t(ins->a), argc, construct, true, 0,
              isNew ? callee : isSuper ? fr->newTarget : JSValue::undefined()};
    // `new` runs the baseline code: optimized code is made for calls only.
    return {reinterpret_cast<std::uint64_t>(vm.frameTop - 1),
            reinterpret_cast<std::uint64_t>(construct ? c->tier1->ctorEntry : c->tier1->entry)};
}
}  // namespace

/// `this` for `new f(...)` from compiled code: an object inheriting from `f.prototype` (an ordinary function: the property
/// is its third slot). Owned; 0 with the exception parked.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitNewThis(VM* vm, JSFunction* f)
{
    try {
        const JSValue pv = *f->slotAt(2);
        Shape* root = vm->rootShapeFor(isObject(pv) ? asObject(pv) : vm->protos.object, 3);
        return toJSValue(vm->newThis(f, root)).bits;
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

/// `s += y` where the register holds the only count of a string with room for `y`'s characters: they are copied in
/// place. Allocates nothing, so it needs no frame state; false, with nothing done, for anything else.
/// `a + b` of two strings at instruction `index`, the operands in registers: the result as `handOver` gives it, 0 for an
/// exception. (What `jitBinary` does for them, without reading the instruction and the frame's registers.)
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitConcat(VM* vm, std::uint32_t index, std::uint64_t a, std::uint64_t b) noexcept
{
    Frame* fr = vm->frameTop - 1;
    fr->pc = fr->code->code.data() + index + 1;
    vm->stackTop = fr->R + fr->code->nregs;
    try {
        const JSValue r = concatStrings(*vm, JSValue::raw(a), JSValue::raw(b));
        return r.isException() ? 0 : handOver(*vm, r.bits);
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

extern "C" SCRIPT_JIT_ABI bool scriptVmJitAppendInPlace(JSValue* slot, std::uint64_t yBits) noexcept
{
    const JSValue y{yBits};
    if (!isString(*slot) || !isString(y) || *slot == y)
        return false;
    StringCell* s = asString(*slot);
    StringCell* t = asString(y);
    if (s->traced())
        return false;  // no count says who holds it
    if (s->interned || s->rc != 1 || (s->bits & StringCell::kOutOfLine) || (t->bits & StringCell::kOutOfLine))
        return false;
    const std::size_t length = std::size_t(s->length) + t->length;
    if (s->capacity() < length)
        return false;
    // Mostly a character or a few: copied here rather than by the library.
    Char* to = s->mutableChars() + s->length;
    const Char* from = t->mutableChars();
    if (t->length <= 8) {
        for (std::uint32_t k = 0; k < t->length; ++k)
            to[k] = from[k];
    } else {
        std::memcpy(to, from, std::size_t(t->length) * sizeof(Char));
    }
    s->length = std::uint32_t(length);
    s->hash_ = 0;
    return true;
}

/// A native function called from compiled code, the frame's `pc` and the stack top already set. Owned result, or 0 with
/// the exception pending (a C++ one parked).
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitNative(VM* vm, JSFunction* f, JSValue* thisAndArgs, std::uint32_t argc)
{
    try {
        if (otherRealm(*vm, f)) [[unlikely]]
            return handOver(*vm, vm->callInternal(toJSValue(f), thisAndArgs[0], thisAndArgs + 1, argc, false).bits);
        Rare* r = f->rare();
        const JSValue saved = vm->newTarget;
        vm->newTarget = JSValue::undefined();
        vm->nativeCallee = f;
        const JSValue res = r->native(*vm, thisAndArgs[0], thisAndArgs + 1, argc, r->nativeData);
        vm->newTarget = saved;
        return handOver(*vm, res.bits);
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}
/// The same for `f.call(that, ...)`: the direct way first, when `f` has one.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitNativeOf(VM* vm, JSFunction* f, JSValue* thisAndArgs, std::uint32_t argc)
{
    if (const DirectNative direct = otherRealm(*vm, f) ? nullptr : f->rare()->direct)
        if (const std::uint64_t answer = direct(vm, thisAndArgs, argc))
            return answer;
    return scriptVmJitNative(vm, f, thisAndArgs, argc);
}

/// `new Uint8Array(n)` (or another kind's constructor `f`) from compiled code, as `callPrepare` makes it, the frame's
/// `pc` and the stack top already set. Owned result handed over, or 0 with the exception pending.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitNewTyped(VM* vm, JSFunction* f, std::uint32_t length)
{
    try {
        if (otherRealm(*vm, f)) [[unlikely]] {
            const JSValue n = JSValue::int32(std::int32_t(length));
            return handOver(*vm, vm->construct(toJSValue(f), &n, 1).bits);
        }
        const std::size_t kind = std::size_t(reinterpret_cast<std::intptr_t>(f->rare()->nativeData) - 1);
        JSTypedArray* t = vm->newTypedArray(vm->protos.typedArrays[kind], ElemKind(kind), length);
        return handOver(*vm, (t ? toJSValue(t) : JSValue::exception()).bits);
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

/// `new Promise(executor)` from compiled code, as `callPrepare` makes it (`thisAndArgs`: the callee's two registers after it),
/// the frame's `pc` and the stack top already set. Owned result handed over, or 0 with the exception pending.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitNewPromise(VM* vm, JSValue* thisAndArgs)
{
    try {
        const JSValue saved = std::exchange(vm->newTarget, vm->promiseCtor);
        auto* const f = static_cast<JSFunction*>(asObject(vm->promiseCtor));
        vm->nativeCallee = f;
        const JSValue res = f->rare()->native(*vm, JSValue::undefined(), thisAndArgs + 1, 1, f->rare()->nativeData);
        vm->newTarget = saved;
        return handOver(*vm, res.bits);
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

/// The array a callee with `kNeedsArgs` finds in the register after its parameters (its `arguments`, or its rest
/// parameter's array), made from the arguments in its frame-to-be: compiled code calls this before it pushes that frame.
/// 1, or 0 with the exception parked.
/// (`kRestRegs`: only of a call with more arguments than there are registers for.)
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitCaptureArgs(VM* vm, const CodeBlock* c, JSValue* newR, std::uint32_t argc)
{
    if (!capturesArgs(c, argc))
        return 1;
    JSValue* const top = vm->stackTop;
    try {
        // (A scan clears the registers past the top, and bound arguments may sit past the caller's own.)
        vm->stackTop = std::max(top, newR + 1 + argc);
        JSArray* a = jitCaptureArguments(*vm, c, newR + 1, argc);
        vm->stackTop = top;
        setRegister(*vm, newR[capturedAt(c)], toJSValue(a));
        return 1;
    } catch (...) {
        vm->stackTop = top;
        pendingException = std::current_exception();
        return 0;
    }
}

extern "C" SCRIPT_JIT_ABI CallResult scriptVmJitCallWith(VM* vm, std::uint32_t index, std::uint32_t argc)
{
    try {
        const bool other = (argc & kOtherCall) != 0;
        argc &= ~kOtherCall;
        Frame* fr = vm->frameTop - 1;
        const Ins* ins = fr->code->code.data() + index;
        std::uint32_t base = ins->b;
        bool grew = false;
        const CallResult r = callPrepareIn(*vm, index, base, argc, grew, other);
        if (r.a != 0 || r.b != 0)
            return r;
        JSValue* R = fr->R;
        fr->pc = ins + 1;
        vm->stackTop = std::max(R + fr->code->nregs, R + base + 2 + argc);
        const JSValue res = vm->call(R[base], R[base + 1], &R[base + 2], argc);
        return {handOver(*vm, res.bits), 1};
    } catch (...) {
        pendingException = std::current_exception();
        return {0, 1};
    }
}

/// `Reflect.get(o, k, receiver)`: {the value, 1}, {the getter to call on the receiver, 2}, or {0, 0} where it is not one of these.
extern "C" SCRIPT_JIT_ABI CallResult scriptVmReflectGet(VM* vm, JSValue target, JSValue key, JSValue receiver) noexcept
{
    const bool named = isObject(target) && (isSymbol(key) || (isString(key) && asString(key)->interned));
    const GetterSetter* pair = named ? knownAccessor(*vm, asObject(target), key.asCell()) : nullptr;
    if (!pair)
        if (const std::uint64_t v = scriptVmReflect(vm, target.bits, key.bits, 0))
            return {v, 1};
    if (!named)
        return {0, 0};
    if (!pair)
        pair = accessorOf(*vm, asObject(target), key.asCell());
    if (!pair)
        return {0, 0};
    const JSValue getter = pair->getter;
    if (!isFunction(getter))
        return {JSValue::undefined().bits, 1};
    auto* const f = static_cast<JSFunction*>(asObject(getter));
    if (const Rare* r = f->rare(); r && r->native == tableSizeNative() && isObject(receiver) && asObject(receiver)->cls() == tableSizeClass(r->nativeData))
        return {JSValue::boxNumber(double(tableSizeOf(asObject(receiver)))).bits, 1};
    if ((f->flags & JSFunction::kNative) || otherRealm(*vm, f))
        return {0, 0};
    return {getter.bits, 2};
}

/// `Reflect.get(o, k, receiver)` where a getter answers, and `f.apply(that, list)`: natives (`callsThrough`) that end in one call
/// of a function in script. That call is put into the window of theirs and prepared as compiled code's own, so the function runs
/// with no C++ frame below it. Answers as `callPrepare`, and {0, 0} with nothing done when it is not that case.
extern "C" SCRIPT_JIT_ABI CallResult scriptVmJitCallThrough(VM* vm, std::uint32_t index, JSValue* thisAndArgs, std::uint32_t argc)
{
    try {
        JSValue* const w = thisAndArgs;
        Frame* const fr = vm->frameTop - 1;
        JSValue callee, self;
        std::uint32_t n = 0;
        if (static_cast<JSFunction*>(asObject(w[-1]))->rare()->native == reflectOpNative()) {
            if (argc < 2)
                return {0, 0};
            self = w[argc > 2 ? 3 : 1];
            const CallResult r = scriptVmReflectGet(vm, w[1], w[2], self);
            if (r.b != 2)
                return r;
            callee = JSValue::raw(r.a);
        } else {
            if (argc != 2 || !hasElems(w[2]))
                return {0, 0};
            const auto* const list = static_cast<const JSArray*>(asObject(w[2]));
            n = list->length;
            if (w + 1 + n > fr->R + fr->code->nregs)
                return {0, 0};
            for (std::uint32_t k = 0; k < n; ++k)
                if (list->holeAt(k))
                    return {0, 0};
            callee = w[0];
            self = w[1];
        }
        if (!isFunction(callee) || (static_cast<JSFunction*>(asObject(callee))->flags & JSFunction::kNative) ||
            otherRealm(*vm, static_cast<JSFunction*>(asObject(callee))))
            return {0, 0};
        const Ins* const ins = fr->code->code.data() + index;
        if (n)
            noteApply(*vm, callee);
        const JSValue list = w[2];
        for (std::uint32_t k = 0; k < n; ++k)
            w[1 + k] = static_cast<const JSArray*>(asObject(list))->get(k);
        for (std::uint32_t k = n; k < argc; ++k)
            w[1 + k] = JSValue::undefined();
        w[-1] = callee;
        w[0] = self;
        std::uint32_t base = ins->b;
        bool grew = false;
        const CallResult r = callPrepareIn(*vm, index, base, n, grew, true);
        if (r.a != 0 || r.b != 0)
            return r;
        fr->pc = ins + 1;
        vm->stackTop = fr->R + fr->code->nregs;
        return {handOver(*vm, vm->call(callee, self, w + 1, n).bits), 1};
    } catch (...) {
        pendingException = std::current_exception();
        return {0, 1};
    }
}
/// Whether a call of native `f` is one of those.
static bool callsThrough(const VM& vm, JSFunction* f)
{
    const Rare* const r = f->rare();
    return !otherRealm(vm, f) && (r->native == vm.functionApplyNative || (r->native == reflectOpNative() && !r->nativeData));
}

/// A `CallSpread`, or a `NewSpread` of a constructor in script, from compiled code: its arguments spread over the window, then as `scriptVmJitCallWith` with their count.
/// {0, 0} with nothing done when it is not one to do here: the interpreter runs the instruction.
extern "C" SCRIPT_JIT_ABI CallResult scriptVmJitCallSpread(VM* vm, std::uint32_t index)
{
    try {
        Frame* fr = vm->frameTop - 1;
        const Ins* ins = fr->code->code.data() + index;
        const bool isNew = ins->opcode() == Op::NewSpread;
        if (isNew && (!isFunction(fr->R[ins->b]) || (static_cast<JSFunction*>(asObject(fr->R[ins->b]))->flags & JSFunction::kNative) ||
                      !static_cast<JSFunction*>(asObject(fr->R[ins->b]))->code->constructor))
            return {0, 0};
        const std::int64_t n = jitSpreadArgs(*vm, index);
        if (n < 0)
            return {0, 0};
        // (The list's register is the first argument's now: from here the call is made, one way or the other.)
        std::uint32_t base = ins->b, argc = std::uint32_t(n);
        JSValue* R = fr->R;
        // A script callee's frame is pushed here. A native's arguments may reach past this frame's registers, where the
        // code it runs before it reads them would make frames: it is called with the stack's top past them. So is a
        // generator's or an async function's, whose arguments go into the object made for it.
        auto* callee = static_cast<JSFunction*>(asObject(R[base]));
        if (!(callee->flags & JSFunction::kNative) && !(callee->code->flags & CodeBlock::kGenerator)) {
            bool grew = false;
            const CallResult r = callPrepareIn(*vm, index, base, argc, grew);
            if (r.a != 0 || r.b != 0)
                return r;
        }
        fr->pc = ins + 1;
        vm->stackTop = std::max(R + fr->code->nregs, R + base + 2 + argc);
        const JSValue res = isNew ? vm->construct(R[base], &R[base + 2], argc) : vm->call(R[base], R[base + 1], &R[base + 2], argc);
        vm->stackTop = R + fr->code->nregs;
        argsDone(*vm, vm->stackTop);
        return {handOver(*vm, res.bits), 1};
    } catch (...) {
        pendingException = std::current_exception();
        return {0, 1};
    }
}

/// A spread call from compiled code is over: what its arguments left past the caller's registers is let go of.
extern "C" SCRIPT_JIT_ABI void scriptVmJitArgsDone(VM* vm, JSValue* end) noexcept
{
    jitDropArgsPast(*vm, end);
}

extern "C" SCRIPT_JIT_ABI CallResult scriptVmJitCall(VM* vm, std::uint32_t index)
{
    try {
        return callPrepare(*vm, index);
    } catch (...) {
        pendingException = std::current_exception();
        return {0, 1};
    }
}

/// The SSA tier's `new` made in place, when the heap's current block has no room or a collection is due: the object as
/// `VM::newObject` makes it, with the shape the constructor gives it (its slots are filled by the caller). Null when the
/// runtime refused.
/// -1, 0 or 1 (as an int32 in the low half) for two strings by `localeCompare` (a rope is joined for it); 2 when a collator has
/// to say.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaCompareStrings(std::uint64_t a, std::uint64_t b)
{
    int order;
    return localeOrder(JSValue::raw(a), JSValue::raw(b), &order) ? std::uint32_t(order) : 2;
}

/// A rope's characters joined into a buffer of its own (`StringCell::text`), for the SSA tier: nothing is collected.
extern "C" SCRIPT_JIT_ABI void scriptVmSsaFlatten(StringCell* s) { (void)s->text(); }

/// `re.test(s)` for the SSA tier: true or false of `regexpTestQuick`, or 0 when it is not that case (or the matcher
/// failed): the instruction runs again in the interpreter.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaRegexpTest(VM* vm, std::uint64_t self, std::uint64_t s) noexcept
{
    try {
        const int r = regexpTestQuick(*vm, JSValue::raw(self), JSValue::raw(s));
        return r < 0 ? 0 : JSValue::boolean(r != 0).bits;
    } catch (...) {
        return 0;
    }
}

/// `parseInt(s, radix)` for the SSA tier, `s` no object and `radix` an int32 or undefined: a number (no script runs and no
/// cell is made for that; only a rope may be joined), or 0 when that failed (out of memory, or a value whose text would have
/// to be made: the instruction runs again).
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaParseInt(VM* vm, std::uint64_t s, std::uint64_t radix) noexcept
{
    if (JSValue quick; parseIntQuick(JSValue::raw(s), JSValue::raw(radix), &quick))
        return quick.bits;
    const JSValue args[2] = {JSValue::raw(s), JSValue::raw(radix)};
    if (!isString(args[0])) {
        const bool ten = args[1].isUndefined() || args[1].asInt32() == 10;
        const bool noDigits = args[0].isNumber() ? !std::isfinite(args[0].asNumber()) : !args[0].isCell();
        return ten && noDigits ? JSValue::boxDouble(std::nan("")).bits : 0;
    }
    try {
        const JSValue r = parseIntNative()(*vm, JSValue::undefined(), args, 2, nullptr);
        return r.isException() ? 0 : r.bits;
    } catch (...) {
        return 0;
    }
}

/// `s.includes(k, from)` and its family (`how`: their data) for the SSA tier, of strings and a `from` that is an int32 or
/// undefined, or `a.includes(v, from)` and `a.indexOf` (`how` 16 and 17): the answer, no cell, or 0 when it is not that case.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaSearch(VM* vm, std::uint64_t self, std::uint64_t needle, std::uint64_t from,
                                                          std::uintptr_t how) noexcept
{
    const JSValue args[2] = {JSValue::raw(needle), JSValue::raw(from)};
    const JSValue in = JSValue::raw(self);
    if (!args[1].isUndefined() && !args[1].isInt32())
        return 0;
    try {
        if (how >= 16) {
            JSValue out;
            return arraySearchQuick(*vm, in, args[0], args[1], how == 16, &out) ? out.bits : 0;
        }
        return isString(in) && isString(args[0]) ? stringSearchQuick(in, args[0], args[1], int(how)).bits : 0;
    } catch (...) {
        return 0;
    }
}

/// `Op::ProxyPart` and `Op::TrapResult` for the SSA tier: a borrowed value; whether the trap's answer stands as it is.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaProxyPart(VM* vm, std::uint64_t v, std::uint32_t which) noexcept
{
    return proxyPart(*vm, JSValue::raw(v), which).bits;
}
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaTrapOpen(VM* vm, std::uint64_t proxy, CellPtr key) noexcept
{
    return trapAnswersFreely(*vm, JSValue::raw(proxy), key);
}

/// `s.charAt(i)` for the SSA tier: the string the VM keeps for a unit below 256 (borrowed), or 0 when it is not that case.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaCharAt(VM* vm, StringCell* s, std::uint32_t at) noexcept
{
    try {
        const StringView text = s->text();
        if (at >= text.size() || text[at] > 255)
            return 0;
        const JSValue v = vm->smallStrings[text[at]];
        return v.isUndefined() ? 0 : v.bits;
    } catch (...) {
        return 0;
    }
}

/// `new Array(n)` for the SSA tier: owned, or null (out of memory; the instruction runs again in the interpreter).
extern "C" SCRIPT_JIT_ABI JSArray* scriptVmSsaNewArray(VM* vm, std::uint32_t n, CodeBlock* code, std::uint32_t index)
{
    try {
        JSArray* a = vm->newFreshArray(code, index, n);
        handOver(*vm, toJSValue(a).bits);
        return a;
    } catch (...) {
        return nullptr;
    }
}

/// `new Map()` (or `Set`, `WeakMap`, `WeakSet`, by the constructor `f`) for the SSA tier: owned, or null.
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmSsaNewTable(VM* vm, JSFunction* f)
{
    try {
        JSObject* made = newTableObject(*vm, f);
        handOver(*vm, toJSValue(made).bits);
        return made;
    } catch (...) {
        return nullptr;
    }
}

/// `new Set(init)` (or `Map`, `WeakMap`, `WeakSet`) for the graph tier where it runs no code of the program (`newTableFrom`): owned,
/// or null.
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmGraphNewTable(VM* vm, JSFunction* f, std::uint64_t init) noexcept
{
    try {
        JSObject* const made = newTableFrom(*vm, f, JSValue::raw(init));
        if (made)
            handOver(*vm, toJSValue(made).bits);
        return made;
    } catch (...) {
        return nullptr;
    }
}

/// `new Proxy(target, handler)` for the graph tier: owned, or 0 (an argument that is no object, no memory).
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmGraphNewProxy(VM* vm, std::uint64_t target, std::uint64_t handler) noexcept
{
    if (!isObject(JSValue::raw(target)) || !isObject(JSValue::raw(handler)))
        return 0;
    try {
        return handOver(*vm, makeProxy(*vm, JSValue::raw(target), JSValue::raw(handler)).bits);
    } catch (...) {
        return 0;
    }
}

/// `new Date(y, m)` and `new Date(y, m, d)`: null when one of them is no number, and when it cannot be made.
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmGraphNewDate(VM* vm, std::uint64_t y, std::uint64_t m, std::uint64_t d, std::uint32_t argc)
{
    const JSValue args[3] = {JSValue::raw(y), JSValue::raw(m), JSValue::raw(d)};
    try {
        JSObject* const made = newDateOf(*vm, args, argc);
        if (made)
            handOver(*vm, toJSValue(made).bits);
        return made;
    } catch (...) {
        return nullptr;
    }
}

/// `new Date()`, `new Date(number)` or `new Uint8Array(length)` (and the other kinds), by the constructor `f`, for the SSA
/// tier: owned, or null for another argument and when it cannot be made (the instruction runs again in the interpreter).
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmSsaNewNative(VM* vm, JSFunction* f, std::uint64_t arg, std::uint32_t argc)
{
    const JSValue v = JSValue::raw(arg);
    try {
        JSObject* made;
        if (f->flags & JSFunction::kTypedCtor) {
            if (!v.isInt32() || std::uint32_t(v.asInt32()) > (1u << 24))
                return nullptr;
            const std::size_t kind = std::size_t(reinterpret_cast<std::intptr_t>(f->rare()->nativeData) - 1);
            const std::uint32_t n = std::uint32_t(v.asInt32());
            made = vm->newTypedArray(vm->protos.typedArrays[kind], ElemKind(kind), n);
            if (!made)
                vm->clearException();
        } else {
            made = newDateQuick(*vm, v, argc);
        }
        if (made)
            handOver(*vm, toJSValue(made).bits);
        return made;
    } catch (...) {
        return nullptr;
    }
}

/// `self.then(a, b)`, `self.catch(a)` or `Promise.resolve(a)`, by the native of `f`, for the SSA tier (`bi::promiseCallQuick`):
/// the promise, or 0 with nothing done.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaPromiseCall(VM* vm, JSFunction* f, std::uint64_t self, std::uint64_t a, std::uint64_t b)
{
    try {
        const JSValue made = bi::promiseCallQuick(*vm, f->rare()->native, JSValue::raw(self), JSValue::raw(a), JSValue::raw(b));
        return made.isHole() ? 0 : handOver(*vm, made.bits);
    } catch (...) {
        return 0;
    }
}

/// `date.getTime()` for the SSA tier: a number, or 0 when `self` is no Date.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaDateTime(std::uint64_t self) noexcept
{
    JSValue out;
    return dateTimeQuick(JSValue::raw(self), &out) ? out.bits : 0;
}

/// The same for `date.getHours()` and its kind (`part` is the getter's native data).
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaDatePart(std::uint64_t self, std::uint64_t part) noexcept
{
    JSValue out;
    return datePartQuick(JSValue::raw(self), std::uintptr_t(part), &out) ? out.bits : 0;
}

/// Whether a value that comes into a loop from the baseline code is what the code there takes it for (`Baseline::ssaMadeAs`).
extern "C" SCRIPT_JIT_ABI int scriptVmSsaMadeAs(VM* vm, std::uint64_t bits, std::uint64_t what)
{
    const JSValue v = JSValue::raw(bits);
    if (what == 1) {
        bool one = false;
        for (unsigned w = 0; w < 8 && !one; ++w) {
            const JSValue n = vm->typeofName(w);
            one = n.bits == bits;
            vm::release(n);
        }
        return one;
    }
    if (what == 2) {
        if (!isString(v) || asString(v)->length != 1)
            return 1;
        const char16_t unit = asString(v)->text()[0];
        return unit >= 256 || vm->smallStrings[unit].bits == bits;
    }
    return isFunction(v) && static_cast<JSFunction*>(asObject(v))->code &&
           static_cast<JSFunction*>(asObject(v))->code->uid == reinterpret_cast<const CodeBlock*>(what)->uid;
}

extern "C" SCRIPT_JIT_ABI JSObject* scriptVmSsaNewObject(VM* vm, std::uint32_t shape, std::uint32_t aux)
{
    try {
        auto* o = static_cast<JSObject*>(vm->allocCell(JSObject::bytesFor(std::uint8_t(aux)), Kind::Object, ObjClass::Plain,
                                                       std::uint8_t(aux)));
        o->h.shape = shape;
        o->slots = nullptr;
        return o;
    } catch (...) {
        return nullptr;
    }
}

/// Undefined in `count` registers from `first`, which hold no count (a deferred frame).
extern "C" SCRIPT_JIT_ABI void scriptVmJitClearPlain(JSValue* first, std::uint32_t count)
{
    for (std::uint32_t i = 0; i < count; ++i)
        first[i] = JSValue::undefined();
}

/// Let go of `count` registers from `first` and leave undefined in them.
extern "C" SCRIPT_JIT_ABI void scriptVmJitClear(JSValue* first, std::uint32_t count)
{
    for (std::uint32_t i = 0; i < count; ++i) {
        const JSValue v = first[i];
        first[i] = JSValue::undefined();
        release(v);
    }
}

const KindStubs& kindStubs()
{
    static KindStubs result = [] {
        KindStubs st;
        Asm a;
        // xmm0 as the value `JSValue::boxNumber` makes of it, in rax; `hole` for the NaN that stands for one.
        auto boxed = [&a](Label* hole) {
            Label real, number, done;
            if (Asm::hasToInt32()) {
                a.toInt32Exact(RAX, 0);
                a.jcc(CNE, real);
            } else {
                Label nonZero;
                a.cvttsd2si32(RAX, 0);
                a.cvtsi2sd32(1, RAX);
                a.ucomisd(0, 1);
                a.jcc(CNE, real);
                a.jcc(CP, real);
                a.test32(RAX, RAX);
                a.jcc(CNE, nonZero);
                a.movqFromX(RDX, 0);
                a.test(RDX, RDX);
                a.jcc(CNE, real);  // the negative zero
                a.bind(nonZero);
            }
            a.mov32(RAX, RAX);
            a.or_(RAX, R14);
            a.jmp(done);
            a.bind(real);
            a.movqFromX(RAX, 0);
            a.ucomisd(0, 0);
            a.jcc(CNP, number);
            a.movImm(RDX, JSArray::kNumHole);
            a.cmp(RAX, RDX);
            if (hole)
                a.jcc(CE, *hole);
            a.movImm(RAX, kCanonicalNaN);
            a.bind(number);
            a.add(RAX, RBP);
            a.bind(done);
        };
        // The number in rsi (`no`: it is none, or a NaN, which the runtime stores) as a double in xmm0.
        auto number = [&a](Reg v, Label& no) {
            Label dbl, have;
            a.test(v, R14);
            a.jcc(CE, no);
            a.cmp(v, R14);
            a.jcc(CB, dbl);
            a.cvtsi2sd32(0, v);
            a.jmp(have);
            a.bind(dbl);
            a.mov(RDX, v);
            a.sub(RDX, RBP);
            a.movqToX(0, RDX);
            a.ucomisd(0, 0);
            a.jcc(CP, no);
            a.bind(have);
        };
        auto answer = [&a](std::uint32_t v) {
            a.movImm(RDX, v);
            a.ret();
        };
        {
            Label nums, miss, other;
            a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::NumArray));
            a.jcc(CE, nums);
            a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::IntArray));
            a.jcc(CNE, other);
            a.alu32(7, RCX, mem(RAX, kArrayLength));
            a.jcc(CAE, miss);
            a.mov(RDX, mem(RAX, kArrayElems));
            a.mov(RAX, mem(RDX, RCX, 8));
            a.cmpI(RAX, std::int32_t(kHole));
            a.jcc(CE, miss);
            answer(elemprof::kIntArray);
            a.bind(nums);
            a.alu32(7, RCX, mem(RAX, kArrayLength));
            a.jcc(CAE, miss);
            a.mov(RDX, mem(RAX, kArrayElems));
            a.movsdLoad(0, mem(RDX, RCX, 8));
            boxed(&miss);
            answer(elemprof::kNumArray);
            a.bind(miss);
            answer(0);
            a.bind(other);
            answer(1);
        }
        a.align(16);
        const std::int32_t put = a.here();
        {
            Label nums, slow;
            a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::NumArray));
            a.jcc(CE, nums);
            a.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::IntArray));
            a.jcc(CNE, slow);
            for (const bool dbl : {false, true}) {
                Label append;
                if (dbl) {
                    a.bind(nums);
                    number(RSI, slow);
                } else {
                    a.cmp(RSI, R14);
                    a.jcc(CB, slow);
                }
                a.alu32(7, RCX, mem(RAX, kArrayLength));
                a.jcc(CAE, append);
                a.mov(RDX, mem(RAX, kArrayElems));
                a.lea(RDX, mem(RDX, RCX, 8));
                if (dbl) {
                    a.movImm(RDI, JSArray::kNumHole);
                    a.cmp(RDI, mem(RDX, 0));
                    a.jcc(CE, slow);  // a hole: the long way looks at what may intercept the store
                    a.movsdStore(mem(RDX, 0), 0);
                } else {
                    a.cmpI(mem(RDX, 0), std::int32_t(kHole));
                    a.jcc(CE, slow);
                    a.mov(mem(RDX, 0), RSI);
                }
                answer(dbl ? elemprof::kNumArray : elemprof::kIntArray);
                a.bind(append);
                a.alu32(7, RCX, mem(RAX, kArrayLength));
                a.jcc(CNE, slow);
                a.alu32(7, RCX, mem(RAX, kArrayCapacity));
                a.jcc(CAE, slow);
                a.mov(RDX, mem(RAX, kArrayElems));
                if (dbl)
                    a.movsdStore(mem(RDX, RCX, 8), 0);
                else
                    a.mov(mem(RDX, RCX, 8), RSI);
                a.inc32(mem(RAX, kArrayLength));
                answer(dbl ? elemprof::kNumArray : elemprof::kIntArray);
            }
            a.bind(slow);
            answer(0);
        }
        a.align(16);
        const std::int32_t push = a.here();
        {
            Label nums, slow;
            a.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::NumArray));
            a.jcc(CE, nums);
            a.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::IntArray));
            a.jcc(CNE, slow);
            for (const bool dbl : {false, true}) {
                if (dbl) {
                    a.bind(nums);
                    number(RAX, slow);
                } else {
                    a.cmp(RAX, R14);
                    a.jcc(CB, slow);
                }
                a.mov32(RCX, mem(RSI, kArrayLength));
                a.alu32(7, RCX, mem(RSI, kArrayCapacity));
                a.jcc(CAE, slow);
                a.aluI32(7, RCX, 0x7ffffffe);
                a.jcc(CA, slow);
                a.mov(RDX, mem(RSI, kArrayElems));
                if (dbl)
                    a.movsdStore(mem(RDX, RCX, 8), 0);
                else
                    a.mov(mem(RDX, RCX, 8), RAX);
                a.aluI32(0, RCX, 1);
                a.mov32(mem(RSI, kArrayLength), RCX);
                a.mov32(RAX, RCX);
                a.or_(RAX, R14);
                answer(1);
            }
            a.bind(slow);
            answer(0);
        }
        a.align(16);
        const std::int32_t pop = a.here();
        {
            Label nums, slow;
            a.mov32(RCX, mem(RSI, kArrayLength));
            a.test32(RCX, RCX);
            a.jcc(CE, slow);
            a.aluI32(5, RCX, 1);
            {
                // As the template's pop: the native's way when a burst left the buffer mostly empty (`shrinkIfIdle`).
                Label keep;
                a.mov32(RDX, RCX);
                a.aluI32(4, RDX, 63);
                a.jcc(CNE, keep);
                a.cmpI32(mem(RSI, kArrayCapacity), 64);
                a.jcc(CB, keep);
                a.mov32(RDX, RCX);
                a.shiftI32(4, RDX, 2);
                a.alu32(7, RDX, mem(RSI, kArrayCapacity));
                a.jcc(CBE, slow);
                a.bind(keep);
            }
            a.mov(RDX, mem(RSI, kArrayElems));
            a.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::NumArray));
            a.jcc(CE, nums);
            a.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::IntArray));
            a.jcc(CNE, slow);
            a.mov(RAX, mem(RDX, RCX, 8));
            a.cmpI(RAX, std::int32_t(kHole));
            a.jcc(CE, slow);
            a.mov32(mem(RSI, kArrayLength), RCX);
            answer(1);
            a.bind(nums);
            a.movsdLoad(0, mem(RDX, RCX, 8));
            boxed(&slow);
            a.mov32(mem(RSI, kArrayLength), RCX);
            answer(1);
            a.bind(slow);
            answer(0);
        }
        CodeSpan span = allocateCode(a.buf.size());
        if (!span)
            return st;
        commitCode(span, a.buf.data(), a.buf.size());
        st.get = span.rx;
        st.put = span.rx + put;
        st.push = span.rx + push;
        st.pop = span.rx + pop;
        perfMapStub(span.rx, a.buf.size(), "element");
        return st;
    }();
    return result;
}

/// Where a generator stops, in one word (`GenState::pcIndex` and the three fields after it): suspended, to go on at instruction
/// `pc` with what it is sent in register `dst`.
std::uint64_t genStopWord(std::uint32_t pc, std::uint32_t dst, bool delegating) noexcept
{
    return std::uint64_t(pc) | std::uint64_t(dst) << 32 | std::uint64_t(genLayout().suspended) << 48 | std::uint64_t(delegating) << 56;
}

/// The one function made of block `c`, or of a copy of it, that runs it now; null when there are more, or none.
JSFunction* onlyFunctionOf(const CodeBlock* c) noexcept
{
    for (; c; c = c->mergedCopy)
        if (c->made == 1 && c->only && c->only->code == c)
            return c->only;
    return nullptr;
}

void Baseline::emitTails()
{
    while (!cold_.empty())
        cold_.run();
    // One stub per template that can give up: run the instruction in the interpreter, then go on after it.
    for (std::size_t k = 0; k < slows_.size(); ++k) {
        Slow& s = slows_[k];
        a_.bind(s.label);
        if (Site shared; sites_ && s.helper && siteOf(s.helper, shared)) {
            site(shared, s.index);
            a_.jmp(s.back ? *s.back : at_[s.index + length(s.index)]);
            continue;
        }
        Label join;
        if (s.helper) {
            trapCall(s.index, join);
            a_.mov(RDI, R12);
            a_.movImm(RSI, s.index);
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(s.helper));
            a_.callC(RAX);
            a_.aluI32(7, RAX, 1);
            a_.jcc(CNE, exception(s.index));
        } else {
            callStep(s.index);
            if (s.way) {
                a_.cmpI(RAX, std::int32_t(kStepJump));
                a_.jcc(CE, *s.way);
            }
            a_.cmpI(RAX, std::int32_t(kStepFall));
            a_.jcc(CNE, tail_);
        }
        a_.bind(join);
        a_.jmp(s.back ? *s.back : at_[s.index + length(s.index)]);
    }
    emitLeft();
    if (ssa_)
        emitSsaTails();
    for (auto& stub : ssaStubs_)
        stub();
    for (ColdInt& c : coldInts_) {
        a_.bind(c.entry);
        a_.cvtsi2sd32(c.x, c.v);
        a_.jmp(c.back);
    }
    for (auto& t : throws_) {
        a_.bind(t.second);
        a_.movImm(RSI, t.first);
        callShared(Site::Throw, throw_);
        a_.jmp(tail_);
    }
    for (CounterStub& c : counterStubs_) {
        a_.bind(c.stub);
        a_.movImm(RSI, c.target >= 0 ? std::uint64_t(c.target) : std::uint64_t(0xFFFFFFFFu));
        callShared(Site::Tier2, tier2_);
        if (c.target >= 0) {
            a_.test(RAX, RAX);
            a_.jcc(CE, c.back);
            a_.jmp(RAX);
        } else {
            a_.jmp(c.back);
        }
    }
    const auto shared = [&](Label& l, auto* fn) {
        if (!l.waited())
            return;
        a_.bind(l);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(fn));
        a_.jmpC(RAX);
    };
    shared(step_, &scriptVmJitStep);
    shared(call_, &scriptVmJitCall);
    shared(throw_, &scriptVmJitThrow);
    shared(tier2_, &scriptVmJitTier2);
    shared(tick_, &scriptVmJitTick);
    if (ssa_ || graph_) {
        // Leaving for the interpreter or the caller: back to the baseline frame first.
        Label dispatch;
        a_.bind(tail_);
        ssaKeptRestore();
        a_.aluI(0, RSP, spill_);
        a_.bind(tailBase_);
        a_.cmpI(RAX, std::int32_t(kStepJump));
        a_.jcc(CE, dispatch);
        a_.leave(RBX, R13, 8);
        a_.ret();
        a_.bind(dispatch);
        a_.mov(RDI, R12);
        a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitTarget));
        a_.jmp(RAX);
        a_.bind(exit_);
        ssaKeptRestore();
    a_.leave(RBX, R13, 8 + spill_);
        a_.ret();
        return;
    }
    if (sites_) {
        if (tail_.waited()) {
            a_.bind(tail_);
            a_.jmpSite(unsigned(Site::Tail));
        }
        if (exit_.waited()) {
            a_.bind(exit_);
            a_.leave(RBX, R13, 8);
            a_.ret();
        }
        return;
    }
    a_.bind(tail_);
    tailCode();
}

/// What a frame does after an instruction the interpreter ran did not go on here: rax has where it goes on, or what it returns.
void Baseline::tailCode()
{
    a_.cmpI(RAX, std::int32_t(kStepJump));
    a_.jcc(CE, dispatch_);
    a_.bind(exit_);
    a_.leave(RBX, R13, 8);
    a_.ret();
    a_.bind(dispatch_);
    a_.mov(RDI, R12);
    a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitTarget));
    a_.jmp(RAX);
}

void Baseline::emit(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    static const char* const off = std::getenv("JT_OFF");
    if (off) {
        if (std::strstr(off, opName(in.opcode()))) {
            emitStep(i);
            return;
        }
    }
    if (sites_ && shortSite(i, in))
        return;
    switch (in.opcode()) {
    case Op::Nop:
        return;
    case Op::Mov:
        if (sites_) {
            operands(in.b);
            result(in.a);
            return;
        }
        a_.mov(RAX, R(in.b));
        writeCounting(in.a);
        return;
    case Op::LoadK: {
        const JSValue k = code_->consts[in.kIndex()];
        a_.movImm(RAX, k.bits);
        write(in.a, RAX);
        makes(in.a);
        return;
    }
    case Op::LoadInt:
        a_.movImm(RAX, kNumberTag | std::uint32_t(std::int32_t(in.imm())));
        write(in.a, RAX);
        makes(in.a);
        return;
    case Op::LoadUndef:
    case Op::LoadNull:
    case Op::LoadTrue:
    case Op::LoadFalse:
    case Op::LoadHole:
    case Op::LoadUninit: {
        const std::uint64_t v = in.opcode() == Op::LoadUndef ? kUndefined : in.opcode() == Op::LoadNull ? kNull
                                : in.opcode() == Op::LoadTrue ? kTrue : in.opcode() == Op::LoadFalse ? kFalse
                                : in.opcode() == Op::LoadHole ? kHole : kUninit;
        a_.movImm(RAX, v);
        write(in.a, RAX);
        return;
    }
    case Op::In: {
        Label& bad = slow(i, &helperThunk<jitIn>);
        if (!megaTable()) {
            a_.jmp(bad);
            return;
        }
        // `key in o`: what the table says a read of it finds.
        Label absent, done;
        a_.mov(RCX, R(in.b));
        a_.mov(RAX, R(in.c));
        needObject(RAX, bad);
        megaFind(bad);
        a_.movImm(RAX, kTrue);
        a_.sub(RDX, RDI);
        a_.shiftI(4, RDX, 2);
        a_.add(RDX, RDI);
        a_.cmpI32(mem(RDX, kMegaEntries + kMegaIndex), std::int32_t(VM::kMegaAbsent));
        a_.jcc(CNE, done);
        a_.movImm(RAX, kFalse);
        a_.bind(done);
        write(in.a, RAX);
        return;
    }
    case Op::ToString: {
        // A number stays one (its `StrCat` writes the digits) and a string is itself: only anything else calls out.
        Label& other = slow(i, &helperThunk<jitToString>);
        Label number, done;
        a_.mov(RAX, R(in.b));
        a_.test(RAX, R14);
        a_.jcc(CNE, number);
        needString(RAX, other);
        writeCounting(in.a);
        a_.jmp(done);
        a_.bind(number);
        write(in.a, RAX);
        a_.bind(done);
        return;
    }
    case Op::ToConcat: {
        // A string already, most often, or a number: nothing to do when it stays in its register.
        if (in.a != in.b) {
            helperOp(i, &helperThunk<jitToConcat>);
            return;
        }
        Label& other = slow(i, &helperThunk<jitToConcat>);
        Label done;
        a_.mov(RAX, R(in.b));
        a_.test(RAX, R14);
        a_.jcc(CNE, done);
        needString(RAX, other);
        a_.bind(done);
        return;
    }
    case Op::StrCat: {
        // (The optimizer has operands in registers that only a call the long way puts in the frame.)
        if (in.c > kMostRope || !ropeStubs(vm_)[in.c]) {
            helperOp(i, &helperThunk<jitStrCat>);
            return;
        }
        Label& other = slow(i, &helperThunk<jitStrCat>);
        if (!look_) {
            if (code_->elemProf.empty())
                code_->elemProf.assign(code_->code.size(), 0);
            vm_.siteHeap = vm_.ctx.traced;
            vm_.siteContext = &vm_.ctx;
        }
        a_.lea(RSI, R(in.b));
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->elemProf[i]));
        a_.movImm(R8, *wordsAt(i));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(ropeStubs(vm_)[in.c]));
        a_.callReg(RAX);
        Label after;
        a_.bind(after);  // (what the assembler knew of the registers the routine uses is gone)
        a_.test(RAX, RAX);
        a_.jcc(CE, other);
        write(in.a, RAX);
        return;
    }
    case Op::AppendAll: {
#if defined(__aarch64__)
        if (void* const stub = appendAllStub(vm_)) {
            Label& other = slow(i, &helperThunk<jitAppendAll>);
            if (!look_) {
                vm_.siteHeap = vm_.ctx.traced;
                vm_.siteContext = &vm_.ctx;
            }
            a_.mov(RAX, R(in.a));
            needString(RAX, other);
            a_.lea(RSI, R(in.b));
            a_.movImm(RDX, in.c);
            a_.movImm(R9, reinterpret_cast<std::uint64_t>(stub));
            a_.callReg(R9);
            Label after;
            a_.bind(after);  // (what the assembler knew of the registers the routine uses is gone)
            a_.test(RAX, RAX);
            a_.jcc(CE, other);
            write(in.a, RAX);
            return;
        }
#endif
        helperOp(i, &helperThunk<jitAppendAll>);
        return;
    }
    case Op::ToNumber: helperOp(i, &helperThunk<jitToNumber>); return;
    case Op::Exp: {
        Label& bad = slow(i, &helperThunk<jitArith>);
        Label general, power, done;
        if (bigCall(i, in, bad, done))
            return;
        a_.mov(RAX, R(in.b));
        a_.mov(RCX, R(in.c));
        needNumber(RAX, bad);
        needNumber(RCX, bad);
        loadNumber(0, RAX, RDX);
        a_.lea(RDX, mem(R14, 2));
        a_.cmp(RCX, RDX);
        a_.jcc(CNE, general);
        a_.mulsd(0, 0);
        a_.jmp(power);
        a_.bind(general);
        loadNumber(1, RCX, RDX);
        a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitPower));
        a_.bind(power);
        boxNumber0();
        write(in.a, RAX, in.a == in.b || in.a == in.c);
        a_.bind(done);
        return;
    }
    case Op::CopyBox: {
        // A loop's fresh binding: a box made here with the value of the one in the register, which it takes the place of.
        CellHeader h{};
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Box));
        allocCellHere(sizeof(Box), h, slow(i, &helperThunk<jitCopyBox>), false);
        a_.mov(RCX, R(in.a));
        a_.mov(RCX, mem(RCX, std::int32_t(offsetof(Box, value))));
        a_.mov(mem(RAX, std::int32_t(offsetof(Box, value))), RCX);
        write(in.a, RAX);
        return;
    }
    case Op::PromiseNew: promiseNew(i, in); return;
    case Op::PromiseSettle: {
        // Resolving a promise no function has settled and nothing waits on with what is not an object (no `then` to
        // look for): fulfilled here. Anything else the runtime's way.
        if (in.c != 0) {
            helperOp(i, &helperThunk<jitPromiseSettle>);
            return;
        }
        Label& bad = slow(i, &helperThunk<jitPromiseSettle>);
        Label plain, done;
        a_.mov(RAX, R(in.a));
        a_.mov(RCX, R(in.b));
        a_.test(RCX, R15);
        a_.jcc(CNE, plain);
        a_.cmpI8(mem(RCX, kHdrKind), kObjectKind);
        a_.jcc(CE, bad);
        a_.bind(plain);
        static_assert(offsetof(CellHeader, own16) == offsetof(CellHeader, gc) + 2 && offsetof(CellHeader, own8) == offsetof(CellHeader, gc) + 1, "one word");
        const std::int32_t word = std::int32_t(offsetof(CellHeader, gc));
        a_.mov32(RDX, mem(RAX, word));
        a_.aluI32(7, RDX, 0x10000);
        a_.jcc(CAE, done);
        a_.testI8(mem(RAX, std::int32_t(offsetof(CellHeader, own8))), JSPromise::kReaction);
        a_.jcc(CNE, bad);
        a_.aluI32(1, RDX, 0x10000 | std::int32_t(JSPromise::Fulfilled) << 8);
        a_.mov(mem(RAX, std::int32_t(offsetof(JSPromise, first))), RCX);
        a_.mov32(mem(RAX, word), RDX);
        a_.bind(done);
        return;
    }
    case Op::RestSlice: helperOp(i, &helperThunk<jitRestSlice>); return;
    case Op::SpreadObj: helperOp(i, &helperThunk<jitSpreadObj>); return;
    case Op::SpreadArr: helperOp(i, &helperThunk<jitSpreadArr>); return;
    case Op::IterRest: helperOrStep(i, &helperThunk<jitIterRest>); return;
    case Op::InitElem: helperOp(i, &helperThunk<jitInitElem>); return;
    case Op::ToKey: helperOp(i, &helperThunk<jitToKey>); return;
    case Op::SetFnName: helperOp(i, &helperThunk<jitSetFnName>); return;
    case Op::KeysOf: keysOf(i, in); return;
    case Op::LoadCallee:
        // The frame's function, as a register copy is written (`JNotCallee` compares the same word).
        a_.mov(RAX, mem(R13, kFrameFn));
        writeCounting(in.a);
        return;
    case Op::FnBox:
        a_.mov(RAX, R(in.b));
        a_.mov(RAX, mem(RAX, std::int32_t(sizeof(JSFunction) + 8 * in.c)));
        writeCounting(in.a);
        return;
    case Op::ArgCount:
        a_.mov32(RAX, mem(R13, kFrameArgc));
        a_.or_(RAX, R14);
        writeCounting(in.a);
        return;
    case Op::NewTarget:
        a_.mov(RAX, mem(R13, kFrameNewTarget));
        writeCounting(in.a);
        return;
    case Op::CallSpread: case Op::NewSpread: callSpread(i, in); return;
    case Op::RestList: helperOp(i, &helperThunk<jitRestList>); return;
    case Op::ForInHas: {
        // The object's shape as `KeysOf` found it: it has every key still. Else the runtime looks (`jitForInHas`).
        const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
        Label fall;
        a_.mov(RCX, R(in.b + 1u));
        a_.cmpI(RCX, std::int32_t(kUndefined));
        Label look;
        a_.jcc(CE, look);
        a_.mov(RAX, R(in.b));
        a_.mov32(RDX, mem(RAX, 0));
        a_.mov(RAX, RDX);
        a_.or_(RAX, R14);
        a_.cmp(RAX, RCX);
        a_.jcc(CE, fall);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&vm_.chainMark));
        a_.mov(RAX, mem(RAX, 0));
        a_.or_(RAX, RDX);
        a_.cmp(RAX, RCX);
        a_.jcc(CE, fall);
        a_.bind(look);
        a_.mov(RDI, R12);
        a_.movImm(RSI, i);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&helperThunk<jitForInHas>));
        a_.callC(RAX);
        Label stay;
        a_.aluI32(7, RAX, 1);
        a_.jcc(CE, stay);
        a_.aluI32(7, RAX, 2);
        a_.jcc(CNE, exception(i));
        go(i, target);
        a_.bind(stay);
        a_.bind(fall);
        return;
    }
    case Op::AwaitVal:
        a_.mov(RAX, R(in.b));
        awaitedValue(RAX);
        writeCounting(in.a);
        return;
    case Op::AsyncRet: case Op::AsyncFail: helperOrStep(i, &helperThunk<jitAsyncEnd>); return;
    case Op::GenNew: genNew(i, in); return;
    case Op::AsyncStop: helperOrStep(i, &helperThunk<jitStartStopped>); return;
    case Op::AsyncEnter: {
        Label on;
        asyncEntered(on);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitAsyncEnter));
        a_.callC(RAX);
        a_.bind(on);
        return;
    }
    case Op::AsyncLeave: asyncLeft(); return;
    case Op::IterPair: {
        if (!tableLayout().ok) {
            helperOrStep(i, &helperThunk<jitIterPair>);
            return;
        }
        // Along a Map: in line.
        Label& bad = slow(i, &helperThunk<jitIterPair>);
        Label end, over, native, done;
        const TableLayout T = tableLayout();
        a_.mov(RCX, R(in.b + 1u));
        needInt(RCX, iterStubs().pair ? native : bad);
        a_.mov(RSI, R(in.b));
        tableWalkStep(end, bad);
        a_.mov(R(in.b + 1u), RCX);
        a_.mov(RAX, mem(RDX, T.value));
        write(in.a + 1u, RAX);
        a_.mov(RAX, mem(RDX, T.key));
        write(in.a, RAX);
        a_.jmp(done);
        if (iterStubs().pair) {
            a_.bind(native);
            a_.mov(RSI, R(in.b));
            nativeStep(iterStubs().pair, bad, over);
            a_.mov(RDX, RAX);
            write(in.a + 1u, RCX);
            write(in.a, RDX);
            a_.jmp(done);
        }
        a_.bind(end);
        a_.movImm(RAX, kUndefined);
        a_.mov(R(in.b + 1u), RAX);
        a_.bind(over);
        a_.movImm(RAX, kUndefined);
        write(in.a + 1u, RAX);
        a_.movImm(RAX, kHole);
        write(in.a, RAX);
        a_.bind(done);
        return;
    }
    case Op::IterNext: {
        // Along an array (its state is an index): in line.
        Label& bad = slow(i, &helperThunk<jitIterNext>);
        Label end, done, gen;
        a_.mov(RCX, R(in.b + 1u));
        needInt(RCX, gen);
        a_.mov(RSI, R(in.b));
        needObject(RSI, bad);
        Label set, ended;
        needBoxedArray(RSI, tableLayout().ok ? set : bad);
        a_.mov32(RCX, RCX);
        a_.alu32(7, RCX, mem(RSI, kArrayLength));
        a_.jcc(CAE, end);
        a_.mov(RDX, mem(RSI, kArrayElems));
        a_.mov(RAX, mem(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, bad);  // a hole is read through the prototypes (`jitIterNext`)
        a_.aluI32(0, RCX, 1);
        a_.or_(RCX, R14);
        a_.mov(R(in.b + 1u), RCX);
        write(in.a, RAX);
        a_.jmp(done);
        a_.bind(end);
        if (in.c) {
            a_.movImm(RAX, JSValue::int32(kIterEnded).bits);
            a_.mov(R(in.b + 1u), RAX);
        }
        a_.movImm(RAX, in.c ? kUndefined : kHole);
        write(in.a, RAX);
        a_.jmp(done);
        a_.bind(set);
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Set));
        a_.jcc(CNE, bad);
        noteTable(i);
        tableWalkStep(ended, bad);
        a_.mov(R(in.b + 1u), RCX);
        a_.mov(RAX, mem(RDX, tableLayout().key));
        write(in.a, RAX);
        a_.jmp(done);
        a_.bind(ended);
        a_.movImm(RAX, kUndefined);
        a_.mov(R(in.b + 1u), RAX);
        a_.movImm(RAX, in.c ? kUndefined : kHole);
        write(in.a, RAX);
        a_.jmp(done);
        a_.bind(gen);
        Label notGen, notNative;
        if (iterStubs().value && i < code_->prof.size()) {
            // (The first step is the runtime's, which notes what the place walks.)
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
            a_.testI8(mem(RAX, 0), opt::kProfFailed);
            a_.jcc(CE, notNative);
            a_.mov(RSI, R(in.b));
            needObject(RSI, notNative);
            a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Iterator));
            a_.jcc(CNE, notNative);
            nativeStep(iterStubs().value, bad, ended);
            write(in.a, RAX);
            a_.jmp(done);
        }
        a_.bind(notNative);
        genStep(i, in, notGen, done);
        a_.bind(notGen);
        a_.jmp(bad);
        a_.bind(done);
        return;
    }
    case Op::GenAt: case Op::GenGet: case Op::GenPut: case Op::GenRun: case Op::GenStop: case Op::GenRaw: case Op::GenEnd: case Op::GenFn:
        genOp(i, in);
        return;
    case Op::GenStep: {
        Label other, done;
        genStep(i, in, other, done);
        a_.bind(other);
        helperOrStep(i, &helperThunk<jitGenStep>);
        a_.bind(done);
        return;
    }
    case Op::AsyncGenNext: {
        Label other, done;
        genStep(i, in, other, done);
        a_.bind(other);
        helperOrStep(i, &helperThunk<jitAsyncGenNext>);
        a_.bind(done);
        return;
    }
    case Op::DelegateCall: {
        Label other, done;
        a_.mov(RAX, R(in.c + 1u));
        a_.movImm(RCX, JSValue::int32(0).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, other);
        genStep(i, in, other, done);
        a_.bind(other);
        helperOrStep(i, &helperThunk<jitDelegateCall>);
        a_.bind(done);
        return;
    }
    case Op::DelegateCallAsync: helperOrStep(i, &helperThunk<jitDelegateCall>); return;
    case Op::DelegateDone: helperOrStep(i, &helperThunk<jitDelegateDone>); return;
    case Op::IterBegin: helperOrStep(i, &helperThunk<jitIterBegin>); return;
    case Op::GetIteratorObj: {
        Label done, gen;
        generatorIterates(in, gen);
        helperOrStep(i, &helperThunk<jitGetIteratorObj>);
        a_.jmp(done);
        a_.bind(gen);
        noteElem(i, elemprof::kGenIter, RAX);
        a_.bind(done);
        return;
    }
    case Op::IterInit: {
        // Of a plain array that iterates as arrays do.
        const std::uint64_t* const seen = wordsAt(i);
        if (!seen[0]) {
            helperOrStep(i, &helperThunk<jitIterInit>);
            return;
        }
        Label bad, done;
        a_.mov(RAX, R(in.b));
        needObject(RAX, bad);
        Label values;
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CE, values);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CNE, bad);
        if (i < code_->prof.size()) {
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
            a_.orI8(mem(RDX, 0), 1);  // (as `noteWalk` has it)
        }
        a_.bind(values);
        a_.cmpI32(mem(RAX, 0), std::int32_t(seen[0]));
        a_.jcc(CNE, bad);
        // `Array.prototype` and the prototype of its iterators: valid, and the method as made.
        for (const std::uint64_t* w = seen + 1; w != seen + 7; w += 3) {
            hold(reinterpret_cast<ValidityCell*>(w[0]));
            a_.movImm(RCX, w[0]);
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, bad);
            a_.movImm(RCX, w[1]);
            a_.movImm(RDX, w[2]);
            a_.cmp(RDX, mem(RCX, 0));
            a_.jcc(CNE, bad);
        }
        write(in.a, RAX);  // (letting go of an old value keeps no register)
        a_.mov(RCX, R14);  // the int32 zero
        write(in.a + 1u, RCX);
        a_.jmp(done);
        a_.bind(bad);
        if (i < code_->prof.size() && (profAt(i) & opt::kProfFailed)) {
            Label other;
            if (tableLayout().ok && i < code_->elemProf.size() && (elemProfAt(i) & elemprof::kTableIter)) {
                a_.mov(RSI, R(in.b));
                needObject(RSI, other);
                tableWalkStart(other);
                write(in.a, RSI);
                write(in.a + 1u, RCX);
                a_.jmp(done);
            }
            a_.bind(other);
            generatorIterates(in, done);
        }
        helperOrStep(i, &helperThunk<jitIterInit>);
        a_.bind(done);
        return;
    }
    case Op::NewRegExp: case Op::SharedRegExp: {
        const HelperFn helper = in.opcode() == Op::NewRegExp ? &helperThunk<jitNewRegExp> : &helperThunk<jitSharedRegExp>;
        const std::uint64_t literal = wordsAt(i)[0], taker = wordsAt(i)[1];
        if (!literal) {
            helperOp(i, helper);
            return;
        }
        // The one RegExp of the literal's site, while it is there and `RegExp.prototype` is as made (`bi::sharedRegExpLiteral`,
        // `bi::argRegExpLiteral`).
        Label& other = slow(i, helper);
        if (in.opcode() == Op::NewRegExp) {
            a_.mov(RAX, R(in.a - 2u));
            a_.movImm(RCX, taker);
            a_.cmp(RAX, RCX);
            a_.jcc(CNE, other);
            a_.mov(RAX, R(in.a - 1u));
            needString(RAX, other);
        }
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&vm_.regexpEpoch));
        a_.mov32(RAX, mem(RCX, 0));
        a_.alu32(7, RAX, mem(R12, kVmGlobalEpoch));
        a_.jcc(CNE, other);
        const JSValue pattern = code_->consts[in.b], flags = code_->consts[in.c];
        a_.movImm(RDX, literal);
        a_.movImm(RAX, pattern.bits);
        a_.cmp(RAX, mem(RDX, std::int32_t(offsetof(VM::RegExpLiteral, pattern))));
        a_.jcc(CNE, other);
        a_.movImm(RAX, flags.bits);
        a_.cmp(RAX, mem(RDX, std::int32_t(offsetof(VM::RegExpLiteral, flags))));
        a_.jcc(CNE, other);
        a_.mov(RAX, mem(RDX, std::int32_t(offsetof(VM::RegExpLiteral, shared))));
        a_.test(RAX, RAX);
        a_.jcc(CE, other);
        write(in.a, RAX);
        return;
    }
    case Op::EnvHas: helperOp(i, &helperThunk<jitEnvHas>); return;
    case Op::ArgMap: helperOp(i, &helperThunk<jitArgMap>); return;
    case Op::ArgLoad: helperOp(i, &helperThunk<jitArgLoad>); return;
    case Op::ArgStore: helperOp(i, &helperThunk<jitArgStore>); return;
    case Op::NewClass: helperOp(i, &helperThunk<jitNewClass>); return;
    case Op::DefMethod: case Op::DefGetter: case Op::DefSetter: helperOp(i, &helperThunk<jitDefMember>); return;
    case Op::DefPrivMethod: case Op::DefPrivGetter: case Op::DefPrivSetter:
        helperOp(i, &helperThunk<jitDefPrivMethod>);
        return;
    case Op::IterClose: {
        Label done;
        a_.mov(RAX, R(in.a + 1u));
        a_.test(RAX, R15);
        Label open;
        a_.jcc(CE, open);
        a_.mov(RSI, R(in.a));
        ifTable(RAX, RSI, open);
        a_.jmp(done);  // along an array, or at its end
        a_.bind(open);
        helperOrStep(i, &helperThunk<jitIterClose>);
        a_.bind(done);
        return;
    }
    case Op::CheckObject:
        a_.mov(RAX, R(in.a));
        needObject(RAX, slow(i));
        return;
    case Op::CheckInit: case Op::CheckBound: case Op::CheckUnbound: {
        // A compare; the interpreter throws, from the step the out-of-line path runs.
        Label& bad = slow(i);
        a_.mov(RAX, R(in.a));
        a_.movImm(RCX, in.opcode() == Op::CheckInit ? kUninit : kTrue);
        a_.cmp(RAX, RCX);
        a_.jcc(in.opcode() == Op::CheckBound ? CNE : CE, bad);
        return;
    }
    case Op::Yield: case Op::Await: case Op::YieldDelegate:
        if (in.opcode() != Op::Await)
            yieldInLine(i, in);
        a_.mov(RDI, R12);
        a_.movImm(RSI, i);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitSuspend));
        a_.callC(RAX);
        if (in.opcode() == Op::Await) {
            // `kStepFall`: the value is in its register already, and the frame goes on.
            Label on;
            a_.movImm(RCX, kStepFall);
            a_.cmp(RAX, RCX);
            a_.jcc(CE, on);
            a_.jmp(tail_);
            a_.bind(on);
            const auto at = std::lower_bound(resumeIndex_.begin(), resumeIndex_.end(), i + 1);
            if (at != resumeIndex_.end() && *at == i + 1)
                a_.jmp(resumeStubs_[std::size_t(at - resumeIndex_.begin())]);
            return;
        }
        a_.jmp(tail_);
        return;
    case Op::Neg: case Op::BitNot: {
        Label& bad = slow(i, &helperThunk<jitUnary>);
        Label done;
        if (bigCall(i, in, bad, done))
            return;
        a_.mov(RAX, R(in.b));
        if (in.opcode() == Op::BitNot) {
            int32From(RAX, RAX, bad);
            a_.not32(RAX);
            a_.or_(RAX, R14);
            write(in.a, RAX, in.a == in.b);
            return;
        }
        Label dbl;
        a_.cmp(RAX, R14);
        a_.jcc(CB, dbl);
        a_.test32(RAX, RAX);
        a_.jcc(CE, bad);
        a_.aluI32(7, RAX, INT32_MIN);
        a_.jcc(CE, bad);
        a_.neg32(RAX);
        a_.or_(RAX, R14);
        write(in.a, RAX, in.a == in.b);
        a_.jmp(done);
        a_.bind(dbl);
        a_.test(RAX, R14);
        a_.jcc(CE, bad);
        loadNumber(1, RAX, RDX);
        a_.movImm(RDX, std::uint64_t(1) << 63);
        a_.movqToX(0, RDX);
        a_.xorps(0, 1);
        boxDouble0();
        write(in.a, RAX, in.a == in.b);
        if (!ssa_ && !graph_ && i < code_->prof.size() && !(profAt(i) & 2)) {
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
            a_.orI8(mem(RDX, 0), 2);  // (as `Site::Arith` notes it)
        }
        a_.bind(done);
        return;
    }
    case Op::Mod: {
        // Two int32s, the first not below zero (its remainder may be -0) and the second above.
        Label& bad = slow(i, &helperThunk<jitArith>);
        Label general, done;
        if (bigCall(i, in, bad, done))
            return;
        a_.mov(RAX, R(in.b));
        a_.mov(RCX, R(in.c));
        needInts(RAX, RCX, general);
        a_.test32(RAX, RAX);
        a_.jcc(CS, general);
        a_.aluI32(7, RCX, 0);
        a_.jcc(CLE, general);
        a_.mov32(RAX, RAX);
        a_.cdq();
        a_.idiv32(RCX);
        a_.mov32(RAX, RDX);
        a_.or_(RAX, R14);
        write(in.a, RAX, in.a == in.b || in.a == in.c);
        a_.jmp(done);
        a_.bind(general);
        needNumber(RAX, bad);
        needNumber(RCX, bad);
        loadNumber(0, RAX, RDX);
        loadNumber(1, RCX, RDX);
        if (Asm::kModInline) {
            a_.modsd(bad);
        } else {
            a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitMod));
        }
        boxNumber0();
        write(in.a, RAX, in.a == in.b || in.a == in.c);
        a_.bind(done);
        return;
    }
    case Op::Append: append(i, in); return;
    case Op::Unshare: {
        Label done;
        a_.mov(RAX, R(in.a));
        needString(RAX, done);
        a_.testI8(mem(RAX, kStrBits), StringCell::kSole);
        a_.jcc(CE, done);
        a_.andI8(mem(RAX, kStrBits), std::uint8_t(~StringCell::kSole));
        a_.cmpI32(mem(RAX, std::int32_t(offsetof(StringCell, cellBytes))), std::int32_t(StringCell::Bytes::kNoShape | TraceHeap::kMaxSmall));
        a_.jcc(CA, slow(i, &helperThunk<jitBinary>));
        a_.bind(done);
        return;
    }
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::BitAnd: case Op::BitOr: case Op::BitXor:
    case Op::Shl: case Op::Shr: case Op::UShr:
        arith(i, in);
        return;
    case Op::AddI: case Op::SubI: case Op::MulI: case Op::ModI: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI:
    case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::Inc: case Op::Dec:
        arithImm(i, in);
        return;
    case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe:
        compare(i, in);
        return;
    case Op::Jmp: case Op::JTrue: case Op::JFalse: case Op::JNullish: case Op::JNotNullish: case Op::JUndefined:
    case Op::JNotUndefined: case Op::JHole: case Op::JNotCallee: case Op::JNotCode: case Op::JNotArrayIter: case Op::JNotRest: case Op::JNotScriptFn: case Op::JNotPlainIter: case Op::JNotPromise: case Op::JNotBuiltin: case Op::JNotArgs: case Op::JNotGetter: case Op::JNotSetter: case Op::JNotGen: case Op::JNotPairs: case Op::JNotAwaited:
    case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe: case Op::JNotGt:
    case Op::JNotGe: case Op::JStrictNe: case Op::JStrictEq: case Op::JEq: case Op::JNe:
    case Op::JLtI: case Op::JLeI: case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI:
    case Op::JNotGeI: case Op::JStrictNeI: case Op::JStrictEqI:
        jumps(i, in);
        return;
    case Op::GetBox:
        a_.mov(RAX, R(in.b));
        a_.mov(RAX, mem(RAX, kBoxValue));
        writeCounting(in.a);
        makes(in.a);
        return;
    case Op::ToNumeric: {
        // A number and a BigInt are themselves; anything else converts in the interpreter.
        Label& bad = slow(i);
        Label numeric;
        a_.mov(RAX, R(in.b));
        a_.cmp(RAX, RBP);
        a_.jcc(CAE, numeric);
        a_.test(RAX, R15);
        a_.jcc(CNE, bad);
        a_.cmpI8(mem(RAX, 7), 0);
        a_.jcc(CNE, bad);
        a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::BigInt));
        a_.jcc(CNE, bad);
        if (i < code_->prof.size()) {
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
            a_.orI8(mem(RDX, 0), std::uint8_t(8 | kProfBig));
        }
        a_.bind(numeric);
        write(in.a, RAX, false);
        return;
    }
    case Op::Not: {
        Label yes, no, done;
        a_.mov(RAX, R(in.b));
        truth(RAX, yes, no);
        a_.bind(yes);
        a_.movImm(RAX, kFalse);
        write(in.a, RAX, false);
        a_.jmp(done);
        a_.bind(no);
        a_.movImm(RAX, kTrue);
        write(in.a, RAX, false);
        a_.bind(done);
        return;
    }
    case Op::TypeOf:
        typeOf(i, in);
        return;
    case Op::InstanceOf:
        instanceOfOp(i, in);
        return;
    case Op::FieldInit: {
        // The class's field initialiser, a function in the `Rare` of the function running; else undefined.
        Label none, done;
        a_.mov(RAX, mem(R13, kFrameFn));
        a_.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
        a_.jcc(CE, none);
        a_.mov(RAX, mem(RAX, kObjSlots));
        a_.mov(RAX, mem(RAX, -16));
        a_.mov(RAX, mem(RAX, kRareFieldInit));
        a_.test(RAX, R15);
        a_.jcc(CNE, none);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CNE, none);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, none);
        writeCounting(in.a);
        a_.jmp(done);
        a_.bind(none);
        a_.movImm(RAX, kUndefined);
        writeCounting(in.a);
        a_.bind(done);
        return;
    }
    case Op::InitFields: {
        // A class whose constructor this is with no field initialiser (a `Rare` whose `fieldInit` is no function):
        // nothing to do. One with fields runs them in the interpreter.
        Label& bad = slow(i);
        Label done;
        a_.mov(RAX, mem(R13, kFrameFn));
        a_.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
        a_.jcc(CE, done);
        a_.mov(RAX, mem(RAX, kObjSlots));
        a_.mov(RAX, mem(RAX, -16));
        a_.mov(RAX, mem(RAX, kRareFieldInit));
        a_.test(RAX, R15);
        a_.jcc(CNE, done);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CNE, done);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CE, bad);
        a_.bind(done);
        return;
    }
    case Op::PutBox:
        a_.mov(RAX, R(in.a));
        boxWrite(RAX);
        a_.mov(RCX, R(in.b));
        storeBox();
        return;
    case Op::GetUpval:
        a_.mov(RAX, mem(R13, kFrameFn));
        a_.mov(RAX, mem(RAX, kFnUpvals + std::int32_t(8 * in.b)));
        a_.mov(RAX, mem(RAX, kBoxValue));
        writeCounting(in.a);
        makes(in.a);
        return;
    case Op::PutUpval:
        a_.mov(RAX, mem(R13, kFrameFn));
        a_.mov(RAX, mem(RAX, kFnUpvals + std::int32_t(8 * in.a)));
        boxWrite(RAX);
        a_.mov(RCX, R(in.b));
        storeBox();
        return;
    case Op::GetProp:
        getProp(i, in);
        return;
    case Op::PutProp:
        putProp(i, in);
        return;
    case Op::GetElem:
        getElem(i, in);
        return;
    case Op::GetSuperProp:
        getSuperProp(i, in);
        return;
    case Op::PutElem:
        putElem(i, in);
        return;
    case Op::Ret:
        ret(i, in);
        return;
    case Op::Call:
    case Op::New:
    case Op::SuperCall:
        call(i, in);
        return;
    case Op::GetSuperCtor: {
        // The prototype of the running function, a class constructor's parent: the shape of the one function of this code
        // says which (a shape names its prototype), so a function of that shape has that parent. The code holds it.
        const JSFunction* only = code_->made == 1 && code_->only && code_->only->code == code_ ? code_->only : nullptr;
        JSObject* parent = only ? only->proto(vm_) : nullptr;
        if (!parent || !isFunction(toJSValue(parent)) || !constructorFunction(static_cast<JSFunction*>(parent))) {
            helperOp(i, &helperThunk<jitGetSuperCtor>);
            return;
        }
        Label& other = slow(i, &helperThunk<jitGetSuperCtor>);
        holdValue(toJSValue(parent));
        a_.mov(RAX, mem(R13, kFrameFn));
        a_.cmpI32(mem(RAX, 0), std::int32_t(only->h.shape));
        a_.jcc(CNE, other);
        a_.movImm(RAX, toJSValue(parent).bits);
        write(in.a, RAX);
        return;
    }
    case Op::GetSuperCtorOf: helperOp(i, &helperThunk<jitGetSuperCtor>); return;
    case Op::SetNewTarget:
        a_.mov(RCX, R(in.a));
        a_.mov(mem(R13, kFrameNewTarget), RCX);
        return;
    case Op::FreshThisIfBound: {
        // Nothing unless the flag is true: none at all when it was set to something else in this block before.
        if (notTrueBefore(i, in.b))
            return;
        Label& fresh = slow(i, &helperThunk<jitFreshThisIfBound>);
        a_.movImm(RAX, kTrue);
        a_.cmp(RAX, R(in.b));
        a_.jcc(CE, fresh);
        return;
    }
    case Op::NewThis: helperOp(i, &helperThunk<jitNewThis>); return;
    case Op::ProxyPart: helperOp(i, &helperThunk<jitProxyPart>); return;
    case Op::DelProp: case Op::DelElem: helperOp(i, &helperThunk<jitDelete>); return;
    case Op::ReflectRead:
        a_.movImm(RAX, kHole);
        write(in.a, RAX);
        return;
    case Op::TrapResult: helperOp(i, &helperThunk<jitTrapResult>); return;
    case Op::CheckDerivedRet: {
        // An object result, or none with `super()` called: all that is looked at in line.
        Label& bad = slow(i);
        Label ok, notObject;
        a_.mov(RAX, R(in.a));
        needObject(RAX, notObject);
        a_.jmp(ok);
        a_.bind(notObject);
        a_.cmpI(RAX, std::int32_t(kUndefined));
        a_.jcc(CNE, bad);
        a_.mov(RAX, R(in.b));
        a_.cmpI(RAX, std::int32_t(kTrue));
        a_.jcc(CNE, bad);
        a_.bind(ok);
        return;
    }
    case Op::GetGlobal:
    case Op::GetGlobalOrUndef:
        getGlobal(i, in);
        return;
    case Op::PutGlobal:
        putGlobal(i, in);
        return;
    case Op::InitProp:
        initProp(i, in);
        return;
    case Op::DefPrivate:
        defPrivate(i, in);
        return;
    case Op::Closure: {
        const std::uint64_t* const child = wordsAt(i);
        const std::uint32_t n = std::uint32_t(*child >> 1);
        const std::size_t bytes = JSFunction::bytesFor(n);
        if (!*child) {
            helperOp(i, &helperThunk<jitClosure>);
            return;
        }
        // (The first two functions of the code are counted by the runtime.)
        Label& first = slow(i, &helperThunk<jitClosure>);
        // The block's copy with its calls run in place, when it has one by now (as `VM::newFunction` takes it).
        auto childOrCopy = [&] {
            // Read from the block's list: a whole block takes a stub's place there (`VM::fullCode`).
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&code_->children[in.b]));
            a_.mov(RCX, mem(RCX, 0));
            Label last, more;
            a_.bind(more);
            a_.mov(RDX, mem(RCX, kCbMergedCopy));
            a_.test(RDX, RDX);
            Label copy;
            a_.jcc(CNE, copy);
            a_.mov(RDX, mem(RCX, kCbSelfInlined));
            a_.test(RDX, RDX);
            a_.jcc(CE, last);
            a_.bind(copy);
            a_.mov(RCX, RDX);
            a_.jmp(more);
            a_.bind(last);
        };
        childOrCopy();
        a_.cmpI8(mem(RCX, kCbMade), 2);
        a_.jcc(CNE, first);
        CellHeader h{};
        h.shape = std::uint32_t(child[1]);
        h.cls = std::uint8_t(ObjClass::Function);
        h.own16 = std::uint16_t(n);
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
        allocCellHere(bytes, h, slow(i, &helperThunk<jitClosure>), false);
        a_.mov(mem(RAX, kObjSlots), 0);
        childOrCopy();
        a_.mov(mem(RAX, kFnCode), RCX);
        a_.movImm(RCX, child[2]);
        static_assert(offsetof(JSFunction, root) == offsetof(JSFunction, flags) + 4, "written together");
        a_.mov(mem(RAX, kFnFlags), RCX);
        bool outer = false;
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::uint32_t index = std::uint32_t(child[3 + k]);
            if (child[3 + k] >> 32) {
                a_.mov(RCX, R(index + closureBase(in)));
            } else {
                if (!outer)
                    a_.mov(RDX, closureFn(in) >= 0 ? R(unsigned(closureFn(in))) : mem(R13, kFrameFn));
                outer = true;
                a_.mov(RCX, mem(RDX, std::int32_t(sizeof(JSFunction) + 8 * index)));
            }
            a_.mov(mem(RAX, std::int32_t(sizeof(JSFunction) + 8 * k)), RCX);
        }
        write(in.a, RAX);
        return;
    }
    case Op::NewBox: {
        CellHeader h{};
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Box));
        allocCellHere(sizeof(Box), h, slow(i, &helperThunk<jitNewBox>), false);
        a_.mov(RCX, R(in.a));
        a_.mov(mem(RAX, std::int32_t(offsetof(Box, value))), RCX);
        a_.mov(R(in.a), RAX);
        return;
    }
    case Op::NewObject: {
        Label& bad = slow(i, &helperThunk<jitNewObject>);
        if (!allocObject(std::uint32_t(*wordsAt(i)), std::uint8_t(in.b), bad)) {
            a_.jmp(bad);
            return;
        }
        write(in.a, RAX);
        return;
    }
    case Op::NewArray: {
        const std::uint64_t made = wordsAt(i)[1];
        const std::uint32_t places = std::uint32_t(wordsAt(i)[0]), shape = std::uint32_t(made), place = std::uint32_t(made >> 32);
        // A literal of number constants: made with its elements by the runtime.
        if (numberLiteralAt(*code_, i)) {
            helperOp(i, &helperThunk<jitNewArrayFilled>);
            break;
        }
        // A literal of a few elements: the array made here, its elements in place.
        if (in.b > (in.c ? JSArray::kSmall : JSArray::kMostSmall)) {
            helperOp(i, &helperThunk<jitNewArray>);
            break;
        }
        Label& sl = slow(i, &helperThunk<jitNewArray>);
        if (in.c == 2) {
            // A function's `arguments` object, made where the function runs in place (merge_inline.cpp).
            allocArray(sl, ObjClass::Arguments, 0, JSArray::kSmall, shape);
        } else if (in.c && vm_.arrayKinds) {
            // A program's empty array: of the kind that arrays made at this place turned into (`VM::newFreshArray`), else
            // of int32s. The place is asked each time: it may learn after this code is made.
            if (code_->elemProf.empty())
                code_->elemProf.assign(code_->code.size(), 0);
            allocArray(sl, ObjClass::Array, place, places, shape);
            Label made, ints;
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&code_->elemProf[i]));
            a_.testI8(mem(RDX, 0), elemprof::kArray);
            a_.jcc(CNE, made);
            a_.movImm(RCX, std::uint8_t(ObjClass::IntArray));
            a_.testI8(mem(RDX, 0), elemprof::kNumArray);
            a_.jcc(CE, ints);
            a_.movImm(RCX, std::uint8_t(ObjClass::NumArray));
            a_.bind(ints);
            a_.mov8(mem(RAX, kHdrCls), RCX);
            a_.bind(made);
        } else {
            allocArray(sl, ObjClass::Array, place, places, shape);
        }
        write(in.a, RAX);
        break;
    }
        return;
    case Op::ArrayPush: {
        if (numberLiteralPush(*code_, i))
            break;  // (the array was made with it: `jitNewArrayFilled`)
        // An element of a literal, while there is room for it.
        Label& sl = slow(i, &helperThunk<jitArrayPush>);
        Label counted, number;
        a_.mov(RAX, R(in.a));
        a_.mov32(RCX, mem(RAX, kArrayLength));
        a_.alu32(7, RCX, mem(RAX, kArrayCapacity));
        a_.jcc(CAE, sl);
        a_.mov(RDX, R(in.b));
        a_.test(RDX, R14);
        a_.jcc(CNE, number);
        retain(RDX);
        {
            Label stored;
            a_.jmp(stored);
            a_.bind(number);
            packAt(RAX, RCX);
            a_.bind(stored);
        }
        a_.mov(RSI, mem(RAX, kArrayElems));
        a_.mov(mem(RSI, RCX, 8), RDX);
        a_.inc32(mem(RAX, kArrayLength));
        break;
    }
        return;
    default:
        emitStep(i);
        return;
    }
}

/// Whether the result of instruction `i` is read only by a bitwise operator right after it, which takes it modulo 2^32:
/// then an int32 sum or difference that overflows gives that operator what the double would.
bool Baseline::truncatedUse(std::uint32_t i)
{
    return false;
}

/// `s += t` where `s` builds a string: one character to a string that is this register's own and has room, in line.
void Baseline::append(std::uint32_t i, const Ins& in)
{
    Label& bad = slow(i, &helperThunk<jitAppend>);
    a_.mov(RAX, R(in.a));
    needString(RAX, bad);
    a_.testI8(mem(RAX, kStrBits), StringCell::kSole);
    a_.jcc(CE, bad);
    a_.cmpI32(mem(RAX, std::int32_t(detail::kCellCountOffset)), 0);
    a_.jcc(CNE, bad);
    a_.mov(RCX, R(in.b));
    needString(RCX, bad);
    a_.testI8(mem(RCX, kStrBits), StringCell::kOutOfLine);
    a_.jcc(CNE, bad);
    a_.cmpI32(mem(RCX, kStrLength), 1);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RAX, kStrLength));
    a_.lea(RDX, mem(RSI, RSI, 1, kStrChars + 2));
    a_.mov32(RDI, mem(RAX, std::int32_t(offsetof(StringCell, cellBytes))));
    a_.aluI32(4, RDI, std::int32_t(~StringCell::Bytes::kNoShape));
    a_.cmp(RDX, RDI);
    a_.jcc(CA, bad);
    a_.movzx16(RCX, mem(RCX, kStrChars));
    a_.mov16(mem(RAX, RDX, 1, -2), RCX);
    a_.aluI32(0, RSI, 1);
    a_.mov32(mem(RAX, kStrLength), RSI);
    a_.movImm(RCX, 0);
    a_.mov(mem(RAX, std::int32_t(offsetof(StringCell, hash_))), RCX);
}

/// Where BigInts were met: the runtime's entry for the operator, called with the operands (bigint_fast.cpp). It goes to
/// `done` with the result, and on when it had none; true when that is all the code of the instruction.
bool Baseline::bigCall(std::uint32_t i, const Ins& in, Label& bad, Label& done)
{
    const BigEntry entry = !vm_.ctx.options.memoryLimit && i < code_->prof.size() && (profAt(i) & kProfBig) ? bigEntry(in.opcode()) : nullptr;
    if (!entry)
        return false;
    a_.mov(RSI, R(in.b));
    if (in.opcode() != Op::Inc && in.opcode() != Op::Dec && in.opcode() != Op::Neg)
        a_.mov(RDX, R(in.c));
    a_.lea(RCX, R(in.a));
    a_.mov(RDI, R12);
    a_.callAbs(reinterpret_cast<const void*>(entry));
    a_.test32(RAX, RAX);
    if (!(profAt(i) & 3)) {
        a_.jcc(CE, bad);
        a_.bind(done);
        return true;
    }
    a_.jcc(CNE, done);
    return false;
}

void Baseline::arith(std::uint32_t i, const Ins& in)
{
    const Op op = in.opcode();
    const bool wrap = (op == Op::Add || op == Op::Sub) && truncatedUse(i);
    Label& bad = slow(i, &helperThunk<jitArith>);
    Label dbl, done;
    const bool numeric = op == Op::Add || op == Op::Sub || op == Op::Mul;
    const bool bitwise = !numeric && op != Op::Div;
    if (bigCall(i, in, bad, done))
        return;
    a_.mov(RAX, R(in.b));
    a_.mov(RCX, R(in.c));
    if (bitwise) {
        int32From(RAX, RAX, bad);
        int32From(RCX, RCX, bad);
    } else if (op != Op::Div) {
        needInts(RAX, RCX, dbl);
    }
    switch (op) {
    case Op::Add: a_.mov32(RDX, RAX); a_.alu32(0, RDX, RCX); if (!wrap) a_.jcc(CO, dbl); a_.mov32(RAX, RDX); break;
    case Op::Sub: a_.mov32(RDX, RAX); a_.alu32(5, RDX, RCX); if (!wrap) a_.jcc(CO, dbl); a_.mov32(RAX, RDX); break;
    case Op::Mul:
        a_.mov32(RDX, RAX);
        a_.imul32(RDX, RCX);
        a_.jcc(CO, dbl);
        a_.test32(RDX, RDX);  // a zero may be a negative zero: the double path knows
        a_.jcc(CE, dbl);
        a_.mov32(RAX, RDX);
        break;
    case Op::BitAnd: a_.alu32(4, RAX, RCX); break;
    case Op::BitOr: a_.alu32(1, RAX, RCX); break;
    case Op::BitXor: a_.alu32(6, RAX, RCX); break;
    case Op::Shl: a_.shiftCl32(4, RAX); break;
    case Op::Shr: a_.shiftCl32(7, RAX); break;
    case Op::UShr:  // a result past int32 is a double
        a_.shiftCl32(5, RAX);
        a_.test32(RAX, RAX);
        a_.jcc(CS, bad);
        break;
    case Op::Div:  // two integers may divide evenly, and that is an int32 again: the double path decides
        break;
    default:
        break;
    }
    if (op != Op::Div) {
        a_.or_(RAX, R14);
        write(in.a, RAX, in.a == in.b || in.a == in.c);
    }
    if (numeric || op == Op::Div) {
        if (op != Op::Div)
            a_.jmp(done);
        a_.bind(dbl);
        if (op == Op::Add) {
            // Two strings: joined by the runtime, called with them.
            Label notStrings;
            needString(RAX, notStrings);
            needString(RCX, notStrings);
            throws_.emplace_back(i, Label{});
            Label& exc = throws_.back().second;
            a_.mov(RDX, RAX);
            a_.mov(RDI, R12);
            a_.movImm(RSI, i);
            a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitConcat));
            a_.test(RAX, RAX);
            a_.jcc(CE, exc);
            write(in.a, RAX);
            a_.jmp(done);
            a_.bind(notStrings);
        }
        needNumber(RAX, bad);
        needNumber(RCX, bad);
        loadNumber(0, RAX, RDX);
        loadNumber(1, RCX, RDX);
        switch (op) {
        case Op::Add: a_.addsd(0, 1); break;
        case Op::Sub: a_.subsd(0, 1); break;
        case Op::Mul: a_.mulsd(0, 1); break;
        default: a_.divsd(0, 1); break;
        }
        Label asDouble;
        if (op == Op::Div) {
            a_.mov(RDX, RAX);
            a_.and_(RDX, RCX);
            a_.cmp(RDX, R14);
            a_.jcc(CB, asDouble);
            exactInt32(RDX, 0, asDouble);
            a_.mov32(RAX, RDX);
            a_.or_(RAX, R14);
            write(in.a, RAX, in.a == in.b || in.a == in.c);
            a_.jmp(done);
        }
        a_.bind(asDouble);
        // A product of two int32s comes here when it is zero: an int32 zero unless it is -0, as the runtime makes it.
        if (op == Op::Mul)
            boxNumber0();
        else
            boxDouble0();
        write(in.a, RAX, in.a == in.b || in.a == in.c);
    }
    a_.bind(done);
}

void Baseline::arithImm(std::uint32_t i, const Ins& in)
{
    const Op op = in.opcode();
    const bool isRR = op == Op::Inc || op == Op::Dec;
    const std::int32_t imm = isRR ? (op == Op::Inc ? 1 : -1) : std::int32_t(std::int16_t(in.c));
    if (op == Op::ModI && imm <= 0) {
        helperOp(i, &helperThunk<jitBinaryImm>);
        return;
    }
    Label& bad = slow(i, isRR ? &helperThunk<jitStepOne> : &helperThunk<jitBinaryImm>);
    const bool bitwise = op == Op::BitAndI || op == Op::BitOrI || op == Op::BitXorI || op == Op::ShlI || op == Op::ShrI ||
                         op == Op::UShrI;
    const bool dblOk = op == Op::AddI || op == Op::SubI || op == Op::MulI || (op == Op::ModI && Asm::kModInline);
    Label dbl, done;
    if (isRR && bigCall(i, in, bad, done))
        return;
    a_.mov(RAX, R(in.b));
    if (bitwise)
        int32From(RAX, RAX, bad);
    else
        needInt(RAX, dblOk ? dbl : bad);
    switch (op) {
    case Op::AddI: case Op::Inc: case Op::Dec: a_.aluI32(0, RAX, imm); a_.jcc(CO, bad); break;
    case Op::SubI: a_.aluI32(5, RAX, imm); a_.jcc(CO, bad); break;
    case Op::MulI:
        // An overflow, or a zero that may be a negative zero, is the double path's: RAX still holds the operand.
        a_.imulI32(RDX, RAX, imm);
        a_.jcc(CO, dbl);
        a_.test32(RDX, RDX);
        a_.jcc(CE, dbl);
        a_.mov32(RAX, RDX);
        break;
    case Op::ModI:
        a_.test32(RAX, RAX);
        a_.jcc(CS, dblOk ? dbl : bad);  // (its remainder may be -0)
        if ((imm & (imm - 1)) == 0) {
            a_.aluI32(4, RAX, imm - 1);
        } else {
            a_.movImm(RCX, std::uint32_t(imm));
            a_.cdq();
            a_.idiv32(RCX);
            a_.mov32(RAX, RDX);
        }
        break;
    case Op::BitAndI: a_.aluI32(4, RAX, imm); break;
    case Op::BitOrI: a_.aluI32(1, RAX, imm); break;
    case Op::BitXorI: a_.aluI32(6, RAX, imm); break;
    case Op::ShlI: a_.shiftI32(4, RAX, imm & 31); break;
    case Op::ShrI: a_.shiftI32(7, RAX, imm & 31); break;
    default:  // UShrI
        a_.shiftI32(5, RAX, imm & 31);
        a_.test32(RAX, RAX);
        a_.jcc(CS, bad);
        break;
    }
    a_.or_(RAX, R14);
    write(in.a, RAX, in.a == in.b);
    if (dblOk) {
        // A double operand: the result is a double (the interpreter's number path).
        a_.jmp(done);
        a_.bind(dbl);
        needNumber(RAX, bad);
        loadNumber(0, RAX, RDX);
        a_.movImm(RCX, std::uint32_t(imm));
        a_.cvtsi2sd32(1, RCX);
        if (op == Op::AddI)
            a_.addsd(0, 1);
        else if (op == Op::SubI)
            a_.subsd(0, 1);
        else if (op == Op::ModI)
            a_.modsd(bad);
        else
            a_.mulsd(0, 1);
        // An int32 times the immediate comes here when the product is zero: an int32 zero unless it is -0.
        if (op == Op::MulI || op == Op::ModI)
            boxNumber0();
        else
            boxDouble0();
        write(in.a, RAX, in.a == in.b);
    }
    a_.bind(done);
}

Relation relationOf(Op op)
{
    switch (op) {
    case Op::Lt: case Op::JLt: case Op::JLtI: return {CL, true, CA, true};
    case Op::Le: case Op::JLe: case Op::JLeI: return {CLE, true, CAE, true};
    case Op::Gt: case Op::JGt: case Op::JGtI: return {CG, false, CA, true};
    case Op::Ge: case Op::JGe: case Op::JGeI: return {CGE, false, CAE, true};
    case Op::JNotLt: case Op::JNotLtI: return {CGE, true, CBE, true};
    case Op::JNotLe: case Op::JNotLeI: return {CG, true, CB, true};
    case Op::JNotGt: case Op::JNotGtI: return {CLE, false, CBE, true};
    case Op::JNotGe: case Op::JNotGeI: return {CL, false, CB, true};
    case Op::Eq: case Op::StrictEq: case Op::JStrictEq: case Op::JStrictEqI: case Op::JEq: return {CE, false, CE, false};
    default: return {CNE, false, CNE, false};
    }
}

/// rax and rcx (any values): to `no` unless both are BigInts.
void Baseline::needBigInts(Label& no)
{
    a_.mov(RDX, RAX);
    a_.or_(RDX, RCX);
    a_.test(RDX, R15);
    a_.jcc(CNE, no);
    for (const Reg v : {RAX, RCX}) {
        a_.cmpI8(mem(v, 7), 0);
        a_.jcc(CNE, no);
        a_.cmpI8(mem(v, kGcKind), std::uint8_t(detail::CellKind::BigInt));
        a_.jcc(CNE, no);
    }
}

/// The BigInts in rax and rcx: equal, not equal, or `bad` when that takes more than their first limbs. Clobbers rdx, rsi.
void Baseline::bigEqual(Label& eq, Label& neq, Label& bad)
{
    a_.mov32(RSI, mem(RAX, kBigCount));
    a_.alu32(7, RSI, mem(RCX, kBigCount));
    a_.jcc(CNE, neq);
    a_.test32(RSI, RSI);
    a_.jcc(CE, eq);
    a_.mov(RDX, mem(RAX, kBigLimbs));
    a_.alu(7, RDX, mem(RCX, kBigLimbs));
    a_.jcc(CNE, neq);
    a_.aluI32(7, RSI, 1);
    a_.jcc(CNE, bad);
    a_.movzx8(RDX, mem(RAX, kBigNegative));
    a_.movzx8(RSI, mem(RCX, kBigNegative));
    a_.alu32(7, RDX, RSI);
    a_.jcc(CE, eq);
    a_.jmp(neq);
}

/// Whether relation `op` holds for the BigInts in rax and rcx: `bad` when one is below zero or their top limbs are equal
/// and not all there is. Clobbers rdx, rsi.
void Baseline::bigOrder(Op op, Label& yes, Label& no, Label& bad)
{
    const Relation rel = relationOf(op);
    Label decide, same;
    a_.movzx8(RDX, mem(RAX, kBigNegative));
    a_.movzx8(RSI, mem(RCX, kBigNegative));
    a_.alu32(1, RDX, RSI);
    a_.test32(RDX, RDX);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RAX, kBigCount));
    a_.alu32(7, RSI, mem(RCX, kBigCount));
    a_.jcc(CNE, decide);
    a_.test32(RSI, RSI);
    a_.jcc(CE, same);
    a_.mov(RDX, mem(RAX, RSI, 8, kBigLimbs - 8));
    a_.alu(7, RDX, mem(RCX, RSI, 8, kBigLimbs - 8));
    a_.jcc(CNE, decide);
    a_.aluI32(7, RSI, 1);
    a_.jcc(CNE, bad);
    a_.bind(same);
    a_.jmp(rel.ic == CLE || rel.ic == CGE ? yes : no);
    a_.bind(decide);
    a_.jcc(rel.ic == CL ? CB : rel.ic == CLE ? CBE : rel.ic == CG ? CA : CAE, yes);
    a_.jmp(no);
}

/// rax === rcx: go to `eq` or `neq`, or to `bad` when only the interpreter can tell (strings, doubles).
/// `rax === rcx`: to `eq` or `neq`, or to `bad` for two strings of one length not both interned, or a bigint. Clobbers rdx
/// and xmm0-1.
void Baseline::strictCore(Label& eq, Label& neq, Label& bad)
{
    Label differ, aNumber, cells, notString, numbers;
    a_.cmp(RAX, RCX);
    a_.jcc(CNE, differ);
    a_.cmp(RAX, RBP);  // the same bits are equal, unless a double is not a number
    a_.jcc(CB, eq);
    a_.cmp(RAX, R14);
    a_.jcc(CAE, eq);
    a_.mov(RDX, RAX);
    a_.sub(RDX, RBP);
    a_.movqToX(0, RDX);
    a_.ucomisd(0, 0);
    a_.jcc(CP, neq);
    a_.jmp(eq);
    a_.bind(differ);
    a_.cmp(RAX, RBP);
    a_.jcc(CAE, aNumber);
    a_.testI(RAX, 2);  // null, undefined and booleans are only equal to themselves
    a_.jcc(CNE, neq);
    a_.cmp(RCX, RBP);
    a_.jcc(CAE, neq);
    a_.testI(RCX, 2);
    a_.jcc(CNE, neq);
    // Two cells, not the same one: objects and symbols are equal only to themselves; strings by their characters.
    a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
    a_.jcc(CE, neq);
    a_.cmpI8(mem(RCX, kHdrKind), kObjectKind);
    a_.jcc(CE, neq);
    a_.testI8(mem(RAX, 7), 0x80);
    a_.jcc(CNE, bad);
    a_.testI8(mem(RCX, 7), 0x80);
    a_.jcc(CNE, bad);
    a_.testI8(mem(RAX, 7), StringCell::kTag);
    a_.jcc(CE, notString);
    a_.testI8(mem(RCX, 7), StringCell::kTag);
    a_.jcc(CE, neq);
    a_.mov32(RDX, mem(RAX, kStrLength));
    a_.alu32(7, RDX, mem(RCX, kStrLength));
    a_.jcc(CNE, neq);
    a_.cmpI8(mem(RAX, kStrInterned), 0);
    a_.jcc(CE, bad);
    a_.cmpI8(mem(RCX, kStrInterned), 0);
    a_.jcc(CE, bad);
    a_.jmp(neq);  // two strings in the table are the same cell when they are equal
    a_.bind(notString);
    a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::BigInt));
    a_.jcc(big_ ? CNE : CE, big_ ? neq : bad);
    a_.testI8(mem(RCX, 7), StringCell::kTag);  // (a string has no kind there)
    a_.jcc(CNE, neq);
    a_.cmpI8(mem(RCX, kGcKind), std::uint8_t(detail::CellKind::BigInt));
    a_.jcc(big_ ? CNE : CE, big_ ? neq : bad);
    if (big_)
        bigEqual(eq, neq, bad);
    else
        a_.jmp(neq);
    a_.bind(aNumber);
    a_.cmp(RCX, RBP);
    a_.jcc(CB, neq);
    a_.mov(RDX, RAX);
    a_.and_(RDX, RCX);
    a_.cmp(RDX, R14);
    a_.jcc(CAE, neq);  // two int32 that differ
    loadNumber(0, RAX, RDX);
    loadNumber(1, RCX, RDX);
    a_.ucomisd(0, 1);
    a_.jcc(CP, neq);
    a_.jcc(CE, eq);
    a_.jmp(neq);
}

/// `rax == rcx` as the language has it, the two not both int32: to `eq` or `neq`, or to `bad` for what needs the runtime
/// (a string, a symbol or a bigint against anything but itself, a boolean or a number against another kind, a double
/// compared with itself). Clobbers rdx and xmm0-1.
void Baseline::looseCore(Label& eq, Label& neq, Label& bad)
{
    Label differ, aNullish, notNullish, numbers, cells;
    a_.cmp(RAX, RCX);
    a_.jcc(CNE, differ);
    // The same bits: equal, but for a double, which may be a NaN.
    a_.cmp(RAX, RBP);
    a_.jcc(CB, eq);
    a_.cmp(RAX, R14);
    a_.jcc(CAE, eq);
    a_.jmp(bad);
    a_.bind(differ);
    // null and undefined are equal to each other and to nothing else.
    a_.mov(RDX, RAX);
    a_.aluI(4, RDX, -9);
    a_.cmpI(RDX, std::int32_t(kNull));
    a_.jcc(CE, aNullish);
    a_.mov(RDX, RCX);
    a_.aluI(4, RDX, -9);
    a_.cmpI(RDX, std::int32_t(kNull));
    a_.jcc(CE, neq);
    // Two cells: two objects are equal only as the same one, which they are not.
    a_.test(RAX, R15);
    a_.jcc(CNE, notNullish);
    a_.test(RCX, R15);
    a_.jcc(CNE, bad);
    if (big_) {
        Label other;
        needBigInts(other);
        bigEqual(eq, neq, bad);
        a_.bind(other);
    }
    a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
    a_.jcc(CNE, bad);
    a_.cmpI8(mem(RCX, kHdrKind), kObjectKind);
    a_.jcc(CNE, bad);
    a_.jmp(neq);
    a_.bind(notNullish);
    // Two numbers: compared as doubles. Two booleans that differ: not equal.
    a_.cmp(RAX, RBP);
    a_.jcc(CAE, numbers);
    a_.mov(RDX, RAX);
    a_.aluI(4, RDX, -2);
    a_.cmpI(RDX, std::int32_t(kFalse));
    a_.jcc(CNE, bad);
    a_.mov(RDX, RCX);
    a_.aluI(4, RDX, -2);
    a_.cmpI(RDX, std::int32_t(kFalse));
    a_.jcc(CE, neq);
    a_.jmp(bad);
    a_.bind(numbers);
    a_.cmp(RCX, RBP);
    a_.jcc(CB, bad);
    loadNumber(0, RAX, RDX);
    loadNumber(1, RCX, RDX);
    a_.ucomisd(0, 1);
    a_.jcc(CP, neq);
    a_.jcc(CE, eq);
    a_.jmp(neq);
    a_.bind(aNullish);
    a_.mov(RDX, RCX);
    a_.aluI(4, RDX, -9);
    a_.cmpI(RDX, std::int32_t(kNull));
    a_.jcc(CE, eq);
    a_.jmp(neq);
}

/// The value in `v` as the language's `ToBoolean` has it: to `yes` or `no` (clobbers rdx, xmm0-1; `v` may be rax).
void Baseline::truth(Reg v, Label& yes, Label& no)
{
    Label notInt, cell, notString;
    a_.cmpI(v, std::int32_t(kTrue));
    a_.jcc(CE, yes);
    a_.cmpI(v, std::int32_t(kFalse));
    a_.jcc(CE, no);
    a_.cmp(v, R14);
    a_.jcc(CB, notInt);
    a_.test32(v, v);
    a_.jcc(CNE, yes);
    a_.jmp(no);
    a_.bind(notInt);
    a_.test(v, R15);
    a_.jcc(CE, cell);
    a_.cmp(v, RBP);
    a_.jcc(CB, no);  // null, undefined, a hole: neither number nor cell
    // A double: true unless zero or NaN.
    a_.mov(RDX, v);
    a_.sub(RDX, RBP);
    a_.movqToX(0, RDX);
    a_.xorps(1, 1);
    a_.ucomisd(0, 1);
    a_.jcc(CP, no);
    a_.jcc(CE, no);
    a_.jmp(yes);
    a_.bind(cell);
    a_.cmpI8(mem(v, kHdrKind), kObjectKind);
    a_.jcc(CE, yes);  // every object of this engine
    a_.testI8(mem(v, 7), 0x80);
    a_.jcc(CNE, yes);  // a box or the like of this engine: not a value a program sees
    a_.testI8(mem(v, 7), StringCell::kTag);
    a_.jcc(CE, notString);
    a_.cmpI32(mem(v, kStrLength), 0);
    a_.jcc(CNE, yes);
    a_.jmp(no);
    a_.bind(notString);
    a_.cmpI8(mem(v, kGcKind), std::uint8_t(detail::CellKind::BigInt));
    a_.jcc(CNE, yes);  // a symbol
    a_.cmpI32(mem(v, kBigCount), 0);
    a_.jcc(CNE, yes);
    a_.jmp(no);
}

/// `typeof`: the VM's kept answer for numbers, undefined, null, booleans, objects and strings; the rest in the interpreter.
void Baseline::typeOf(std::uint32_t i, const Ins& in)
{
    Label& bad = slow(i);
    std::uint64_t names[8];
    for (unsigned k = 0; k < 8; ++k) {
        const JSValue n = vm_.typeofName(k);  // kept by the VM for its life: its address can be in the code
        names[k] = n.bits;
        vm::release(n);
    }
    Label number, undef, object, boolean, string, function, cell, done;
    a_.mov(RAX, R(in.b));
    a_.cmp(RAX, RBP);
    a_.jcc(CAE, number);
    a_.test(RAX, R15);
    a_.jcc(CE, cell);
    a_.cmpI(RAX, std::int32_t(kNull));
    a_.jcc(CE, object);
    a_.mov(RDX, RAX);
    a_.aluI(4, RDX, -2);
    a_.cmpI(RDX, std::int32_t(kFalse));
    a_.jcc(CE, boolean);
    a_.jmp(undef);  // undefined, a hole, uninitialised
    a_.bind(cell);
    a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
    Label notObject;
    a_.jcc(CNE, notObject);
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
    a_.jcc(CE, function);
    a_.jmp(object);
    a_.bind(notObject);
    a_.testI8(mem(RAX, 7), StringCell::kTag);
    a_.jcc(CNE, string);
    a_.jmp(bad);
    const std::pair<Label*, unsigned> cases[] = {{&undef, 0}, {&object, 1}, {&boolean, 2}, {&number, 3}, {&string, 4},
                                                 {&function, 7}};
    // What the place was asked of goes to its profile (`profBit`): the SSA tier takes one that has met numbers only for
    // "number".
    const bool noted = i < code_->prof.size();
    for (const auto& [l, k] : cases) {
        a_.bind(*l);
        if (noted) {
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
            if (k == 3) {
                Label fraction, known;
                a_.cmp(RAX, R14);
                a_.jcc(CB, fraction);
                a_.orI8(mem(RDX, 0), 1);
                a_.jmp(known);
                a_.bind(fraction);
                a_.orI8(mem(RDX, 0), 2);
                a_.bind(known);
            } else {
                a_.orI8(mem(RDX, 0), 8);
            }
        }
        a_.movImm(RAX, names[k]);
        a_.jmp(done);
    }
    a_.bind(done);
    write(in.a, RAX);
}

void Baseline::strictJump(std::uint32_t i, const Ins& in)
{
    const Op op = in.opcode();
    const bool imm = op == Op::JStrictEqI || op == Op::JStrictNeI;
    const bool wantEqual = op == Op::JStrictEq || op == Op::JStrictEqI;
    const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
    Label& bad = slow(i);
    Label eq, neq;
    a_.mov(RAX, R(in.a));
    if (imm) {
        Label isInt;
        a_.cmp(RAX, R14);
        a_.jcc(CAE, isInt);
        a_.cmp(RAX, RBP);
        a_.jcc(CAE, bad);  // a double
        a_.jmp(neq);
        a_.bind(isInt);
        a_.aluI32(7, RAX, std::int32_t(std::int16_t(in.b)));
        a_.jcc(CE, eq);
        a_.jmp(neq);
    } else {
        a_.mov(RCX, R(in.b));
        strictCore(eq, neq, bad);
    }
    a_.bind(wantEqual ? eq : neq);
    go(i, target);
    a_.bind(wantEqual ? neq : eq);
}

/// `a instanceof F` for an object and a function the runtime has answered for before (`VM::instanceCache`): the entry of the
/// object's shape names the function's shape and its `prototype`, and the chain above is as it was. Else the runtime.
void Baseline::instanceOfOp(std::uint32_t i, const Ins& in)
{
    static_assert(sizeof(VM::InstanceEntry) == 32, "the entry is addressed by a shift");
    static_assert(offsetof(VM::InstanceEntry, fnShape) == 4 && offsetof(VM::InstanceEntry, want) == 8 &&
                  offsetof(VM::InstanceEntry, validity) == 16 && offsetof(VM::InstanceEntry, result) == 24, "layout");
    Label& bad = slow(i, &helperThunk<jitInstanceOf>);
    Label store, no, prim, probe;
    a_.mov(RAX, R(in.b));
    a_.mov(RCX, R(in.c));
    needObject(RCX, bad);
    // A function, of the runtime's as well, whose `prototype` is a data property in slot 2 (by its shape's flag; a proxy
    // has a dictionary's shape). One made by `bind` asks what it is bound to.
    a_.cmpI8(mem(RCX, kHdrCls), std::uint8_t(ObjClass::Function));
    a_.jcc(CNE, bad);
    Label plain;
    a_.mov32(RDX, mem(RCX, kFnFlags));
    a_.aluI32(4, RDX, std::int32_t(JSFunction::kNative | JSFunction::kLazyProps | JSFunction::kConstructor | JSFunction::kBound));
    a_.aluI32(7, RDX, std::int32_t(JSFunction::kConstructor));
    a_.jcc(CE, plain);  // a constructor of the program with its properties made: `prototype` cannot leave slot 2
    a_.testI32(mem(RCX, kFnFlags), JSFunction::kBound);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RCX, 0));
    a_.aluI32(4, RSI, std::int32_t(kShapeIndexMask));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(vm_.shapeTable()));
    a_.mov(RSI, mem(RDI, RSI, 8));
    a_.testI8(mem(RSI, kShapeFlags), Shape::kProtoAt2);
    a_.jcc(CE, bad);
    a_.testI8(mem(RSI, kShapeFlags), Shape::kDictionary);
    a_.jcc(CNE, bad);
    a_.bind(plain);
    prototypeSlot();
    // The entry: by the object's shape (0 for a value that is no object) and the prototype's address.
    a_.test(RAX, R15);
    a_.jcc(CNE, prim);
    a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
    a_.jcc(CNE, prim);
    a_.mov32(RDI, mem(RAX, 0));
    a_.jmp(probe);
    a_.bind(prim);
    a_.movImm(RDI, 0);
    a_.bind(probe);
    a_.mov(RSI, RDX);
    a_.shiftI32(5, RSI, 4);
    a_.alu32(6, RSI, RDI);
    a_.aluI32(4, RSI, std::int32_t(VM::kInstanceEntries - 1));
    a_.shiftI32(4, RSI, 5);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&vm_.instanceCache[0]));
    a_.lea(RAX, mem(RAX, RSI, 1, 0));
    a_.cmp(RDX, mem(RAX, 8));
    a_.jcc(CNE, bad);
    a_.alu32(7, RDI, mem(RAX, 0));
    a_.jcc(CNE, bad);
    a_.mov32(RDX, mem(RCX, 0));
    a_.alu32(7, RDX, mem(RAX, 4));
    a_.jcc(CNE, bad);
    a_.mov(RSI, mem(RAX, 16));
    a_.test(RSI, RSI);
    a_.jcc(CE, bad);
    a_.cmpI32(mem(RSI, 4), 0);
    a_.jcc(CE, bad);
    // No `Symbol.hasInstance` anywhere, no proxy as a prototype: the cache is emptied when either comes.
    a_.cmpI8(mem(RAX, 24), 0);
    a_.jcc(CE, no);
    a_.movImm(RAX, kTrue);
    a_.jmp(store);
    a_.bind(no);
    a_.movImm(RAX, kFalse);
    a_.bind(store);
    write(in.a, RAX);
}

void Baseline::strictValue(std::uint32_t i, const Ins& in)
{
    const bool wantEqual = in.opcode() == Op::StrictEq;
    Label& bad = slow(i, &helperThunk<jitBinary>);
    Label eq, neq, store;
    a_.mov(RAX, R(in.b));
    a_.mov(RCX, R(in.c));
    strictCore(eq, neq, bad);
    a_.bind(eq);
    a_.movImm(RAX, wantEqual ? kTrue : kFalse);
    a_.jmp(store);
    a_.bind(neq);
    a_.movImm(RAX, wantEqual ? kFalse : kTrue);
    a_.bind(store);
    write(in.a, RAX);
}

void Baseline::compare(std::uint32_t i, const Ins& in)
{
    if (in.opcode() == Op::StrictEq || in.opcode() == Op::StrictNe) {
        strictValue(i, in);
        return;
    }
    const Relation rel = relationOf(in.opcode());
    Label& bad = slow(i, &helperThunk<jitBinary>);
    Label dbl, done;
    a_.mov(RAX, R(in.b));
    a_.mov(RCX, R(in.c));
    if (in.opcode() == Op::Eq || in.opcode() == Op::Ne) {
        // `==` and `!=`: int32s here, and what looseCore decides; strings, symbols, bigints and mixed kinds the long way.
        Label loose, eq, neq;
        needInts(RAX, RCX, loose);
        a_.alu32(7, RAX, RCX);
        a_.jcc(CE, eq);
        a_.jmp(neq);
        a_.bind(loose);
        looseCore(eq, neq, bad);
        const bool wantEqual = in.opcode() == Op::Eq;
        a_.bind(eq);
        a_.movImm(RAX, wantEqual ? kTrue : kFalse);
        write(in.a, RAX, false);
        a_.jmp(done);
        a_.bind(neq);
        a_.movImm(RAX, wantEqual ? kFalse : kTrue);
        write(in.a, RAX, false);
        a_.bind(done);
        return;
    }
    needInts(RAX, RCX, rel.doubles ? dbl : bad);
    a_.alu32(7, RAX, RCX);
    a_.setccZx(rel.ic, RAX);
    a_.aluI32(0, RAX, 6);
    write(in.a, RAX, false);
    if (rel.doubles) {
        a_.jmp(done);
        a_.bind(dbl);
        if (big_) {
            Label other, yes, no;
            needBigInts(other);
            bigOrder(in.opcode(), yes, no, bad);
            for (const bool holds : {true, false}) {
                a_.bind(holds ? yes : no);
                a_.movImm(RAX, holds ? kTrue : kFalse);
                write(in.a, RAX, false);
                a_.jmp(done);
            }
            a_.bind(other);
        }
        needNumber(RAX, bad);
        needNumber(RCX, bad);
        loadNumber(0, RAX, RDX);
        loadNumber(1, RCX, RDX);
        if (rel.swap)
            a_.ucomisd(1, 0);
        else
            a_.ucomisd(0, 1);
        a_.setccZx(rel.dc, RAX);
        a_.aluI32(0, RAX, 6);
        write(in.a, RAX, false);
    }
    a_.bind(done);
}

void Baseline::jumps(std::uint32_t i, const Ins& in)
{
    const Op op = in.opcode();
    if (op == Op::JStrictEq || op == Op::JStrictNe || op == Op::JStrictEqI || op == Op::JStrictNeI) {
        strictJump(i, in);
        return;
    }
    switch (op) {
    case Op::Jmp:
        go(i, i + 1 + std::uint32_t(in.jump()));
        return;
    case Op::JTrue:
    case Op::JFalse: {
        const std::uint32_t target = i + 1 + std::uint32_t(in.jump());
        Label taken, notTaken;
        a_.mov(RAX, R(in.a));
        if (op == Op::JTrue)
            truth(RAX, taken, notTaken);
        else
            truth(RAX, notTaken, taken);
        a_.bind(taken);
        go(i, target);
        a_.bind(notTaken);
        return;
    }
    case Op::JEq:
    case Op::JNe: {
        // `==` and `!=`: int32s here, and what looseCore decides; strings, symbols, bigints and mixed kinds the long way.
        const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
        Label& bad = slow(i);
        Label loose, eq, neq;
        a_.mov(RAX, R(in.a));
        a_.mov(RCX, R(in.b));
        needInts(RAX, RCX, loose);
        a_.alu32(7, RAX, RCX);
        a_.jcc(CE, eq);
        a_.jmp(neq);
        a_.bind(loose);
        looseCore(eq, neq, bad);
        a_.bind(op == Op::JEq ? eq : neq);
        go(i, target);
        a_.bind(op == Op::JEq ? neq : eq);
        return;
    }
    case Op::JNullish:
    case Op::JNotNullish:
    case Op::JUndefined:
    case Op::JNotUndefined:
    case Op::JHole: {
        const std::uint32_t target = i + 1 + std::uint32_t(in.jump());
        a_.mov(RAX, R(in.a));
        if (op == Op::JNullish || op == Op::JNotNullish) {
            a_.aluI(4, RAX, -9);  // clears bit 3: null and undefined become 2
            a_.cmpI(RAX, std::int32_t(kNull));
        } else {
            a_.cmpI(RAX, std::int32_t(op == Op::JHole ? kHole : kUndefined));
        }
        const bool wantEqual = op == Op::JNullish || op == Op::JUndefined || op == Op::JHole;
        goIf(wantEqual ? CE : CNE, i, target);
        return;
    }
    case Op::JNotCode: {
        // The register holds a function of the code whose uid the constant names (or the constant itself, a function), and a
        // `this` it can take as it is.
        const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
        const JSValue want = code_->consts[in.b];
        const std::uint64_t uid = want.isInt32() ? std::uint64_t(want.asInt32()) : 0;
        Label no, yes;
        // The block that holds this instruction holds a count of the callee's block.
        const std::uint64_t word = *wordsAt(i);
        const bool callee = word & 1, anyThis = word & 2;
        const std::int32_t root = std::int32_t(word >> 32);
        a_.mov(RAX, R(in.a));
        if (!want.isInt32()) {
            a_.movImm(RDX, want.bits);
            a_.cmp(RAX, RDX);
            a_.jcc(CNE, no);
        } else {
        needObject(RAX, no);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, no);
        a_.mov(RCX, mem(RAX, kFnCode));
        if (callee) {
            // That block, or a copy of it with calls run in place that its function runs now (`mergeInline`).
            if (!root)
                a_.jmp(no);  // (0 is a native function's too)
            a_.cmpI32(mem(RAX, kFnRoot), root);
        } else {
            a_.test(RCX, RCX);
            a_.jcc(CE, no);
            a_.movImm(RDX, uid);
            a_.cmp(RDX, mem(RCX, kCbUid));
        }
        a_.jcc(CNE, no);
        }
        const unsigned self = in.a + 1u;
        if (!anyThis) {
            a_.mov(RAX, R(self));
            needObject(RAX, no);
        }
        a_.jmp(yes);
        a_.bind(no);
        // How often it failed here (`ssa::guardExits`): a function whose callees are its closure's own meets all of the
        // others in one call, and one compile knows them.
        if (code_->callProf.empty())
            code_->callProf.assign(code_->code.size(), 0);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&code_->callProf[i]));
        a_.inc32(mem(RCX, 0));
        go(i, target);
        a_.bind(yes);
        return;
    }
    case Op::JNotPairs: {
        Label no, yes, call, on;
        const auto note = [&](std::uint8_t way) {
            if (i < code_->prof.size()) {
                a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
                a_.orI8(mem(RCX, 0), way);
            }
        };
        // The walk of a Map, while arrays iterate as made; the runtime looks at anything else.
        a_.mov(RDX, R(in.a + 1u));
        a_.mov(RSI, R(in.a));
        needInt(RDX, call);
        needObject(RSI, no);
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Map));
        a_.jcc(CNE, no);
        a_.aluI32(7, RDX, 0);
        a_.jcc(CL, no);  // (of its keys or its values: `namespace walk`)
        a_.mov32(RAX, mem(R12, kVmGlobalEpoch));
        a_.alu32(7, RAX, mem(R12, kVmArrayIterEpoch));
        a_.jcc(CE, on);
        a_.bind(call);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitIsPairs));
        a_.callC(RAX);
        a_.test32(RAX, RAX);
        a_.jcc(CE, no);
        a_.aluI32(7, RAX, 2);
        a_.jcc(CNE, on);
        noteElem(i, elemprof::kArrayEntries, RCX);
        a_.bind(on);
        note(kPairsSeen);
        a_.jmp(yes);
        a_.bind(no);
        note(kOthersSeen);
        go(i, i + 1 + std::uint32_t(in.jump()));
        a_.bind(yes);
        return;
    }
    case Op::JNotAwaited: {
        Label no, yes;
        a_.mov(RSI, R(in.a));
        awaitedTest(RSI, no, yes);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitAwaited));
        a_.callC(RAX);
        a_.test32(RAX, RAX);
        a_.jcc(CNE, yes);
        a_.bind(no);
        go(i, i + 1 + std::uint32_t(std::int32_t(in.jump16())));
        a_.bind(yes);
        return;
    }
    case Op::JNotGen: {
        Label no, yes;
        a_.mov(RSI, R(in.a));
        a_.mov(RAX, R(in.a + 1u));
        generatorTest(RSI, RAX, code_->consts[in.b], no);
        a_.jmp(yes);
        a_.bind(no);
        go(i, i + 1 + std::uint32_t(std::int32_t(in.jump16())));
        a_.bind(yes);
        return;
    }
    case Op::JNotGetter: case Op::JNotSetter: {
        const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
        Label no, yes;
        a_.mov(RAX, R(in.a));
        getterTest(RAX, i, no);
        a_.jmp(yes);
        a_.bind(no);
        go(i, target);
        a_.bind(yes);
        return;
    }
    case Op::JNotArgs: {
        const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
        Label no, yes;
        a_.mov(RAX, R(in.a));
        argsListTest(RAX, in.b, no);
        a_.jmp(yes);
        a_.bind(no);
        go(i, target);
        a_.bind(yes);
        return;
    }
    case Op::JNotRest:
        a_.cmpI32(mem(R13, kFrameArgc), std::int32_t(restFrom(code_) + in.a));
        goIf(in.a ? CNE : CA, i, i + 1 + std::uint32_t(in.jump()));
        return;
    case Op::JNotCallee: {
        const std::uint32_t target = i + 1 + std::uint32_t(in.jump());
        a_.mov(RAX, R(in.a));
        a_.cmp(RAX, mem(R13, kFrameFn));
        goIf(CNE, i, target);
        return;
    }
    case Op::JNotArrayIter:
        a_.mov32(RAX, mem(R12, kVmGlobalEpoch));
        a_.mov32(RDX, mem(R12, kVmArrayIterEpoch));
        a_.cmp(RAX, RDX);
        goIf(CNE, i, i + 1 + std::uint32_t(in.jump()));
        return;
    case Op::JNotScriptFn: case Op::JNotPlainIter: {
        const std::uint32_t target = i + 1 + std::uint32_t(in.jump());
        Label no, yes;
        a_.mov(RAX, R(in.a));
        if (op == Op::JNotPlainIter) {
            plainIterTest(RAX, no);
            if (i < code_->prof.size()) {
                a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
                a_.orI8(mem(RDI, 0), opt::kProfFailed);  // (as the interpreter notes it)
            }
        } else {
            scriptFnTest(RAX, no);
        }
        a_.jmp(yes);
        a_.bind(no);
        go(i, target);
        a_.bind(yes);
        return;
    }
    case Op::JNotPromise:
    case Op::JNotBuiltin: {
        // %Promise%, or the built-in named, which live as long as the context.
        const std::uint32_t target = i + 1 + std::uint32_t(op == Op::JNotPromise ? in.jump() : std::int32_t(in.jump16()));
        a_.mov(RAX, R(in.a));
        a_.movImm(RDX, *wordsAt(i));
        a_.cmp(RAX, RDX);
        goIf(CNE, i, target);
        return;
    }
    case Op::JLtI: case Op::JLeI: case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI:
    case Op::JNotGeI: case Op::JStrictEqI: case Op::JStrictNeI: {
        const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
        const std::int32_t imm = std::int32_t(std::int16_t(in.b));
        const Relation rel = relationOf(op);
        Label& bad = slow(i);
        Label dbl, done;
        a_.mov(RAX, R(in.a));
        needInt(RAX, rel.doubles ? dbl : bad);
        a_.aluI32(7, RAX, imm);
        goIf(rel.ic, i, target);
        if (rel.doubles) {
            a_.jmp(done);
            a_.bind(dbl);
            needNumber(RAX, bad);
            loadNumber(0, RAX, RDX);
            a_.movImm(RCX, std::uint32_t(imm));
            a_.cvtsi2sd32(1, RCX);
            if (rel.swap)
                a_.ucomisd(1, 0);
            else
                a_.ucomisd(0, 1);
            goIf(rel.dc, i, target);
        }
        a_.bind(done);
        return;
    }
    default: {  // register against register
        const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
        const Relation rel = relationOf(op);
        Label& bad = slow(i);
        Label dbl, done;
        a_.mov(RAX, R(in.a));
        a_.mov(RCX, R(in.b));
        needInts(RAX, RCX, rel.doubles ? dbl : bad);
        a_.alu32(7, RAX, RCX);
        goIf(rel.ic, i, target);
        if (rel.doubles) {
            a_.jmp(done);
            a_.bind(dbl);
            if (big_) {
                Label other, yes;
                needBigInts(other);
                bigOrder(op, yes, done, bad);
                a_.bind(yes);
                go(i, target);
                a_.bind(other);
            }
            needNumber(RAX, bad);
            needNumber(RCX, bad);
            loadNumber(0, RAX, RDX);
            loadNumber(1, RCX, RDX);
            if (rel.swap)
                a_.ucomisd(1, 0);
            else
                a_.ucomisd(0, 1);
            goIf(rel.dc, i, target);
        }
        a_.bind(done);
        return;
    }
    }
}

void Baseline::getProp(std::uint32_t i, const Ins& in)
{
    if (const CodeLook::Prop p = propAt(i); p.kind == CodeLook::Prop::Accessor) {
        // Getters, found where the site has found them: called like script functions, without the runtime.
        accessorCall(i, in, p, false);
        return;
    }
    const Key key = code_->atoms[in.c];
    const std::uint16_t cacheId = code_->code[i + 1].a;
    const InlineCache* ic = cacheId != kNoCache ? &code_->caches[cacheId] : nullptr;
    const bool isLength = key == vm_.atoms.length;
    // The shapes the site has seen: its inline cache, then the data entries of its `PolyCache` (accessors go to the helper).
    struct Seen
    {
        std::uint32_t shape, index;
        JSObject* holder;
        ValidityCell* validity;
        bool absent = false;
    };
    Seen seen[5];
    int count = 0;
    if (ic && ic->shape != 0 && (!ic->holder || ic->validity))
        seen[count++] = Seen{ic->shape, ic->index, ic->holder, ic->validity};
    if (ic && ic->pad && ic->pad <= code_->poly.size()) {
        const PolyCache& pc = code_->poly[ic->pad - 1];
        for (std::uint8_t k = 0; k < pc.n; ++k) {
            const PolyEntry& e = pc.e[k];
            if (e.kind == PolyEntry::OwnData || (e.kind == PolyEntry::ProtoData && e.validity))
                seen[count++] = Seen{e.shape, e.index, e.holder, e.validity};
            else if (e.kind == PolyEntry::Absent && !isLength)
                seen[count++] = Seen{e.shape, 0, nullptr, e.validity, true};
        }
    }
    // A string receiver: its length, or a data property of String.prototype while that chain is as it was.
    JSValue* protoSlot = nullptr;
    ValidityCell* protoCell = nullptr;
    double numeric;
    if (!isLength && vm_.protos.string && !canonicalNumericIndex(key, &numeric)) {
        std::uint8_t attrs = 0;
        JSObject* sp = vm_.protos.string;
        protoCell = vm_.validityOf(sp);
        JSValue* slot = sp->findOwn(vm_, key, &attrs);
        if (slot && !(attrs & attr::kAccessor) && protoCell->valid)
            protoSlot = slot;
    }
    const bool stringPath = isLength || protoSlot;
    if (count == 0 && !stringPath) {
        if (!ic) {
            helperOp(i, &helperThunk<jitGetProp>);
            return;
        }
        // Nothing seen yet when this code was made: what the site's cache holds when it runs, or the table. Only a read
        // neither has counts as one the code knew nothing of (a site the table serves never learns more).
        Label& bad = slow(i, &helperThunk<jitGetProp>);
        a_.mov(RAX, R(in.b));
        needObject(RAX, bad);
        // The table's probe, which only a site the runtime marked takes, out of line.
        Label& probeIn = coldLabels_.emplace_back();
        Label& back = coldLabels_.emplace_back();
        cachedRead(i, in, ic, probeIn);
        a_.bind(back);
        cold_.push_back([this, i, in, ic, key, &probeIn, &back, &bad]() {
            a_.bind(probeIn);
            megaProbe(i, in, ic, key, bad);
            a_.jmp(back);
        });
        return;
    }
    Label& bad = slow(i, &helperThunk<jitGetProp>);
    Label done, lengthPath, stringRecv, cached;
    // A shape none of those: the one the site's cache holds now (objects that changed, such as one become a dictionary).
    const bool probe = ic && !isLength;
    a_.mov(RAX, R(in.b));
    if (count == 0 && isLength) {
        // No shape seen: an array's length, or a string's.
        a_.test(RAX, R15);
        a_.jcc(CNE, bad);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CE, lengthPath);
        a_.jmp(stringRecv);
    } else if (count == 0) {
        a_.jmp(stringRecv);
    } else {
        a_.test(RAX, R15);
        a_.jcc(CNE, bad);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CNE, stringPath ? stringRecv : bad);
    }
    for (int k = 0; k < count; ++k) {
        Label next;
        const bool last = k == count - 1;
        // The last entry that does not match goes where a miss goes; a hit falls through to the end.
        a_.cmpI32(mem(RAX, 0), std::int32_t(seen[k].shape));
        a_.jcc(CNE, last ? (isLength ? lengthPath : probe ? cached : bad) : next);
        if (seen[k].holder || (seen[k].absent && seen[k].validity)) {
            hold(seen[k].validity);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(seen[k].validity));
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, bad);
            if (seen[k].holder)
                a_.movImm(RAX, reinterpret_cast<std::uint64_t>(seen[k].holder));
        }
        if (seen[k].absent) {
            a_.movImm(RAX, kUndefined);
        } else if (seen[k].holder) {
            slotAddress(seen[k].index);
            a_.mov(RAX, mem(RDX, 0));
        } else {
            a_.mov(RAX, slotMem(seen[k].shape, seen[k].index));
        }
        writeCounting(in.a);
        if (!last || isLength)
            a_.jmp(done);
        if (!last)
            a_.bind(next);
    }
    // A shape none of those compiled in: out of line, so that a large function's hot code stays small. The shape the
    // site's cache holds now, then the megamorphic table.
    Label* coldBack = nullptr;
    if (probe && count > 0) {
        Label& probeIn = coldLabels_.emplace_back();
        Label& back = coldLabels_.emplace_back();
        coldBack = &back;
        a_.jmp(done);
        a_.bind(cached);
        a_.jmp(probeIn);
        cold_.push_back([this, i, in, ic, key, &probeIn, &back, &bad]() {
            a_.bind(probeIn);
            megaProbe(i, in, ic, key, bad, true);
            a_.jmp(back);
        });
    }
    if (isLength) {
        a_.bind(lengthPath);
        Label typedLength, intLength, arrayLength;
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, typedLength);
        a_.bind(arrayLength);
        a_.mov32(RAX, mem(RAX, kArrayLength));
        a_.jmp(intLength);
        // A typed array's length, as the runtime gives it.
        a_.bind(typedLength);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Arguments));
        a_.jcc(CE, arrayLength);  // `arguments`: elements of an array's kind
        static_assert(ObjClass::NumArray > ObjClass::IntArray && ObjClass::IntArray > ObjClass::TypedArray, "");
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CAE, arrayLength);  // an array of int32s or of doubles
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::TypedArray));
        a_.jcc(CNE, bad);
        typedLengthGuard(RAX, RCX, RDX, bad);
        a_.mov32(RAX, mem(RAX, kTypedLength));
        a_.bind(intLength);
        a_.test32(RAX, RAX);
        a_.jcc(CS, bad);
        deliverInt(in.a);
    }
    if (stringPath) {
        a_.jmp(done);
        a_.bind(stringRecv);
        needString(RAX, bad);
        if (isLength) {
            a_.mov32(RAX, mem(RAX, kStrLength));
            a_.test32(RAX, RAX);
            a_.jcc(CS, bad);
            deliverInt(in.a);
        } else {
            hold(protoCell);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(protoCell));
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, bad);
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(protoSlot));
            a_.mov(RAX, mem(RDX, 0));
            writeCounting(in.a);
        }
    }
    a_.bind(done);
    if (coldBack)
        a_.bind(*coldBack);
}

/// The megamorphic table, made on first use; null without memory for it.
bool Baseline::megaTable()
{
    return vm_.megaTable() != nullptr;
}

/// `KeysOf`: the key array the entry for the object's shape keeps (`forInKeys`), when the entry's chain of shapes is the
/// object's; anything else is the runtime's (`jitKeysOf`).
void Baseline::keysOf(std::uint32_t i, const Ins& in)
{
    using Names = VM::ForInNames;
    static_assert((VM::kForInNames & (VM::kForInNames - 1)) == 0, "the entry is the shape's low bits");
    Label& bad = slow(i, &helperThunk<jitKeysOf>);
    const auto entries = reinterpret_cast<std::uint64_t>(&vm_.forInNames[0]);
    const auto shapesAt = std::int32_t(offsetof(Names, shapes)), depthAt = std::int32_t(offsetof(Names, depth));
    const auto ownAt = std::int32_t(offsetof(Names, own)), keysAt = std::int32_t(offsetof(Names, keys));
    // The entry, in rsi.
    auto entry = [&](Reg shape) {
        a_.aluI32(4, shape, std::int32_t(VM::kForInNames - 1));
        a_.imulI32(RSI, shape, std::int32_t(sizeof(Names)));
        a_.movImm(RDI, entries);
        a_.add(RSI, RDI);
    };
    a_.mov(RAX, R(in.b));
    needObject(RAX, bad);
    a_.mov32(RDX, mem(RAX, 0));
    entry(RDX);
    a_.cmpI(mem(RSI, keysAt), std::int32_t(kUndefined));
    a_.jcc(CE, bad);
    // The chain: each object plain, of the shape the entry has at its depth, and no more of them than it has.
    Label walk;
    a_.alu32(6, RCX, RCX);
    a_.bind(walk);
    a_.alu32(7, RCX, mem(RSI, depthAt));
    a_.jcc(CAE, bad);
    a_.mov32(RDX, mem(RAX, 0));
    a_.alu32(7, RDX, mem(RSI, RCX, 4, shapesAt));
    a_.jcc(CNE, bad);
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Plain));
    a_.jcc(CNE, bad);
    a_.aluI32(4, RDX, std::int32_t(kShapeIndexMask));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(vm_.shapeTable()));
    a_.mov(RDX, mem(RDI, RDX, 8));
    a_.mov(RAX, mem(RDX, kShapeProto));
    a_.aluI32(0, RCX, 1);
    a_.test(RAX, RAX);
    a_.jcc(CNE, walk);
    a_.alu32(7, RCX, mem(RSI, depthAt));
    a_.jcc(CNE, bad);
    // The keys, the object, and its shape while every key is its own (`forInMark`); each read again after a write, which
    // may let go of what a register held.
    a_.mov(RAX, mem(RSI, keysAt));
    write(in.a, RAX);
    a_.mov(RAX, R(in.b));
    write(in.c, RAX);
    if (code_->flags & (CodeBlock::kGenerator | CodeBlock::kAsync)) {
        a_.movImm(RAX, kUndefined);
    } else {
        Label notOwn, none, have;
        a_.mov(RAX, R(in.b));
        a_.mov32(RDX, mem(RAX, 0));
        entry(RDX);
        a_.cmpI8(mem(RSI, ownAt), 0);
        a_.jcc(CE, notOwn);
        a_.mov32(RAX, mem(RAX, 0));
        a_.or_(RAX, R14);
        a_.jmp(have);
        a_.bind(notOwn);  // (the entry's objects are plain, up to the last)
        a_.mov32(RDX, mem(RAX, 0));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&vm_.chainMark));
        a_.mov(RAX, mem(RAX, 0));
        a_.test(RAX, RAX);
        a_.jcc(CE, none);
        a_.or_(RAX, RDX);
        a_.jmp(have);
        a_.bind(none);
        a_.movImm(RAX, kUndefined);
        a_.bind(have);
    }
    write(in.c + 1u, RAX);
}

/// The place in the megamorphic table (of the VM in r12) of the object in rax and the key in rcx: into rdx, the table into rdi,
/// and into rsi the tag to be found there.
static void megaAt(Asm& a)
{
    a.mov32(RDX, mem(RAX, 0));
    a.mov(RSI, RCX);
    a.shiftI(4, RSI, 28);  // (`VM::megaTag`)
    a.or_(RSI, RDX);
    a.mov(RDI, RCX);
    a.shiftI(5, RDI, 4);  // (`VM::megaKeyPart`)
    a.add(RDX, RDI);
    a.shiftI(4, RDI, 6);
    a.add(RDX, RDI);
    a.mov(RDI, RCX);
    a.shiftI(5, RDI, 36);
    a.add(RDX, RDI);
    a.aluI32(4, RDX, (1 << VM::kMegaBits) - 1);
    a.shiftI(4, RDX, 4);
    a.mov(RDI, mem(R12, std::int32_t(offsetof(VM, megaRead))));
    a.add(RDX, RDI);
}

const IterStubs& iterStubs()
{
    static const IterStubs result = [] {
        IterStubs st;
        const IterLayout L = iterLayout();
        const ArrayIterLayout A = bi::arrayIterLayout();
        const TableLayout T = tableLayout();
        if (!T.ok)
            return st;
        Asm a;
        const auto step = [&](bool pair) {
            Label no, table, end, first, finish;
            a.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Iterator));
            a.jcc(CNE, no);
            a.testI8(mem(RSI, kHdrFlags), cellflags::kHasRare);  // (the state may be there: `JSObject::embeddedState`)
            a.jcc(CNE, no);
            a.cmpI8(mem(RSI, kHdrAux), 0);
            a.jcc(CNE, no);
            a.aluI(0, RSI, std::int32_t(JSObject::kHeaderBytes));
            if (!pair) {
                a.mov32(RAX, mem(RSI, L.family));
                a.mov(RAX, mem(R12, RAX, 8, kVmNativeNext));
                a.cmp(RAX, RCX);
                a.jcc(CNE, no);
            }
            a.cmpI8(mem(RSI, L.how), pair ? L.tablePairs : L.tableValues);
            a.jcc(CE, table);
            a.cmpI8(mem(RSI, L.how), pair ? A.arrayPairs : A.arrayValues);
            a.jcc(CNE, no);
            // Along an array.
            a.cmpI8(mem(RSI, A.finished), 0);
            a.jcc(CNE, end);
            a.mov(RDX, mem(RSI, A.target));
            a.test(RDX, R15);
            a.jcc(CNE, no);
            Label boxed;
            a.cmpI8(mem(RDX, kHdrCls), std::uint8_t(ObjClass::Array));
            a.jcc(CE, boxed);
            a.cmpI8(mem(RDX, kHdrCls), std::uint8_t(ObjClass::IntArray));
            a.jcc(CNE, no);
            a.bind(boxed);
            a.mov32(RDI, mem(RSI, A.index));
            a.alu32(7, RDI, mem(RDX, kArrayLength));
            a.jcc(CAE, finish);
            a.mov(RDX, mem(RDX, kArrayElems));
            a.mov(RAX, mem(RDX, RDI, 8));
            a.cmpI(RAX, std::int32_t(kHole));
            a.jcc(CE, no);
            if (pair) {
                a.mov(RCX, RAX);
                a.mov32(RAX, RDI);
                a.or_(RAX, R14);
            }
            a.aluI32(0, RDI, 1);
            a.mov32(mem(RSI, A.index), RDI);
            a.movImm(RDX, 1);
            a.ret();
            a.bind(finish);
            a.movI8(mem(RSI, A.finished), 1);
            a.bind(end);
            a.movImm(RDX, 2);
            a.ret();
            // Along a Map or a Set (`TableState::after`): the entry after the one it gave last, while that is where it was.
            a.bind(table);
            Label done;
            a.mov(RAX, mem(RSI, L.table));
            a.test(RAX, R15);
            a.jcc(CNE, end);
            a.mov(RDI, mem(RSI, L.state));
            a.mov(RDX, mem(RDI, T.entries));
            a.mov(RDI, mem(RDI, T.entries + 8));
            a.mov32(RAX, mem(RSI, L.at));
            a.aluI32(7, RAX, -1);
            a.jcc(CE, first);
            a.mov(RCX, RAX);
            a.shiftI(4, RCX, 5);
            a.add(RDX, RCX);
            a.cmp(RDX, RDI);
            a.jcc(CAE, no);
            a.mov(RCX, mem(RDX, L.seq));
            a.cmp(RCX, mem(RSI, L.last));
            a.jcc(CNE, no);
            a.aluI(0, RDX, 32);
            a.bind(first);
            a.cmp(RDX, RDI);
            a.jcc(CAE, done);
            a.cmpI8(mem(RDX, T.live), 0);
            a.jcc(CE, no);
            a.aluI32(0, RAX, 1);
            a.mov32(mem(RSI, L.at), RAX);
            a.mov(RCX, mem(RDX, L.seq));
            a.mov(mem(RSI, L.last), RCX);
            if (pair) {
                a.mov32(RCX, mem(RSI, L.second));
                a.mov(RAX, mem(RDX, T.key));
                a.mov(RCX, mem(RDX, RCX, 1));
            } else {
                a.mov32(RCX, mem(RSI, L.first));
                a.mov(RAX, mem(RDX, RCX, 1));
            }
            a.movImm(RDX, 1);
            a.ret();
            a.bind(done);
            a.movImm(RAX, kUndefined);
            a.mov(mem(RSI, L.table), RAX);
            a.movImm(RDX, 2);
            a.ret();
            a.bind(no);
            a.movImm(RDX, 0);
            a.ret();
        };
        step(false);
        a.align(16);
        const std::int32_t pairAt = a.here();
        step(true);
        CodeSpan span = allocateCode(a.buf.size());
        if (!span)
            return st;
        commitCode(span, a.buf.data(), a.buf.size());
        st.value = span.rx;
        st.pair = span.rx + pairAt;
        perfMapStub(st.value, std::size_t(pairAt), "iterValue");
        perfMapStub(st.pair, a.buf.size() - std::size_t(pairAt), "iterPair");
        return st;
    }();
    return result;
}

#if defined(__aarch64__)
  // (`TextStubs::flat`)
#endif

void* const* ropeStubs(VM& vm)
{
    static const auto result = [&vm] {
        std::array<void*, kMostRope + 1> st{};
        // The bytes after its size of a rope's cell, as `ContextImpl::newTraced` leaves them.
        static_assert(offsetof(StringCell, cellBytes) == 0 && kStrBits == 4 && offsetof(StringCell, rc) == 8 && kStrLength == 12);
        constexpr std::uint32_t kRopeFlags = StringCell::kRope | std::uint32_t(StringCell::kTag | StringCell::kInTraced) << 24;
        std::int32_t at[kMostRope + 2] = {};
        Asm a;
        for (std::uint32_t n = 2; n <= kMostRope; ++n) {
            Label no, small;
            const auto isText = [&] {
                a.testI8(mem(RAX, 7), StringCell::kTag);
                a.jcc(CE, no);
            };
            a.align(16);
            at[n] = a.here();
            a.alu32(6, R9, R9);
            a.alu32(6, RDX, RDX);  // (the empty pieces)
            Label number[kMostRope], text[kMostRope], empty[kMostRope], next[kMostRope], some, few;
            for (std::uint32_t k = 0; k < n; ++k) {
                a.mov(RAX, mem(RSI, std::int32_t(8 * k)));
                a.test(RAX, R15);
                a.jcc(CNE, number[k]);
                isText();
                a.bind(text[k]);
                a.mov32(RCX, mem(RAX, kStrLength));
                a.test32(RCX, RCX);
                a.jcc(CE, empty[k]);
                a.add(R9, RCX);
                a.bind(next[k]);
            }
            if (n > 2) {
                a.test32(RDX, RDX);
                a.jcc(CNE, some);
                a.bind(few);
            }
            a.testI8(mem(RDI, 0), elemprof::kRead);
            a.jcc(CNE, small);
            const std::uint32_t least = std::max(std::uint32_t(ContextImpl::kInternedLength) + 1, 8 * n);
            a.lea(RCX, mem(R9, -std::int32_t(least)));
            a.aluI(7, RCX, std::int32_t(StringCell::kFlatText - least));
            a.jcc(CAE, small);
            // The cell, as `ContextImpl::newTraced` makes it: what all strings of the VM have in common is copied from the first.
            const std::size_t bytes = sizeof(StringCell) + StringCell::ropeBytes(n);
            TraceHeap& heap = *vm.ctx.traced;
            const auto room = reinterpret_cast<char*>(heap.room(TraceHeap::Space::Links, bytes)) - reinterpret_cast<char*>(&heap);
            a.mov(RCX, mem(R12, std::int32_t(offsetof(VM, siteHeap))));
            a.aluI(0, RCX, std::int32_t(room));
            a.mov(RAX, mem(RCX, std::int32_t(offsetof(TraceHeap::Room, bump))));
            a.cmp(RAX, mem(RCX, std::int32_t(offsetof(TraceHeap::Room, end))));
            a.jcc(CE, no);
            a.lea(RDX, mem(RAX, std::int32_t(TraceHeap::usableSize(bytes))));
            a.mov(mem(RCX, std::int32_t(offsetof(TraceHeap::Room, bump))), RDX);
            a.movImm(RDX, std::uint64_t(kRopeFlags) << 32 | StringCell::Bytes::kNoShape | bytes);
            a.mov(mem(RAX, 0), RDX);
            a.mov(mem(RAX, 8), 0);  // (no count)
            a.mov32(mem(RAX, kStrLength), R9);
            a.mov(mem(RAX, std::int32_t(offsetof(StringCell, hash_))), 0);
            for (std::uint32_t k = 0; k < n; ++k) {
                a.mov(RDX, mem(RSI, std::int32_t(8 * k)));
                a.mov(mem(RAX, kStrChars + std::int32_t(8 * k)), RDX);
            }
            a.mov32(mem(RAX, kStrChars + std::int32_t(8 * n)), R8);
            a.ret();
            a.bind(small);
#if defined(__aarch64__)
            if (void* const flat = flatStub(vm, n)) {
                a.aluI(7, R9, std::int32_t(ContextImpl::kRopeLength));
                a.jcc(CAE, no);
                a.movImm(RAX, reinterpret_cast<std::uint64_t>(flat));
                a.jmp(RAX);
            }
#endif
            // A small number is the string that is its name, once there is one (`joinShort`).
            for (std::uint32_t k = 0; k < n; ++k) {
                a.bind(number[k]);
                a.sub(RAX, R14);
                a.aluI(7, RAX, std::int32_t(VM::kSmallIndexKeys));
                a.jcc(CAE, no);
                a.mov(RAX, mem(R12, RAX, 8, std::int32_t(offsetof(VM, smallIndexKeys))));
                a.test(RAX, RAX);
                a.jcc(CE, no);
                a.mov(mem(RSI, std::int32_t(8 * k)), RAX);
                a.jmp(text[k]);
            }
            // Of two, the other one is the text. Of more, two at least have some.
            for (std::uint32_t k = 0; k < n; ++k) {
                a.bind(empty[k]);
                if (n > 2) {
                    a.aluI32(0, RDX, 1);
                    a.jmp(next[k]);
                    continue;
                }
                a.mov(RAX, mem(RSI, std::int32_t(8 * (1 - k))));
                if (k == 0) {
                    a.test(RAX, R15);
                    a.jcc(CNE, no);
                    isText();
                }
                a.ret();
            }
            if (n > 2) {
                a.bind(some);
                a.aluI32(7, RDX, std::int32_t(n - 1));
                a.jcc(CB, few);
            }
            a.bind(no);
            a.movImm(RAX, 0);
            a.ret();
        }
        CodeSpan span = allocateCode(a.buf.size());
        if (!span)
            return st;
        commitCode(span, a.buf.data(), a.buf.size());
        at[kMostRope + 1] = std::int32_t(a.buf.size());
        for (std::uint32_t n = 2; n <= kMostRope; ++n) {
            st[n] = span.rx + at[n];
            perfMapStub(st[n], std::size_t(at[n + 1] - at[n]), "rope");
        }
        return st;
    }();
    return result.data();
}

void Baseline::nativeStep(void* stub, Label& no, Label& end)
{
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(stub));
    a_.callReg(RDI);
    Label after;
    a_.bind(after);  // (what the assembler knew of the registers the routine uses is gone)
    a_.aluI32(7, RDX, 1);
    a_.jcc(CB, no);
    a_.jcc(CNE, end);
}

/// The value at the place in rdx, of the object in rax: into rax. Uses rdx.
void megaLoad(Asm& a)
{
    Label other, out, have;
    a.mov(RDX, mem(RDX, kMegaWhere));
    a.cmpI(RDX, MegaPlace::kInPlace);
    a.jcc(CA, other);
    a.mov(RAX, mem(RAX, RDX, 1));
    a.jmp(have);
    a.bind(other);
    a.test(RDX, RDX);
    a.jcc(CS, out);
    a.mov(RAX, mem(RDX, 0));
    a.jmp(have);
    a.bind(out);
    a.mov(RAX, mem(RAX, kObjSlots));
    a.sub(RAX, RDX);
    a.mov(RAX, mem(RAX, -8));
    a.bind(have);
}

/// The place in the megamorphic table that says what the object in rax reads under the key in rcx, in rdx; none: `bad`. Uses
/// rsi, rdi.
void Baseline::megaFind(Label& bad)
{
    a_.test(RCX, R15);  // (a tag says which cell the key is, not that it is one)
    a_.jcc(CNE, bad);
    megaAt(a_);
    a_.cmp(RSI, mem(RDX, 0));
    a_.jcc(CNE, bad);
}

/// The key in rcx, when it is `null`, `undefined`, `true` or `false`: its name (`VM::wordNames`). Uses rdx.
void Baseline::wordName()
{
    Label not_;
    a_.cmpI(RCX, std::int32_t(kUndefined));
    a_.jcc(CA, not_);
    a_.movImm(RDX, reinterpret_cast<std::uint64_t>(vm_.wordNames));
    a_.mov(RCX, mem(RDX, RCX, 8));
    a_.bind(not_);
}

/// What the slot of a trap in rdx, with its holder in rdi (null: the object in rax), has: into rax. Uses rdx, rsi, rdi.
void Baseline::slotLoad()
{
    Label own, out, have;
    a_.mov32(RSI, mem(RDX, kMegaIndex));
    a_.test(RDI, RDI);
    a_.jcc(CE, own);
    a_.mov(RAX, RDI);
    a_.bind(own);
    a_.movzx8(RDI, mem(RAX, kHdrAux));
    a_.alu32(7, RSI, RDI);
    a_.jcc(CAE, out);
    a_.mov(RAX, mem(RAX, RSI, 8, kObjInline));
    a_.jmp(have);
    a_.bind(out);
    a_.alu32(5, RSI, RDI);
    a_.mov(RDX, mem(RAX, kObjSlots));
    a_.mov(RAX, mem(RDX, RSI, 8));
    a_.bind(have);
}

const ReadStubs& readStubs()
{
    static ReadStubs result = [] {
        ReadStubs st;
        Asm a;
        Label table, miss, none, out;
        a.mov32(RSI, mem(RCX, kIcShape));
        a.alu32(7, RSI, mem(RAX, 0));
        a.jcc(CNE, table);
        a.mov(RSI, mem(RCX, kIcHolder));
        a.test(RSI, RSI);
        a.jcc(CNE, table);
        a.mov32(RSI, mem(RCX, kIcNext));
        a.test32(RSI, RSI);
        a.jcc(CNE, table);
        a.mov32(RSI, mem(RCX, kIcIndex));
        a.movzx8(RDI, mem(RAX, kHdrAux));
        a.alu32(7, RSI, RDI);
        a.jcc(CAE, out);
        a.mov(RAX, mem(RAX, RSI, 8, kObjInline));
        a.movImm(RDX, 1);
        a.ret();
        a.bind(out);
        a.alu32(5, RSI, RDI);
        a.mov(RDX, mem(RAX, kObjSlots));
        a.mov(RAX, mem(RDX, RSI, 8));
        a.movImm(RDX, 1);
        a.ret();
        // The entry for the object's shape and the key; `own`: none that says what a getter answers for the object itself.
        const auto probe = [&a](bool own, Label& miss) {
            a.mov(RCX, RDX);
            if (own) {
                a.test(RCX, R15);  // (any value can come here)
                a.jcc(CNE, miss);
            }
            megaAt(a);
            a.cmp(RSI, mem(RDX, 0));
            a.jcc(CNE, miss);
            if (own) {
                a.mov(RSI, RDX);
                a.sub(RSI, RDI);
                a.shiftI(4, RSI, 2);
                a.add(RSI, RDI);
                a.cmpI32(mem(RSI, kMegaEntries + kMegaGetter), 0);
                a.jcc(CNE, miss);
            }
            megaLoad(a);
            a.movImm(RDX, 1);
            a.ret();
            a.bind(miss);
            a.movImm(RDX, 0);
            a.ret();
        };
        a.align(16);
        const std::int32_t tableAt = a.here();
        a.bind(table);
        a.testI8(mem(RCX, kIcFlags), InlineCache::kMegaSite);
        a.jcc(CE, miss);
        probe(false, miss);
        a.align(16);
        const std::int32_t plainAt = a.here();
        probe(true, none);
        CodeSpan span = allocateCode(a.buf.size());
        if (!span)
            return st;
        commitCode(span, a.buf.data(), a.buf.size());
        st.full = span.rx;
        perfMapStub(span.rx, a.buf.size(), "megaRead1");
        st.table = span.rx + tableAt;
        st.plain = span.rx + plainAt;
        return st;
    }();
    return result;
}

/// A named store that the shapes compiled into its place do not cover, by the megamorphic store cache of the VM in r12: the
/// object in rax, the value in rcx, the key in rdx. 1 into rdx when it is done, else 0, and the runtime does it.
/// Keeps rax and rcx. Uses rsi, rdi, r8.
void* storeStub()
{
    static void* const result = []() -> void* {
        Asm a;
        Label miss, write, room, out;
        a.mov32(RSI, mem(RAX, 0));
        a.imulI32(R8, RSI, std::int32_t(0x9E3779B1u));
        a.mov(RDI, RDX);
        a.shiftI(5, RDI, 4);
        a.imulI32(RDI, RDI, std::int32_t(0x85EBCA6Bu));
        a.alu32(6, R8, RDI);
        a.shiftI32(5, R8, 32 - int(VM::kMegaBits));
        static_assert(sizeof(MegaStore) == 32, "an entry is 32 bytes");
        a.shiftI(4, R8, 5);
        a.mov(RDI, mem(R12, std::int32_t(offsetof(VM, megaStores))));
        a.test(RDI, RDI);
        a.jcc(CE, miss);
        a.add(R8, RDI);
        a.alu32(7, RSI, mem(R8, std::int32_t(offsetof(MegaStore, shape))));
        a.jcc(CNE, miss);
        a.cmp(RDX, mem(R8, std::int32_t(offsetof(MegaStore, key))));
        a.jcc(CNE, miss);
        a.mov32(RSI, mem(R8, std::int32_t(offsetof(MegaStore, index))));
        a.movzx8(RDI, mem(RAX, kHdrAux));
        a.cmpI32(mem(R8, std::int32_t(offsetof(MegaStore, next))), 0);
        a.jcc(CE, write);
        // An add: the prototypes as they were, an object that may grow, a slot it has.
        Label chain;
        a.mov(RDX, mem(R8, std::int32_t(offsetof(MegaStore, validity))));
        a.test(RDX, RDX);
        a.jcc(CE, chain);
        a.cmpI32(mem(RDX, kValidityValid), 0);
        a.jcc(CE, miss);
        a.bind(chain);
        a.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kIsProto | cellflags::kNotExtensible));
        a.jcc(CNE, miss);
        a.lea(RDX, mem(RAX, RSI, 8, kObjInline));
        a.alu32(7, RSI, RDI);
        a.jcc(CB, room);
        a.alu32(5, RSI, RDI);
        a.mov(RDX, mem(RAX, kObjSlots));
        a.test(RDX, RDX);
        a.jcc(CE, miss);
        a.alu32(7, RSI, mem(RDX, -8));
        a.jcc(CAE, miss);
        a.lea(RDX, mem(RDX, RSI, 8));
        a.bind(room);
        a.mov32(R8, mem(R8, std::int32_t(offsetof(MegaStore, next))));
        a.mov32(mem(RAX, 0), R8);
        a.mov(mem(RDX, 0), RCX);
        a.movImm(RDX, 1);
        a.ret();
        a.bind(write);
        a.lea(RDX, mem(RAX, RSI, 8, kObjInline));
        a.alu32(7, RSI, RDI);
        a.jcc(CB, out);
        a.alu32(5, RSI, RDI);
        a.mov(RDX, mem(RAX, kObjSlots));
        a.lea(RDX, mem(RDX, RSI, 8));
        a.bind(out);
        a.mov(mem(RDX, 0), RCX);
        a.movImm(RDX, 1);
        a.ret();
        a.bind(miss);
        a.movImm(RDX, 0);
        a.ret();
        const CodeSpan span = allocateCode(a.buf.size());
        if (!span)
            return nullptr;
        commitCode(span, a.buf.data(), a.buf.size());
        perfMapStub(span.rx, a.buf.size(), "megaStore1");
        return span.rx;
    }();
    return result;
}

/// `trapAnswered` for `trapStub`: the bits of what the operation gives, or 0 with the exception pending.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTrapAnswered(VM* vm, std::uint64_t proxy, CellPtr key, std::uint64_t answer, std::uint64_t value,
                                                             std::uint32_t which) noexcept
{
    try {
        const JSValue v = trapAnswered(*vm, asObject(JSValue::raw(proxy)), key, JSValue::raw(answer), JSValue::raw(value), TrapSet::Which(which));
        return v.isException() ? 0 : v.bits;
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
    }
}

/// The name that a trap is given for the key in rdx: a string that is an atom, or a symbol; for a small integer the name the VM keeps
/// for it. (No trap sees a private name.)
static void trapName(Asm& a, Label& no)
{
    Label text, string, known;
    a.cmp(RDX, R14);
    a.jcc(CB, text);
    a.mov32(RDX, RDX);
    a.aluI32(7, RDX, std::int32_t(VM::kSmallIndexKeys));
    a.jcc(CAE, no);
    a.mov(RDX, mem(R12, RDX, 8, std::int32_t(offsetof(VM, smallIndexKeys))));
    a.test(RDX, RDX);
    a.jcc(CE, no);
    a.jmp(known);
    a.bind(text);
    a.test(RDX, R15);
    a.jcc(CNE, no);
    a.testI8(mem(RDX, 7), StringCell::kTag);
    a.jcc(CNE, string);
    a.cmpI8(mem(RDX, kGcKind), std::uint8_t(detail::CellKind::Symbol));
    a.jcc(CNE, no);
    a.cmpI8(mem(RDX, std::int32_t(offsetof(ecmascript::SymbolCell, isPrivate))), 0);
    a.jcc(CE, known);
    a.jmp(no);
    a.bind(string);
    a.cmpI8(mem(RDX, kStrInterned), 0);
    a.jcc(CE, no);
    a.bind(known);
}

/// An operation on a proxy (rax) whose handler has a trap in script for it, called from here as a getter is
/// (`Baseline::accessorCall`): the key in rdx, for a store the value in rcx, the trap's registers at r9 (undefined up to
/// `VM::stackInit`), the caller's `pc` told. 1 into rdx and into rax what the operation gives (a store: whether it was done), or
/// 0 with an exception pending; or 0 into rdx where nothing has happened and the runtime has to do it. `any`: the key may be
/// any value. Uses every register a call may.
static void* makeTrapStub(TrapSet::Which which, bool any)
{
    Asm a;
    Label miss, no, known, slots, have, args, done, other;
    const unsigned argc = which == TrapSet::kGet ? 3 : which == TrapSet::kSet ? 4 : 2;
    static_assert(CodeBlock::kRestRoom >= 4, "a trap's arguments go in as parameters");
    const auto object = [&](Reg r, ObjClass cls) {
        a.test(r, R15);
        a.jcc(CNE, no);
        a.cmpI8(mem(r, kHdrKind), kObjectKind);
        a.jcc(CNE, no);
        a.cmpI8(mem(r, kHdrCls), std::uint8_t(cls));
        a.jcc(CNE, no);
    };
    // (Five words: the stack is as compiled code has it where it calls.)
    a.push(RAX);
    a.push(RDX);
    a.push(RCX);
    a.push(R9);
    a.push(R9);
    if (any) {
        trapName(a, no);
        a.mov(mem(RSP, 24), RDX);
    }
    object(RAX, ObjClass::Proxy);
    // The trap, where the handler's `TrapSet` says it is (`quickTrap`).
    Label valid, own;
    a.mov(RSI, RAX);
    a.mov(RDI, mem(RSI, kProxyTraps));
    a.test(RDI, RDI);
    a.jcc(CE, no);
    a.mov(R8, mem(RSI, kProxyHandler));
    a.mov32(R10, mem(R8, 0));
    a.alu32(7, R10, mem(RDI, std::int32_t(offsetof(TrapSet, shape))));
    a.jcc(CNE, no);
    a.lea(RDI, mem(RDI, std::int32_t(offsetof(TrapSet, slot) + which * sizeof(TrapSet::Slot))));
    a.cmpI8(mem(RDI, kTrapKnown), 0);
    a.jcc(CE, no);
    a.mov(R10, mem(RDI, kTrapValidity));
    a.test(R10, R10);
    a.jcc(CE, valid);
    a.cmpI32(mem(R10, kValidityValid), 0);
    a.jcc(CE, no);
    a.bind(valid);
    a.mov32(R10, mem(RDI, std::int32_t(offsetof(TrapSet::Slot, index))));
    a.aluI32(7, R10, std::int32_t(VM::kMegaAbsent));
    a.jcc(CE, no);
    a.mov(RAX, mem(RDI, kTrapHolder));
    a.test(RAX, RAX);
    a.jcc(CNE, own);
    a.mov(RAX, R8);
    a.bind(own);
    a.movzx8(RDI, mem(RAX, kHdrAux));
    a.alu32(7, R10, RDI);
    a.jcc(CAE, slots);
    a.mov(RAX, mem(RAX, R10, 8, kObjInline));
    a.jmp(have);
    a.bind(slots);
    a.alu32(5, R10, RDI);
    a.mov(RAX, mem(RAX, kObjSlots));
    a.mov(RAX, mem(RAX, R10, 8));
    a.bind(have);
    // A compiled script function of this realm whose frame has room.
    object(RAX, ObjClass::Function);
    a.mov32(RDI, mem(RAX, kFnFlags));
    a.aluI32(4, RDI, std::int32_t(JSFunction::kNative | JSFunction::kRealmMask));
    a.alu32(7, RDI, mem(R12, kVmRealmBits));
    a.jcc(CNE, no);
    a.mov(RCX, mem(RAX, kFnCode));
    a.mov(R10, mem(RCX, kCbTier1));
    a.test(R10, R10);
    a.jcc(CE, no);
    a.testI32(mem(RCX, kCbFlags), CodeBlock::kClassConstructor | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen |
                                      CodeBlock::kNeedsArgs);  // (`kRestRegs`: up to `kRestRoom` arguments go in as parameters)
    a.jcc(CNE, no);
    a.mov32(RDI, mem(RCX, kCbNregs));
    a.lea(RDI, mem(R9, RDI, 8, 8));
    a.alu(7, RDI, mem(R12, kVmStackInit));
    a.jcc(CA, no);
    a.lea(R11, mem(R13, std::int32_t(sizeof(Frame))));
    a.alu(7, R11, mem(R12, kVmFrameLimit));
    a.jcc(CAE, no);
    a.cmpI32(mem(R12, kVmTicks), 1);
    a.jcc(CBE, no);
    a.alu(7, RSP, mem(R12, kVmStackFloor));
    a.jcc(CB, no);
    a.movI8(mem(RCX, kCbAge), 0);
    // The handler as `this`, and as many arguments as it has parameters.
    a.mov(mem(R9, 0), R8);
    a.movzx16(RDI, mem(RCX, kCbNparams));
    a.aluI32(7, RDI, 1);
    a.jcc(CB, args);
    a.mov(R8, mem(RSI, kProxyTarget));
    a.mov(mem(R9, 8), R8);
    a.aluI32(7, RDI, 2);
    a.jcc(CB, args);
    a.mov(mem(R9, 16), RDX);
    for (unsigned k = 3; k <= argc; ++k) {
        a.aluI32(7, RDI, std::int32_t(k));
        a.jcc(CB, args);
        a.mov(R8, mem(RSP, k == argc ? 32 : 16));  // (the receiver last; before it the value)
        a.mov(mem(R9, std::int32_t(8 * k)), R8);
    }
    // (Those there is no argument for are undefined.)
    Label more;
    a.movImm(R8, kUndefined);
    a.bind(more);
    a.aluI32(7, RDI, std::int32_t(argc));
    a.jcc(CBE, args);
    a.mov(mem(R9, RDI, 8, 0), R8);
    a.aluI32(5, RDI, 1);
    a.jmp(more);
    a.bind(args);
    a.dec32(mem(R12, kVmTicks));
    a.lea(RDI, mem(R11, std::int32_t(sizeof(Frame))));
    a.mov(mem(R12, kVmFrameTop), RDI);
    a.mov(mem(R11, kFrameCode), RCX);
    a.mov(mem(R11, kFrameFn), RAX);
    a.mov(mem(R11, kFramePc), 0);
    a.mov(mem(R11, kFrameR), R9);
    a.movImm(RDI, std::uint64_t(argc) << 32);
    a.mov(mem(R11, kFrameRetDst), RDI);
    a.mov(mem(R11, kFrameEntry - 1), std::int32_t(0x100));
    a.mov(mem(R11, kFrameNewTarget), std::int32_t(kUndefined));
    a.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
    a.mov(RSI, R11);
    a.mov(RDI, R9);
    a.mov(RDX, mem(R10, kTierEntry));
    a.callReg(RDX);
    a.pop(R9);
    a.pop(R9);
    a.pop(R8);
    a.pop(RDX);
    a.pop(RSI);
    for (unsigned k = 0; k <= argc; ++k)
        a.mov(mem(R9, std::int32_t(8 * k)), std::int32_t(kUndefined));
    a.test(RAX, RAX);
    a.jcc(CE, done);
    if (which != TrapSet::kGet) {
        a.cmpI(RAX, std::int32_t(kTrue));
        a.jcc(CNE, other);
    }
    if (which != TrapSet::kHas) {
        // A target known to limit no answer.
        a.mov(RDI, mem(RSI, kProxyTarget));
        a.mov(RDI, mem(RDI, 0));
        a.mov32(RCX, RDI);
        a.aluI32(4, RCX, std::int32_t(std::extent_v<decltype(VM::openTargets)> - 1));
        a.cmp(RDI, mem(R12, RCX, 8, kVmOpenTargets));
        a.jcc(CNE, other);
    }
    a.bind(done);
    a.movImm(RDX, 1);
    a.ret();
    a.bind(other);
    a.push(RSI);  // (one word, as above)
    a.mov(RDI, R12);
    a.mov(RCX, RAX);
    a.movImm(R9, which);
    a.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmTrapAnswered));
    a.callC(RAX);
    a.pop(RSI);
    a.movImm(RDX, 1);
    a.ret();
    a.bind(no);
    a.pop(R9);
    a.pop(R9);
    a.pop(RCX);
    a.pop(RDX);
    a.pop(RAX);
    a.movImm(RDX, 0);
    a.ret();
    const CodeSpan span = allocateCode(a.buf.size());
    if (!span)
        return nullptr;
    commitCode(span, a.buf.data(), a.buf.size());
    perfMapStub(span.rx, a.buf.size(), "trap");
    return span.rx;
}
static void* trapStub(TrapSet::Which which, bool any)
{
    static void* const stubs[TrapSet::kCount][2] = {{makeTrapStub(TrapSet::kGet, false), makeTrapStub(TrapSet::kGet, true)},
                                                    {makeTrapStub(TrapSet::kSet, false), makeTrapStub(TrapSet::kSet, true)},
                                                    {nullptr, makeTrapStub(TrapSet::kHas, true)}};
    return stubs[which][any];
}

/// For the graph tier: whether instruction `i` has run one trap so far, which `trapCall` then calls directly: the registers that its
/// frame may take, else 0.
std::uint32_t Baseline::trapSite(std::uint32_t i)
{
    const Op op = code_->code[i].opcode();
    if (!(op == Op::GetProp || op == Op::GetElem || op == Op::PutProp || op == Op::PutElem || op == Op::In) || i >= code_->callProf.size() || !code_->callProf[i])
        return 0;
    const CodeBlock* const C = vm_.codeByUid(code_->callProf[i]);
    if (!C)
        return 0;
    const VM::TrapPlace& place = vm_.trapPlaces[C->uid % std::size(vm_.trapPlaces)];
    if (!C->rootId() || place.uid != C->uid || capturesArgs(C, 4) ||
        (C->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kArgCount | CodeBlock::kClassConstructor)))
        return 0;
    const bool newTarget = std::any_of(C->code.begin(), C->code.end(), [](const Ins& in) {
        return in.opcode() == Op::NewTarget || in.opcode() == Op::SetNewTarget || in.opcode() == Op::SuperCall;
    });
    trapSites_.push_back({i, C->rootId(), place, std::uint16_t(C->nparams), newTarget});
    return graph::kAnyCalleeRegs;
}

/// The call of `trapStub` for the trap that `t` knows, in a frame past this one's registers: the proxy in rax, the key in rdx, and
/// this frame's `pc` told. On at `other` where it is not that trap, with both as they were, and at `done` with the answer in rax.
void Baseline::trapDirect(std::uint32_t i, const TrapSite& t, unsigned which, Label& other, Label& done)
{
    const Ins& in = code_->code[i];
    const bool get = which == TrapSet::kGet, set = which == TrapSet::kSet;
    const unsigned argc = get ? 3 : set ? 4 : 2;
    a_.mov(RSI, mem(RAX, kProxyHandler));
    a_.cmpI(RSI, std::int32_t(kNull));  // (a revoked proxy's)
    a_.jcc(CE, other);
    a_.cmpI32(mem(RSI, 0), std::int32_t(t.place.shape));
    a_.jcc(CNE, other);
    if (t.place.slot < t.place.inside) {
        a_.mov(R10, mem(RSI, kObjInline + 8 * t.place.slot));
    } else {
        a_.mov(R10, mem(RSI, kObjSlots));
        a_.mov(R10, mem(R10, 8 * (t.place.slot - t.place.inside)));
    }
    needObject(R10, other);
    a_.cmpI8(mem(R10, kHdrCls), std::uint8_t(ObjClass::Function));
    a_.jcc(CNE, other);
    a_.cmpI32(mem(R10, kFnRoot), std::int32_t(t.root));
    a_.jcc(CNE, other);
    a_.mov(RCX, mem(R10, kFnCode));
    a_.mov(R8, mem(RCX, kCbArgsEntry));
    a_.test(R8, R8);
    a_.jcc(CE, other);
    a_.cmpI32(mem(RCX, kCbNregs), std::int32_t(graph::kAnyCalleeRegs));
    a_.jcc(CAE, other);
    a_.mov32(RDI, mem(R12, kVmTicks));
    a_.aluI32(5, RDI, 1);
    a_.jcc(CBE, other);
    a_.mov32(mem(R12, kVmTicks), RDI);
    a_.movI8(mem(RCX, kCbAge), 0);
    a_.lea(R9, R(code_->nregs));
    a_.lea(R11, mem(R13, std::int32_t(sizeof(Frame))));
    a_.mov(mem(R11, kFrameCode), RCX);
    a_.mov(mem(R11, kFrameFn), R10);
    a_.mov(mem(R9, 0), RSI);
    a_.mov(RCX, mem(RAX, kProxyTarget));
    if (t.params >= 1)
        a_.mov(mem(R9, 8), RCX);
    if (t.params >= 2)
        a_.mov(mem(R9, 16), RDX);
    if (set && t.params >= 3) {
        a_.mov(RDI, R(in.c));
        a_.mov(mem(R9, 24), RDI);
    }
    if (which != TrapSet::kHas && t.params >= argc)
        a_.mov(mem(R9, std::int32_t(8 * argc)), RAX);
    for (unsigned r = argc + 1; r <= t.params; ++r)
        a_.mov(mem(R9, std::int32_t(8 * r)), std::int32_t(kUndefined));
    a_.lea(RDI, mem(R11, std::int32_t(sizeof(Frame))));
    a_.mov(mem(R12, kVmFrameTop), RDI);
    a_.mov(mem(R11, kFramePc), 0);
    a_.mov(mem(R11, kFrameR), R9);
    a_.movImm(RDI, std::uint64_t(argc) << 32);
    a_.mov(mem(R11, kFrameRetDst), RDI);
    a_.mov(mem(R11, kFrameEntry - 1), std::int32_t(0x100));
    if (t.newTarget) {
        a_.mov(mem(R11, kFrameNewTarget), std::int32_t(kUndefined));
        a_.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
    }
    a_.mov(RAX, RSI);
    a_.mov(RSI, R11);
    a_.mov(RDI, R9);
    a_.callReg(R8);
    a_.test(RAX, RAX);
    a_.jcc(CE, exception(i));
    // What it answered, checked as `trapStub` does. (The registers of this frame are as they were.)
    Label ask;
    if (!get) {
        a_.cmpI(RAX, std::int32_t(kTrue));
        a_.jcc(CNE, ask);
    }
    a_.mov(RSI, R(set ? in.a : get ? in.b : in.c));
    if (which != TrapSet::kHas) {
        a_.mov(RDI, mem(RSI, kProxyTarget));
        a_.mov(RDI, mem(RDI, 0));
        a_.mov32(RCX, RDI);
        a_.aluI32(4, RCX, std::int32_t(std::extent_v<decltype(VM::openTargets)> - 1));
        a_.cmp(RDI, mem(R12, RCX, 8, kVmOpenTargets));
        a_.jcc(CNE, ask);
    }
    a_.jmp(done);
    a_.bind(ask);
    a_.mov(RCX, RAX);
    a_.mov(RSI, R(set ? in.a : get ? in.b : in.c));
    if (in.opcode() == Op::GetProp || in.opcode() == Op::PutProp) {
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_->atoms[set ? in.b : in.c]));
    } else {
        a_.mov(RDX, R(in.opcode() == Op::GetElem ? in.c : in.b));
        trapName(a_, exception(i));  // (it had one before)
    }
    if (set)
        a_.mov(R8, R(in.c));
    a_.mov(RDI, R12);
    a_.movImm(R9, which);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmTrapAnswered));
    a_.callC(RAX);
    a_.test(RAX, RAX);
    a_.jcc(CE, exception(i));
    a_.jmp(done);
}

/// Before the runtime is asked for instruction `i`: the operation of a proxy with a trap (`trapStub`), then on at `join`.
void Baseline::trapCall(std::uint32_t i, Label& join)
{
    const Ins& in = code_->code[i];
    const Op op = in.opcode();
    const bool set = op == Op::PutProp || op == Op::PutElem, elem = op == Op::GetElem || op == Op::PutElem, has = op == Op::In;
    if (!(ssa_ || graph_) || !(set || elem || has || op == Op::GetProp))
        return;
    void* const stub = trapStub(set ? TrapSet::kSet : has ? TrapSet::kHas : TrapSet::kGet, elem || has);
    if (!stub)
        return;
    Label no, primitive;
    // A name read on a string or a number: what the prototype has by the table. (Not what a string has itself.)
    double numeric;
    const bool named = op == Op::GetProp && megaTable() && readStubs().table && code_->atoms[in.c] != vm_.atoms.length &&
                       !canonicalNumericIndex(code_->atoms[in.c], &numeric);
    a_.mov(RAX, R(set ? in.a : has ? in.c : in.b));
    needObject(RAX, named ? primitive : no);
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Proxy));
    a_.jcc(CNE, no);
    if (elem || has)
        a_.mov(RDX, R(op == Op::GetElem ? in.c : in.b));
    else
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_->atoms[set ? in.b : in.c]));
    if (set)
        a_.mov(RCX, R(in.c));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + length(i)]));
    a_.mov(mem(R13, kFramePc), RDI);
    Label other, answered;
    const auto direct = std::find_if(trapSites_.begin(), trapSites_.end(), [&](const TrapSite& t) { return t.at == i; });
    if (direct != trapSites_.end()) {
        if (elem || has)
            trapName(a_, no);
        trapDirect(i, *direct, set ? TrapSet::kSet : has ? TrapSet::kHas : TrapSet::kGet, other, answered);
        a_.bind(other);
    }
    a_.lea(R9, R(code_->nregs));
    if (set && direct != trapSites_.end())
        a_.mov(RCX, R(in.c));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(stub));
    a_.callReg(RDI);
    Label after;
    a_.bind(after);  // (what the assembler knew of the registers the routine uses is gone)
    a_.test(RDX, RDX);
    a_.jcc(CE, no);
    a_.test(RAX, RAX);
    a_.jcc(CE, exception(i));
    a_.bind(answered);
    if (!set) {
        write(in.a, RAX);
        a_.jmp(join);
    } else if (code_->strictAt(i)) {
        a_.cmpI(RAX, std::int32_t(kTrue));
        a_.jcc(CE, join);
        a_.mov(RDI, R12);
        a_.movImm(RSI, i);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&helperThunk<jitTrapRefused>));
        a_.callC(RAX);
        a_.jmp(exception(i));
    } else {
        a_.jmp(join);
    }
    if (named) {
        static constexpr InlineCache kTableOnly = [] {
            InlineCache ic{};
            ic.flags = InlineCache::kMegaSite;
            return ic;
        }();
        Label number, proto;
        a_.jmp(no);
        a_.bind(primitive);
        a_.test(RAX, R14);
        a_.jcc(CNE, number);
        a_.test(RAX, R15);
        a_.jcc(CNE, no);
        a_.testI8(mem(RAX, 7), StringCell::kTag);
        a_.jcc(CE, no);
        a_.mov(RAX, mem(R12, vmOffset(&vm_.protos.string)));
        a_.jmp(proto);
        a_.bind(number);
        a_.mov(RAX, mem(R12, vmOffset(&vm_.protos.number)));
        a_.bind(proto);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&kTableOnly));
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_->atoms[in.c]));
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(readStubs().table));
        a_.callReg(RDI);
        Label back;
        a_.bind(back);
        a_.test(RDX, RDX);
        a_.jcc(CE, no);
        write(in.a, RAX);
        a_.jmp(join);
    }
    a_.bind(no);
}

/// `R[in.a].key = R[in.c]`, the object in rax, as `storeStub` does it, else `bad`.
void Baseline::megaPut(std::uint32_t i, const Ins& in, Label& bad)
{
    void* const stub = storeStub();
    if (!stub) {
        a_.jmp(bad);
        return;
    }
    a_.mov(RCX, R(in.c));
    a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_->atoms[in.b]));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(stub));
    a_.callReg(RDI);
    Label after;
    a_.bind(after);  // (what the assembler knew of the registers the routine uses is gone)
    a_.test(RDX, RDX);
    a_.jcc(CE, bad);
}

/// The object in rax: its property `key` as `readStubs` finds it (`cached`: what the place's cache holds now first),
/// else `bad`.
void Baseline::megaProbe(std::uint32_t i, const Ins& in, const InlineCache* ic, Key key, Label& bad, bool cached)
{
    const ReadStubs& st = readStubs();
    if (!megaTable() || !st.full) {
        a_.jmp(bad);
        return;
    }
    a_.movImm(RCX, reinterpret_cast<std::uint64_t>(ic));
    a_.movImm(RDX, reinterpret_cast<std::uint64_t>(key));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(cached ? st.full : st.table));
    a_.callReg(RDI);
    Label after;
    a_.bind(after);  // (what the assembler knew of the registers the routine uses is gone)
    a_.test(RDX, RDX);
    a_.jcc(CE, bad);
    writeCounting(in.a);
}

void Baseline::cachedRead(std::uint32_t i, const Ins& in, const InlineCache* ic, Label& bad)
{
    // The object in rax: an own data property where the site's cache says, read from the cache as it is now.
    a_.movImm(RCX, reinterpret_cast<std::uint64_t>(ic));
    a_.mov32(RSI, mem(RCX, kIcShape));
    a_.alu32(7, RSI, mem(RAX, 0));
    a_.jcc(CNE, bad);
    a_.mov(RSI, mem(RCX, kIcHolder));
    a_.test(RSI, RSI);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RCX, kIcNext));
    a_.test32(RSI, RSI);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RCX, kIcIndex));
    Label out, have;
    a_.movzx8(RDI, mem(RAX, kHdrAux));
    a_.alu32(7, RSI, RDI);
    a_.jcc(CAE, out);
    a_.mov(RAX, mem(RAX, RSI, 8, kObjInline));
    a_.jmp(have);
    a_.bind(out);
    a_.alu32(5, RSI, RDI);
    a_.mov(RDX, mem(RAX, kObjSlots));
    a_.mov(RAX, mem(RDX, RSI, 8));
    a_.bind(have);
    writeCounting(in.a);
}

/// A getter (`set` false: `a = b.key`) or a setter (`a.key = c`) where the site has found it, called like a script
/// function without the runtime.
void Baseline::accessorCall(std::uint32_t i, const Ins& in, const CodeLook::Prop& p, bool set)
{
    // The accessor's frame goes above this function's registers: `this` (not counted: the receiver register holds it until
    // the call is done) and a setter's argument (counted as a register's value is: the setter may assign its parameter),
    // nothing else but the parameters there is no value for.
    const unsigned recv = set ? in.a : in.b;
    Label& bad = slow(i, set ? &helperThunk<jitPutProp> : &helperThunk<jitGetProp>);
    throws_.emplace_back(i, Label{});
    Label& exc = throws_.back().second;
    const std::int32_t thisAt = std::int32_t(8 * code_->nregs);
    a_.mov(RAX, R(recv));
    needCell(RAX, bad);
    Label found;
    // (A place of more shapes than its cache has: `VM::accessors` knows the rest.)
    const bool mega = !set && p.mega;
    for (std::uint8_t k = 0; k < p.n; ++k) {
        const CodeLook::Way& w = p.ways[k];
        Label next;
        const bool last = !mega && k + 1 == p.n;
        a_.cmpI32(mem(RAX, 0), std::int32_t(w.shape));
        a_.jcc(CNE, last ? bad : next);
        if (w.holder) {
            hold(w.validity);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(w.validity));
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, bad);
            holderRead(w.holder, w.index, std::uint32_t(w.aux));
        } else {
            a_.mov(RAX, slotMemOf(w.aux, w.index));
        }
        if (!last)
            a_.jmp(found);
        a_.bind(next);
    }
    if (mega) {
        needObject(RAX, bad);
        a_.mov(RDI, R12);
        a_.mov(RSI, RAX);
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_->atoms[in.c]));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(static_cast<std::uint64_t (*)(VM*, JSObject*, Key) noexcept>(
                           [](VM* vm, JSObject* o, Key key) noexcept { return reinterpret_cast<std::uint64_t>(accessorOf(*vm, o, key)); })));
        a_.callC(RAX);
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
    }
    a_.bind(found);
    a_.mov(RAX, mem(RAX, set ? kGsSetter : kGsGetter));
    needObject(RAX, bad);
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
    a_.jcc(CNE, bad);
    testScriptHere(mem(RAX, kFnFlags), RCX);
    a_.jcc(CNE, bad);
    a_.mov(RCX, mem(RAX, kFnCode));
    a_.mov(RDX, mem(RCX, kCbTier1));
    a_.test(RDX, RDX);
    a_.jcc(CE, bad);
    a_.movI8(mem(RCX, kCbAge), 0);
    a_.testI32(mem(RCX, kCbFlags), CodeBlock::kClassConstructor | CodeBlock::kGenerator | CodeBlock::kAsync |
                                       CodeBlock::kAsyncGen | CodeBlock::kNeedsArgs);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RCX, kCbNregs));
    a_.lea(R9, mem(RBX, thisAt));
    // The frame and one past it filled: the stack is never filled closer than 8 to its end (`VM::fillStack`).
    a_.lea(R10, mem(R9, RSI, 8, 8));
    a_.alu(7, R10, mem(R12, kVmStackInit));
    a_.jcc(CA, bad);
    topFrame();
    a_.alu(7, R11, mem(R12, kVmFrameLimit));
    a_.jcc(CAE, bad);
    a_.cmpI32(mem(R12, kVmTicks), 1);
    a_.jcc(CBE, bad);
    a_.alu(7, RSP, mem(R12, kVmStackFloor));
    a_.jcc(CB, bad);
    a_.mov(RDI, R(recv));
    a_.mov(mem(R9, 0), RDI);
    if (set) {
        a_.mov(RDI, R(in.c));
        a_.mov(mem(R9, 8), RDI);
    }
    clearWindow(set ? 1 : 0);
    a_.dec32(mem(R12, kVmTicks));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + length(i)]));
    a_.mov(mem(R13, kFramePc), RDI);
    topFrame();
    a_.lea(RDI, mem(R11, std::int32_t(sizeof(Frame))));
    a_.mov(mem(R12, kVmFrameTop), RDI);
    a_.mov(mem(R11, kFrameCode), RCX);
    a_.mov(mem(R11, kFrameFn), RAX);
    a_.mov(mem(R11, kFramePc), 0);
    a_.mov(mem(R11, kFrameR), R9);
    // (A setter has its one argument, which its return leaves to this frame; its result goes nowhere.)
    a_.movImm(RDI, set ? (std::uint64_t(1) << 32) | in.a : std::uint64_t(in.a));
    a_.mov(mem(R11, kFrameRetDst), RDI);
    a_.mov(mem(R11, kFrameEntry - 1), std::int32_t(0x100));
    a_.mov(mem(R11, kFrameNewTarget), std::int32_t(kUndefined));
    a_.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
    a_.mov(RSI, R11);
    a_.mov(RDI, R9);
    a_.mov(RDX, mem(RDX, kTierEntry));
    a_.callReg(RDX);
    if (set) {
        // The argument as the setter left it, and its result: let go of (the result parked where `this` was meanwhile).
        a_.mov(mem(RBX, thisAt), RAX);
        a_.mov(RCX, mem(RBX, thisAt + 8));
        a_.mov(mem(RBX, thisAt + 8), std::int32_t(kUndefined));
        a_.mov(RAX, mem(RBX, thisAt));
        a_.mov(mem(RBX, thisAt), std::int32_t(kUndefined));
        a_.test(RAX, RAX);
        a_.jcc(CE, exc);
        return;
    }
    a_.mov(mem(RBX, thisAt), std::int32_t(kUndefined));
    a_.test(RAX, RAX);
    a_.jcc(CE, exc);
    write(in.a, RAX);
}

/// `f(...list)`, `new F(...list)`: the arguments spread over the window by the runtime, which pushes the frame of a compiled script callee
/// as a call's long way does; entered from here, not through the runtime.
void Baseline::callSpread(std::uint32_t i, const Ins& in)
{
    // (The runtime notes a script callee for the merging inliner, which runs it in place behind a test of the list.)
    if (code_->callProf.empty())
        code_->callProf.assign(code_->code.size(), 0);
    if (code_->elemProf.empty())
        code_->elemProf.assign(code_->code.size(), 0);
    throws_.emplace_back(i, Label{});
    Label& exc = throws_.back().second;
    Label stepIt, native, done;
    if (in.opcode() == Op::CallSpread && spreadSite(i, exc)) {
        write(in.a, RAX);
        return;
    }
    a_.mov(RDI, R12);
    a_.movImm(RSI, i);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitCallSpread));
    a_.callC(RAX);
    a_.test(RDX, RDX);
    a_.jcc(CE, stepIt);
    a_.cmpI(RDX, 1);
    a_.jcc(CE, native);
    a_.mov(RSI, RAX);
    a_.mov(RDI, mem(RAX, kFrameR));
    a_.callReg(RDX);
    a_.bind(native);
    a_.test(RAX, RAX);
    a_.jcc(CE, exc);
    write(in.a, RAX);
    // The arguments past this frame's registers, let go of now the call is over (`VM::argsHigh`).
    a_.lea(RSI, R(code_->nregs));
    a_.cmp(RSI, mem(R12, kVmArgsHigh));
    a_.jcc(CAE, done);
    a_.mov(RDI, R12);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitArgsDone));
    a_.callC(RAX);
    a_.jmp(done);
    a_.bind(stepIt);
    callStep(i);
    a_.cmpI(RAX, std::int32_t(kStepFall));
    a_.jcc(CNE, tail_);
    a_.bind(done);
}

void Baseline::putProp(std::uint32_t i, const Ins& in)
{
    if (const CodeLook::Prop p = propAt(i); p.kind == CodeLook::Prop::Accessor) {
        // Setters, found where the site has found them: called like script functions, without the runtime.
        accessorCall(i, in, p, true);
        return;
    }
    const std::uint16_t cacheId = code_->code[i + 1].a;
    const InlineCache* ic = cacheId != kNoCache ? &code_->caches[cacheId] : nullptr;
    if (!ic || ic->shape == 0 || ic->holder) {
        if (!ic) {
            helperOp(i, &helperThunk<jitPutProp>);
            return;
        }
        // Nothing seen yet when this code was made: a write where the site's cache says when it runs.
        Label& bad = slow(i, &helperThunk<jitPutProp>);
        Label done;
        a_.mov(RAX, R(in.a));
        needObject(RAX, bad);
        cachedWrite(i, in, ic, done, bad);
        a_.bind(done);
        return;
    }
    Label& bad = slow(i, &helperThunk<jitPutProp>);
    Label done;
    a_.mov(RAX, R(in.a));
    needObject(RAX, bad);
    if (ic->flags & InlineCache::kMegaSite) {
        megaPut(i, in, bad);
        return;
    }
    // The shapes the site has seen: its inline cache, then the entries of its `PolyCache`.
    struct Seen
    {
        std::uint32_t shape, index, next;
        ValidityCell* validity;
    };
    std::vector<Seen> seen{{ic->shape, ic->index, ic->next, ic->validity}};
    if (ic->pad && ic->pad <= code_->poly.size()) {
        const PolyCache& pc = code_->poly[ic->pad - 1];
        for (std::uint8_t k = 0; k < pc.n; ++k)
            if (pc.e[k].kind == PolyEntry::Write || pc.e[k].kind == PolyEntry::Add)
                seen.push_back({pc.e[k].shape, pc.e[k].index, pc.e[k].kind == PolyEntry::Add ? pc.e[k].next : 0u, pc.e[k].validity});
    }
    for (const Seen& s : seen) {
        Label next;
        a_.cmpI32(mem(RAX, 0), std::int32_t(s.shape));
        a_.jcc(CNE, next);
        putPropKnown(in, s.shape, s.index, s.next, s.validity, bad);
        a_.jmp(done);
        a_.bind(next);
    }
    // Another shape: where the site's cache says now, out of line.
    Label& probeIn = coldLabels_.emplace_back();
    Label& back = coldLabels_.emplace_back();
    a_.jmp(probeIn);
    cold_.push_back([this, i, in, ic, &probeIn, &back, &bad]() {
        a_.bind(probeIn);
        cachedWrite(i, in, ic, back, bad);
        a_.jmp(back);
    });
    a_.bind(done);
    a_.bind(back);
}

void Baseline::cachedWrite(std::uint32_t i, const Ins& in, const InlineCache* ic, Label& done, Label& bad)
{
    // The object in rax: an own writable data property where the site's cache says, as the cache is now, or a store by the
    // megamorphic cache, to which the site may have gone since. Jumps to `done`, or falls through.
    (void)i;
    a_.movImm(RCX, reinterpret_cast<std::uint64_t>(ic));
    Label one;
    a_.testI8(mem(RCX, kIcFlags), InlineCache::kMegaSite);
    a_.jcc(CE, one);
    megaPut(i, in, bad);
    a_.jmp(done);
    a_.bind(one);
    a_.mov32(RSI, mem(RCX, kIcShape));
    a_.alu32(7, RSI, mem(RAX, 0));
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RCX, kIcNext));
    a_.test32(RSI, RSI);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RCX, kIcIndex));
    Label out, have;
    a_.movzx8(RDI, mem(RAX, kHdrAux));
    a_.alu32(7, RSI, RDI);
    a_.jcc(CAE, out);
    a_.lea(RDX, mem(RAX, RSI, 8, kObjInline));
    a_.jmp(have);
    a_.bind(out);
    a_.alu32(5, RSI, RDI);
    a_.mov(RDX, mem(RAX, kObjSlots));
    a_.lea(RDX, mem(RDX, RSI, 8));
    a_.bind(have);
    a_.mov(RCX, R(in.c));
    storeSlot();
}

/// The store of `in` to the object in rax, whose shape is known: to its slot `index`, or (`next`) as the property that moves it
/// to that shape.
void Baseline::putPropKnown(const Ins& in, std::uint32_t shape, std::uint32_t index, std::uint32_t next, ValidityCell* validity, Label& bad)
{
    if (next == 0) {
        // A store of what the slot holds already changes nothing and counts nothing.
        Label same;
        slotAddress(shape, index);
        a_.mov(RCX, R(in.c));
        a_.cmp(RCX, mem(RDX, 0));
        a_.jcc(CE, same);
        storeSlot();
        a_.bind(same);
        return;
    }
    if (validity) {
        hold(validity);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(validity));
        a_.cmpI32(mem(RCX, kValidityValid), 0);
        a_.jcc(CE, bad);
    }
    a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kIsProto | cellflags::kNotExtensible));
    a_.jcc(CNE, bad);
    addSlot(shape, index, bad);
    a_.mov(RCX, R(in.c));
    a_.mov(mem(RDX, 0), RCX);
    a_.mov32(mem(RAX, 0), std::int32_t(next));
}

/// The address of the slot a property added to the object in rax, of shape `shape`, gets, in rdx: in place, or in the buffer
/// it has, if that has room; else `bad`.
void Baseline::addSlot(std::uint32_t shape, std::uint32_t index, Label& bad)
{
    const Shape* s = liveShape(shape);
    addSlotOf(s ? s->aux : -1, index, bad);
}

void Baseline::addSlotOf(std::int32_t aux, std::uint32_t index, Label& bad)
{
    if (aux < 0) {
        a_.jmp(bad);
        return;
    }
    const std::uint32_t in = std::uint32_t(aux);
    if (index < in) {
        a_.lea(RDX, mem(RAX, kObjInline + std::int32_t(8 * index)));
        return;
    }
    a_.mov(RDX, mem(RAX, kObjSlots));
    a_.test(RDX, RDX);
    a_.jcc(CE, bad);
    a_.cmpI32(mem(RDX, -8), std::int32_t(index - in));
    a_.jcc(CBE, bad);
    a_.lea(RDX, mem(RDX, std::int32_t(8 * (index - in))));
}

void Baseline::getSuperProp(std::uint32_t i, const Ins& in)
{
    // The slot the helper found last time, while the function's home object is the same and its chain unchanged.
    if (code_->superCaches.empty())
        code_->superCaches.assign(code_->code.size(), SuperCache{});
    const SuperCache* sc = &code_->superCaches[i];
    Label& bad = slow(i, &helperThunk<jitGetSuperProp>);
    a_.mov(RAX, mem(R13, kFrameFn));
    a_.test(RAX, RAX);
    a_.jcc(CE, bad);
    a_.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
    a_.jcc(CE, bad);
    a_.mov(RAX, mem(RAX, kObjSlots));
    a_.mov(RAX, mem(RAX, -16));
    a_.mov(RAX, mem(RAX, kRareHome));
    a_.movImm(RCX, reinterpret_cast<std::uint64_t>(sc));
    a_.cmp(RAX, mem(RCX, kSuperHome));
    a_.jcc(CNE, bad);
    a_.mov(RDX, mem(RCX, kSuperValidity));
    a_.cmpI32(mem(RDX, kValidityValid), 0);
    a_.jcc(CE, bad);
    a_.mov(RDX, mem(RCX, kSuperSlot));
    a_.mov(RAX, mem(RDX, 0));
    writeCounting(in.a);
}

void Baseline::getElem(std::uint32_t i, const Ins& in)
{
    using E = ElemKind;
    Label& bad = slow(i, &helperThunk<jitGetElem>);
    Label typed, done, notInt;
    const bool priv = privateSites();
    a_.mov(RAX, R(in.b));
    a_.mov(RCX, R(in.c));
    Label noObject;
    needInt(RCX, notInt);
    a_.test32(RCX, RCX);
    a_.jcc(CS, bad);
    needObject(RAX, noObject);
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
    a_.jcc(CNE, typed);
    a_.mov32(RCX, RCX);
    Label holeRead;
    a_.alu32(7, RCX, mem(RAX, kArrayLength));
    a_.jcc(CAE, holeRead);
    a_.mov(RDX, mem(RAX, kArrayElems));
    a_.mov(RAX, mem(RDX, RCX, 8));
    a_.cmpI(RAX, std::int32_t(kHole));
    a_.jcc(CE, holeRead);
    noteElem(i, elemprof::kArray, RDX);
    writeCounting(in.a);
    a_.jmp(done);
    // A hole, or past the end, of a plain array whose prototypes have no elements: undefined.
    a_.bind(holeRead);
    a_.mov(RAX, R(in.b));
    if (plainHoleGuard(RDX, bad, i)) {
        a_.movImm(RAX, kUndefined);
        writeCounting(in.a);
        a_.jmp(done);
    } else {
        a_.jmp(bad);
    }

    a_.bind(typed);
    Label otherKind, ints, args;
    a_.movzx8(RDX, mem(RAX, kHdrCls));
    a_.aluI32(7, RDX, std::int32_t(ObjClass::IntArray));
    a_.jcc(CE, ints);
    a_.aluI32(7, RDX, std::int32_t(ObjClass::Arguments));
    a_.jcc(CE, args);
    a_.aluI32(7, RDX, std::int32_t(ObjClass::TypedArray));
    a_.jcc(CNE, otherKind);
    a_.mov32(RCX, RCX);
    a_.alu32(7, RCX, mem(RAX, kTypedLength));
    a_.jcc(CAE, bad);
    a_.movzx8(RDX, mem(RAX, kTypedKind));
    a_.mov(RSI, mem(RAX, kTypedData));
    Label f64, i32, u32, u8, s8, i16, u16, f32;
    using namespace elemprof;
    kindDispatch(i, {{E::Float64, kFloat64, &f64}, {E::Int32, kInt32, &i32}, {E::Uint32, kOtherTyped, &u32}, {E::Uint8, kUint8, &u8},
                     {E::Uint8Clamped, kOtherTyped, &u8}, {E::Int8, kOtherTyped, &s8}, {E::Int16, kOtherTyped, &i16},
                     {E::Uint16, kOtherTyped, &u16}, {E::Float32, kOtherTyped, &f32}}, bad);
    Label intResult;
    a_.bind(f64);
    a_.movsdLoad(0, mem(RSI, RCX, 8));
    Label box;
    a_.jmp(box);
    a_.bind(f32);
    a_.movssLoad(0, mem(RSI, RCX, 4));
    a_.cvtss2sd(0, 0);
    a_.bind(box);
    deliverDouble(in.a);
    a_.jmp(done);
    a_.bind(i32);
    a_.mov32(RAX, mem(RSI, RCX, 4));
    a_.jmp(intResult);
    a_.bind(u32);
    a_.mov32(RAX, mem(RSI, RCX, 4));
    a_.test32(RAX, RAX);
    a_.jcc(CS, bad);  // (no int32: `jitGetElem` takes note)
    a_.jmp(intResult);
    a_.bind(u8);
    a_.movzx8(RAX, mem(RSI, RCX, 1));
    a_.jmp(intResult);
    a_.bind(s8);
    a_.movsx8(RAX, mem(RSI, RCX, 1));
    a_.jmp(intResult);
    a_.bind(i16);
    a_.movsx16(RAX, mem(RSI, RCX, 2));
    a_.jmp(intResult);
    a_.bind(u16);
    a_.movzx16(RAX, mem(RSI, RCX, 2));
    a_.bind(intResult);
    deliverInt(in.a);
    a_.jmp(done);
    // `arguments`: its elements are values, as an array's; a hole or past the end goes the long way (its prototype is not an
    // array's). Noted, for the optimizing tier's read of it in place.
    a_.bind(args);
    {
        a_.mov32(RCX, RCX);
        a_.alu32(7, RCX, mem(RAX, kArrayLength));
        a_.jcc(CAE, bad);
        noteElem(i, elemprof::kArguments, RDX);
        a_.mov(RDX, mem(RAX, kArrayElems));
        a_.mov(RAX, mem(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, bad);
        writeCounting(in.a);
        a_.jmp(done);
    }
    // An array of int32s: read as one of values is (a hole is the same there).
    a_.bind(ints);
    a_.mov32(RCX, RCX);
    a_.alu32(7, RCX, mem(RAX, kArrayLength));
    a_.jcc(CAE, holeRead);
    a_.mov(RDX, mem(RAX, kArrayElems));
    a_.mov(RAX, mem(RDX, RCX, 8));
    a_.cmpI(RAX, std::int32_t(kHole));
    a_.jcc(CE, holeRead);
    noteElem(i, elemprof::kIntArray, RDX);
    writeCounting(in.a);
    a_.jmp(done);
    // An array of doubles: read by code all functions share (`KindStubs`).
    a_.bind(otherKind);
    if (Asm::kStubs && kindStubs().get) {
        a_.mov32(RCX, RCX);
        a_.callStub(kindStubs().get);
        a_.aluI32(7, RDX, 1);
        a_.jcc(CB, holeRead);
        a_.jcc(CE, bad);
        noteElemIn(i, RDX, RSI, RCX);
        writeCounting(in.a);
        a_.jmp(done);
    } else {
        a_.jmp(bad);
    }
    a_.bind(notInt);
    if (priv) {
        Label another;
        privateSlot(i, bad, megaTable() ? &another : nullptr);
        a_.mov(RAX, mem(RDX, 0));
        writeCounting(in.a);
        a_.jmp(done);
        a_.bind(another);
    }
    if (megaTable()) {
        // By a name or a symbol: where the table says objects of the shape find it (its keys are atoms, compared by address).
        needObject(RAX, bad);
        Label dict;
        wordName();
        megaFind(dict);
        megaLoad(a_);
        noteElem(i, elemprof::kNamed, RDX);
        writeCounting(in.a);
        a_.jmp(done);
        // Not there: an object of many names answers from its own table (a loop over thousands of names misses the
        // megamorphic table at every read), before the general read.
        a_.bind(dict);
        a_.mov(RDI, R12);
        a_.mov(RSI, RAX);
        a_.mov(RDX, RCX);
        a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitDictRead));
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
        noteElem(i, elemprof::kOther, RDX);
        writeCounting(in.a);
    } else if (!priv) {
        a_.jmp(bad);
    }
    a_.jmp(done);
    a_.bind(noObject);
    {
        // A character of a string, one the runtime keeps made.
        a_.mov(RAX, R(in.b));
        needString(RAX, bad);
        a_.mov32(RCX, RCX);
        a_.alu32(7, RCX, mem(RAX, kStrLength));
        a_.jcc(CAE, bad);
        stringChars(RAX, RDX, bad);
        a_.movzx16(RCX, mem(RDX, RCX, 2));
        a_.aluI32(7, RCX, 255);
        a_.jcc(CA, bad);
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&vm_.smallStrings[0]));
        a_.mov(RAX, mem(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kUndefined));
        a_.jcc(CE, bad);
        noteElem(i, elemprof::kString, RDX);
        writeCounting(in.a);
    }
    a_.bind(done);
}

void Baseline::defPrivate(std::uint32_t i, const Ins& in)
{
    // `#x = v` of a class body: the field added the way the site added it last, to an object of that shape.
    if (!privateSites()) {
        emitStep(i);
        return;
    }
    Label& bad = slow(i, &helperThunk<jitDefPrivate>);
    a_.mov(RAX, R(in.a));
    a_.mov(RCX, R(in.b));
    a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_->privCacheAt(i)));
    a_.cmp(RCX, mem(RDX, kPrivKey));
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RDX, kPrivNext));
    a_.test32(RSI, RSI);
    a_.jcc(CE, bad);
    needObject(RAX, bad);
    a_.mov32(RSI, mem(RDX, kPrivShape));
    a_.alu32(7, RSI, mem(RAX, 0));
    a_.jcc(CNE, bad);
    a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kIsProto | cellflags::kNotExtensible));
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RDX, kPrivIndex));
    a_.movzx8(RDI, mem(RAX, kHdrAux));
    a_.alu32(7, RSI, RDI);
    a_.jcc(CAE, bad);
    a_.mov(RCX, R(in.c));
    a_.mov(mem(RAX, RSI, 8, kObjInline), RCX);
    a_.mov32(RSI, mem(RDX, kPrivNext));
    a_.mov32(mem(RAX, 0), RSI);
}

void Baseline::putElem(std::uint32_t i, const Ins& in)
{
    using E = ElemKind;
    Label& bad = slow(i, &helperThunk<jitPutElem>);
    Label isNumber, typed, done, notInt;
    const bool priv = privateSites();
    a_.mov(RAX, R(in.a));
    a_.mov(RCX, R(in.b));
    needInt(RCX, priv ? notInt : bad);
    a_.test32(RCX, RCX);
    a_.jcc(CS, bad);
    needObject(RAX, bad);
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
    a_.jcc(CNE, typed);
    a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
    a_.jcc(CNE, bad);
    a_.mov32(RCX, RCX);
    a_.alu32(7, RCX, mem(RAX, kArrayLength));
    Label append;
    a_.jcc(CAE, append);
    a_.mov(RDX, mem(RAX, kArrayElems));
    a_.lea(RDX, mem(RDX, RCX, 8));
    a_.mov(RDI, mem(RDX, 0));
    a_.cmpI(RDI, std::int32_t(kHole));
    Label hole;
    a_.jcc(CE, hole);
    noteElem(i, elemprof::kArray, RSI);
    a_.mov(RSI, R(in.c));
    retain(RSI);
    a_.test(RSI, R14);
    a_.jcc(CNE, isNumber);
    unpackAt(RAX, RCX);
    {
        Label stored;
        a_.jmp(stored);
        a_.bind(isNumber);
        packAt(RAX, RCX);
        a_.bind(stored);
    }
    a_.mov(RDI, mem(RDX, 0));
    a_.mov(mem(RDX, 0), RSI);
    release(RDI);
    a_.jmp(done);

    // A hole of a plain array (no properties of its own, the usual prototype chain, which has not changed since): nothing
    // can intercept the store.
    a_.bind(hole);
    {
        if (!plainHoleGuard(RDI, bad, i)) {
            a_.jmp(bad);
        } else {
            noteElem(i, elemprof::kArray, RSI);
            Label stored;
            a_.mov(RSI, R(in.c));
            retain(RSI);
            a_.test(RSI, R14);
            a_.jcc(CE, stored);
            packAt(RAX, RCX);
            a_.bind(stored);
            a_.mov(mem(RDX, 0), RSI);
            a_.jmp(done);
        }
    }

    a_.bind(append);
    a_.mov(RSI, R(in.c));
    appendAt(false, bad, i);
    noteElem(i, elemprof::kArray, RSI);
    a_.jmp(done);

    // A typed array takes a number; one past its end is ignored.
    a_.bind(typed);
    Label otherKind, ints;
    a_.movzx8(RDX, mem(RAX, kHdrCls));
    a_.aluI32(7, RDX, std::int32_t(ObjClass::IntArray));
    a_.jcc(CE, ints);
    a_.aluI32(7, RDX, std::int32_t(ObjClass::TypedArray));
    a_.jcc(CNE, otherKind);
    a_.mov(RDI, R(in.c));
    a_.test(RDI, R14);
    a_.jcc(CE, bad);
    a_.mov32(RCX, RCX);
    a_.alu32(7, RCX, mem(RAX, kTypedLength));
    a_.jcc(CAE, done);
    a_.movzx8(RDX, mem(RAX, kTypedKind));
    a_.mov(RSI, mem(RAX, kTypedData));
    Label f64, i32, i8, i16, f32;
    using namespace elemprof;
    kindDispatch(i, {{E::Float64, kFloat64, &f64}, {E::Int32, kInt32, &i32}, {E::Uint32, kOtherTyped, &i32},
                     {E::Uint8, kUint8, &i8}, {E::Int8, kOtherTyped, &i8}, {E::Int16, kOtherTyped, &i16},
                     {E::Uint16, kOtherTyped, &i16}, {E::Float32, kOtherTyped, &f32}}, bad);
    a_.bind(f64);
    loadNumber(0, RDI, RDX);
    a_.movsdStore(mem(RSI, RCX, 8), 0);
    a_.jmp(done);
    a_.bind(f32);
    loadNumber(0, RDI, RDX);
    a_.cvtsd2ss(0, 0);
    a_.movssStore(mem(RSI, RCX, 4), 0);
    a_.jmp(done);
    a_.bind(i32);
    int32From(RAX, RDI, bad);
    a_.mov32(mem(RSI, RCX, 4), RAX);
    a_.jmp(done);
    a_.bind(i8);
    int32From(RAX, RDI, bad);
    a_.mov8(mem(RSI, RCX, 1), RAX);
    a_.jmp(done);
    a_.bind(i16);
    int32From(RAX, RDI, bad);
    a_.mov16(mem(RSI, RCX, 2), RAX);
    if (priv) {
        a_.jmp(done);
        a_.bind(notInt);
        privateSlot(i, bad);
        a_.mov(RCX, R(in.c));
        storeSlot();
    }
    a_.jmp(done);
    // An array of int32s or of doubles (never frozen, always extensible) takes what it holds, with nothing to count or
    // let go of. An int32 over an element of an array of int32s: here. The rest (right behind the last, a double) by
    // code all functions share (`KindStubs`); anything else is the runtime's, which changes the array's kind.
    a_.bind(ints);
    a_.mov(RSI, R(in.c));
    needInt(RSI, otherKind);
    a_.mov32(RCX, RCX);
    a_.alu32(7, RCX, mem(RAX, kArrayLength));
    a_.jcc(CAE, otherKind);
    a_.mov(RDX, mem(RAX, kArrayElems));
    a_.lea(RDX, mem(RDX, RCX, 8));
    a_.cmpI(mem(RDX, 0), std::int32_t(kHole));
    a_.jcc(CE, otherKind);
    a_.mov(mem(RDX, 0), RSI);
    noteElem(i, elemprof::kIntArray, RDI);
    a_.jmp(done);
    a_.bind(otherKind);
    if (Asm::kStubs && kindStubs().put) {
        a_.mov32(RCX, RCX);
        // The stub also stores behind the last element, which a prototype may intercept as it may a store into a hole.
        Label within;
        a_.alu32(7, RCX, mem(RAX, kArrayLength));
        a_.jcc(CB, within);
        if (!plainHoleGuard(RDX, bad, i))
            a_.jmp(bad);
        a_.bind(within);
        a_.mov(RSI, R(in.c));
        a_.callStub(kindStubs().put);
        a_.test32(RDX, RDX);
        a_.jcc(CE, bad);
        noteElemIn(i, RDX, RSI, RCX);
    } else {
        a_.jmp(bad);
    }
    a_.bind(done);
}

void Baseline::initProp(std::uint32_t i, const Ins& in)
{
    const CodeLook::Prop p = propAt(i);
    // (A literal takes new properties, the object that a class gives a field perhaps not.)
    auto takes = [&](Label& bad) {
        if (definesField(*code_, i)) {
            a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kNotExtensible));
            a_.jcc(CNE, bad);
        }
    };
    if (p.kind == CodeLook::Prop::General) {
        helperOp(i, &helperThunk<jitInitProp>);
        return;
    }
    if (p.kind == CodeLook::Prop::Shared) {
        const InlineCache* const ic = &code_->caches[code_->code[i + 1].a];
        // The cache learned nothing before this code was made (a literal not run yet): what it learns later, read here
        // as the helper reads it. An inline slot only.
        Label& bad = slow(i, &helperThunk<jitInitProp>);
        a_.mov(RAX, R(in.a));
        a_.movImm(RSI, reinterpret_cast<std::uint64_t>(ic));
        a_.cmpI32(mem(RSI, std::int32_t(offsetof(InlineCache, next))), 0);
        a_.jcc(CE, bad);
        a_.mov32(RCX, mem(RSI, std::int32_t(offsetof(InlineCache, shape))));
        a_.alu32(7, RCX, mem(RAX, 0));
        a_.jcc(CNE, bad);
        takes(bad);
        a_.mov32(RCX, mem(RSI, std::int32_t(offsetof(InlineCache, index))));
        a_.movzx8(RDX, mem(RAX, kHdrAux));
        a_.alu32(7, RCX, RDX);
        a_.jcc(CAE, bad);
        a_.lea(RDX, mem(RAX, RCX, 8, kObjInline));
        a_.mov(RCX, R(in.c));
        a_.mov(mem(RDX, 0), RCX);
        a_.movImm(RSI, reinterpret_cast<std::uint64_t>(ic));
        a_.mov32(RCX, mem(RSI, std::int32_t(offsetof(InlineCache, next))));
        a_.mov32(mem(RAX, 0), RCX);
        return;
    }
    Label& bad = slow(i, &helperThunk<jitInitProp>);
    a_.mov(RAX, R(in.a));
    a_.cmpI32(mem(RAX, 0), std::int32_t(p.ways[0].shape));
    a_.jcc(CNE, bad);
    takes(bad);
    addSlotOf(p.ways[0].aux, p.ways[0].index, bad);
    a_.mov(RCX, R(in.c));
    a_.mov(mem(RDX, 0), RCX);
    a_.mov32(mem(RAX, 0), std::int32_t(p.next));
}

/// The address of the global object's property the record of instruction `i` names, into rdx; `bad` when the record is
/// not for the global object as it is now. Clobbers rax and rcx.
void Baseline::globalRecSlot(std::uint32_t i, Label& bad, bool write)
{
    // (On a helper: the global object of the block's realm, whichever runs meanwhile.)
    const std::uint64_t* const seen = look_ ? wordsAt(i) : nullptr;
    const std::uint64_t word = seen ? seen[0] : reinterpret_cast<std::uint64_t>(vm_.global) | std::uint64_t(vm_.global->h.aux) << 48;
    const std::uint64_t watch = seen ? seen[1] : reinterpret_cast<std::uint64_t>(vm_.globalWatch.get());
    const std::int32_t aux = std::int32_t(word >> 48);
    code_->ensureGlobalRecs();
    a_.movImm(RCX, reinterpret_cast<std::uint64_t>(code_->globalRecAt(i)));
    a_.mov32(RAX, mem(RCX, 0));
    a_.alu32(7, RAX, mem(R12, kVmGlobalEpoch));
    a_.jcc(CNE, bad);
    a_.mov32(RAX, mem(RCX, 4));
    if (write && watch) {
        // A slot whose value optimized code relies on is written by the runtime.
        Label plain;
        a_.aluI32(7, RAX, std::int32_t(VM::kWatchable));
        a_.jcc(CAE, plain);
        a_.movImm(RDX, watch);
        a_.testI8(mem(RDX, RAX, 1), VM::kWatched);
        a_.jcc(CNE, bad);
        a_.bind(plain);
    }
    Label outside, have;
    a_.movImm(RDX, word << 16 >> 16);
    a_.aluI32(7, RAX, aux);
    a_.jcc(CAE, outside);
    a_.lea(RDX, mem(RDX, RAX, 8, kObjInline));
    a_.jmp(have);
    a_.bind(outside);
    a_.mov(RDX, mem(RDX, kObjSlots));
    a_.aluI32(5, RAX, aux);
    a_.lea(RDX, mem(RDX, RAX, 8));
    a_.bind(have);
}

void Baseline::getGlobal(std::uint32_t i, const Ins& in)
{
    // Self-healing: where the property is now is kept in a record the helper rewrites, so the code stays good after the
    // global object grows or changes.
    Label& stale = slow(i, &helperThunk<jitGetGlobal>);
    globalRecSlot(i, stale);
    a_.mov(RAX, mem(RDX, 0));
    writeCounting(in.a);
    return;
}

void Baseline::putGlobal(std::uint32_t i, const Ins& in)
{
    Label& stale = slow(i, &helperThunk<jitPutGlobal>);
    globalRecSlot(i, stale, true);
    a_.mov(RCX, R(in.b));
    retain(RCX);
    a_.mov(RSI, mem(RDX, 0));
    a_.mov(mem(RDX, 0), RCX);
    release(RSI);
    return;
}

void Baseline::call(std::uint32_t i, const Ins& in)
{
    Label& bad = slow(i);
    throws_.emplace_back(i, Label{});
    Label& exc = throws_.back().second;
    Label helper, enter, native, afterCall;
    const unsigned base = in.b, argc = in.c;
    // (A deferred frame's hold no counts: `clearWindow` leaves them, however many there are.)
    // `super(...)` is such a call too, as a construction: the frame says so, and its `new.target` is this frame's.
    const bool isSuper = in.opcode() == Op::SuperCall;
    const bool fast = in.opcode() == Op::Call || isSuper;
    // The natives done in place (`a.push(v)`, `s.charCodeAt(i)`, `String.fromCharCode(c)`, `Math.floor(x)`, a native
    // through `f.call(...)`) are for the callee a site most likely has: a method read by name just before the call, when
    // that name is such a native's on the built-in that has it, or a global that is one. A callee that came another way
    // (a local, a parameter, a variable of a function around this one) is seldom one of them, and each site would carry
    // several hundred bytes for all of them: such a native is then called as any other is, below.
    bool pushInPlace = false, charInPlace = false, fromCharInPlace = false, mathInPlace = false, callOfInPlace = false;
    if (in.opcode() == Op::Call) {
        auto ownData = [&](JSObject* o, Key name) {
            std::uint8_t attrs = 0;
            JSValue* slot = !o ? nullptr : o == vm_.global ? vm_.globalVar(*code_, name, &attrs) : o->findOwn(vm_, name, &attrs);
            return slot && !(attrs & attr::kAccessor) ? *slot : JSValue::undefined();
        };
        // (The instruction that last wrote a register, among the few before `before`: the callee is read just before its
        // arguments are made.)
        auto lastWriter = [&](std::uint32_t before, unsigned reg) -> std::int64_t {
            std::uint32_t seen = 0;
            for (std::uint32_t j = before; j-- > 0 && seen < 64;) {
                if (code_->code[j].opcode() == Op::Cache)
                    continue;
                ++seen;
                if (opt::writesReg(*code_, j, reg))
                    return j;
            }
            return -1;
        };
        auto likely = [&](JSValue v) {
            if (!isFunction(v))
                return;
            auto* f = static_cast<JSFunction*>(asObject(v));
            if (!(f->flags & JSFunction::kNative) || !f->rare())
                return;
            const FastNative nat = f->rare()->native;
            pushInPlace |= argc <= 1 && nat == (argc == 1 ? arrayPushNative() : arrayPopNative());
            charInPlace |= argc == 1 && nat == stringCharNative();
            fromCharInPlace |= argc == 1 && nat == stringFromCharCodeNative();
            mathInPlace |= argc == 1 && nat == mathUnaryNative();
            callOfInPlace |= argc > 0 && vm_.functionCallNative && nat == vm_.functionCallNative;
        };
        if (const std::int64_t j = lastWriter(i, in.b); j >= 0) {
            const Ins& r = code_->code[std::size_t(j)];
            if ((r.opcode() == Op::GetGlobal || r.opcode() == Op::GetGlobalOrUndef) && r.a == in.b) {
                likely(ownData(vm_.global, code_->atoms[r.b]));
            } else if (r.opcode() == Op::GetProp && r.a == in.b) {
                const Key name = code_->atoms[r.c];
                // (`Math.floor`, `String.fromCharCode`: a property of a global object.)
                const std::int64_t k = r.b != in.b ? lastWriter(std::uint32_t(j), r.b) : -1;
                const Ins* g = k >= 0 ? &code_->code[std::size_t(k)] : nullptr;
                const JSValue holder = g && g->opcode() == Op::GetGlobal && g->a == r.b ? ownData(vm_.global, code_->atoms[g->b]) : JSValue::undefined();
                if (isObject(holder))
                    likely(ownData(asObject(holder), name));
                for (JSObject* proto : {vm_.protos.array, vm_.protos.string, vm_.protos.function})
                    likely(ownData(proto, name));
            }
        }
    }
    // (`f(x)` of a variable: where optimized code is made with no script function met yet, a function of `Math` is worth its few
    // instructions.)
    mathInPlace |= in.opcode() == Op::Call && argc == 1 && (ssa_ || graph_) && i < code_->callProf.size() && !code_->callProf[i];
    // The sequence for a callee in `calleeReg` with `nargs` arguments; a native callee goes to `isNative`. `note`: the callee is
    // noted in the site's profile.
    auto fastCall = [&](unsigned calleeReg, unsigned nargs, bool note, Label& isNative, Label& miss) {
            // A script function that is compiled, takes at least as many parameters as there are arguments and needs nothing
            // the interpreter's call sequence does on the side: its frame is pushed here.
            a_.mov(RAX, R(calleeReg));
            needObject(RAX, miss);
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
            a_.jcc(CNE, miss);
            testScriptHere(mem(RAX, kFnFlags), RCX);
            a_.jcc(CNE, isNative);
            a_.mov(RCX, mem(RAX, kFnCode));
            // Optimized code at a site that has called more than one function already: what it calls next changes nothing
            // (a stub call on each change of callee, every call at a site that alternates).
            // (The newer compilers go on until there is no room for another: merging takes in up to four.)
            if (note && (ssa_ || graph_) && i < code_->callTargetAt.size() && code_->callTargetAt[i]) {
                const CodeBlock::CallTargets& t = code_->callTargets[code_->callTargetAt[i] - 1];
                note = !t.more;
            }
            if (note) {
                noteCalled(i);
            }
            a_.mov(RDX, mem(RCX, kCbTier1));
            a_.test(RDX, RDX);
            a_.jcc(CE, miss);
            a_.movI8(mem(RCX, kCbAge), 0);
            // A callee with an `arguments` array or a rest parameter (in a deferred frame) goes out of the way, to the same
            // checks and then the array made (`captureArgs`): the one flags test covers it.
            const bool capture = !isSuper;
            const std::int32_t refused = (isSuper ? 0 : std::int32_t(CodeBlock::kClassConstructor)) | CodeBlock::kGenerator | CodeBlock::kAsync |
                                         CodeBlock::kAsyncGen;
            // (Tested after the checks, which are the same for it.)
            Label cap, back;
            a_.testI32(mem(RCX, kCbFlags), capture ? refused : refused | capturing(nargs));
            a_.jcc(CNE, miss);
            auto checks = [&] {
                // (Arguments past the parameters: in a deferred frame they sit in registers the callee's code sees to.)
                a_.mov32(RSI, mem(RCX, kCbNregs));
                a_.lea(R9, R(calleeReg + 1));
                // The frame and one past it filled: the stack is never filled closer than 8 to its end (`VM::fillStack`).
                a_.lea(R10, mem(R9, RSI, 8, 8));
                a_.alu(7, R10, mem(R12, kVmStackInit));
                a_.jcc(CA, miss);
                topFrame();
                a_.alu(7, R11, mem(R12, kVmFrameLimit));
                a_.jcc(CAE, miss);
                a_.cmpI32(mem(R12, kVmTicks), 1);
                a_.jcc(CBE, miss);
                a_.alu(7, RSP, mem(R12, kVmStackFloor));
                a_.jcc(CB, miss);
                // What the frame sits on: caller registers above the arguments hold stale values; the call sequence of the
                // interpreter lets them go. Plain values are overwritten here; a cell takes the long way.
                clearWindow(nargs);
                if (!isSuper) {
                    // A sloppy function called with no `this` gets the global object; with a primitive one, an object of
                    // it, which the long way makes.
                    Label thisOk, someThis;
                    a_.testI32(mem(RCX, kCbFlags), CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis);
                    a_.jcc(CNE, thisOk);
                    a_.mov(RDI, R(calleeReg + 1));
                    a_.aluI(4, RDI, -9);
                    a_.cmpI(RDI, std::int32_t(kNull));
                    a_.jcc(CNE, someThis);
                    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(vm_.global));
                    a_.mov(R(calleeReg + 1), RDI);
                    a_.jmp(thisOk);
                    a_.bind(someThis);
                    a_.mov(RDI, R(calleeReg + 1));
                    needObject(RDI, miss);
                    a_.bind(thisOk);
                }
            };
            checks();
            if (capture) {
                a_.testI32(mem(RCX, kCbFlags), capturing(nargs));
                a_.jcc(CNE, cap);
            }
            a_.bind(back);
            a_.dec32(mem(R12, kVmTicks));
            a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
            a_.mov(mem(R13, kFramePc), RDI);
            topFrame();
            a_.lea(RDI, mem(R11, std::int32_t(sizeof(Frame))));
            a_.mov(mem(R12, kVmFrameTop), RDI);
            a_.mov(mem(R11, kFrameCode), RCX);
            a_.mov(mem(R11, kFrameFn), RAX);
            a_.mov(mem(R11, kFramePc), 0);
            a_.mov(mem(R11, kFrameR), R9);
            a_.movImm(RDI, (std::uint64_t(nargs) << 32) | in.a);
            a_.mov(mem(R11, kFrameRetDst), RDI);
            a_.mov(mem(R11, kFrameEntry - 1), std::int32_t(isSuper ? 0x101 : 0x100));
            if (isSuper) {
                a_.mov(RDI, mem(R13, kFrameNewTarget));
                a_.mov(mem(R11, kFrameNewTarget), RDI);
            } else {
                a_.mov(mem(R11, kFrameNewTarget), std::int32_t(kUndefined));
            }
            a_.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
            a_.mov(RSI, R11);
            a_.mov(RDI, R9);
            a_.mov(RDX, mem(RDX, isSuper ? kTierCtor : kTierEntry));
            a_.jmp(enter);
            if (capture) {
                a_.bind(cap);
                captureArgs(i, calleeReg, nargs, exc, back);
            }

    };
    Label nativeBody, viaTrampoline, prepared;
    // What the runtime reads of this frame while it runs: where it is, and how far its registers go.
    auto tellFrame = [&] {
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
        a_.mov(mem(R13, kFramePc), RDI);
        a_.lea(RDI, R(code_->nregs));
        a_.mov(mem(R12, kVmStackTop), RDI);
    };
    // The usual case of a native (`Rare::direct`): `fn`, or what is in r8 when there is none.
    auto callDirect = [&](DirectNative fn) {
        a_.mov(RDI, R12);
        a_.lea(RSI, R(base + 1));
        a_.movImm(RDX, argc);
        if (fn)
            a_.movImm(R8, reinterpret_cast<std::uint64_t>(fn));
        a_.callC(R8);
    };
    if (in.opcode() == Op::Call && (ssa_ || graph_)) {
        // The native function the callee most likely is (a constant, or the method of that name of a built-in
        // prototype), when nothing is done in place for it: one compare, then its call. Any other callee goes on below.
        // (What a register most likely holds, read back through the instructions: wrong is harmless, the callee is compared.)
        auto writerOf = [&](std::uint32_t before, unsigned reg) -> std::int64_t {
            for (std::uint32_t j = before; j-- > 0;) {
                if (code_->code[j].opcode() == Op::Cache)
                    continue;
                if (opt::writesReg(*code_, j, reg))
                    return j;
            }
            return -1;
        };
        auto dataOf = [&](JSObject* o, Key name) {
            std::uint8_t attrs = 0;
            JSValue* slot = !o ? nullptr : o == vm_.global ? vm_.globalVar(*code_, name, &attrs) : o->findOwn(vm_, name, &attrs);
            return slot && !(attrs & attr::kAccessor) ? *slot : JSValue::undefined();
        };
        JSValue guess[2] = {JSValue::undefined(), JSValue::undefined()};
        if (const std::int64_t j = writerOf(i, in.b); j >= 0) {
            const Ins& r = code_->code[std::size_t(j)];
            if (r.opcode() == Op::GetGlobal && r.a == in.b) {
                guess[0] = dataOf(vm_.global, code_->atoms[r.b]);
            } else if (r.opcode() == Op::GetProp && r.a == in.b) {
                const std::int64_t k = r.b != in.b ? writerOf(std::uint32_t(j), r.b) : -1;
                const Ins* g = k >= 0 ? &code_->code[std::size_t(k)] : nullptr;
                const JSValue holder = g && g->opcode() == Op::GetGlobal && g->a == r.b ? dataOf(vm_.global, code_->atoms[g->b]) : JSValue::undefined();
                if (isObject(holder))
                    guess[0] = dataOf(asObject(holder), code_->atoms[r.c]);
                if (!isFunction(guess[0])) {
                    // (Not a property of that object itself, `arr.map` of a global array: a method of a prototype.)
                    guess[0] = JSValue::undefined();
                    unsigned found = 0;
                    for (JSObject* proto : {vm_.protos.string, vm_.protos.array, vm_.protos.map, vm_.protos.set, vm_.protos.object,
                                            vm_.protos.number, vm_.protos.regexp, vm_.protos.promise, vm_.protos.function}) {
                        const JSValue v = found < 2 ? dataOf(proto, code_->atoms[r.c]) : JSValue::undefined();
                        if (isFunction(v) && (found == 0 || guess[0] != v))
                            guess[found++] = v;
                    }
                }
            }
        }
        for (const JSValue callee : guess) {
            if (!isFunction(callee))
                continue;
            auto* f = static_cast<JSFunction*>(asObject(callee));
            if (!(f->flags & JSFunction::kNative) || !f->rare() || !f->rare()->boundTarget.isUndefined())
                continue;
            const FastNative nat = f->rare()->native;
            if (nat == arrayPushNative() || nat == arrayPopNative() || nat == stringCharNative() || nat == stringFromCharCodeNative() ||
                nat == mathUnaryNative() || nat == vm_.functionCallNative)
                continue;
            holdValue(callee);
            a_.mov(RAX, R(base));
            a_.movImm(RCX, callee.bits);
            a_.cmp(RAX, RCX);
#if !defined(_WIN32)
            if (f->flags & JSFunction::kLeaf) {
                // A leaf (`JSFunction::kLeaf`) known here: its function and data as constants. It neither allocates nor runs
                // anything, so the frame's `pc` and the stack top need not be told.
                Label other;
                a_.jcc(CNE, other);
                a_.mov(RDI, R12);
                a_.mov(RSI, R(base + 1));
                a_.lea(RDX, R(base + 2));
                a_.movImm(RCX, argc);
                a_.movImm(R8, reinterpret_cast<std::uint64_t>(f->rare()->nativeData));
                a_.movImm(RAX, reinterpret_cast<std::uint64_t>(nat));
                a_.callC(RAX);
                a_.jmp(native);
                a_.bind(other);
                continue;
            }
#endif
            if (nat == reflectOpNative() && callsThrough(vm_, f) && argc >= 2) {
                // The getter goes into the window as the call's callee, on the receiver and with no arguments.
                Label other, slow, miss, ask;
                a_.jcc(CNE, other);
                if (vm_.megaTable() && readStubs().plain) {
                    a_.mov(RAX, R(base + 2));
                    needObject(RAX, ask);
                    a_.mov(RDX, R(base + 3));
                    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(readStubs().plain));
                    a_.callReg(RDI);
                    Label after;
                    a_.bind(after);  // (what the assembler knew of the registers the routine uses is gone)
                    a_.test(RDX, RDX);
                    a_.jcc(CNE, native);
                }
                a_.bind(ask);
                tellFrame();
                a_.mov(RDI, R12);
                a_.mov(RSI, R(base + 2));
                a_.mov(RDX, R(base + 3));
                a_.mov(RCX, R(base + (argc > 2 ? 4 : 2)));
                a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmReflectGet));
                a_.callC(RAX);
                a_.cmpI(RDX, 1);
                a_.jcc(CE, native);
                a_.jcc(CB, slow);
                a_.mov(R(base), RAX);
                a_.mov(RCX, R(base + (argc > 2 ? 4 : 2)));
                a_.mov(R(base + 1), RCX);
                a_.movImm(RCX, kUndefined);
                for (unsigned k = 0; k < argc; ++k)
                    a_.mov(R(base + 2 + k), RCX);
                fastCall(base, 0, false, miss, miss);
                a_.bind(miss);
                a_.mov(RDI, R12);
                a_.movImm(RSI, i);
                a_.movImm(RDX, kOtherCall);
                a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitCallWith));
                a_.callC(RAX);
                a_.jmp(prepared);
                a_.bind(slow);
                a_.mov(RAX, R(base));
                a_.jmp(viaTrampoline);
                a_.bind(other);
                continue;
            }
            if (callsThrough(vm_, f)) {
                Label other;
                a_.jcc(CNE, other);
                if (graph_ && argc == 2 && nat == vm_.functionApplyNative && vm_.siteCode[unsigned(Site::CallApply)] &&
                    i < code_->callTargetAt.size() && code_->callTargetAt[i] && code_->callTargets[code_->callTargetAt[i] - 1].viaApply) {
                    // (`noteApplied` has seen it.)
                    a_.movImm(RSI, i);
                    siteCall(Site::CallApply);
                    a_.aluI32(7, RDX, 1);
                    a_.jcc(CBE, native);  // (0 where it threw)
                }
                tellFrame();
                a_.mov(RDI, R12);
                a_.movImm(RSI, i);
                a_.lea(RDX, R(base + 1));
                a_.movImm(RCX, argc);
                a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitCallThrough));
                a_.callC(RAX);
                a_.test(RDX, RDX);
                a_.jcc(CNE, prepared);
                a_.mov(RAX, R(base));
                a_.jmp(viaTrampoline);
                a_.bind(other);
                continue;
            }
            if (const DirectNative direct = otherRealm(vm_, f) ? nullptr : f->rare()->direct) {
                Label other;
                a_.jcc(CNE, other);
                tellFrame();
                callDirect(direct);
                a_.test(RAX, RAX);
                a_.jcc(CNE, native);
                a_.mov(RAX, R(base));
                a_.jmp(viaTrampoline);
                a_.bind(other);
                continue;
            }
            a_.jcc(CE, nativeBody);
        }
    }
    if (fast) {
        // `f.call(that, ...)` where the long way has met it (only known when optimized code is made): the same sequence
        // one register on, for `f` with `that` and the rest.
        const bool viaCall = !isSuper && code_->tier1 && argc >= 1 && i < code_->callTargetAt.size() && code_->callTargetAt[i] &&
                             code_->callTargets[code_->callTargetAt[i] - 1].viaCall;
        // A bound script function with the same number of bound arguments each time (only known when optimized code is
        // made): its target, `this` and arguments put in the window here, then the same sequence.
        const std::uint8_t vb = !isSuper && code_->tier1 && i < code_->callTargetAt.size() && code_->callTargetAt[i]
                                    ? code_->callTargets[code_->callTargetAt[i] - 1].viaBound
                                    : 0;
        const unsigned bk = vb && vb <= 5 ? vb - 1u : 0;
        // (A counted frame: the moved arguments within its own registers, as `unwrapBound` keeps them.)
        const bool viaBound = vb && vb <= 5;
        Label shifted, bound;
        Label& notPlain = viaBound ? bound : helper;
        if (isSuper) {
            Label some;
            a_.mov(RAX, R(base));
            a_.cmp(RAX, mem(R12, vmOffset(&vm_.emptySupers[VM::superSlot(code_->uid, i)])));
            a_.jcc(CNE, some);
            a_.mov(RAX, R(base + 1));
            a_.jmp(native);
            a_.bind(some);
        }
        fastCall(base, argc, !isSuper, viaCall ? shifted : notPlain, helper);
        if (viaCall) {
            a_.bind(shifted);
            a_.mov(RCX, mem(RAX, kObjSlots));
            a_.mov(RCX, mem(RCX, -16));
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(vm_.functionCallNative));
            a_.cmp(RDX, mem(RCX, kRareNative));
            a_.jcc(CNE, notPlain);
            fastCall(base + 1, argc - 1, false, helper, helper);
        }
        if (viaBound) {
            a_.bind(bound);
            boundIntoWindow(i, base, argc, bk, helper);
            // (The window holds the call of the target now: the long way from here is told how many arguments it has.)
            Label boundMiss;
            fastCall(base, argc + bk, false, boundMiss, boundMiss);
            a_.bind(boundMiss);
            a_.mov(RDI, R12);
            a_.movImm(RSI, i);
            a_.movImm(RDX, argc + bk);
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitCallWith));
            a_.callC(RAX);
            a_.cmpI(RDX, 1);
            a_.jcc(CE, native);
            a_.mov(RSI, RAX);
            a_.mov(RDI, mem(RAX, kFrameR));
            a_.jmp(enter);
        }
    }
    if (in.opcode() == Op::New) {
        // `new f(...)` of an ordinary compiled function: `this` made by a call into the runtime, the frame pushed here.
        a_.mov(RAX, R(base));
        needObject(RAX, helper);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, helper);
        testScriptHere(mem(RAX, kFnFlags), RSI);
        a_.jcc(CNE, helper);
        // `prototype` in slot 2 (an ordinary function, or a class whatever its statics), by the shape's flag.
        a_.mov32(RSI, mem(RAX, 0));
        a_.aluI32(4, RSI, std::int32_t(kShapeIndexMask));  // and: the table is indexed by the low bits of the id
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(vm_.shapeTable()));
        a_.mov(RSI, mem(RDI, RSI, 8));
        a_.testI8(mem(RSI, kShapeFlags), Shape::kProtoAt2);
        a_.jcc(CE, helper);
        a_.testI8(mem(RSI, kShapeFlags), Shape::kDictionary);
        a_.jcc(CNE, helper);
        a_.mov(RCX, mem(RAX, kFnCode));
        a_.cmpI8(mem(RCX, kCbConstructor), 0);
        a_.jcc(CE, helper);
        // The last one, for the merging inliner.
        if (code_->callProf.empty())
            code_->callProf.assign(code_->code.size(), 0);
        a_.mov(RDI, mem(RCX, kCbUid));
        a_.movImm(RSI, reinterpret_cast<std::uint64_t>(&code_->callProf[i]));
        a_.mov(mem(RSI, 0), RDI);
        a_.mov(RDX, mem(RCX, kCbTier1));
        a_.test(RDX, RDX);
        a_.jcc(CE, helper);
        a_.movI8(mem(RCX, kCbAge), 0);
        // (A class with no constructor of its own takes the long way, which runs the constructor it inherits, or makes
        // the typed array of a class over one, with none of the constructors that only pass their arguments on.)
        a_.testI32(mem(RCX, kCbFlags), CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kImplicit |
                                           0);
        a_.jcc(CNE, helper);
        // (Arguments past the parameters: in a deferred frame they sit in registers the callee's code sees to.)
        a_.mov32(RSI, mem(RCX, kCbNregs));
        a_.lea(R9, R(base + 1));
        // The frame and one past it filled: the stack is never filled closer than 8 to its end (`VM::fillStack`).
        a_.lea(R10, mem(R9, RSI, 8, 8));
        a_.alu(7, R10, mem(R12, kVmStackInit));
        a_.jcc(CA, helper);
        topFrame();
        a_.alu(7, R11, mem(R12, kVmFrameLimit));
        a_.jcc(CAE, helper);
        a_.cmpI32(mem(R12, kVmTicks), 1);
        a_.jcc(CBE, helper);
        a_.alu(7, RSP, mem(R12, kVmStackFloor));
        a_.jcc(CB, helper);
        clearWindow(argc);
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
        a_.mov(mem(R13, kFramePc), RDI);
        {
            // `this` made here when `f.prototype` is an object that is already some shape tree's prototype.
            Label viaRuntime, made;
            a_.mov(RSI, mem(RAX, kObjSlots));
            a_.test(RSI, RSI);
            a_.jcc(CE, viaRuntime);
            a_.mov(RSI, mem(RSI, 16));
            needObject(RSI, viaRuntime);
            a_.testI8(mem(RSI, kHdrFlags), cellflags::kHasRare);
            a_.jcc(CE, viaRuntime);
            a_.mov(RSI, mem(RSI, kObjSlots));
            a_.mov(RSI, mem(RSI, -16));
            a_.mov(RSI, mem(RSI, kRareChildRoot));
            a_.test(RSI, RSI);
            a_.jcc(CE, viaRuntime);
            allocForHint(RSI, viaRuntime);
            a_.jmp(made);
            a_.bind(viaRuntime);
            a_.mov(RAX, R(base));
            a_.mov(RDI, R12);
            a_.mov(RSI, RAX);
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitNewThis));
            a_.callC(RAX);
            a_.test(RAX, RAX);
            a_.jcc(CE, exc);
            a_.bind(made);
        }
        a_.mov(R(base + 1), RAX);
        a_.mov(RAX, R(base));
        a_.mov(RCX, mem(RAX, kFnCode));
        a_.mov(RDX, mem(RCX, kCbTier1));
        a_.lea(R9, R(base + 1));
        Label cap, back;
        captureTest(cap, back, argc);
        a_.dec32(mem(R12, kVmTicks));
        topFrame();
        a_.lea(RDI, mem(R11, std::int32_t(sizeof(Frame))));
        a_.mov(mem(R12, kVmFrameTop), RDI);
        a_.mov(mem(R11, kFrameCode), RCX);
        a_.mov(mem(R11, kFrameFn), RAX);
        a_.mov(mem(R11, kFramePc), 0);
        a_.mov(mem(R11, kFrameR), R9);
        a_.movImm(RDI, (std::uint64_t(argc) << 32) | in.a);
        a_.mov(mem(R11, kFrameRetDst), RDI);
        a_.mov(mem(R11, kFrameEntry - 1), std::int32_t(0x101));
        a_.mov(mem(R11, kFrameNewTarget), RAX);
        a_.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
        a_.mov(RSI, R11);
        a_.mov(RDI, R9);
        a_.mov(RDX, mem(RDX, kTierCtor));
        a_.jmp(enter);
        a_.bind(cap);
        captureArgs(i, base, argc, exc, back);
    }
    a_.bind(helper);
    Label genericCall, inPush, inChar, inFromChar, inMath, inCallOf;
    if (in.opcode() == Op::Call) {
        // The callee tested once: a native goes to its place below (one done in place, past the test of its callee) or
        // straight to its call; anything else, a bound function and `Function.prototype.call` take the long way.
        a_.mov(RAX, R(base));
        needObject(RAX, genericCall);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, genericCall);
        a_.testI32(mem(RAX, kFnFlags), JSFunction::kNative);
        a_.jcc(CE, genericCall);
        a_.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
        a_.jcc(CE, genericCall);
        a_.mov(RCX, mem(RAX, kObjSlots));
        a_.mov(RCX, mem(RCX, -16));
        a_.cmpI(mem(RCX, kRareBoundTarget), std::int32_t(kUndefined));
        a_.jcc(CNE, genericCall);
        auto when = [&](FastNative which, Label& there) {
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(which));
            a_.cmp(RDX, mem(RCX, kRareNative));
            a_.jcc(CE, there);
        };
        if (pushInPlace)
            when(argc == 1 ? arrayPushNative() : arrayPopNative(), inPush);
        if (charInPlace)
            when(stringCharNative(), inChar);
        if (fromCharInPlace)
            when(stringFromCharCodeNative(), inFromChar);
        if (mathInPlace)
            when(mathUnaryNative(), inMath);
        if (vm_.functionCallNative)
            when(vm_.functionCallNative, callOfInPlace ? inCallOf : genericCall);
        a_.jmp(nativeBody);
    }
    if (pushInPlace) {
        // `a.push(v)` with room for it, `a.pop()` of an element that is there: done here on a plain array.
        Label generic;
        a_.mov(RAX, R(base));
        needObject(RAX, generic);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, generic);
        a_.testI32(mem(RAX, kFnFlags), JSFunction::kNative);
        a_.jcc(CE, generic);
        a_.mov(RCX, mem(RAX, kObjSlots));
        a_.mov(RCX, mem(RCX, -16));
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(argc == 1 ? arrayPushNative() : arrayPopNative()));
        a_.cmp(RDX, mem(RCX, kRareNative));
        a_.jcc(CNE, generic);
        a_.bind(inPush);
        a_.mov(RSI, R(base + 1));
        needObject(RSI, generic);
        Label otherKind;
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, otherKind);
        a_.testI8(mem(RSI, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
        a_.jcc(CNE, generic);
        a_.mov32(RCX, mem(RSI, kArrayLength));
        a_.mov(RDX, mem(RSI, kArrayElems));
        if (argc == 1) {
            a_.alu32(7, RCX, mem(RSI, kArrayCapacity));
            a_.jcc(CAE, generic);
            a_.aluI32(7, RCX, 0x7ffffffe);
            a_.jcc(CA, generic);
            // (`push` is a store behind the last element: a setter of a prototype at that index takes it.)
            if (!plainHoleGuard(RAX, generic, i, RSI))
                a_.jmp(generic);
            Label stored;
            a_.mov(RAX, R(base + 2));
            retain(RAX);
            a_.test(RAX, R14);
            a_.jcc(CE, stored);
            packAt(RSI, RCX);
            a_.bind(stored);
            a_.mov(mem(RDX, RCX, 8), RAX);
            a_.aluI32(0, RCX, 1);
            a_.mov32(mem(RSI, kArrayLength), RCX);
            a_.mov32(RAX, RCX);
            a_.or_(RAX, R14);
        } else {
            a_.test32(RCX, RCX);
            a_.jcc(CE, generic);
            a_.aluI32(5, RCX, 1);
            {
                // At a length that is a multiple of 64 with a buffer of 64 or more, a quarter or less of it in use: the
                // native's way, which gives back what a burst left (`shrinkIfIdle`).
                Label keep;
                a_.mov32(RAX, RCX);
                a_.aluI32(4, RAX, 63);
                a_.jcc(CNE, keep);
                a_.cmpI32(mem(RSI, kArrayCapacity), 64);
                a_.jcc(CB, keep);
                a_.mov32(RAX, RCX);
                a_.shiftI32(4, RAX, 2);
                a_.alu32(7, RAX, mem(RSI, kArrayCapacity));
                a_.jcc(CBE, generic);
                a_.bind(keep);
            }
            a_.mov(RAX, mem(RDX, RCX, 8));
            a_.cmpI(RAX, std::int32_t(kHole));
            a_.jcc(CE, generic);
            a_.mov32(mem(RSI, kArrayLength), RCX);
            unpackAt(RSI, RCX);
        }
        write(in.a, RAX);
        if (argc == 0)
            release(RAX);  // the array's count of what it held: the frame holds it without one
        a_.jmp(afterCall);
        // An array of int32s or of doubles (never frozen, always extensible) takes and gives what it holds, by code all
        // functions share (`KindStubs`); anything else is the native's. Nothing is counted.
        a_.bind(otherKind);
        if (Asm::kStubs && kindStubs().push) {
            if (argc == 1) {
                if (!plainHoleGuard(RAX, generic, i, RSI))
                    a_.jmp(generic);
                a_.mov(RAX, R(base + 2));
            }
            a_.callStub(argc == 1 ? kindStubs().push : kindStubs().pop);
            a_.test32(RDX, RDX);
            a_.jcc(CE, generic);
            write(in.a, RAX);
            a_.jmp(afterCall);
        }
        a_.bind(generic);
    }
    if (charInPlace) {
        // `s.charCodeAt(i)`: the character read here.
        Label generic;
        a_.mov(RAX, R(base));
        needObject(RAX, generic);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, generic);
        a_.testI32(mem(RAX, kFnFlags), JSFunction::kNative);
        a_.jcc(CE, generic);
        a_.mov(RCX, mem(RAX, kObjSlots));
        a_.mov(RCX, mem(RCX, -16));
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(stringCharNative()));
        a_.cmp(RDX, mem(RCX, kRareNative));
        a_.jcc(CNE, generic);
        a_.bind(inChar);
        a_.cmpI(mem(RCX, kRareData), 1);
        a_.jcc(CNE, generic);
        a_.mov(RSI, R(base + 1));
        needString(RSI, generic);
        a_.mov(RDX, R(base + 2));
        needInt(RDX, generic);
        a_.mov32(RDX, RDX);
        a_.alu32(7, RDX, mem(RSI, kStrLength));
        a_.jcc(CAE, generic);  // also a negative index
        stringChars(RSI, RCX, generic);
        a_.movzx16(RAX, mem(RCX, RDX, 2));
        a_.or_(RAX, R14);
        write(in.a, RAX, false);
        a_.jmp(afterCall);
        a_.bind(generic);
    }
    if (fromCharInPlace) {
        // `String.fromCharCode(c)` of a character below 256: the string the VM keeps for it.
        Label generic;
        a_.mov(RAX, R(base));
        needObject(RAX, generic);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, generic);
        a_.testI32(mem(RAX, kFnFlags), JSFunction::kNative);
        a_.jcc(CE, generic);
        a_.mov(RCX, mem(RAX, kObjSlots));
        a_.mov(RCX, mem(RCX, -16));
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(stringFromCharCodeNative()));
        a_.cmp(RDX, mem(RCX, kRareNative));
        a_.jcc(CNE, generic);
        a_.bind(inFromChar);
        a_.mov(RDX, R(base + 2));
        needInt(RDX, generic);
        a_.aluI32(4, RDX, 0xFFFF);
        a_.aluI32(7, RDX, 255);
        a_.jcc(CA, generic);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&vm_.smallStrings[0]));
        a_.mov(RAX, mem(RCX, RDX, 8));
        a_.cmpI(RAX, std::int32_t(kUndefined));
        a_.jcc(CE, generic);
        write(in.a, RAX);
        a_.jmp(afterCall);
        a_.bind(generic);
    }
    if (mathInPlace) {
        // `Math.floor(x)` and its kind: a native whose data is a function of one double, called without the interpreter.
        Label generic, notInt;
        a_.mov(RAX, R(base));
        needObject(RAX, generic);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, generic);
        a_.testI32(mem(RAX, kFnFlags), JSFunction::kNative);
        a_.jcc(CE, generic);
        a_.mov(RCX, mem(RAX, kObjSlots));
        a_.mov(RCX, mem(RCX, -16));
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(mathUnaryNative()));
        a_.cmp(RDX, mem(RCX, kRareNative));
        a_.jcc(CNE, generic);
        a_.bind(inMath);
        a_.mov(RSI, R(base + 2));
        needNumber(RSI, generic);
        a_.mov(RAX, mem(RCX, kRareData));
        loadNumber(0, RSI, RDX);
        a_.callC(RAX);
        boxNumber0();
        write(in.a, RAX);
        a_.jmp(afterCall);
        a_.bind(generic);
    }
    if (in.opcode() == Op::Call) {
        // Any other native: called directly.
        Label notNative;
        a_.mov(RAX, R(base));
        needObject(RAX, notNative);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, notNative);
        a_.testI32(mem(RAX, kFnFlags), JSFunction::kNative);
        a_.jcc(CE, notNative);
        a_.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
        a_.jcc(CE, notNative);
        // A bound function is called through its target: the long way (`callPrepare`) takes that apart.
        a_.mov(RCX, mem(RAX, kObjSlots));
        a_.mov(RCX, mem(RCX, -16));
        a_.cmpI(mem(RCX, kRareBoundTarget), std::int32_t(kUndefined));
        a_.jcc(CNE, notNative);
        if (vm_.functionCallNative && !callOfInPlace) {
            // (`Function.prototype.call` itself is never called as a native: the long way takes it apart.)
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(vm_.functionCallNative));
            a_.cmp(RDX, mem(RCX, kRareNative));
            a_.jcc(CE, notNative);
        }
        if (callOfInPlace) {
            // `f.call(that, ...)`: a native `f` (not bound, not `call` itself) is called here with the window one register
            // on; a script `f` takes the long way, which calls it as a call of this code (`unwrapCall`).
            Label notCall;
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(vm_.functionCallNative));
            a_.cmp(RDX, mem(RCX, kRareNative));
            a_.jcc(CNE, notCall);
            a_.bind(inCallOf);
            a_.mov(RAX, R(base + 1));
            needObject(RAX, notNative);
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
            a_.jcc(CNE, notNative);
            a_.testI32(mem(RAX, kFnFlags), JSFunction::kNative);
            a_.jcc(CE, notNative);
            a_.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
            a_.jcc(CE, notNative);
            a_.mov(RCX, mem(RAX, kObjSlots));
            a_.mov(RCX, mem(RCX, -16));
            a_.cmpI(mem(RCX, kRareBoundTarget), std::int32_t(kUndefined));
            a_.jcc(CNE, notNative);
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(vm_.functionCallNative));
            a_.cmp(RDX, mem(RCX, kRareNative));
            a_.jcc(CE, notNative);
            a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
            a_.mov(mem(R13, kFramePc), RDI);
            a_.lea(RDI, R(code_->nregs));
            a_.mov(mem(R12, kVmStackTop), RDI);
            a_.mov(RDI, R12);
            a_.mov(RSI, RAX);
            a_.lea(RDX, R(base + 2));
            a_.movImm(RCX, argc - 1);
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitNativeOf));
            a_.callC(RAX);
            a_.jmp(native);
            a_.bind(notCall);
        }
        a_.bind(nativeBody);
        tellFrame();
        if (!vm_.realmBits) {
            // A native with a direct way in, and of this realm (the first): that way first.
            a_.testI32(mem(RAX, kFnFlags), std::int32_t(JSFunction::kRealmMask));
            a_.jcc(CNE, viaTrampoline);
            a_.mov(RCX, mem(RAX, kObjSlots));
            a_.mov(RCX, mem(RCX, -16));
            a_.mov(R8, mem(RCX, kRareDirect));
            a_.test(R8, R8);
            a_.jcc(CE, viaTrampoline);
            callDirect(nullptr);
            a_.test(RAX, RAX);
            a_.jcc(CNE, native);
            a_.mov(RAX, R(base));
        }
        a_.bind(viaTrampoline);
#if !defined(_WIN32)
        {
            // A leaf (`JSFunction::kLeaf`): its function called here, with what the trampoline would give it.
            Label trampoline;
            a_.testI32(mem(RAX, kFnFlags), JSFunction::kLeaf);
            a_.jcc(CE, trampoline);
            a_.mov(RCX, mem(RAX, kObjSlots));
            a_.mov(RCX, mem(RCX, -16));
            a_.mov(R8, mem(RCX, kRareData));
            a_.mov(RAX, mem(RCX, kRareNative));
            a_.mov(RDI, R12);
            a_.mov(RSI, R(base + 1));
            a_.lea(RDX, R(base + 2));
            a_.movImm(RCX, argc);
            a_.callC(RAX);
            a_.jmp(native);
            a_.bind(trampoline);
        }
#endif
        a_.mov(RDI, R12);
        a_.mov(RSI, RAX);
        a_.lea(RDX, R(base + 1));
        a_.movImm(RCX, argc);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitNative));
        a_.callC(RAX);
        a_.jmp(native);
        a_.bind(notNative);
    }
    if (in.opcode() == Op::New && argc == 1) {
        // `new Uint8Array(n)` and its kind: the typed array, without the long way (`callPrepare` makes it the same). And
        // `new Promise(f)`.
        Label generic, other;
        a_.mov(RAX, R(base));
        needObject(RAX, generic);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&vm_.promiseCtor));
        a_.cmp(RAX, mem(RCX, 0));
        a_.jcc(CNE, other);
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
        a_.mov(mem(R13, kFramePc), RDI);
        a_.lea(RDI, R(code_->nregs));
        a_.mov(mem(R12, kVmStackTop), RDI);
        a_.mov(RDI, R12);
        a_.lea(RSI, R(base + 1));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitNewPromise));
        a_.callC(RAX);
        a_.jmp(native);
        a_.bind(other);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, generic);
        a_.mov32(RCX, mem(RAX, kFnFlags));
        a_.aluI32(4, RCX, std::int32_t(JSFunction::kNative | JSFunction::kTypedCtor));
        a_.aluI32(7, RCX, std::int32_t(JSFunction::kNative | JSFunction::kTypedCtor));
        a_.jcc(CNE, generic);
        a_.mov(RDX, R(base + 2));
        needInt(RDX, generic);
        a_.mov32(RDX, RDX);
        a_.aluI32(7, RDX, std::int32_t(1) << 24);
        a_.jcc(CA, generic);  // also a negative length
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
        a_.mov(mem(R13, kFramePc), RDI);
        a_.lea(RDI, R(code_->nregs));
        a_.mov(mem(R12, kVmStackTop), RDI);
        a_.mov(RDI, R12);
        a_.mov(RSI, RAX);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitNewTyped));
        a_.callC(RAX);
        a_.jmp(native);
        a_.bind(generic);
    }
    a_.bind(genericCall);
    a_.mov(RDI, R12);
    a_.movImm(RSI, i);
    a_.call(call_);
    a_.test(RDX, RDX);
    a_.jcc(CE, bad);
    a_.bind(prepared);
    a_.cmpI(RDX, 1);
    a_.jcc(CE, native);
    a_.mov(RSI, RAX);
    a_.mov(RDI, mem(RAX, kFrameR));
    a_.bind(enter);
    a_.callReg(RDX);
    a_.bind(native);
    a_.test(RAX, RAX);
    a_.jcc(CE, exc);
    if (!ssa_ && !graph_ && in.opcode() == Op::Call && i < code_->prof.size()) {
        // What the call made goes to its profile (`profBit`), as the interpreter notes it: the optimized code takes a
        // result that has been numbers only for one, and a loop that runs here for long would else never say that a
        // result has turned from an int32 into a double.
        noteMade(i);
    }
    write(in.a, RAX);
    a_.bind(afterCall);
}

/// `yield` of a deferred frame, a generator's whose state is in its cell and keeps as many registers as the yield does:
/// what `suspendFrame` does, here, and the frame left with the value it yields. The same for a `yield*` that gives out a
/// value (`DelegateCall`) and not an inner result object. Anything else goes on to what follows.
void Baseline::yieldInLine(std::uint32_t i, const Ins& in)
{
    if (ssa_ || graph_ || !code_->gen || code_->suspendMax > 24)
        return;
    const std::uint16_t* live = code_->gen->liveAt(i + 1);
    const std::uint32_t n = code_->suspendMax;
    const GenLayout& L = genLayout();
    Label other;
    a_.mov(RSI, mem(R13, kFrameGen));
    a_.test(RSI, R15);
    a_.jcc(CNE, other);
    a_.testI8(mem(RSI, kHdrFlags), cellflags::kHasRare);
    a_.jcc(CNE, other);
    // The state, in rsi: after the generator's slots.
    a_.movzx8(RCX, mem(RSI, kHdrAux));
    a_.lea(RSI, mem(RSI, RCX, 8, std::int32_t(JSObject::kHeaderBytes)));
    a_.cmpI32(mem(RSI, L.count), std::int32_t(n));
    a_.jcc(CNE, other);
    const bool delegating = in.opcode() == Op::YieldDelegate;
    if (delegating && in.c == 0) {
        a_.mov(RAX, R(in.a + 1u));
        a_.movImm(RCX, JSValue::int32(0).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, other);
    }
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::int32_t at = L.regs + std::int32_t(8 * k);
        if (live[k] == GenPlan::kDead)
            a_.movImm(RAX, kUndefined);
        else
            a_.mov(RAX, R(live[k]));
        a_.mov(mem(RSI, at), RAX);
    }
    a_.movImm(RCX, 0);
    a_.mov8(mem(RSI, L.raw), RCX);
    a_.mov8(mem(R12, vmOffset(&vm_.suspendedOnAwait)), RCX);
    a_.movImm(RCX, genStopWord(i + 1, in.a, delegating));
    a_.mov(mem(RSI, L.pcIndex), RCX);
    a_.movImm(RCX, reinterpret_cast<std::uint64_t>(code_));
    a_.mov(mem(RSI, L.resumeCode), RCX);
    a_.mov(RAX, R(in.b));
    a_.mov(mem(R12, kVmFrameTop), R13);
    a_.jmp(exit_);
    a_.bind(other);
}

/// `JNotAwaited` of `v`, as far as it goes without a call: to `no`, to `yes`, or on for an object (`jitAwaited`).
void Baseline::awaitedTest(Reg v, Label& no, Label& yes)
{
    a_.cmp(R13, mem(R12, kVmJobFrame));
    a_.jcc(CNE, no);
    a_.mov(RAX, mem(R12, kVmJobsAt));
    a_.cmp(RAX, mem(R12, kVmJobsPast));
    a_.jcc(CNE, no);
    a_.cmpI8(mem(R12, kVmAsyncContextUsed), 0);
    a_.jcc(CNE, no);
    needObject(v, yes);
}

/// To `no` unless the result of a generator's `next` that the job's frame awaits is there at once (`bi::asyncGenNextHere`).
/// Clobbers rax.
void Baseline::resultAtOnce(Label& no)
{
    a_.mov(RAX, mem(R12, kVmJobsAt));
    a_.cmp(RAX, mem(R12, kVmJobsPast));
    a_.jcc(CNE, no);
    a_.cmpI8(mem(R12, kVmAsyncContextUsed), 0);
    a_.jcc(CNE, no);
    a_.mov32(RAX, mem(R12, kVmNoThenEpoch));
    a_.alu32(7, RAX, mem(R12, kVmGlobalEpoch));
    a_.jcc(CNE, no);
}

/// `AsyncEnter`: to `on` unless the frame below is the job's (`jitAsyncEnter`). Clobbers rax.
void Baseline::asyncEntered(Label& on)
{
    a_.lea(RAX, mem(R13, -std::int32_t(sizeof(Frame))));
    a_.cmp(RAX, mem(R12, kVmJobFrame));
    a_.jcc(CNE, on);
}

/// `AsyncLeave`. Clobbers rax.
void Baseline::asyncLeft()
{
    Label on;
    a_.cmp(R13, mem(R12, kVmJobFrame));
    a_.jcc(CNE, on);
    a_.lea(RAX, mem(R13, -std::int32_t(sizeof(Frame))));
    a_.mov(mem(R12, kVmJobFrame), RAX);
    a_.bind(on);
}

/// `AwaitVal`: the value in `v` becomes the outcome of the promise that it is; another value stays.
void Baseline::awaitedValue(Reg v)
{
    Label done;
    needObject(v, done);
    a_.cmpI8(mem(v, kHdrCls), std::uint8_t(ObjClass::Promise));
    a_.jcc(CNE, done);
    a_.mov(v, mem(v, std::int32_t(offsetof(JSPromise, first))));
    a_.bind(done);
}

/// The block in rcx, which instruction `i` is about to run, to its profile (`callProf`, `callTargets`). Clobbers rsi, rdi, rdx, r9.
void Baseline::noteCalled(std::uint32_t i)
{
    needCallTables();
    a_.mov(RDI, mem(RCX, kCbUid));
    a_.movImm(RSI, reinterpret_cast<std::uint64_t>(&code_->callProf[i]));
    Label same;
    a_.cmp(RDI, mem(RSI, 0));
    a_.jcc(CE, same);
    if (code_->callTargetAt[i]) {
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&code_->callTargets[code_->callTargetAt[i] - 1]));
        a_.movImm(R9, reinterpret_cast<std::uint64_t>(stubs().noteCallee));
        a_.callReg(R9);
    } else {
        a_.mov(mem(RSI, 0), RDI);
    }
    a_.bind(same);
}

/// `callProf` and `callTargets` of the block, made whole.
void Baseline::needCallTables(CodeBlock* code)
{
    if (code->callProf.empty())
        code->callProf.assign(code->code.size(), 0);
    if (code->callTargetAt.empty()) {
        // One place for each call (made whole now: the code has their addresses).
        code->callTargetAt.assign(code->code.size(), 0);
        std::uint32_t calls = 0;
        for (std::uint32_t j = 0; j < code->code.size(); j = opt::nextOf(*code, j))
            if (const Op op = code->code[j].opcode(); op == Op::Call || op == Op::IterNext || op == Op::GenStep || op == Op::DelegateCall)
                code->callTargetAt[j] = ++calls;
        code->callTargets.resize(calls);
    }
}

/// What instruction `i` made, in rax, to its profile (`profBit`). Clobbers rdx.
void Baseline::noteMade(std::uint32_t i)
{
    Label isInt, other, noted;
    a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
    a_.cmp(RAX, R14);
    a_.jcc(CAE, isInt);
    a_.test(RAX, R14);
    a_.jcc(CE, other);
    a_.orI8(mem(RDX, 0), 2);
    a_.jmp(noted);
    a_.bind(other);
    a_.orI8(mem(RDX, 0), 8);
    a_.jmp(noted);
    a_.bind(isInt);
    a_.orI8(mem(RDX, 0), 1);
    a_.bind(noted);
}

/// The state of the generator in `obj`, of a step's block (whose generators all have it in their cells), at `field`.
Mem Baseline::genField(Reg obj, std::int32_t field)
{
    return mem(obj, std::int32_t(JSObject::kHeaderBytes) + field);
}

/// The test of `JNotGen`: `gen` and `next` hold its two registers. Clobbers rax, rcx, rdx.
void Baseline::generatorTest(Reg gen, Reg next, JSValue uid, Label& no)
{
    const GenLayout& L = genLayout();
    a_.movImm(RCX, realm().generatorNext);
    a_.cmp(next, RCX);
    a_.jcc(CNE, no);
    a_.test(gen, R15);
    a_.jcc(CNE, no);
    a_.cmpI8(mem(gen, kHdrCls), std::uint8_t(ObjClass::Generator));
    a_.jcc(CNE, no);
    a_.testI8(mem(gen, kHdrFlags), cellflags::kHasRare);
    a_.jcc(CNE, no);
    a_.cmpI8(genField(gen, L.state), L.suspended);  // (or not started)
    a_.jcc(CA, no);
    a_.mov(RDX, genField(gen, L.resumeCode));
    a_.movImm(RCX, std::uint64_t(uid.asInt32()));
    a_.cmp(RCX, mem(RDX, kCbUid));
    a_.jcc(CNE, no);
}

/// `GenAt` to `GenFn`, of a deferred frame.
void Baseline::genOp(std::uint32_t i, const Ins& in)
{
    const GenLayout& L = genLayout();
    switch (in.opcode()) {
    case Op::GenAt:
        a_.mov(RSI, R(in.b));
        a_.mov32(RAX, genField(RSI, L.pcIndex));
        a_.or_(RAX, R14);
        write(in.a, RAX);
        return;
    case Op::GenGet:
        a_.mov(RSI, R(in.b));
        a_.mov(RAX, genField(RSI, L.regs + std::int32_t(8 * in.c)));
        if (!ssa_ && i < code_->prof.size())
            noteMade(i);
        write(in.a, RAX);
        return;
    case Op::GenFn:
        a_.mov(RSI, R(in.b));
        a_.mov(RAX, genField(RSI, L.callee));
        write(in.a, RAX);
        return;
    case Op::GenPut:
        a_.mov(RSI, R(in.a));
        a_.mov(RAX, R(in.c));
        a_.mov(genField(RSI, L.regs + std::int32_t(8 * in.b)), RAX);
        return;
    case Op::GenRun:
        a_.mov(RSI, R(in.a));
        a_.movImm(RCX, L.running);
        a_.mov8(genField(RSI, L.state), RCX);
        return;
    case Op::GenStop:
        a_.mov(RSI, R(in.a));
        a_.movImm(RCX, genStopWord(in.b, in.c & 0x7FFF, (in.c & 0x8000) != 0));
        a_.mov(genField(RSI, L.pcIndex), RCX);
        return;
    case Op::GenEnd:
        a_.mov(RSI, R(in.a));
        genEnd();
        return;
    default:
        helperOp(i, &helperThunk<jitGenOp>);
        return;
    }
}

/// The body of the generator in rsi has ended (`GenState::clear_`). Clobbers rcx.
void Baseline::genEnd()
{
    const GenLayout& L = genLayout();
    a_.mov32(genField(RSI, L.count), 0);
    a_.movImm(RCX, kUndefined);
    a_.mov(genField(RSI, L.callee), RCX);
    a_.movImm(RCX, L.done);
    a_.mov8(genField(RSI, L.state), RCX);
}

/// `IterNext`, `GenStep` or the `next` of a `DelegateCall` along a generator with its own `next`: its step (`GenPlan::step`) is called from here, and `done`
/// reached with the result written. Another iterator, and a generator that has no compiled step, go to `other`, with nothing
/// done. `AsyncGenNext` in the job's frame does the same: the frame of the step is the job's while it runs, so that its awaits
/// go on in place.
void Baseline::genStep(std::uint32_t i, const Ins& in, Label& other, Label& done)
{
    const GenLayout& L = genLayout();
    const bool isAsync = in.opcode() == Op::AsyncGenNext;
    const bool delegate = in.opcode() != Op::IterNext && !isAsync;
    Label no, leave, leaveMoved, over;
    a_.mov(RSI, R(in.b));
    a_.movImm(RAX, isAsync ? realm().asyncGenNext : realm().generatorNext);
    a_.cmp(RAX, R(in.b + 1u));
    a_.jcc(CNE, no);
    if (isAsync) {
        a_.cmp(R13, mem(R12, kVmJobFrame));
        a_.jcc(CNE, no);
        resultAtOnce(no);
    }
    a_.test(RSI, R15);
    a_.jcc(CNE, no);
    a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(isAsync ? ObjClass::AsyncGenerator : ObjClass::Generator));
    a_.jcc(CNE, no);
    a_.testI8(mem(RSI, kHdrFlags), cellflags::kHasRare);
    a_.jcc(CNE, no);
    if (isAsync) {
        a_.cmpI(genField(RSI, L.requests), 0);
        a_.jcc(CNE, no);
    }
    a_.cmpI8(genField(RSI, L.state), L.suspended);  // (or not started)
    a_.jcc(CA, no);
    // rcx its step, r8 the step's compiled code. (A plan is there from the generator's making on.)
    a_.mov(RCX, genField(RSI, L.resumeCode));
    a_.mov(RCX, mem(RCX, kCbGen));
    a_.mov(RCX, mem(RCX, std::int32_t(offsetof(GenPlan, step))));
    a_.test(RCX, RCX);
    a_.jcc(CE, no);
    a_.mov(R8, mem(RCX, kCbTier1));
    a_.test(R8, R8);
    a_.jcc(CE, no);
    // r9 its registers, above this frame's; filled already, and one past them (`VM::fillStack`).
    a_.lea(R9, R(code_->nregs));
    a_.mov32(R10, mem(RCX, kCbNregs));
    a_.lea(R10, mem(R9, R10, 8, 8));
    a_.alu(7, R10, mem(R12, kVmStackInit));
    a_.jcc(CA, no);
    topFrame();
    a_.alu(7, R11, mem(R12, kVmFrameLimit));
    a_.jcc(CAE, no);
    a_.cmpI32(mem(R12, kVmTicks), 1);
    a_.jcc(CBE, no);
    a_.alu(7, RSP, mem(R12, kVmStackFloor));
    a_.jcc(CB, no);
    a_.mov(RAX, genField(RSI, L.callee));
    a_.mov32(RDI, mem(RAX, kFnFlags));
    a_.aluI32(4, RDI, std::int32_t(JSFunction::kRealmMask));
    a_.aluI32(7, RDI, std::int32_t(realm().bits));
    a_.jcc(CNE, no);
    // Taken: from here on nothing goes back.
    a_.dec32(mem(R12, kVmTicks));
    if (!delegate && i < code_->prof.size()) {
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
        a_.orI8(mem(RDI, 0), opt::kProfFailed);  // (as `jitIterNext` notes it)
    }
    noteCalled(i);
    a_.mov(RSI, R(in.b));
    a_.lea(R9, R(code_->nregs));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
    a_.mov(mem(R13, kFramePc), RDI);
    // The generator, and what it is sent.
    a_.mov(mem(R9, 0), RSI);
    if (delegate)
        a_.mov(RDX, R(in.c));
    else
        a_.movImm(RDX, kUndefined);
    a_.mov(mem(R9, 8), RDX);
    a_.lea(RDI, mem(R11, std::int32_t(sizeof(Frame))));
    a_.mov(mem(R12, kVmFrameTop), RDI);
    if (isAsync)
        a_.mov(mem(R12, kVmJobFrame), R11);
    a_.mov(mem(R11, kFrameCode), RCX);
    a_.mov(mem(R11, kFrameFn), RAX);
    a_.mov(mem(R11, kFrameR), R9);
    a_.mov(mem(R11, kFrameRetDst), 0);
    a_.mov(mem(R11, kFrameEntry - 1), std::int32_t(0x100));
    a_.mov(mem(R11, kFrameNewTarget), std::int32_t(kUndefined));
    a_.mov(mem(R11, kFrameGen), std::int32_t(kUndefined));
    a_.movImm(RDX, 0);
    a_.mov8(mem(RCX, kCbAge), RDX);
    a_.mov(RAX, mem(R8, kTierEntry));
    a_.mov(RSI, R11);
    a_.mov(RDI, R9);
    a_.callReg(RAX);
    if (isAsync)
        a_.mov(mem(R12, kVmJobFrame), R13);
    // Back with a value and suspended, nothing else to look at: written here.
    a_.test(RAX, RAX);
    a_.jcc(CE, leave);
    a_.mov(RSI, R(in.b));
    a_.cmpI8(genField(RSI, L.state), L.suspended);
    a_.jcc(CNE, isAsync ? leave : over);
    a_.cmpI8(genField(RSI, L.raw), 0);
    a_.jcc(CNE, leave);
    if (isAsync) {
        // (At a `yield`, not an `await`, and with no request made on the way.)
        a_.cmpI(genField(RSI, L.requests), 0);
        a_.jcc(CNE, leave);
        a_.mov(RCX, genField(RSI, L.resumeCode));
        a_.mov(RCX, mem(RCX, kCbCode));
        a_.mov32(RDX, genField(RSI, L.pcIndex));
        a_.movzx16(RCX, mem(RCX, RDX, 8, -std::int32_t(sizeof(Ins))));
        a_.aluI32(7, RCX, std::int32_t(Op::Await));
        a_.jcc(CE, leave);
        a_.mov(RDX, RAX);
        resultAtOnce(leaveMoved);
        a_.mov(RAX, RDX);
    }
    write(in.a, RAX);
    if (delegate) {
        a_.movImm(RAX, JSValue::int32(0).bits);
        write(in.c + 1u, RAX);
    }
    if (isAsync) {
        a_.movImm(RAX, JSValue::int32(0).bits);
        write(in.c, RAX);
    }
    a_.jmp(done);
    if (!isAsync) {
        // It has returned (`jitGenLeave`).
        a_.bind(over);
        a_.cmpI8(genField(RSI, L.raw), 0);
        a_.jcc(CNE, leave);
        if (delegate) {
            write(in.a, RAX);
            a_.movImm(RAX, JSValue::int32(1).bits);
            write(in.c + 1u, RAX);
        } else {
            a_.movImm(RAX, kUndefined);
            write(in.b + 1u, RAX);
            if (!in.c)
                a_.movImm(RAX, kHole);
            write(in.a, RAX);
        }
        a_.jmp(done);
    }
    a_.bind(leave);
    a_.mov(RDX, RAX);
    a_.bind(leaveMoved);
    a_.mov(RDI, R12);
    a_.movImm(RSI, i);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitGenLeave));
    a_.callC(RAX);
    a_.test(RAX, RAX);
    a_.jcc(CE, exception(i));
    a_.jmp(done);
    a_.bind(no);
    a_.jmp(other);
}

/// `ret` of a deferred frame: the result goes back as the frame holds it, without a count (`enterTier1` takes one for C++),
/// and the registers stay as they are: a stale one names no cell that is gone (only a scan frees, and it clears what is above
/// the frames first).
void Baseline::retDeferred(std::uint32_t i, const Ins& in, bool numberInRax, bool constructs)
{
    (void)i;
    if (sites_) {
        operands(in.a);
        if (constructs) {
            a_.jmpSite(unsigned(Site::RetNew));
            return;
        }
    } else if (!numberInRax) {
        a_.mov(RAX, R(in.a));
    }
    returnCode(constructs, numberInRax);
}

/// The end of a deferred frame, the result in rax.
void Baseline::returnCode(bool constructs, bool numberInRax)
{
    if (constructs) {
        // A constructor's result that is not an object is `this`.
        Label have, useThis;
        a_.cmpI8(mem(R13, kFrameConstruct), 0);
        a_.jcc(CE, have);
        if (!numberInRax || ssa_) {
            a_.test(RAX, R15);
            a_.jcc(CNE, useThis);
            a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
            a_.jcc(CE, have);
        }
        a_.bind(useThis);
        a_.mov(RAX, R(0));
        a_.bind(have);
    }
    a_.mov(mem(R12, kVmFrameTop), R13);
    ssaKeptRestore();
    a_.leave(RBX, R13, 8 + spill_);
    a_.ret();
}

void Baseline::ret(std::uint32_t i, const Ins& in, bool numberInRax)
{
    // `numberInRax`: the result is a number the optimized code has boxed in rax already, which needs no count.
    // Optimized code that runs no frame `new` made returns what it returns.
    const bool constructs = ssa_ ? ssaCtor_ : (code_->constructor || (code_->flags & CodeBlock::kClassConstructor));
    retDeferred(i, in, numberInRax, constructs);
}

/// The one typed-array kind element instruction `i` has indexed, when it has seen one only and the optimizing compiler can
/// load or store it in place: a store into a clamped array rounds, and a read of a Uint32 can be past int32.
bool Baseline::typedSiteKind(std::uint32_t i, bool put, ElemKind* kind)
{
    using namespace elemprof;
    const std::uint16_t ep = i < code_->elemProf.size() ? code_->elemProf[i] : 0;
    if (ep == kFloat64 || ep == kInt32 || ep == kUint8) {
        *kind = ep == kFloat64 ? ElemKind::Float64 : ep == kInt32 ? ElemKind::Int32 : ElemKind::Uint8;
        return true;
    }
    if (ep != kOtherTyped)
        return false;
    const std::uint8_t seen = i < code_->elemKinds.size() ? code_->elemKinds[i] : 0;
    if (seen == 0 || (seen & (seen - 1)) != 0)
        return false;
    *kind = ElemKind(__builtin_ctz(seen));
    return !(put && *kind == ElemKind::Uint8Clamped);
}

void Baseline::emitCounter(std::uint32_t i, std::int64_t target)
{
    counterStubs_.push_back(CounterStub{i, target, Label{}, Label{}});
    CounterStub& c = counterStubs_.back();
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&code_->tier2Counter));
#if defined(__aarch64__)
    const Mem atEntry = mem(RAX, std::int32_t(offsetof(CodeBlock, hotness)) - std::int32_t(offsetof(CodeBlock, tier2Counter)));
    a_.dec32(mem(RAX, 0), target < 0 ? &atEntry : nullptr);
#else
    a_.dec32(mem(RAX, 0));
#endif
    a_.jcc(CLE, c.stub);
    a_.bind(c.back);
}

Tier2Code* compileOptimizedCode(VM& vm, CodeBlock* code, const WaitingFrame& frame)
{
    if (!code->tier1)
        return nullptr;
    const VM::NoCollect noCollect(vm.ctx);  // (the values its code will compare against are in lists of the compilers)
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* f = std::getenv("T2FAIL")) {
        // Testing: treat these instructions as having failed a guard.
        for (const char* q = f; *q;) {
            const unsigned long v = std::strtoul(q, nullptr, 10);
            if (v < code->code.size() && v < code->prof.size())
                code->prof[v] |= opt::kProfFailed;
            while (*q && *q != ',')
                ++q;
            if (*q == ',')
                ++q;
        }
    }
#endif
    if ((code->flags & CodeBlock::kGenerator) && !code->suspendMax)
        opt::planSuspends(*code);  // (an async function that has not waited yet)
#if defined(__aarch64__)
    if (graphTierOn()) {
        const char* why = nullptr;
        if (Tier2Code* t = compileGraph(vm, code, frame, &why))
            return t;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("GRAPH_REFUSED"))
            std::fprintf(stderr, "graph refused %s line %u: %s\n", mapName(code).c_str(),
                         code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])), why ? why : "?");
#endif
    }
#endif
    // A read that has filled its cache will meet yet another shape: the runtime reads that one, and nothing leaves there.
    // (The graph tier has the table for those.)
    for (std::uint32_t j = 0, out[5]; j < code->code.size() && j < code->prof.size(); j = opt::nextOf(*code, j))
        if (fullReadShapes(*code, j, out))
            code->prof[j] |= opt::kProfFailed;
    if (ssaTierMode() != 0) {
        ssa::Graph g = ssa::build(*code);
        const char* why = g.why;
        if (g.ok) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
            if (std::getenv("SSA_DUMP"))
                std::fprintf(stderr, "== ssa %s\n%s", code->name ? toUtf8(asStringCell(code->name)->text()).c_str() : "anon",
                             dump(*code).c_str());
#endif
            // A very large function: every branch long, as its baseline code has them (`compileTier1`).
            Asm::longBranchDefault() = code->code.size() > 4000;
            Baseline compiler(vm, code);
            Asm::longBranchDefault() = false;
            compiler.ssaOn_ = ssaTierMode();
            compiler.waiting_ = frame;
            if (Tier2Code* t = compiler.compileSsa(g, code->tier1))
                return t;
            why = compiler.ssaWhy_;
        }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("SSA_REFUSED"))
            std::fprintf(stderr, "ssa refused %s line %u: %s %s\n",
                         code->name ? toUtf8(asStringCell(code->name)->text()).c_str() : "anon",
                         code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])), why,
                         g.whyAt < code->code.size() ? opName(code->code[g.whyAt].opcode()) : "");
#endif
        (void)why;
    }
    return nullptr;
}

void VM::noteRetiredCode(CodeBlock* code) noexcept
{
    // (A block may be listed twice: each retire or recompile lists it at most once, and both are few for any block.)
    if (!retiredCode_.empty() && retiredCode_.back() == code->uid)
        return;
    try {
        retiredCode_.push_back(code->uid);
    } catch (...) {
        // Not listed: freed with its block, as before.
    }
}

std::size_t VM::retiredCodeBytes() const noexcept
{
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < retiredCode_.size(); ++i)
        if (const CodeBlock* code = codeByUid(retiredCode_[i]); code && std::find(retiredCode_.begin(), retiredCode_.begin() + std::ptrdiff_t(i), retiredCode_[i]) == retiredCode_.begin() + std::ptrdiff_t(i))
            for (const Tier2Code* t = code->tier2; t; t = t->older)
                if (t != code->tier2 || t->retired)
                    bytes += t->bytes;
    return bytes;
}

namespace {

/// Free the versions `code`'s optimized code replaced, and the code itself when it was taken out of use (it is compiled
/// again when next wanted, its tries counted as before). No frame may be running in them.
void releaseRetiredOf(VM& vm, CodeBlock* code) noexcept
{
    Tier2Code* t = code->tier2;
    if (!t)
        return;
    if (t->older) {
        releaseTier2(t->older, &vm);
        t->older = nullptr;
    }
    if (t->retired) {
        if (code->tier1 && (code->tier1->entry == t->entry || code->argsEntry == t->argsEntry ||
                            code->tier1->ctorEntry == t->entry)) {
            code->tier1->entry = code->tier1->ctorEntry = code->argsEntry = code->tier1->rx;
        }
        code->tier2 = nullptr;
        releaseTier2(t, &vm);
    }
}

/// Whether every version of `code`'s optimized code that `releaseRetiredOf` frees was retired with no frame in it
/// (`Tier2Code::frameless`): no frame runs in it now, as none enters retired code.
bool framelessRetired(const CodeBlock* code) noexcept
{
    for (const Tier2Code* t = code->tier2; t; t = t->older)
        if ((t != code->tier2 || t->retired) && (!t->frameless || t->leaving))
            return false;
    return true;
}

}  // namespace

/// No frame is left, so none is in code taken out of use: free it all.
void VM::releaseRetiredCode() noexcept
{
    for (std::uint64_t uid : retiredCode_)
        if (CodeBlock* code = codeByUid(uid))
            releaseRetiredOf(*this, code);
    retiredCode_.clear();
}

/// Script is running (a server's loop that never returns to the host with no frame): the retired code of every block
/// that has no frame on the stack goes. Native code runs only under a frame of its own block (a call into it pushes one;
/// code inlined into another block is that block's), and callers reach it through the entry, which retiring reset. A
/// generator's or an async function's frame waits off the stack: their code stays for `atHost`. Nothing goes while a
/// compile is under way (it may read the versions it replaces).
void VM::releaseRetiredCodeOffStack() noexcept
{
    if (retiredCode_.empty() || codeWork_ || frameTop == frameBase)
        return;
    Vec<const CodeBlock*> live;
    try {
        live.reserve(std::size_t(frameTop - frameBase));
        for (const Frame* f = frameBase; f < frameTop; ++f)
            live.push_back(f->code);
    } catch (...) {
        return;
    }
    std::sort(live.begin(), live.end());
    std::size_t keep = 0;
    for (const std::uint64_t uid : retiredCode_) {
        CodeBlock* code = codeByUid(uid);
        if (!code)
            continue;
        // A block with a frame on the stack keeps what that frame may be running in, unless each version to go was retired
        // as the one frame of the block in it left it (a program's, which runs as long as the script does).
        if ((code->flags & (CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen)) ||
            (std::binary_search(live.begin(), live.end(), code) && !framelessRetired(code))) {
            retiredCode_[keep++] = uid;
            continue;
        }
        releaseRetiredOf(*this, code);
    }
    retiredCode_.resize(keep);
}

void noteHot(VM& vm, CodeBlock* code, std::uint32_t index, std::uint64_t uid) { noteHotCallee(vm, code, index, uid); }
void noteObject(CodeBlock& code, std::size_t i) noexcept { noteAhead(code, i, graph::note::Shape); }

void ageBaseJobs(VM& vm) noexcept;

void VM::ageCode() noexcept
{
    codeByUid_.forEach([this](std::uint64_t, CodeBlock* code) {
        if (code->tier1 && code->codeAge < 255)
            ++code->codeAge;
        // Optimized code that took for constant what has changed would leave at its next run: out of use now, so that the
        // next collection frees it with the old value, whether it runs again or not. A frame in it leaves it itself.
        if (const Tier2Code* t = code->tier2; t && t->patched && !t->retired && t->outdated(globalEpoch) &&
                                              std::none_of(frameBase, frameTop, [&](const Frame& f) { return f.code == code; }))
            retireTier2(*this, code);
#if defined(__aarch64__)
        // (Code that nothing came back for: the block is compiled again when it is hot again. That counts as a drop: a block that
        // each round of a program runs once, with more collections between than this, would get no optimized code ever.)
        if (code->tier1 && code->codeAge > 2 && code->tier1->graphJob && graphJobDone(code->tier1->graphJob)) {
            dropGraphJobOf(code->tier1, this);
            code->tier1->graphDrops = std::uint8_t(std::min(code->tier1->graphDrops + 1, 255));
        }
#endif
    });
#if defined(__aarch64__)
    sweepGraphJobs();
#endif
    ageBaseJobs(*this);
    const std::size_t limit = ctx.options.jit.codeCacheLimit;
    if (limit && codeInUse() > limit / 4 * 3)
        codeDropDue_ = true;
    copyDropDue_ = copiesMade;
}

/// The copies `mergeInline` made that went cold are kept no longer by the block they were made from: each goes when no function
/// runs it, and the block makes another when it turns hot again.
void VM::dropCopies() noexcept
{
    copyDropDue_ = false;
    if (codeWork_ || frameTop != frameBase)
        return;
    codeByUid_.forEach([&](std::uint64_t, CodeBlock* code) {
        bool cold = code->mergedCopy != nullptr;
        for (const CodeBlock* b = code->mergedCopy; b; b = b->mergedCopy)
            cold = cold && b->codeAge >= kColdAge;
        if (cold) {
            code->mergedCopy = nullptr;
            code->mergeTried = false;
        }
    });
}

/// Only with no frame left: a compiled call sequence reads the callee's baseline code again after a call into the
/// runtime that may collect (`captureArgs`, `this` made for `new`), and a frame returns into its block's code. Optimized
/// code exits into its own block's baseline code, so both go together. Generators and async functions keep theirs (a
/// suspended one resumes in it), and so do the blocks of `mergeInline` (a block and its copy share entries).
void VM::dropColdCode() noexcept
{
    codeDropDue_ = false;
    if (codeWork_ || frameTop != frameBase)
        return;
    std::size_t dropped = 0;
    codeByUid_.forEach([&](std::uint64_t, CodeBlock* code) {
        if (!code->tier1 || code->codeAge < kColdAge || code->mergedCopy || code->mergedFrom ||
            (code->flags & (CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen)))
            return;
        if (code->tier2) {
            releaseTier2(code->tier2, this);
            code->tier2 = nullptr;
        }
        dropBaseJobs(*this, code);
        dropped += code->tier1->bytes;
        releaseTier1(code->tier1, this);
        code->tier1 = nullptr;
        code->argsEntry = nullptr;
        code->flags &= ~std::uint32_t(CodeBlock::kPlainAll);
        code->hotness = 0;
        code->tier1Failed = false;
        code->tier2Counter = 0x40000000;
        code->codeAge = 0;
        // What the code learned goes with it: it is learned again if the function gets hot again. (The records of
        // holes stay: `HoleRec` is named by address.)
        for (const ElemCache& e : code->elemCaches) {
            if (e.validity)
                releaseValidity(e.validity);
            if (e.key)
                detail::decRef(e.key);
        }
        code->elemCaches = {};
        code->elemSite = {};
        code->prof = {};
        code->callProf = {};
        code->callTargetAt = {};
        code->callTargets = {};
        code->elemProf = {};
        code->elemKinds = {};
        code->globalRecs = {};
        code->privCaches = {};
    });
    codeDropped_ += dropped;
}

#endif  // SCRIPT_VM_BASELINE

// Kept outside the compiler: a build with no compiled code still lets go of the shape ids its caches hold.
/// Everything that holds a shape id lets go of it (`recycleShapeIds`). Compiled code compares and stores ids as
/// immediates, so all of it goes, generators' too (a suspended one resumes at the address its block's code has for its
/// bytecode index when it resumes: `enterTier1`); the caches of the blocks are cleared where they are
/// (compiled code names them by address), and so are the VM's tables. A new place that keeps a shape id past a call
/// must be cleared here.
bool VM::forgetShapeIds() noexcept
{
    if (codeWork_ || frameTop != frameBase)
        return false;
    dropBaseJobs(*this, nullptr);
    if (!retiredCode_.empty())
        releaseRetiredCode();
    // What each realm holds of them: the one that runs, and the others.
    const auto forgetIn = [](RealmState& s) {
        s.arraySpeciesShape = s.arraySpeciesNamed = 0;  // (no array's shape is 0)
        s.arraySpeciesEpoch = ~0u;
        s.noThenEpoch = ~0u;
        s.generatorEpoch = ~0u;  // (`pristineGenerators`)
        for (RegExpSlot& slot : s.regexpSlots)
            slot.shape = VM::kNoShape;  // (looked up again, by its key, at its next use)
        for (SpeciesHit& h : s.speciesHits)
            h = SpeciesHit{};
        s.jsonCleanShape = 0;
        for (std::uint32_t& id : s.iteratorShapes_)
            id = 0;
        s.arrayRootShape = s.argumentsRootShape = 0;
        s.assignFrom = s.assignOver = 0;
        s.matchRoot = s.matchShape = 0;
        s.withResolversShape = s.resolverShape = 0;
        s.regexpOwnShape = VM::kNoShape;
        s.typedClassShape = 0;
        s.concatSpreadEpoch = ~0u;  // (`concatSpreadShape`)
        for (auto& shapes : s.tableShapes)
            shapes[0] = shapes[1] = 0;
        s.iterResultShape = 0;
        s.descriptorShapes[0] = s.descriptorShapes[1] = 0;
        for (VM::DescriptorSlots& d : s.descriptorSlots)
            d.shape = 0;
    };
    forgetIn(*this);
    for (RealmSlot& r : realms_)
        if (r.state)
            forgetIn(*r.state);
    codeByUid_.forEach([&](std::uint64_t, CodeBlock* code) {
        if (code->tier2) {
            releaseTier2(code->tier2, this);
            code->tier2 = nullptr;
        }
        if (code->tier1) {
            codeDropped_ += code->tier1->bytes;
            releaseTier1(code->tier1, this);
            code->tier1 = nullptr;
            code->argsEntry = nullptr;
            code->flags &= ~std::uint32_t(CodeBlock::kPlainAll);
            code->hotness = 0;
            code->tier1Failed = false;
            code->tier2Counter = 0x40000000;
            code->codeAge = 0;
        }
        for (InlineCache& c : code->caches) {
            if (c.validity)
                releaseValidity(c.validity);
            c.shape = c.index = c.next = 0;
            c.aux = 0;
            c.holder = nullptr;
            c.validity = nullptr;  // (`pad`, the site's PolyCache, and `flags` stay)
        }
        for (PolyCache& p : code->poly) {
            for (std::uint8_t i = 0; i < p.n; ++i)
                if (p.e[i].validity)
                    releaseValidity(p.e[i].validity);
            p = PolyCache{};
        }
        for (auto& [at, c] : code->privCaches)
            c.shape = c.next = c.index = 0;
        for (ElemCache& e : code->elemCaches) {
            if (e.validity)
                releaseValidity(e.validity);
            if (e.key)
                detail::decRef(e.key);
            e = ElemCache{};
        }
        for (const auto& [at, h] : code->holeRecs)
            h->shape = 0;  // (the record stays where it is, with its cell)
        code->generatorShape = 0;
        if (code->constructor)
            code->firstTree = 0;
    });
    // The VM's tables.
    megaClear();
    clearInstanceCache();
    for (TrapSet& s : trapSets)
        clearTrapSet(s);
    std::fill(std::begin(openTargets), std::end(openTargets), 0);
    for (Cut& c : cuts)
        c = Cut{};
    for (Hardened& h : hardened)
        h = Hardened{};
    for (TrapPlace& t : trapPlaces)
        t = TrapPlace{};
    for (PlainIndexRead& r : plainIndexReads)
        r = PlainIndexRead{};
    for (PlainIndexPut& p : plainIndexPuts)
        p = PlainIndexPut{};
    for (ShapeKeys& k : shapeKeys)
        k = ShapeKeys{};
    withoutLength = 0;
    for (std::uint32_t& id : noThenShapes)
        id = 0;
    for (ForInProto& p : forInProtos)
        p = ForInProto{};
    for (ForInNames& entry : forInNames) {
        for (Key k : entry.names)
            release(JSValue::cell(k));
        release(entry.keys);
        entry = ForInNames{};
    }
    for (const auto& entry : jsonShapes) {
        for (Key k : entry->names)
            release(JSValue::cell(k));
        if (Shape* shape = shapeById(entry->shape); shape && shape->jsonKeys() == entry.get())
            shape->setJsonKeys(nullptr);
    }
    jsonShapes.clear();
    jsonShapeTurn = 0;
    for (JsonStep& step : jsonSteps) {
        if (step.key)
            release(JSValue::cell(step.key));
        step = JsonStep{};
    }
    for (JsonFinal& f : jsonFinals)
        f = JsonFinal{};
    for (RootHit& h : rootHits_)
        h = RootHit{};
    forgetTaken();
    functionShapes[0] = functionShapes[1] = FunctionShapes();
    return true;
}

#if defined(SCRIPT_VM_BASELINE)

bool makeAgain(VM& vm, CodeBlock* code) noexcept
{
    if (!tier2Current(code))
        return false;
    retireTier2(vm, code);
    code->tier2->frameless = false;  // (the frame on top may be in it)
    --code->tier2Tries;
    code->tier2Counter = std::min<std::int32_t>(code->tier2Counter, kBackAfter);
    return true;
}

void releaseTier2(Tier2Code* code, VM* vm) noexcept
{
    while (code) {
        if (vm) {
            for (ValidityCell* v : code->validities)
                vm->releaseValidity(v);
            if (!vm->tearingDown)
                for (JSValue v : code->held)
                    release(v);
        }
        if (code->listed) {
            auto& list = code->listed->epochCodes;
            list.erase(std::find(list.begin(), list.end(), code));
        }
        if (code->pollListed) {
            auto& list = code->pollListed->pollCodes;
            list.erase(std::find(list.begin(), list.end(), code));
        }
        CodeSpan span;
        span.rx = code->rx;
        span.bytes = code->bytes;
        releaseCode(span);
        Tier2Code* older = code->older;
#if defined(__aarch64__)
        dropGraphExits(code->graph);
#endif
        delete code;
        code = older;
    }
}

bool tier1Available() noexcept
{
    return entryStub() != nullptr;
}

static void haveTier1(VM& vm, CodeBlock* code, Tier1Code* t);

#include "base_job.inc"

void compileTier1(VM& vm, CodeBlock* code, When when)
{
    SCRIPT_VM_CENSUS_TIME(Tier1Nanos);
    if (when == When::Calls)
        when = code->hotness >= vm.tier1Threshold + code->code.size() / 64 ? When::Due : When::Near;
    if (when == When::Near && code->tries.noHelper)
        return;
    const VM::CodeWork busy(vm);
    if ((!vm.baseJobs.empty() || when != When::Now) && BaseJob::settles(vm, code, when))
        return;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    const CompileTime timed("baseline", code);
#endif
    code->tier1Failed = true;
    const std::size_t limit = vm.ctx.options.jit.codeCacheLimit;
    // (The variables of a closure with more than its cell holds are elsewhere: compiled code reads them in the cell.)
    if (code->code.size() > 20000 || !entryStub() || JSFunction::outOfLine(code->upvals.size()))
        return;
    if (limit && codeInUse() > limit) {
        // No room now, which is not for good: tried again after as many calls as it took to get here.
        code->tier1Failed = false;
        code->hotness = 0;
        return;
    }
    const CodeLimit within(limit);
    if (vm.ctx.options.helperThreads)
        prepareCode();
    (void)codeRoomRefused();
    if ((code->flags & CodeBlock::kGenerator) && !code->suspendMax)
        opt::planSuspends(*code);  // (an async function that has not waited yet)
    Baseline::Written w;
    if (!Baseline::writeAll(vm, code, w)) {
        if (codeRoomRefused()) {
            code->tier1Failed = false;  // no room (the limit, or the region full): again once as many calls have passed
            code->hotness = 0;
        }
        return;
    }
    haveTier1(vm, code, Baseline::made(vm, code, w));
}

/// `t` is the block's baseline code from now on.
static void haveTier1(VM& vm, CodeBlock* code, Tier1Code* t)
{
    code->tier1 = t;
    code->argsEntry = t->entry;
    vm.plainCall(code);
    thisSlotsOf(code);
    code->tier1Failed = false;
    code->tier2Counter = vm.tier2Threshold > 0 ? vm.tier2Threshold : 0x40000000;
    SCRIPT_VM_CENSUS(Tier1Compiled);
    SCRIPT_VM_CENSUS_ADD(Tier1Bytes, t->bytes);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* dir = std::getenv("SCRIPT_VM_CODEDUMP")) {
        // Raw code for `objdump -D -b binary -mi386:x86-64 --adjust-vma=<rx>`.
        static int serial = 0;
        const std::string nm = code->name ? toUtf8(asStringCell(code->name)->text()) : std::string("anon");
        const std::string path = std::string(dir) + "/t1-" + std::to_string(++serial) + "-" + nm + ".bin";
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(t->rx, 1, t->bytes, f);
            std::fclose(f);
        }
    }
    perfMapNote(t->rx, t->bytes, code, "js");
    if (const char* mapFile = std::getenv("T1MAP")) {
        // One line per instruction: code address, function, line, opcode, offset, bytecode index.
        if (std::FILE* f = std::fopen(mapFile, "a")) {
            const std::string nm = mapName(code);
            for (std::uint32_t j = 0; j < code->code.size(); j = opt::nextOf(*code, j))
                if (t->labels[j] != ~0u)
                    std::fprintf(f, "%llx %s %u %s %u %u\n", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(t->rx)),
                                 nm.c_str(), unsigned(code->lines.empty() ? 0 : positionLine(code->lines[0])), opName(code->code[j].opcode()),
                                 unsigned(t->labels[j]), unsigned(j));
            std::fclose(f);
        }
    }
#endif
}

void dropGraphJobOf([[maybe_unused]] Tier1Code* code, [[maybe_unused]] VM* vm) noexcept
{
#if defined(__aarch64__)
    if (code && code->graphJob)
        dropGraphJob(std::exchange(code->graphJob, nullptr), vm);
#endif
}

void releaseTier1(Tier1Code* code, VM* vm) noexcept
{
    if (!code)
        return;
    dropGraphJobOf(code, vm);
    if (vm)
        for (ValidityCell* v : code->validities)
            vm->releaseValidity(v);
    CodeSpan span;
    span.rx = code->rx;
    span.bytes = code->bytes;
    releaseCode(span);
    delete code;
}

/// `stubs()` once made: each entry reads it with no guard of a static to test.
std::atomic<const Stubs*> stubsMade{nullptr};

namespace {
/// What `Stubs::run` gave, for C++.
inline JSValue leftTier1(VM& vm, std::uint64_t bits)
{
    if (bits == 0 && pendingException) [[unlikely]] {
        std::exception_ptr e = std::move(pendingException);
        pendingException = nullptr;
        std::rethrow_exception(e);
    }
    // Compiled code of a deferred frame returns what it does not own: C++ gets a count of its own.
    if (bits)
        retain(JSValue::raw(bits));
    return JSValue::raw(bits);
}
}  // namespace

JSValue enterTier1(VM& vm, Tier1Code* code, std::uint32_t index)
{
    Frame* fr = vm.frameTop - 1;
    fr->code->codeAge = 0;
    {
        std::uintptr_t floor = nativeStackFloorCache;
        if (floor == 0)
            floor = nativeStackFloorLookup();
        vm.jitStackFloor = floor == 1 ? 0 : floor + kStackReserve;
    }
    const Stubs* made = stubsMade.load(std::memory_order_acquire);
    if (!made) [[unlikely]] {
        made = &stubs();
        stubsMade.store(made, std::memory_order_release);
    }
    const Stubs& st = *made;
    // `new` runs the baseline code: optimized code is made for calls only.
    return leftTier1(vm, index == 0 ? st.run(&vm, fr, nullptr, fr->construct ? code->ctorEntry : code->entry)
                                    : st.run(&vm, fr, code->startFor(index), st.osrEnter));
}

std::uint64_t enterTier1Again(VM& vm, Frame* fr, const Tier1Code* code)
{
    fr->code->codeAge = 0;
    const std::uint64_t bits = stubsMade.load(std::memory_order_relaxed)->run(&vm, fr, nullptr, code->entry);
    if (bits == 0 && pendingException) [[unlikely]]
        std::rethrow_exception(std::exchange(pendingException, nullptr));
    return bits;
}

#else

std::uint64_t enterTier1Again(VM&, Frame*, const Tier1Code*) { return 0; }
bool tier1Available() noexcept { return false; }
void compileTier1(VM&, CodeBlock* code, When) { code->tier1Failed = true; }
bool writeCopy(VM&, CodeBlock*) { return false; }
bool helperWrites(const VM&, const CodeBlock*) noexcept { return false; }
void dropBaseJobs(VM&, CodeBlock*) noexcept {}
void releaseTier1(Tier1Code*, VM*) noexcept {}
void dropGraphJobOf(Tier1Code*, VM*) noexcept {}
void releaseTier2(Tier2Code*, VM*) noexcept {}
bool makeAgain(VM&, CodeBlock*) noexcept { return false; }
void noteObject(CodeBlock&, std::size_t) noexcept {}
// (No optimized code is made without the baseline compiler: nothing is ever retired.)
void VM::noteRetiredCode(CodeBlock*) noexcept {}
std::size_t VM::retiredCodeBytes() const noexcept { return 0; }
void VM::releaseRetiredCode() noexcept { retiredCode_.clear(); }
void VM::releaseRetiredCodeOffStack() noexcept {}
void VM::ageCode() noexcept {}
void VM::dropCopies() noexcept {}
void VM::dropColdCode() noexcept { codeDropDue_ = false; }
JSValue enterTier1(VM&, Tier1Code*, std::uint32_t) { return JSValue::exception(); }

#endif

CodeBlock::~CodeBlock()
{
    if (tier2)
        releaseTier2(tier2, nullptr);
    if (tier1)
        releaseTier1(tier1, nullptr);
    delete gen;
}

int ssaTierMode() noexcept
{
    static const int mode = [] {
        if (const char* e = std::getenv("SCRIPT_VM_SSA"); e && *e >= '0' && *e <= '2')
            return *e - '0';
        return 2;
    }();
    return mode;
}

bool hasGraphTier() noexcept
{
#if defined(SCRIPT_VM_BASELINE) && defined(__aarch64__)
    return graphTierOn();
#else
    return false;
#endif
}

}  // namespace vm
}  // namespace internal
}  // namespace script
