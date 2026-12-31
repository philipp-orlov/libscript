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
#include "script/internal/ecmascript/datecalc.hpp"
#include "script/internal/ecmascript/object.hpp"
#include "script/internal/ecmascript/regexp_program.hpp"
#include "script/internal/vm/jit.hpp"

#include <cmath>
#include <cstddef>
#include <chrono>
#include <cstdio>
#include <string>
#if defined(_WIN32)
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <exception>
#include <utility>
#include <initializer_list>
#include <tuple>

#include "script/internal/helpers.hpp"
#include "script/internal/stack_guard.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/census.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/host.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/typed.hpp"
#include "script/internal/vm/operators.hpp"
#include "opt_analysis.hpp"
#include "lir.hpp"
#include "graph.hpp"
#include "ssa.hpp"
#include "../builtins_util.hpp"
#include "../parts.hpp"

#if defined(__GNUC__)
// The compilers bake the offsets of fields of cells, which are not standard layout, into the code they emit.
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif

// An interpreter-only build (SCRIPT_VM_TIERS=0) compiles no back end: the functions at the end of this file stand in.
#include "script/config.hpp"
#include "sys/proc.hpp"

#if SCRIPT_VM_TIERS < 1
#elif defined(__x86_64__) && (defined(__linux__) || defined(_WIN32))
#include "asm_x64.hpp"
#include "script/internal/code_region.hpp"
#define SCRIPT_VM_BASELINE 1
#elif defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__))
// The same templates, through an assembler with the same interface: see asm_a64.hpp for what the register names mean there.
#include "asm_a64.hpp"
#include "script/internal/code_region.hpp"
#define SCRIPT_VM_BASELINE 1
#endif

namespace script {
namespace internal {
namespace vm {

#if defined(SCRIPT_VM_BASELINE)

namespace {

void perfMapStub(const void* rx, std::size_t bytes, const char* name);

using namespace jit;

/// run(vm, frame, label, entry): set the registers compiled code keeps fixed and call `entry` with the frame in rsi and
/// `label` in rdx. A function's own entry (its prologue) ignores `label`; `osrEnter` jumps to it.
using Stub = std::uint64_t (SCRIPT_JIT_ABI*)(VM*, Frame*, void*, void*);

struct Stubs
{
    Stub run = nullptr;
    void* osrEnter = nullptr;
    /// Another function than the last is called from a site: rdi its uid, rsi the site's `callProf`, rdx its `callTargets`.
    /// Clobbers rsi.
    void* noteCallee = nullptr;
    /// `VM::epochMoved` for the box in `VM::movedBox`, all registers kept.
    void* boxMoved = nullptr;
};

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

Stub entryStub()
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
std::uint64_t stepCounts[std::size_t(Op::Count)];
std::map<std::pair<CodeBlock*, std::uint32_t>, std::uint64_t> stepSites;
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

/// What the runtime hands compiled code: nothing runs before compiled code stores it in a frame or a register.
inline std::uint64_t handOver(VM& vm, std::uint64_t bits) noexcept
{
    (void)vm;
    return bits;
}

/// `handOver` of a step's answer: the result of a frame the interpreter returned from, or a step code.
inline std::uint64_t handOverStep(VM& vm, std::uint64_t r) noexcept
{
    return r == kStepFall || r == kStepJump ? r : handOver(vm, r);
}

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

/// Optimized code that holds registers without a count (`BorrowInfo`) is about to let other code run: count what they
/// hold in the frame `f` (when `self`) and in each frame up from it that passed it arguments so, and mark those frames:
/// each leaves its optimized code when its call returns. Every frame on that way runs the code `info` belongs to (such a
/// call goes the long way once the code is no longer the entry).
extern "C" SCRIPT_JIT_ABI void scriptVmBorrowGate(VM* vm, Frame* f, const BorrowInfo* info, int self)
{
    (void)vm;
    auto own = [&](Frame* fr) {
        for (std::uint16_t r : info->regs)
            retain(fr->R[r]);
        fr->borrow |= Frame::kOwned;
    };
    if (self) {
        if (f->borrow & Frame::kOwned)
            return;
        own(f);
    }
    while (f->borrow & Frame::kArgsBorrowed) {
        --f;
        if (f->borrow & Frame::kOwned)
            break;
        own(f);
    }
}

/// A call of optimized code that holds registers without a count needs the stack made ready up to `upTo`: done here, which
/// runs no script. 0 when the stack has no room for it (the call goes the long way).
extern "C" SCRIPT_JIT_ABI int scriptVmJitFillStack(VM* vm, JSValue* upTo)
{
    if (upTo + 8 > vm->stackEnd)
        return 0;
    vm->fillStack(upTo);
    return 1;
}

/// The entries and back edges to wait before the optimizing compiler is asked again: the threshold, doubled for each time
/// optimized code has been taken out of use or could not be made, so that a function it cannot settle on is looked at ever
/// more rarely, and never after the sixteenth.
std::int32_t tier2Backoff(const VM& vm, const CodeBlock* code) noexcept
{
    if (vm.tier2Threshold <= 0 || code->tier2Tries >= 16)
        return 0x40000000;
    const int shift = code->tier2Tries > 10 ? 10 : (code->tier2Tries > 0 ? code->tier2Tries - 1 : 0);
    const std::int64_t wait = std::int64_t(vm.tier2Threshold) << shift;
    return wait > 0x3fffffff ? 0x3fffffff : std::int32_t(wait);
}

/// Whether the block's optimized code is the one in use: the function's entry, or, for a block that has a copy with its
/// calls run in place (whose entry stays the baseline code's, `scriptVmJitTier2`), the code its loops are entered in.
inline bool tier2Current(const CodeBlock* code) noexcept
{
    return code->tier2 && code->tier1 && !code->tier2->retired &&
           (code->tier1->entry == code->tier2->entry || code->mergedCopy);
}

/// Where the baseline code of a generator goes on after each stop: in the optimized code in use, if there is one.
void setResumes(CodeBlock* code) noexcept
{
    Tier1Code* t1 = code->tier1;
    const Tier2Code* t2 = code->tier2;
    if (t1)
        for (std::size_t k = 0; k < t1->resumes.size(); ++k)
            t1->resumes[k] = t2 && !t2->retired ? t2->osrAddress(t1->resumeIndex[k]) : nullptr;
}

/// Whether the frame on top is of `code` and no other frame is.
bool onlyFrameOnTop(const VM& vm, const CodeBlock* code) noexcept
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
    if (code->tier2 && code->tier2->borrow)
        code->tier2->borrow->retired = 1;
    if (code->tier2)
        vm.noteRetiredCode(code);
    if (code->tier2Tries < 255)
        ++code->tier2Tries;
    code->tier2Counter = tier2Backoff(vm, code);
}

/// How often optimized code of `code` may leave at one instruction before it makes way for a new compile. An exit costs a
/// microsecond or a few, a compile about one for each instruction: a large function leaves more often first, and what its
/// baseline code learns in the meantime goes into the same compile.
unsigned exitsAllowed(const CodeBlock& code) noexcept
{
    return unsigned(std::min<std::size_t>(120, std::max<std::size_t>(3, code.code.size() / 64)));
}

/// The back edges the baseline code runs after such an exit, before a loop goes back into the optimized code.
std::int32_t exitWait(const CodeBlock& code) noexcept
{
    return std::max<std::int32_t>(20, std::int32_t(900 / exitsAllowed(code)));
}

/// Counts an exit of the code in use at `index`. Whether it was the last one allowed there; else the code stays.
bool lastExitAt(CodeBlock* code, std::uint32_t index)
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
unsigned fullReadShapes(const CodeBlock& code, std::uint32_t j, std::uint32_t (&out)[5]) noexcept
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
void failFullReads(CodeBlock& code, std::uint32_t index, const JSValue* R) noexcept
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
void spreadElemKind(CodeBlock& code, std::uint32_t index, std::uint8_t bits) noexcept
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

/// While an exit of `code`'s optimized code is under way.
struct LeavingTier2
{
    Tier2Code* const t;
    explicit LeavingTier2(const CodeBlock* code) noexcept : t(code->tier2)
    {
        if (t)
            ++t->leaving;
    }
    ~LeavingTier2()
    {
        if (t)
            --t->leaving;
    }
    LeavingTier2(const LeavingTier2&) = delete;
    LeavingTier2& operator=(const LeavingTier2&) = delete;
};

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
                         code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon", index, opName(code->code[index].opcode()),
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
                                  up.code->name ? toUtf8(static_cast<StringCell*>(up.code->name)->text()).c_str() : "anon",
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
            std::fprintf(stderr, "tier2 exit %s @%u %s kind %d (n=%zu tries %d)%s\n", code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon", index,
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
            // The guards of a callee run in place leave from here: once more, and the call is made (`inlineRefused`).
            for (const auto& [head, call] : code->tier2->inlined) {
                if (head != index)
                    continue;
                auto& left = code->tier1->inlineLeft;
                auto e = std::find_if(left.begin(), left.end(), [&](std::uint32_t x) { return (x & 0xFFFFFFu) == call; });
                if (e == left.end())
                    left.push_back(call | (1u << 24));
                else if ((*e >> 24) < 255)
                    *e += 1u << 24;
            }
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

struct CallResult
{
    std::uint64_t a, b;
};

/// Bytes the SSA code's exit routine saves below its stack pointer: 24 general registers by number, then 24 doubles.
constexpr std::int32_t kSsaExitSave = 8 * 48;

/// A guard of SSA code failed: writes the frame as the record at `block + at` says, then `scriptVmOptExit`. A record is
/// a word (the instruction, the kind, how many slots), the address of the baseline code after the instruction, and a word
/// for each slot: the register, where its value is (0 to 2: a general register holding a boxed value or an int32, a
/// double register; 3 to 5: the same in the code's own slots; 6: a constant, in the next word), whether the value and
/// what the slot held may be cells, and the register's number or the slot's offset. `block[0]` is the baseline code,
/// `block[1]` is 1 for a deferred frame (its slots hold no counts). New values are counted first and the old contents
/// let go of last, so nothing live is freed in between. Returns the step's result and where to go on (null: the tail).
extern "C" SCRIPT_JIT_ABI CallResult scriptVmSsaExit(VM* vm, std::uint64_t at, const std::uint64_t* saved, const std::uint64_t* block)
{
    const std::uint64_t* rec = block + at;
    const std::uint32_t index = std::uint32_t(rec[0]);
    const int kind = int((rec[0] >> 32) & 0xFF);
    const std::uint32_t count = std::uint32_t((rec[0] >> 40) & 0xFFFF);
    const std::uint64_t after = rec[1];
    const bool deferred = (block[1] & 1) != 0;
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
    if (deferred) {
        for (std::uint32_t k = 0; k < count; ++k, p += wordsOf(p))
            if (isVirtual(p))
                virtuals = true;
            else
                R[*p & 0xFFFF] = valueOf(p);
    } else {
        for (std::uint32_t k = 0; k < count; ++k, p += wordsOf(p))
            if (!isVirtual(p) && ((*p >> 24) & 1))
                retain(valueOf(p));
        p = rec + 2;
        for (std::uint32_t k = 0; k < count; ++k, p += wordsOf(p)) {
            if (isVirtual(p)) {
                virtuals = true;
                continue;
            }
            const std::uint32_t r = std::uint32_t(*p & 0xFFFF);
            const JSValue before = R[r];
            R[r] = valueOf(p);
            if ((*p >> 24) & 2)
                release(before);
        }
    }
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
                if (deferred) {
                    R[r] = ov;
                } else {
                    if (!mine[m])
                        retain(ov);
                    mine[m] = false;
                    const JSValue before = R[r];
                    R[r] = ov;
                    if ((*p >> 24) & 2)
                        release(before);
                }
            }
        } catch (...) {
            pendingException = std::current_exception();
            for (std::uint32_t m = 0; m < nMade; ++m)
                if (mine[m] && !deferred)
                    release(JSValue::cell(made[m]));
                else if (mine[m])
                    handOver(*vm, JSValue::cell(made[m]).bits);
            return CallResult{0, 0};
        }
        // What no register took over: let go of (a box its function holds lives on; a deferred frame's slots count nothing).
        for (std::uint32_t m = 0; m < nMade; ++m)
            if (mine[m] && !deferred)
                release(JSValue::cell(made[m]));
            else if (mine[m])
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
                     code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon",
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

extern "C" SCRIPT_JIT_ABI void scriptVmOptEntryFail(VM* vm)
{
    optEntryFail(vm, 0xFFFFFFFFu);
}

extern "C" SCRIPT_JIT_ABI void scriptVmOptLoopEntryFail(VM* vm, std::uint32_t header)
{
    optEntryFail(vm, header);
}

/// The frame that waits for optimized code: its registers, and the loop head it is at (~0u: at the function's entry, with
/// `args` arguments given). The compiler may read what is live there, for a guess that its code checks.
struct WaitingFrame
{
    const JSValue* R = nullptr;
    std::uint32_t at = ~0u;
    std::uint32_t args = 0;
    bool brief = false;  ///< the frame will not be in the loop long enough for a way in there to pay
};
/// What code written by a helper needs of the VM, looked up before by the VM's own thread (graph_emit.inc).
struct GraphSeen
{
    struct Site
    {
        std::uint32_t bc;
        HoleRec* hole;            ///< of a `push` (`VM::holeRecAt`)
        std::uint32_t array;      ///< of an array made (`VM::arraySiteOf`)
        std::uint32_t upvals;     ///< of a function made: how many variables it takes
        std::uint32_t fnFlags, fnRoot;
        int typed = -1;           ///< of an element's place: the kind of typed array it has met, -1 for none or several
    };
    struct Callee
    {
        std::uint64_t uid;
        CodeBlock* code;
        std::uint32_t params;
        bool plainThis, newTarget;  ///< a `this` that is no object is the global one there; reads `new.target`
        std::uint32_t flags;
    };
    struct Holes
    {
        std::uint32_t bc, shape;  ///< of a store that has met arrays of a class (`VM::noteHoleShape`)
        ValidityCell* cell;
    };
    std::vector<Site> sites;  ///< by `bc`
    std::vector<Holes> holes;
    std::vector<Callee> callees;
    std::vector<std::uint32_t> counted;  ///< the calls that count `VM::ticks` down (`mayMergeLater`)
    std::array<std::uint64_t, 8> typeNames{};
    ValidityCell* holeCell = nullptr;  ///< `VM::holeStoreCell`
    bool protoIsArray = false;
    std::uint32_t arrayShape = 0, argumentsShape = 0, functionShape = 0, realmBits = 0;
    JSObject* arrayProto = nullptr;
    JSObject* global = nullptr;
    std::uint64_t generatorNext = 0;
    std::array<std::uint64_t, 3> protos{};  ///< of numbers, truth values and strings
    const Site* at(std::uint32_t bc) const noexcept
    {
        const auto s = std::lower_bound(sites.begin(), sites.end(), bc, [](const Site& x, std::uint32_t i) { return x.bc < i; });
        return s != sites.end() && s->bc == bc ? &*s : nullptr;
    }
};
Tier2Code* compileOptimizedCode(VM& vm, CodeBlock* code, const WaitingFrame& frame);
/// What `compileOptimizedCode` gives while a helper is at the code: asked again in a while.
Tier2Code* const kCompileLater = reinterpret_cast<Tier2Code*>(std::uintptr_t(1));
void dropGraphJob(void* job, VM* vm) noexcept;
#if defined(__aarch64__)
void sweepGraphJobs() noexcept;
bool graphJobDone(const void* job) noexcept;
bool graphJobHere(void* job) noexcept;
#endif
#if defined(__aarch64__)
bool graphTierOn() noexcept;
#endif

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
                 tier, code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon",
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
    std::string nm = code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()) : std::string("anon");
    if (nm.empty())
        nm = "anon";
    for (char& c : nm)
        if (c == ' ' || c == '\n' || c == '\t')
            c = '_';
    return nm;
}

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
int tier2Compiles = 0;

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
        const std::string nm = code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()) : std::string("anon");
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
CodeBlock** codeOwner(Frame* fr, CodeBlock* code) noexcept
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
bool copyLater(VM& vm, CodeBlock* code, CodeBlock* d)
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
bool readyCopy(VM& vm, CodeBlock* code, CodeBlock* d)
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
void useCopy(VM& vm, Frame* fr, CodeBlock* code, CodeBlock** owner, CodeBlock* d)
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
std::int32_t copyWait(const VM& vm, const CodeBlock& d) noexcept { return vm.tier2Threshold / (d.code.size() <= 200 ? 8 : 5) + 1; }

/// The same, and says when the copy is optimized.
void startCopy(VM& vm, Frame* fr, CodeBlock* code, CodeBlock** owner, CodeBlock* d)
{
    useCopy(vm, fr, code, owner, d);
    if (vm.tier2Threshold > 0)
        d->tier2Counter = copyWait(vm, *d);
}

/// Both. False when `d` could not be compiled.
bool runCopy(VM& vm, Frame* fr, CodeBlock* code, CodeBlock** owner, CodeBlock* d)
{
    if (!readyCopy(vm, code, d))
        return false;
    startCopy(vm, fr, code, owner, d);
    return true;
}

constexpr unsigned kMergeAgain = 3;  // how often a block takes in calls found worth it later (`mergeAgain`)
constexpr unsigned kMergeSteps = 12;  // the same of a generator's step

/// A frame goes into the optimized code at `header` (`Tier1Code::graphUses`).
void noteLoopEntered(Tier1Code& t, std::uint32_t header) noexcept
{
    for (std::size_t k = 0; k < t.graphHeads.size() && k < 2; ++k)
        t.graphUses[k] += t.graphHeads[k] == header;
}

/// `scriptVmJitTier2` at loop head `header` of `code`, which frame `fr` runs while its function runs `code`'s copy
/// (`mergedCopy`): the frame made the copy's (its registers past `code`'s undefined, as they are past a frame's own), the
/// copy's optimized code made if it is not there; the way into it at that loop head, or null to stay.
void* enterCopiedLoop(VM* vm, Frame* fr, CodeBlock* code, std::uint32_t header, bool* later)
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
std::int32_t lookAgain(const VM& vm, const CodeBlock& code) noexcept
{
    return std::min(std::max(1, vm.tier2Threshold), std::max(3, 256000 / std::int32_t(code.code.size() + 1)));
}

/// The rounds of a loop in the baseline code, after optimized code was left there, until it is looked at again for a way in: a
/// frame often comes to a loop that has none.
constexpr std::int32_t kBackAfter = 60;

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
                         code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon",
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
            const std::string nm = code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()) : std::string("anon");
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

using HelperFn = int (SCRIPT_JIT_ABI*)(VM*, std::uint32_t);

/// An interpreter helper (see jit.hpp) with C++ exceptions parked as in `scriptVmJitStep`.
template <int (*F)(VM&, std::uint32_t)>
SCRIPT_JIT_ABI int helperThunk(VM* vm, std::uint32_t index)
{
    try {
        return F(*vm, index);
    } catch (...) {
        pendingException = std::current_exception();
        return 0;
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
void takeCopyAhead(VM& vm, Frame* fr, CodeBlock* code, CodeBlock** owner, bool optimized = true)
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
void noteHotCallee(VM& vm, CodeBlock* code, std::uint32_t index, std::uint64_t uid)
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

/// `callProf` and `callTargets` of a call the runtime makes (compiled code does the same, `Stubs::noteCallee`).
inline void noteCallee(CodeBlock* code, std::uint32_t index, std::uint64_t uid) noexcept
{
    if (code->callProf[index] == uid)
        return;
    code->callProf[index] = uid;
    if (index >= code->callTargetAt.size() || !code->callTargetAt[index])
        return;
    CodeBlock::CallTargets& t = code->callTargets[code->callTargetAt[index] - 1];
    for (std::uint64_t& u : t.uid) {
        if (u == uid)
            return;
        if (!u) {
            u = uid;
            return;
        }
    }
    t.more = 1;
}

/// The block function `f` is to run: the copy with its calls run in place when another function of its block has one.
CodeBlock* mergedBlock(VM& vm, JSFunction* f) noexcept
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

CallResult callPrepare(VM& vm, std::uint32_t index)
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
        (*counts)[(code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()) : std::string("anon")) + buf + " -> " + what]++;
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
        JSValue* callerEnd = R + code->nregs;
        const std::uint32_t overlap = vm.deferred ? 1u + c->nparams : callerEnd > newR ? std::uint32_t(callerEnd - newR) : 0;
        for (std::uint32_t i = keep; i < overlap; ++i)
            clearRegister(vm, newR[i]);
        if (!vm.deferred)
            for (std::uint32_t i = std::max(keep, overlap); i < 1 + argc && i < c->nregs; ++i)
                clearRegister(vm, newR[i]);
    }
    if (argsArray) {
        // In the register after the parameters, which the clearing above left empty.
        if (newR + 1 + c->nparams >= vm.stackInit)
            vm.fillStack(newR + 2 + c->nparams);
        setRegister(vm, newR[capturedAt(c)], toJSValue(argsArray));
    }
    *vm.frameTop++ =
        Frame{c, runs, nullptr, newR, std::uint16_t(ins->a), 0, argc, construct, true, 0,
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
    if (s->traced)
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

/// A `Call` whose window compiled code has rewritten as the call of a bound function's target, with `argc` arguments now
/// (`Baseline::boundIntoWindow`): run from here, as `callPrepare` runs the one it rewrote itself. With `kOtherCall` in `argc`
/// the profiles do not hear of it.
constexpr std::uint32_t kOtherCall = 0x80000000u;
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
bool callsThrough(const VM& vm, JSFunction* f)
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

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
constexpr std::int32_t kFrameFn = std::int32_t(offsetof(Frame, fn));
/// Whether `new` may be applied to `f` (`isConstructorFn` of the interpreter).
inline bool constructorFunction(const JSFunction* f)
{
    return (f->flags & JSFunction::kNative) ? (f->flags & JSFunction::kConstructor) != 0 : f->code && f->code->constructor;
}
constexpr std::int32_t kFrameCode = std::int32_t(offsetof(Frame, code));
constexpr std::int32_t kFramePc = std::int32_t(offsetof(Frame, pc));
constexpr std::int32_t kFrameR = std::int32_t(offsetof(Frame, R));
constexpr std::int32_t kFrameRetDst = std::int32_t(offsetof(Frame, retDst));
constexpr std::int32_t kFrameEntry = std::int32_t(offsetof(Frame, entry));
constexpr std::int32_t kFrameBorrow = std::int32_t(offsetof(Frame, borrow));
static_assert(offsetof(Frame, borrow) == offsetof(Frame, retDst) + 2 && offsetof(Frame, argc) == offsetof(Frame, retDst) + 4,
              "the return register, the borrow flags and the count of arguments are one 64-bit store");
constexpr std::int32_t kFrameNewTarget = std::int32_t(offsetof(Frame, newTarget));
constexpr std::int32_t kFrameGen = std::int32_t(offsetof(Frame, gen));
static_assert(offsetof(Frame, argc) == offsetof(Frame, retDst) + 4, "retDst and argc are stored together");
static_assert(offsetof(Frame, entry) == offsetof(Frame, construct) + 1, "construct and entry are stored together");
constexpr std::int32_t kVmStackFillLimit = std::int32_t(offsetof(VM, stackFillLimit));
constexpr std::int32_t kVmNumberSlots = std::int32_t(offsetof(VM, numberSlots));
constexpr std::int32_t kVmStackTop = std::int32_t(offsetof(VM, stackTop));
constexpr std::int32_t kVmArgsHigh = std::int32_t(offsetof(VM, argsHigh));
constexpr std::int32_t kVmStackInit = std::int32_t(offsetof(VM, stackInit));
constexpr std::int32_t kVmFrameCapacity = std::int32_t(offsetof(VM, frameCapacity));
constexpr std::int32_t kVmFrameBase = std::int32_t(offsetof(VM, frameBase));
constexpr std::int32_t kVmGlobalEpoch = std::int32_t(offsetof(VM, globalEpoch));
constexpr std::int32_t kVmTypedLengthProto = std::int32_t(offsetof(VM, typedLengthProto));
constexpr std::int32_t kVmTypedLengthEpoch = std::int32_t(offsetof(VM, typedLengthEpoch));
constexpr std::int32_t kVmArrayIterEpoch = std::int32_t(offsetof(VM, arrayIterationEpoch));
constexpr std::int32_t kVmNativeNext = std::int32_t(offsetof(VM, origNativeNext));
constexpr std::int32_t kVmStackFloor = std::int32_t(offsetof(VM, jitStackFloor));
constexpr std::int32_t kCbMade = std::int32_t(offsetof(CodeBlock, made));
constexpr std::int32_t kCbMergedCopy = std::int32_t(offsetof(CodeBlock, mergedCopy));
constexpr std::int32_t kCbSelfInlined = std::int32_t(offsetof(CodeBlock, selfInlined));
constexpr std::int32_t kFnCode = std::int32_t(offsetof(JSFunction, code));
constexpr std::int32_t kFnRoot = std::int32_t(offsetof(JSFunction, root));
constexpr std::int32_t kFnFlags = std::int32_t(offsetof(JSFunction, flags));
constexpr std::int32_t kCbTier1 = std::int32_t(offsetof(CodeBlock, tier1));
constexpr std::int32_t kCbAge = std::int32_t(offsetof(CodeBlock, codeAge));  // 0 on each call (`VM::dropColdCode`)
constexpr std::int32_t kCbGen = std::int32_t(offsetof(CodeBlock, gen));
constexpr std::int32_t kCbUid = std::int32_t(offsetof(CodeBlock, uid));
constexpr std::int32_t kCbRootUid = std::int32_t(offsetof(CodeBlock, rootUid));
constexpr std::int32_t kCbConstructor = std::int32_t(offsetof(CodeBlock, constructor));
constexpr std::int32_t kCbThisSlots = std::int32_t(offsetof(CodeBlock, thisSlots));
constexpr std::int32_t kCbFlags = std::int32_t(offsetof(CodeBlock, flags));
constexpr std::int32_t kCbNparams = std::int32_t(offsetof(CodeBlock, nparams));
constexpr std::int32_t kCbCode = std::int32_t(offsetof(CodeBlock, code));  // (its first word: where the instructions are)
constexpr std::int32_t kCbNregs = std::int32_t(offsetof(CodeBlock, nregs));
constexpr std::int32_t kCbCallProf = std::int32_t(offsetof(CodeBlock, callProf));
constexpr std::int32_t kCbTargetAt = std::int32_t(offsetof(CodeBlock, callTargetAt));
constexpr std::int32_t kCbTargets = std::int32_t(offsetof(CodeBlock, callTargets));
constexpr std::int32_t kTierEntry = std::int32_t(offsetof(Tier1Code, entry));
constexpr std::int32_t kCbArgsEntry = std::int32_t(offsetof(CodeBlock, argsEntry));
constexpr std::int32_t kTierCtor = std::int32_t(offsetof(Tier1Code, ctorEntry));  // of a frame `new` made
constexpr std::int32_t kFrameArgc = std::int32_t(offsetof(Frame, argc));
constexpr std::int32_t kFrameConstruct = std::int32_t(offsetof(Frame, construct));
static_assert(offsetof(Frame, entry) == offsetof(Frame, construct) + 1, "a frame push writes both flags in one store");
constexpr std::int32_t kVmJobsAt = std::int32_t(offsetof(VM, jobs) + offsetof(JobQueue, at));
constexpr std::int32_t kVmJobsPast = std::int32_t(offsetof(VM, jobs) + offsetof(JobQueue, past));
constexpr std::int32_t kVmAsyncContextUsed = std::int32_t(offsetof(VM, asyncContextUsed));
constexpr std::int32_t kVmNoThenEpoch = std::int32_t(offsetof(VM, noThenEpoch));
constexpr std::int32_t kVmJobFrame = std::int32_t(offsetof(VM, jobFrame));
constexpr std::int32_t kVmTicks = std::int32_t(offsetof(VM, ticks));
constexpr std::int32_t kVmEntryBlame = std::int32_t(offsetof(VM, entryBlame));
constexpr std::int32_t kVmInterruptSet = std::int32_t(offsetof(VM, interruptSet));
constexpr std::int32_t kVmFrameTop = std::int32_t(offsetof(VM, frameTop));
constexpr std::int32_t kVmFrameLimit = std::int32_t(offsetof(VM, frameLimit));
constexpr std::int32_t kArrayElems = std::int32_t(offsetof(JSArray, store));
constexpr std::int32_t kArrayCapacity = std::int32_t(offsetof(JSArray, capacity));
constexpr std::int32_t kArrayLength = std::int32_t(offsetof(JSArray, length));
constexpr std::int32_t kArrayPacked = std::int32_t(offsetof(JSArray, packed));
#pragma GCC diagnostic pop
constexpr std::int32_t kTypedData = std::int32_t(offsetof(JSTypedArray, data));
constexpr std::int32_t kTypedLength = std::int32_t(offsetof(JSTypedArray, length));
constexpr std::int32_t kTypedKind = std::int32_t(offsetof(JSTypedArray, kind));
constexpr std::int32_t kTypedBuffer = std::int32_t(offsetof(JSTypedArray, buffer));
constexpr std::int32_t kTypedByteOffset = std::int32_t(offsetof(JSTypedArray, byteOffset));
constexpr std::int32_t kRareNative = std::int32_t(offsetof(Rare, native));
constexpr std::int32_t kProxyTarget = std::int32_t(sizeof(JSObject) + offsetof(ProxyState, target));  // (of a `JSProxy`)
constexpr std::int32_t kProxyHandler = std::int32_t(sizeof(JSObject) + offsetof(ProxyState, handler));
constexpr std::int32_t kProxyTraps = std::int32_t(sizeof(JSObject) + offsetof(ProxyState, traps));
constexpr std::int32_t kVmOpenTargets = std::int32_t(offsetof(VM, openTargets));
constexpr std::int32_t kVmRealmBits = std::int32_t(offsetof(VM, realmBits));
constexpr std::int32_t kTrapKnown = std::int32_t(offsetof(TrapSet::Slot, known));
constexpr std::int32_t kTrapHolder = std::int32_t(offsetof(TrapSet::Slot, holder));
constexpr std::int32_t kTrapValidity = std::int32_t(offsetof(TrapSet::Slot, validity));
static_assert(offsetof(TrapSet::Slot, index) == offsetof(MegaEntry, index), "Baseline::slotLoad");
constexpr std::int32_t kRareBoundTarget = std::int32_t(offsetof(Rare, boundTarget));
constexpr std::int32_t kRareBoundThis = std::int32_t(offsetof(Rare, boundThis));
constexpr std::int32_t kRareBoundArgs = std::int32_t(offsetof(Rare, boundArgs));
constexpr std::int32_t kRareData = std::int32_t(offsetof(Rare, nativeData));
constexpr std::int32_t kRareDirect = std::int32_t(offsetof(Rare, direct));
constexpr std::int32_t kRareHome = std::int32_t(offsetof(Rare, home));
constexpr std::int32_t kRareFieldInit = std::int32_t(offsetof(Rare, fieldInit));
constexpr std::int32_t kGcKind = std::int32_t(offsetof(detail::GCObject, kind));
constexpr std::int32_t kStrBits = std::int32_t(offsetof(StringCell, bits));
constexpr std::int32_t kBigCount = std::int32_t(offsetof(ecmascript::BigIntCell, count));
constexpr std::int32_t kBigNegative = std::int32_t(offsetof(ecmascript::BigIntCell, negative));
constexpr std::int32_t kBigLimbs = std::int32_t(sizeof(ecmascript::BigIntCell));
constexpr std::int32_t kStrLength = std::int32_t(offsetof(StringCell, length));
constexpr std::int32_t kStrHash = std::int32_t(offsetof(StringCell, hash_));
constexpr std::int32_t kStrInterned = std::int32_t(offsetof(StringCell, interned));
constexpr std::int32_t kStrChars = std::int32_t(sizeof(StringCell));
constexpr std::int32_t kRareChildRoot = std::int32_t(offsetof(Rare, childRoot));
constexpr std::int32_t kRareExt = std::int32_t(offsetof(Rare, ext));
constexpr std::int32_t kViewBuffer = std::int32_t(offsetof(ViewState, buffer));
constexpr std::int32_t kViewOffset = std::int32_t(offsetof(ViewState, offset));
constexpr std::int32_t kViewLength = std::int32_t(offsetof(ViewState, length));
constexpr std::int32_t kViewTracking = std::int32_t(offsetof(ViewState, tracking));
constexpr std::int32_t kBufferData = std::int32_t(offsetof(BufferState, data));
constexpr std::int32_t kBufferSize = std::int32_t(offsetof(BufferState, size));
constexpr std::int32_t kBufferDetached = std::int32_t(offsetof(BufferState, detached));
constexpr std::int32_t kBufferShared = std::int32_t(offsetof(BufferState, shared));
constexpr std::int32_t kShapeId = std::int32_t(offsetof(Shape, id));
constexpr std::int32_t kShapeAuxIds = std::int32_t(offsetof(Shape, auxIds));
constexpr std::int32_t kShapeSlotHint = std::int32_t(offsetof(Shape, slotHint));
constexpr std::int32_t kShapeMarks = std::int32_t(offsetof(Shape, marks));
constexpr std::int32_t kShapeFlags = std::int32_t(offsetof(Shape, flags));
constexpr std::int32_t kShapeCount = std::int32_t(offsetof(Shape, count));
constexpr std::int32_t kShapeProto = std::int32_t(offsetof(Shape, proto));
constexpr std::int32_t kGsGetter = std::int32_t(offsetof(GetterSetter, getter));
constexpr std::int32_t kGsSetter = std::int32_t(offsetof(GetterSetter, setter));
constexpr std::int32_t kSuperHome = std::int32_t(offsetof(SuperCache, home));
constexpr std::int32_t kSuperSlot = std::int32_t(offsetof(SuperCache, slot));
constexpr std::int32_t kMegaIndex = std::int32_t(offsetof(MegaEntry, index)), kMegaGetter = std::int32_t(offsetof(MegaEntry, getter));
constexpr std::int32_t kMegaEntries = std::int32_t(offsetof(VM::MegaTable, entry)), kMegaWhere = std::int32_t(offsetof(MegaPlace, where));
static_assert(sizeof(MegaPlace) == 16 && sizeof(MegaEntry) == 64, "a place in one of the two is found from that in the other");
constexpr std::int32_t kIcShape = std::int32_t(offsetof(InlineCache, shape));
constexpr std::int32_t kIcIndex = std::int32_t(offsetof(InlineCache, index));
constexpr std::int32_t kIcNext = std::int32_t(offsetof(InlineCache, next));
constexpr std::int32_t kIcHolder = std::int32_t(offsetof(InlineCache, holder));
constexpr std::int32_t kIcFlags = std::int32_t(offsetof(InlineCache, flags));
constexpr std::int32_t kPrivKey = std::int32_t(offsetof(PrivateCache, key));
constexpr std::int32_t kPrivShape = std::int32_t(offsetof(PrivateCache, shape));
constexpr std::int32_t kPrivIndex = std::int32_t(offsetof(PrivateCache, index));
constexpr std::int32_t kPrivNext = std::int32_t(offsetof(PrivateCache, next));
constexpr std::int32_t kSuperValidity = std::int32_t(offsetof(SuperCache, validity));
constexpr std::int32_t kObjSlots = 16;
constexpr std::int32_t kObjInline = 24;
constexpr std::int32_t kBoxValue = 16;
constexpr std::int32_t kFnUpvals = std::int32_t(sizeof(JSFunction));
constexpr std::uint8_t kObjectKind = 0x80 | std::uint8_t(Kind::Object);
constexpr std::int32_t kHdrAux = 4, kHdrFlags = 5, kHdrCls = 6, kHdrKind = 7;
constexpr std::int32_t kValidityValid = 4;

/// What the baseline code does with an array of int32s or of doubles (`JSArray`), once for all code: an element read
/// and stored, `push` and `pop`. Each leaves in rdx whether it did it; the code that calls goes its long way when not.
/// They use rdx, rsi, rdi, xmm0 and xmm1 beside what they are given, and the registers compiled code keeps fixed.
struct KindStubs
{
    /// rax the array (an object that is no `Array` of values and no typed array), rcx the index (an int32 not below
    /// zero, its high half clear). rdx: the `elemprof` bit of the kind, with the element as a value in rax; 0: a hole or
    /// past the end; 1: no such array.
    void* get = nullptr;
    /// rax and rcx as for `get`, rsi the value. rdx: the `elemprof` bit when it is stored (over an element, or right
    /// behind the last where there is room), else 0.
    void* put = nullptr;
    /// rsi the array, rax the value. rdx: 1 with the new length as a value in rax, else 0.
    void* push = nullptr;
    /// rsi the array. rdx: 1 with the element taken as a value in rax, else 0.
    void* pop = nullptr;
};

/// What a place of the baseline code calls (`VM::siteCode`), with the index of its instruction in rsi. Each reads the
/// instruction for what else it needs, does it, and answers in rdx: 0 when it is done, 1 when it threw, 2 when the interpreter
/// ran it and the frame goes on elsewhere (rax as from `scriptVmJitStep`); rsi is the index still. The operands are in rax,
/// rcx and r8 (a call's are not), and what the instruction makes comes back in rax: the site writes its register, which is
/// much faster than to find the register from here. `Truth`, `Strict`, `Loose` and `Lt` to `Ge` answer in rax only: 0 or 1,
/// or 2 for what the runtime is to do. `Step`, `Throw` and `Tier2` answer as the functions of the runtime they call, and
/// `Tail`, `Ret` and `RetNew` are jumped to: the function's end. `BoxWritten` is asked with a watched box in rax and keeps
/// every register. The registers compiled code keeps fixed are kept; no other is.
enum class Site : unsigned
{
    Call, New, GetElem, PutElem, GetProp, PutProp, GetGlobal, TypeOf, InstanceOf, Truth, Strict, Loose, Lt, Le, Gt, Ge, CallSpread, CallApply,
    Arith,                    // Add to UShr, then the same with an immediate, Inc and Dec (`arithSites`)
    Helper = Arith + 24,      // the helpers of `siteHelpers`: rdx 0 or 1, or 2 for what the interpreter is to run
    Step = Helper + 72, Throw, Tier2, Tail, Ret, RetNew, BoxWritten, GetPropAt,
    Count
};
static_assert(unsigned(Site::Count) == sizeof(VM::siteCode) / sizeof(void*), "the VM has room for them");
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
static JSFunction* onlyFunctionOf(const CodeBlock* c) noexcept
{
    for (; c; c = c->mergedCopy)
        if (c->made == 1 && c->only && c->only->code == c)
            return c->only;
    return nullptr;
}

/// A value of an inlined function (opt_inline.inc): a typed variable of the caller, a register of the caller's frame, a
/// slot of the inline area, or a constant.
struct IVal
{
    enum Kind : std::uint8_t { I32, F64, Box, Const };
    Kind kind = Const;
    std::int32_t web = -1;
    std::int32_t frameReg = -1;
    std::int32_t slot = -1;
    JSValue c = JSValue::undefined();
    JSValue known = JSValue::undefined();  ///< Box: the function it was when compiled, when it is one
    std::uint8_t hint = 0;                 ///< Box: profBit bits of what it has held
    std::uint32_t epoch = 0;               ///< Box: side effects before it was read (a later one may have let it go)
};

/// A step of a native iterator in rsi, an object, as `bi::IteratorState::step` does it for one along a plain array or a table
/// (process-wide; the VM in r12). Into rdx: 1, 2 at its end, or 0 when the runtime has to do it, and then nothing has
/// happened. `value`: its `next` in rcx is compared with the one it was made with; the value into rax. `pair`: the
/// iterator is one of pairs (`pairIterator`); the two into rax and rcx. Uses rdi.
struct IterStubs
{
    void* value = nullptr;
    void* pair = nullptr;
};

const IterStubs& iterStubs();

/// `ropeStubs(vm)[n]` makes the string of the `n` strings or small numbers at rsi as `concatAll` makes a rope: in rax, or 0 where
/// that is not what it makes. In rdi where the profile of the place is, in r8 its `VM::arraySiteOf`. Null where there is none.
constexpr std::uint32_t kMostRope = 8;
void* const* ropeStubs(VM& vm);
#if defined(__aarch64__)
void* appendAllStub(VM& vm);  // (`TextStubs::appendAll`)
#endif

/// A std::deque that takes no memory before something goes in: most of those a compile has stay empty.
template <class T>
class LazyDeque
{
public:
    template <class... A>
    T& emplace_back(A&&... a)
    {
        return made().emplace_back(std::forward<A>(a)...);
    }
    void push_back(T v) { made().push_back(std::move(v)); }
    void resize(std::size_t n)
    {
        if (n)
            made().resize(n);
    }
    std::size_t size() const noexcept { return all_ ? all_->size() : 0; }
    T& back() noexcept { return all_->back(); }
    T& operator[](std::size_t i) noexcept { return (*all_)[i]; }
    auto begin() noexcept { return all_ ? all_->begin() : typename std::deque<T>::iterator(); }
    auto end() noexcept { return all_ ? all_->end() : typename std::deque<T>::iterator(); }

private:
    std::deque<T>& made() { return all_ ? *all_ : all_.emplace(); }
    std::optional<std::deque<T>> all_;
};

/// What the plain baseline code of a block takes from the running program, as the main thread has read it for a helper that
/// writes the code (`BaseJob`). An instruction that takes more is compiled by the main thread (`lookAt`).
struct CodeLook
{
    /// A shape of a property site and where it has the property.
    struct Way
    {
        std::uint32_t shape = 0, index = 0;
        std::int32_t aux = -1;  ///< the inline slots of the object that has it; -1: not known
        JSObject* holder = nullptr;
        ValidityCell* validity = nullptr;
    };
    struct Prop
    {
        enum Kind : std::uint8_t { General, Shared, Length, Ways, Add, Own, Accessor } kind = General;
        std::uint8_t n = 0;
        bool mega = false;       ///< of an `Accessor`: more shapes than the site's cache has
        std::uint32_t at = 0;    ///< the instruction
        std::uint32_t next = 0;  ///< the shape after an `Add`
        Way ways[5];
    };
    /// What the realm of the block has.
    struct Realm
    {
        std::uint32_t bits = 0, arrayRoot = 0, argumentsRoot = 0;
        std::uint64_t generatorNext = 0, asyncGenNext = 0;
        bool operator==(const Realm& o) const noexcept
        {
            return bits == o.bits && arrayRoot == o.arrayRoot && argumentsRoot == o.argumentsRoot && generatorNext == o.generatorNext &&
                   asyncGenNext == o.asyncGenNext;
        }
    } realm;
    std::vector<std::uint8_t> prof, elemKinds;
    std::vector<std::uint16_t> elemProf;
    std::vector<Prop> props;             ///< of `GetProp`, `PutProp`, `InitProp`, `JNotGetter` and `JNotSetter`, in their order
    std::vector<std::uint64_t> words;    ///< what the others take, in their order: the instruction, how many words, those
    std::vector<ValidityCell*> cells;    ///< a count of each
    std::size_t prop = 0, word = 0;      ///< read so far
};

class Baseline
{
public:
    Baseline(VM& vm, CodeBlock* code, CodeLook* look = nullptr)
        : vm_(vm), code_(code), look_(look), n_(std::uint32_t(code->code.size())), at_(n_ + 1)
    {
        def_ = vm.deferred;
        // (Of a store of an element the bit says another thing: `opt::kProfAppends`.)
        for (std::size_t i = 0; i < code->prof.size(); ++i)
            big_ = big_ || ((profAt(i) & kProfBig) && !(i < n_ && code->code[i].opcode() == Op::PutElem));
    }

    /// Reads what instruction `i` takes, for a helper. False when it takes what `CodeLook` has no place for.
    static bool lookAt(VM& vm, CodeBlock* code, std::uint32_t i, CodeLook& look);
    /// Whether what `look` has of the program besides its caches is so still.
    static bool stillSo(VM& vm, CodeBlock* code, const CodeLook& look);
    static CodeLook::Realm realmOf(VM& vm);
    static bool sitesReady(VM& vm, CodeBlock* code);
    static void needCallTables(CodeBlock* code);

    /// The optimizing tier for the function this was made for, given the analysis of it; null when there is no room.
    Tier2Code* optimize(const opt::Plan& plan, Tier1Code* base)
    {
        plan_ = &plan;
        base_ = base;
        return compileOptimized();
    }

    /// The first register that holds nothing of the caller's as the function begins.
    unsigned firstLocal() const noexcept { return 1u + code_->nparams + ((code_->flags & CodeBlock::kNeedsArgs) ? 1u : 0u); }
    /// A deferred frame's registers that may be read before they are written become undefined.
    /// Whether an instruction may read `this`.
    bool emitEntryUndefs()
    {
        bool readsThis = false;
        const std::vector<std::uint16_t> undefs = entryUndefs(*code_, &readsThis);
        for (std::uint16_t r : undefs)
            if (def_)
                a_.mov(R(r), std::int32_t(kUndefined));
        return readsThis;
    }
    /// The most instructions of a function whose code may load constants from behind it (a load reaches a megabyte).
    static constexpr std::uint32_t kPoolCode = 4000;
    /// A function whose code would be larger (tens of thousands of instructions of straight-line code, as a generated
    /// table builder has, at a few hundred bytes each) is left to the interpreter: it runs rarely for its size, and
    /// megabytes of code would stay mapped and in the caches for as long as the function lives.
    static constexpr std::size_t kMaxFunctionCode = std::size_t(2) << 20;
    /// What `write` leaves for `made`.
    struct Written
    {
        CodeSpan span;
        std::vector<std::uint32_t> labels, starts, resumeIndex;
        Vec<void*> resumes;
        std::vector<ValidityCell*> validities;
        bool readsThis = true;
    };
    /// The function's code, without a word to the VM when a helper runs it. False when there is none.
    bool write(Written& w)
    {
        sites_ = look_ || sitesReady();
        if (code_->flags & CodeBlock::kGenerator)
            for (std::uint32_t i = 0; i < n_; i += length(i))
                if (ssa::stops(code_->code[i].opcode()) && i + 1 < n_)
                    resumeIndex_.push_back(i + 1);
        Vec<void*> resumes(resumeIndex_.size(), nullptr);
        resumeStubs_.resize(resumeIndex_.size());
        std::vector<std::uint32_t> resumeStarts;
        a_.buf.reserve(std::size_t(n_) * 40);
        emitPrologue(a_);
        const bool readsThis = emitEntryUndefs();
        if (vm_.tier2Threshold > 0)
            emitCounter(0, -1);
        std::vector<bool> joins(n_ + 1);  // jumped to
        if (sites_)
            for (std::uint32_t i = 0; i < n_; i += length(i))
                if (const std::int64_t t = opt::jumpTarget(*code_, i); t >= 0)
                    joins[std::size_t(t)] = true;
        for (std::uint32_t i = 0; i < n_;) {
            if (std::size_t(a_.here()) > kMaxFunctionCode) {
                for (ValidityCell* v : validities_)
                    vm_.releaseValidity(v);
                validities_.clear();
                return false;  // too large to be worth its room (below): left to the interpreter
            }
            have_ = made_ != kNoReg && !joins[i] && takes(i, made_) ? made_ : kNoReg;
            haveIn_ = madeIn_;
            made_ = kNoReg;
            if (have_ != kNoReg) {
                // (Whoever comes here from elsewhere has it in the frame only.)
                Label& on = coldLabels_.emplace_back();
                a_.bind(on);
                cold_.push_back([this, i, r = have_, v = haveIn_, &on] {
                    a_.bind(at_[i]);
                    a_.mov(v, R(r));
                    a_.jmp(on);
                });
            } else {
                a_.bind(at_[i]);
            }
            emit(i);
            i += length(i);
        }
        have_ = kNoReg;
        a_.bind(at_[n_]);
        a_.int3();  // the code never falls off its end
        for (std::size_t k = 0; k < resumeIndex_.size(); ++k) {
            // A frame goes on after a stop: in the optimized code, if that has a way in there.
            Label none;
            a_.bind(resumeStubs_[k]);
            resumeStarts.push_back(std::uint32_t(resumeStubs_[k].pos));
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&resumes[k]));
            a_.mov(RAX, mem(RAX, 0));
            a_.test(RAX, RAX);
            a_.jcc(CE, none);
            a_.jmp(RAX);
            a_.bind(none);
            if (vm_.tier2Threshold > 0)
                emitCounter(resumeIndex_[k], resumeIndex_[k]);
            a_.jmp(at_[resumeIndex_[k]]);
        }
        emitTails();
        CodeSpan span = a_.failed() || a_.buf.size() > kMaxFunctionCode ? CodeSpan{} : allocateCode(a_.buf.size());
        if (!span) {
            for (ValidityCell* v : validities_)
                vm_.releaseValidity(v);
            return false;
        }
        a_.linkSites(span.rx, vm_.siteCode);
        commitCode(span, a_.buf.data(), a_.buf.size());
        w.span = span;
        w.readsThis = readsThis;
        w.labels.resize(n_);
        for (std::uint32_t i = 0; i < n_; ++i)
            w.labels[i] = std::uint32_t(at_[i].pos);
        w.starts = std::move(resumeStarts);
        w.resumeIndex = std::move(resumeIndex_);
        w.resumes = std::move(resumes);  // (its elements stay where the code reads them)
        w.validities = std::move(validities_);
        return true;
    }
    /// The block's code of what was written; on the main thread.
    static Tier1Code* made(VM& vm, CodeBlock* code, Written& w)
    {
        if (!w.readsThis)
            code->flags |= CodeBlock::kNoThis;
        auto* t = new Tier1Code;
        vm.ctx.hastenCollection(w.span.bytes);
        t->rx = w.span.rx;
        t->bytes = w.span.bytes;
        t->entry = t->ctorEntry = t->rx;
        t->validities.assign(w.validities.begin(), w.validities.end());
        t->labels.reserve(w.labels.size() + 1);
        t->labels.assign(w.labels.begin(), w.labels.end());
        t->labels.push_back(~0u);
        t->startAt = t->labels.data();
        if (!w.resumeIndex.empty()) {
            t->starts = t->labels;
            for (std::size_t k = 0; k < w.resumeIndex.size(); ++k)
                t->starts[w.resumeIndex[k]] = w.starts[k];
            t->startAt = t->starts.data();
            t->resumeIndex.assign(w.resumeIndex.begin(), w.resumeIndex.end());
            t->resumes = std::move(w.resumes);
        }
        return t;
    }
    /// `write`, again until every conditional branch reaches: one that did not (a very large function) is made long, and only that
    /// one. If a round finds none to name, every branch is made long.
    static bool writeAll(VM& vm, CodeBlock* code, Written& w, CodeLook* look = nullptr)
    {
        const auto once = [&](bool allLong) {
            if (look)
                look->prop = look->word = 0;
            Asm::longBranchDefault() = allLong;
            struct End { ~End() { Asm::longBranchDefault() = false; } } end;
            return Baseline(vm, code, look).write(w);
        };
        Asm::longSet().clear();
        // A very large function would be compiled again for each branch found out of reach: every branch is long at once.
        bool ok = code->code.size() > 4000 && once(true);
        for (int round = 0; !ok; ++round) {
            Asm::reachFailed() = false;
            Asm::newLong().clear();
            ok = once(false);
            if (ok || !Asm::reachFailed())
                break;
            if (round >= 16 || Asm::newLong().empty()) {
                ok = once(true);
                break;
            }
            std::vector<bool>& set = Asm::longSet();
            for (std::uint32_t n : Asm::newLong()) {
                if (set.size() <= n)
                    set.resize(n + 1, false);
                set[n] = true;
            }
        }
        Asm::longSet().clear();
        return ok;
    }

private:
    VM& vm_;
    /// `VM::deferred`: frame registers hold values without counts, and so does this code in its machine registers. It
    /// counts only what it stores into cells; a value a call into the runtime hands it is one it does not own.
    bool def_ = false;
    CodeBlock* code_;
    CodeLook* look_;  ///< on a helper: all it may know of the program
    std::uint32_t n_;
    std::uint8_t profAt(std::size_t i) const noexcept { return look_ ? look_->prof[i] : code_->prof[i]; }
    std::uint16_t elemProfAt(std::size_t i) const noexcept { return look_ ? look_->elemProf[i] : code_->elemProf[i]; }
    std::uint8_t elemKindsAt(std::size_t i) const noexcept { return look_ ? look_->elemKinds[i] : code_->elemKinds[i]; }
    static CodeLook::Prop propOf(VM& vm, CodeBlock* code, std::uint32_t i);
    CodeLook::Prop propAt(std::uint32_t i)
    {
        if (!look_)
            return propOf(vm_, code_, i);
        while (look_->props[look_->prop].at != i)
            ++look_->prop;
        return look_->props[look_->prop];
    }
    /// What instruction `i` takes besides, in words.
    static void wordsOf(VM& vm, CodeBlock* code, std::uint32_t i, std::vector<std::uint64_t>& to);
    const std::uint64_t* wordsAt(std::uint32_t i)
    {
        if (!look_) {
            words_.clear();
            wordsOf(vm_, code_, i, words_);
            return words_.data();
        }
        while (look_->words[look_->word] != i)
            look_->word += 2 + look_->words[look_->word + 1];
        return &look_->words[look_->word + 2];
    }
    std::vector<std::uint64_t> words_;
    CodeLook::Realm realm() const { return look_ ? look_->realm : realmOf(vm_); }
    Asm a_;
    std::vector<Label> at_;
    std::vector<std::uint32_t> resumeIndex_;  ///< the instruction after each stop of a generator
    LazyDeque<Label> resumeStubs_;  ///< for each stop of a generator, where it goes on (`Tier1Code::starts`)
    std::vector<std::uint32_t> offsets_;
    std::vector<ValidityCell*> validities_;
    std::vector<JSValue> held_;  ///< values optimized code compares against, each counted (moved into its Tier2Code)
    /// Keep `v` alive for as long as the optimized code is: its address is in the code.
    void holdValue(JSValue v)
    {
        vm::retain(v);
        held_.push_back(v);
    }
    /// The value frame register `reg` will hold when instruction `i` runs, if straight-line code before it in the same block
    /// loads it from a global and (optionally) one property of that: read now, to be guarded at run time. Undefined if not.
    /// The box a `GetBox` reads where the code names it (`mergeInline` puts the constant just before), else null.
    Box* namedBox(std::uint32_t i) const
    {
        const Ins* in = &code_->code[i];
        return i && in[-1].opcode() == Op::LoadK && in[-1].a == in->b
                   ? reinterpret_cast<Box*>(code_->consts[in[-1].kIndex()].asCell())
                   : nullptr;
    }
    /// The nearest instruction before `i` that writes register `reg`, `~0u` if none does. (What a call may be is asked in
    /// several ways, each of which starts here: the last answers are kept.)
    std::uint32_t writerBefore(std::uint32_t i, unsigned reg) const
    {
        Writer& w = writers_[(i ^ reg) % std::size(writers_)];
        if (w.before != i || w.reg != reg) {
            w = {i, reg, ~0u};
            for (std::uint32_t j = i; j-- > 0;) {
                if (code_->code[j].opcode() == Op::Cache)
                    continue;
                if (opt::writesReg(*code_, j, reg)) {
                    w.at = j;
                    break;
                }
            }
        }
        return w.at;
    }
    struct Writer { std::uint32_t before = ~0u, reg = 0, at = ~0u; };
    mutable Writer writers_[8];
    /// What register `reg` likely holds as instruction `i` begins: the global the nearest instruction before it that writes
    /// the register read, as it is now. Calls and joins between are passed over: only for code that checks the guess.
    JSValue guessBefore(std::uint32_t i, unsigned reg) const
    {
        // (The graph tier asks for a call's function once for each kind it may be.)
        if (!graph_)
            return guessedBefore(i, reg);
        if (i == toldAt_ && reg - toldReg_ < 2)
            return told_[reg - toldReg_];
        if (guessAt_ != i || guessReg_ != reg) {
            guess_ = guessedBefore(i, reg);
            guessAt_ = i;
            guessReg_ = reg;
        }
        return guess_;
    }
    /// The same where a `JNotCode` before has looked at the register: the only function of that code, if there is one only.
    JSValue checkedBefore(std::uint32_t i, unsigned reg) const
    {
        const std::uint32_t written = writerBefore(i, reg);
        for (std::uint32_t j = i; j-- > 0 && j != written;) {
            const Ins& in = code_->code[j];
            if (in.opcode() != Op::JNotCode || in.a != reg)
                continue;
            const JSValue want = code_->consts[in.b];
            JSFunction* const f = onlyFunctionOf(want.isInt32() ? vm_.codeByUid(std::uint64_t(want.asInt32())) : static_cast<JSFunction*>(asObject(want))->code);
            return f ? toJSValue(f) : JSValue::undefined();
        }
        return JSValue::undefined();
    }
    /// What the graph's lowering knows two registers of an instruction to hold: a call that it takes for another one.
    std::uint32_t toldAt_ = ~0u, toldReg_ = 0;
    JSValue told_[2];
    mutable std::uint32_t guessAt_ = ~0u, guessReg_ = 0;
    mutable JSValue guess_;
    JSValue guessedBefore(std::uint32_t i, unsigned reg) const
    {
        if (const std::uint32_t j = writerBefore(i, reg); j != ~0u) {
            const Ins& in = code_->code[j];
            if (in.opcode() == Op::GetGlobal && in.a == reg &&
                !(j < skipDef_.size() && skipDef_[j] && !newWinDefs_.count(j))) {  // a `new`'s, read by the `new`
                std::uint8_t attrs = 0;
                JSValue* slot = vm_.globalVar(*code_, code_->atoms[in.b], &attrs);
                return slot && !(attrs & attr::kAccessor) ? *slot : JSValue::undefined();
            }
            if (in.opcode() == Op::GetUpval && in.a == reg) {
                // What the upvalue holds for a closure of this code running now (the code compares before it relies).
                for (const Frame* fr = vm_.frameTop; fr-- > vm_.frameBase;)
                    if (fr->code == code_ && fr->fn && in.b < fr->fn->nUpvals())
                        return reinterpret_cast<Box*>(fr->fn->upvals()[in.b])->value;
                if (const Box* const box = vm_.sharedBox(code_, in.b, true))
                    return box->value;
            }
            if (in.opcode() == Op::GetBox && in.a == reg)
                if (const Box* box = namedBox(j))
                    return box->value;
            if (in.opcode() == Op::GetBox && j && code_->code[j - 1].opcode() == Op::FnBox && code_->code[j - 1].a == in.b) {
                // A variable of the function run in place there: what it is for the only one of its code.
                const InlineSite* const s = code_->siteAt(j);
                const CodeBlock* c = s ? s->callee : nullptr;
                if (c && c->gen && c->gen->of)  // a step: the function runs the generator's block, or what starts it
                    c = c->gen->of->gen->start ? c->gen->of->gen->start : c->gen->of;
                JSFunction* const f = onlyFunctionOf(c);
                if (f && code_->code[j - 1].c < f->nUpvals())
                    return reinterpret_cast<Box*>(f->upvals()[code_->code[j - 1].c])->value;
                if (const Box* const box = s && !f ? vm_.sharedBox(s->callee, code_->code[j - 1].c, true) : nullptr)
                    return box->value;
            }
            return JSValue::undefined();
        }
        return JSValue::undefined();
    }
    /// Whether register `reg` holds undefined or false at `i`: its last writer in the block before is a load of one.
    bool notTrueBefore(std::uint32_t i, unsigned reg)
    {
        for (std::uint32_t j = i; j-- > 0;) {
            if (code_->code[j].opcode() == Op::Cache)
                continue;
            const opt::Effects e = ssa::effects(*code_, j);
            if (!e.ok)
                return false;
            if (std::find(e.wr.begin(), e.wr.end(), std::uint16_t(reg)) != e.wr.end()) {
                const Op op = code_->code[j].opcode();
                if ((op != Op::LoadUndef && op != Op::LoadFalse) || code_->code[j].a != reg)
                    return false;
                // Straight code from there: nothing jumps in between (or to a handler there).
                for (std::uint32_t q = 0; q < n_; q += length(q)) {
                    const std::int64_t t = opt::jumpTarget(*code_, q);
                    if (t > std::int64_t(j) && t <= std::int64_t(i))
                        return false;
                }
                for (const Handler& h : code_->handlers)
                    if (h.target > j && h.target <= i)
                        return false;
                return true;
            }
            if (opt::jumpTarget(*code_, j) >= 0)
                return false;
        }
        return false;
    }
    JSValue constantBefore(std::uint32_t i, unsigned reg, int depth = 0)
    {
        if (depth > 2)
            return JSValue::undefined();
        for (std::uint32_t j = i; j-- > 0;) {
            if (code_->code[j].opcode() == Op::Cache)
                continue;
            const Ins& in = code_->code[j];
            const opt::Effects e = opt::effectsOf(*code_, j);
            bool writes = false;
            for (std::uint16_t w : e.wr)
                writes = writes || w == reg;
            if (!writes) {
                if (!e.ok || plan_->isLeader[j] || in.opcode() == Op::Call || in.opcode() == Op::New)
                    return JSValue::undefined();
                continue;
            }
            if (in.opcode() == Op::GetGlobal && in.a == reg) {
                std::uint8_t attrs = 0;
                JSValue* slot = vm_.globalVar(*code_, code_->atoms[in.b], &attrs);
                return slot && !(attrs & attr::kAccessor) ? *slot : JSValue::undefined();
            }
            if (in.opcode() == Op::GetProp && in.a == reg && in.b != reg) {
                const JSValue base = constantBefore(j, in.b, depth + 1);
                if (!isObject(base))
                    return JSValue::undefined();
                std::uint8_t attrs = 0;
                JSValue* slot = asObject(base)->findOwn(vm_, code_->atoms[in.c], &attrs);
                return slot && !(attrs & attr::kAccessor) ? *slot : JSValue::undefined();
            }
            return JSValue::undefined();
        }
        return JSValue::undefined();
    }
    /// The object in `o` is an array whose elements are values: one of values, or one of int32s (`JSArray`); else `bad`.
    void needBoxedArray(Reg o, Label& bad)
    {
        Label ok;
        a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CE, ok);
        a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CNE, bad);
        a_.bind(ok);
    }
    /// The state of a Map or Set in `o` (its class known), to `o`: on the side (`Rare::ext`, a table its constructor made), or
    /// in the cell after its 3 slots.
    void tableState(Reg o, Reg tmp, Label& bad)
    {
        Label inCell, have;
        a_.testI8(mem(o, kHdrFlags), cellflags::kHasRare);
        a_.jcc(CE, inCell);
        a_.mov(tmp, mem(o, kObjSlots));
        a_.mov(tmp, mem(tmp, -16));
        a_.mov(tmp, mem(tmp, kRareExt));
        a_.test(tmp, tmp);
        a_.jcc(CE, inCell);
        a_.mov(o, tmp);
        a_.jmp(have);
        a_.bind(inCell);
        a_.cmpI8(mem(o, kHdrAux), 3);
        a_.jcc(CNE, bad);
        a_.aluI(0, o, std::int32_t(JSObject::bytesFor(3)));
        a_.bind(have);
    }
    /// The walk of the object in rsi begins, a Map or a Set that iterates as made (`bi::tableWalk`): its state in rcx. Another
    /// object, or a table with numbers missing: to `cold`. Clobbers rax, rdx, rdi.
    void tableWalkStart(Label& cold)
    {
        const TableLayout T = tableLayout();
        auto at = [&](const std::uint32_t& field) {
            return mem(R12, std::int32_t(reinterpret_cast<const char*>(&field) - reinterpret_cast<const char*>(&vm_)));
        };
        Label map, pristine, empty;
        a_.mov32(RAX, mem(RSI, 0));
        a_.mov32(RDX, at(vm_.globalEpoch));
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Map));
        a_.jcc(CE, map);
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Set));
        a_.jcc(CNE, cold);
        for (const bool isMap : {false, true}) {
            if (isMap)
                a_.bind(map);
            a_.alu32(7, RDX, at(vm_.tableEpoch[isMap]));
            a_.jcc(CNE, cold);
            a_.alu32(7, RAX, at(vm_.tableShapes[isMap][0]));
            a_.jcc(CE, pristine);
            a_.alu32(7, RAX, at(vm_.tableShapes[isMap][1]));
            if (!isMap)
                a_.jcc(CE, pristine);
            else
                a_.jcc(CNE, cold);
            if (!isMap)
                a_.jmp(cold);
        }
        a_.bind(pristine);
        a_.mov(RDI, RSI);
        tableState(RDI, RCX, cold);
        a_.orI8(mem(RDI, T.walked), 1);
        a_.mov(RDX, mem(RDI, T.entries));
        a_.mov(RAX, mem(RDI, T.entries + 8));
        a_.mov(RCX, mem(RDI, T.nextSeq));
        a_.cmp(RDX, RAX);
        a_.jcc(CE, empty);
        a_.mov(RCX, mem(RDX, T.seq));
        a_.mov(RDI, mem(RAX, T.seq - 32));
        a_.alu(5, RDI, RCX);  // the numbers from the first entry to the last, as many as there are entries
        a_.shiftI(4, RDI, 5);
        a_.alu(5, RAX, RDX);
        a_.aluI(5, RAX, 32);
        a_.cmp(RAX, RDI);
        a_.jcc(CNE, cold);
        a_.bind(empty);
        a_.aluI(5, RCX, 1);
        a_.mov(RAX, RCX);
        a_.shiftI(5, RAX, 31);
        a_.test(RAX, RAX);
        a_.jcc(CNE, cold);  // (a number past the int32s)
        a_.or_(RCX, R14);
    }
    /// A step of the walk of the Map or Set in rsi whose state, an int32, is in rcx: the entry in rdx and the state after it in
    /// rcx. At its end: to `end`. Past a deleted entry, or after entries moved: to `cold`, with nothing done. Clobbers rax, rdi.
    void tableWalkStep(Label& end, Label& cold)
    {
        const TableLayout T = tableLayout();
        a_.mov(RDI, RSI);
        tableState(RDI, RAX, cold);
        a_.mov(RDX, mem(RDI, T.entries));
        a_.mov(RAX, mem(RDI, T.entries + 8));
        a_.cmp(RDX, RAX);
        a_.jcc(CE, end);
        a_.mov32(RCX, RCX);
        a_.aluI(0, RCX, 1);  // the number after the last one's
        a_.cmp(RCX, mem(RAX, T.seq - 32));
        a_.jcc(CA, end);
        a_.mov(RDI, RCX);
        a_.alu(5, RDI, mem(RDX, T.seq));
        a_.jcc(CB, cold);
        a_.shiftI(4, RDI, 5);
        a_.alu(0, RDX, RDI);
        a_.cmp(RDX, RAX);
        a_.jcc(CAE, cold);
        a_.cmp(RCX, mem(RDX, T.seq));
        a_.jcc(CNE, cold);
        a_.cmpI8(mem(RDX, T.live), 0);
        a_.jcc(CE, cold);
        a_.mov(RAX, RCX);
        a_.shiftI(5, RAX, 31);
        a_.test(RAX, RAX);
        a_.jcc(CNE, cold);
        a_.or_(RCX, R14);
    }
    /// The step of the iterator in rsi by one of `iterStubs`: on with what it gave, at its end to `end`, to `no` when it did nothing.
    void nativeStep(void* stub, Label& no, Label& end);
    /// To `table` when an iterator's two registers, with a state that is no cell, are the walk of a Map or a Set.
    void ifTable(Reg state, Reg src, Label& table)
    {
        Label no;
        a_.test(state, R14);
        a_.jcc(CE, no);  // (undefined: at its end)
        needObject(src, no);
        a_.cmpI8(mem(src, kHdrCls), std::uint8_t(ObjClass::Map));
        a_.jcc(CE, table);
        a_.cmpI8(mem(src, kHdrCls), std::uint8_t(ObjClass::Set));
        a_.jcc(CE, table);
        a_.bind(no);
    }
    /// Marks an `IterInit` or `IterNext` that this code did in place for a Map or a Set, as the runtime would. Clobbers rax.
    void noteTable(std::uint32_t i)
    {
        noteElem(i, elemprof::kTableIter, RAX);
        if (i < code_->prof.size()) {
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
            a_.orI8(mem(RAX, 0), opt::kProfFailed);
        }
    }
    /// Records in the element profile of instruction `i` that it has seen `bit` (elemprof), with `tmp` as scratch.
    void noteElem(std::uint32_t i, std::uint16_t bit, Reg tmp)
    {
        if (code_->elemProf.empty())
            code_->elemProf.assign(code_->code.size(), 0);
        a_.movImm(tmp, reinterpret_cast<std::uint64_t>(&code_->elemProf[i]));
        if (bit >> 8)
            a_.orI8(mem(tmp, 1), std::uint8_t(bit >> 8));
        else
            a_.orI8(mem(tmp, 0), std::uint8_t(bit));
    }
    /// As `noteElem`, of the bit in `bit`; `tmp` and `tmp2` are scratch.
    void noteElemIn(std::uint32_t i, Reg bit, Reg tmp, Reg tmp2)
    {
        if (code_->elemProf.empty())
            code_->elemProf.assign(code_->code.size(), 0);
        a_.movImm(tmp, reinterpret_cast<std::uint64_t>(&code_->elemProf[i]));
        a_.movzx8(tmp2, mem(tmp, 0));
        a_.or_(tmp2, bit);
        a_.mov8(mem(tmp, 0), tmp2);
    }
    /// Records that instruction `i` has indexed a typed array of `kind`, one of those `kOtherTyped` stands for.
    void noteKind(std::uint32_t i, ElemKind kind, Reg tmp)
    {
        if (std::uint8_t(kind) >= 8)
            return;
        if (code_->elemKinds.empty())
            code_->elemKinds.assign(code_->code.size(), 0);
        a_.movImm(tmp, reinterpret_cast<std::uint64_t>(&code_->elemKinds[i]));
        a_.orI8(mem(tmp, 0), std::uint8_t(1u << std::uint8_t(kind)));
    }
    /// For each element kind `kinds[k]`, a jump (on RDX equal to it) to a stub that notes `bits[k]` and goes on to `to[k]`.
    void kindDispatch(std::uint32_t i, std::initializer_list<std::tuple<ElemKind, std::uint8_t, Label*>> kinds, Label& none)
    {
        std::vector<Label> stubs(kinds.size());
        std::size_t k = 0;
        for (const auto& [kind, bit, to] : kinds) {
            a_.aluI32(7, RDX, int(kind));
            a_.jcc(CE, stubs[k++]);
        }
        a_.jmp(none);
        k = 0;
        for (const auto& [kind, bit, to] : kinds) {
            a_.bind(stubs[k++]);
            noteElem(i, bit, RDX);
            if (bit == elemprof::kOtherTyped)
                noteKind(i, kind, RDX);
            a_.jmp(*to);
        }
    }
    /// Guards (`arr` the array) that a store into a hole of it, or behind its last element, cannot be intercepted
    /// (VM::holeStoreCell), with `tmp` as scratch; false, emitting nothing, when it can be now.
    bool plainHoleGuard(Reg tmp, Label& fail, std::uint32_t i, Reg arr = RAX)
    {
        JSObject* const ap = seen_ ? seen_->arrayProto : vm_.protos.array;
        ValidityCell* const cell = seen_ ? seen_->holeCell : vm_.holeStoreCell();
        if (!cell)
            return false;
        if (!seen_)
            hold(cell);
        // A plain array, or one of the shape the site met last whose prototypes have no element while its cell holds
        // (`HoleRec`, which the runtime fills).
        HoleRec* const rec = seen_ ? seen_->at(i)->hole : vm_.holeRecAt(code_, i);
        Label recorded, chain;
        a_.cmpI32(mem(arr, 0), std::int32_t(seen_ ? seen_->arrayShape : vm_.rootShapeFor(ap, 0)->id));
        a_.jcc(CNE, recorded);
        a_.movImm(tmp, reinterpret_cast<std::uint64_t>(cell));
        a_.cmpI32(mem(tmp, kValidityValid), 0);
        a_.jcc(CE, fail);
        a_.jmp(chain);
        a_.bind(recorded);
        a_.movImm(tmp, reinterpret_cast<std::uint64_t>(rec));
        a_.mov32(tmp, mem(tmp, std::int32_t(offsetof(HoleRec, shape))));
        a_.alu32(7, tmp, mem(arr, 0));
        a_.jcc(CNE, fail);
        a_.movImm(tmp, reinterpret_cast<std::uint64_t>(rec));
        a_.mov(tmp, mem(tmp, std::int32_t(offsetof(HoleRec, cell))));
        a_.cmpI32(mem(tmp, kValidityValid), 0);
        a_.jcc(CE, fail);
        a_.cmpI32(mem(tmp, std::int32_t(offsetof(ValidityCell, holes))), 1);
        a_.jcc(CNE, fail);
        a_.bind(chain);
        if (seen_ ? seen_->protoIsArray : ap->cls() == ObjClass::Array) {
            a_.movImm(tmp, reinterpret_cast<std::uint64_t>(ap));
            a_.cmpI32(mem(tmp, kArrayLength), 0);
            a_.jcc(CNE, fail);
        }
        return true;
    }
    /// A plain object of shape `shape` with `aux` inline slots, made here (as `VM::newObject` does, counters and all) when
    /// the heap's current block has room and no collection is due; else `slow`. The object, owned, in rax; clobbers rcx,
    /// rdx, rsi. False when it cannot be done here at all.
    /// Whether `allocObject` can make an object with `aux` inline slots here.
    bool canAllocObject(std::uint8_t aux) const
    {
        return JSObject::bytesFor(aux) <= 512;
    }
    bool allocObject(std::uint32_t shape, std::uint8_t aux, Label& slow, bool shapeInR8 = false)
    {
        if (!canAllocObject(aux))
            return false;
        CellHeader h{};
        h.shape = shape;
        h.cls = std::uint8_t(ObjClass::Plain);
        h.aux = aux;
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
        allocCellHere(JSObject::bytesFor(aux), h, slow, shapeInR8);
        a_.mov(mem(RAX, kObjSlots), 0);
        return true;
    }
    /// What `new` of the code in rcx makes, in rax: an object with the slots in place that the first root in `root` has a hint of, else
    /// with 3. To `slow` when the runtime has to see to it. Clobbers rcx, rdx, rsi and r8.
    void allocForHint(Reg root, Label& slow)
    {
        Label hinted, have;
        a_.movzx8(RDX, mem(root, kShapeSlotHint));
        a_.test32(RDX, RDX);
        a_.jcc(CNE, hinted);
        a_.cmpI8(mem(RCX, kCbThisSlots), 3);
        a_.jcc(CNE, slow);
        a_.movImm(RDX, 3);
        a_.mov32(R8, mem(root, kShapeAuxIds));
        a_.jmp(have);
        a_.bind(hinted);
        a_.mov32(R8, mem(root, kShapeAuxIds + 4));
        a_.bind(have);
        a_.test32(R8, R8);
        a_.jcc(CE, slow);
        // The bytes of such a cell, and where the cells of that size go (`TraceHeap::roomAt`).
        static_assert(JSObject::bytesFor(kMostInPlace) <= 512);  // (to there the sizes are `kGranule` apart)
        constexpr std::int32_t kGranule = std::int32_t(TraceHeap::kGranule);
        const std::ptrdiff_t first = TraceHeap::roomAt(TraceHeap::Space::Cells, kGranule);
        const std::int32_t scale = std::int32_t(TraceHeap::roomAt(TraceHeap::Space::Cells, 2 * kGranule) - first) / kGranule;
        a_.mov(RSI, RDX);
        a_.shiftI(4, RSI, 3);
        a_.aluI(0, RSI, std::int32_t(JSObject::bytesFor(0)) + kGranule - 1);
        a_.aluI(4, RSI, -kGranule);
        if (sitesWritten_) {
            a_.mov(RCX, mem(R12, vmOffset(&vm_.siteHeap)));
            a_.aluI(0, RCX, std::int32_t(first));
        } else {
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(vm_.ctx.traced) + std::uint64_t(first));
        }
        a_.lea(RCX, mem(RCX, RSI, std::uint8_t(scale), -scale * kGranule));
        a_.mov(RAX, mem(RCX, std::int32_t(offsetof(TraceHeap::Room, bump))));
        a_.cmp(RAX, mem(RCX, std::int32_t(offsetof(TraceHeap::Room, end))));
        a_.jcc(CE, slow);
        a_.alu(0, RSI, RAX);
        a_.mov(mem(RCX, std::int32_t(offsetof(TraceHeap::Room, bump))), RSI);
        CellHeader h{};
        h.cls = std::uint8_t(ObjClass::Plain);
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
        std::uint64_t word;
        std::memcpy(&word, &h, sizeof word);
        a_.shiftI(4, RDX, 8 * int(offsetof(CellHeader, aux)));
        a_.movImm(RSI, word);
        a_.or_(RSI, RDX);
        a_.or_(RSI, R8);
        a_.mov(mem(RAX, 0), RSI);
        a_.mov(mem(RAX, 8), 0);
        a_.mov(mem(RAX, kObjSlots), 0);
    }
    /// `IterInit` or `GetIteratorObj` of a generator that iterates as generators do, one of those found so (`generatorPristine`): to `done`.
    void generatorIterates(const Ins& in, Label& done)
    {
        auto at = [&](const void* field) {
            return mem(R12, std::int32_t(reinterpret_cast<const char*>(field) - reinterpret_cast<const char*>(&vm_)));
        };
        Label other;
        a_.mov(RAX, R(in.b));
        needObject(RAX, other);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Generator));
        a_.jcc(CNE, other);
        a_.mov32(RCX, at(&vm_.generatorEpoch));
        a_.alu32(7, RCX, at(&vm_.globalEpoch));
        a_.jcc(CNE, other);
        a_.mov32(RCX, mem(RAX, 0));
        using Entry = std::remove_reference_t<decltype(vm_.pristineGenerators[0])>;
        static_assert(sizeof(Entry) == 16);
        a_.mov(RDX, RCX);
        a_.aluI32(4, RDX, std::int32_t(std::size(vm_.pristineGenerators) - 1));
        a_.shiftI(4, RDX, 4);
        a_.lea(RDX, mem(R12, RDX, 1, at(&vm_.pristineGenerators).disp));
        a_.alu32(7, RCX, mem(RDX, std::int32_t(offsetof(Entry, shape))));
        a_.jcc(CNE, other);
        a_.mov(RSI, mem(RDX, std::int32_t(offsetof(Entry, proto))));
        a_.mov32(RSI, mem(RSI, 0));
        a_.alu32(7, RSI, mem(RDX, std::int32_t(offsetof(Entry, protoShape))));
        a_.jcc(CNE, other);
        write(in.a, RAX);
        a_.mov(RCX, at(&vm_.origGeneratorNext));
        write(in.a + 1u, RCX);
        a_.jmp(done);
        a_.bind(other);
    }
    /// `Op::GenNew`: the generator made here, as `generatorStarted` does, when its function has its `prototype` where one is
    /// made and the block knows the root shape of that; else the runtime's way.
    void genNew(std::uint32_t i, const Ins& in)
    {
        const std::uint64_t* const made = wordsAt(i);
        if (!made[0]) {
            helperOrStep(i, &helperThunk<jitStartStopped>);
            return;
        }
        Label& bad = slow(i, &helperThunk<jitStartStopped>, true);
        savePool(i);
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(vm_.shapeTable()));
        auto shapeOf = [&](Reg id, Reg to) {
            if (to != id)
                a_.mov32(to, id);
            a_.aluI32(4, to, std::int32_t(kShapeIndexMask));
            a_.mov(to, mem(RDI, to, 8));
        };
        // Its `prototype` (rcx), in slot 2.
        a_.mov(RAX, R(in.a));
        a_.mov32(RSI, mem(RAX, 0));
        shapeOf(RSI, RSI);
        a_.testI8(mem(RSI, kShapeFlags), Shape::kProtoAt2);
        a_.jcc(CE, bad);
        a_.testI8(mem(RSI, kShapeFlags), Shape::kDictionary);
        a_.jcc(CNE, bad);
        a_.mov(RCX, mem(RAX, kObjSlots));
        a_.test(RCX, RCX);
        a_.jcc(CE, bad);
        a_.mov(RCX, mem(RCX, 16));
        // The root shape of that prototype, as `VM::rootShapeIdFor` finds it: its id in r8.
        a_.movImm(RSI, made[1]);
        a_.mov32(R8, mem(RSI, 0));
        a_.test32(R8, R8);
        a_.jcc(CE, bad);
        shapeOf(R8, RSI);
        a_.test(RSI, RSI);
        a_.jcc(CE, bad);
        a_.alu32(7, R8, mem(RSI, kShapeId));
        a_.jcc(CNE, bad);
        a_.cmp(RCX, mem(RSI, kShapeProto));
        a_.jcc(CNE, bad);
        a_.testI8(mem(RSI, kShapeFlags), Shape::kRoot);
        a_.jcc(CE, bad);
        a_.testI8(mem(RSI, kShapeFlags), Shape::kOwnRoot);
        a_.jcc(CNE, bad);
        CellHeader h{};
        h.cls = std::uint8_t(made[2]);
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
        allocCellHere(made[0], h, bad, true);
        a_.mov(mem(RAX, kObjSlots), 0);
        const std::int32_t state = std::int32_t(JSObject::bytesFor(0));
        const GenLayout& gl = genLayout();
        const std::uint64_t* const words = made + 3;
        for (unsigned k = 0; k < kGenStateWords; ++k) {
            const std::int32_t at = state + std::int32_t(8 * k);
            if (std::int32_t(8 * k) == gl.callee)
                continue;
            if (words[k] <= std::uint64_t(INT32_MAX)) {
                a_.mov(mem(RAX, at), std::int32_t(words[k]));
            } else {
                a_.movImm(RCX, words[k]);
                a_.mov(mem(RAX, at), RCX);
            }
        }
        a_.mov(RCX, R(in.a));
        a_.mov(mem(RAX, state + gl.callee), RCX);
        for (std::uint32_t k = 0; k + 2 < in.b; ++k) {
            a_.mov(RCX, R(in.a + 2u + k));
            a_.mov(mem(RAX, state + gl.regs + std::int32_t(8 * k)), RCX);
        }
        write(in.a, RAX);
        restorePool(i);
    }
    /// `Op::PromiseNew`: the promise and the functions asked for made here, as `bi::promiseNewInPlace` does, while the
    /// heap's current blocks have room and no collection is due; else the runtime's way for the whole instruction.
    void promiseNew(std::uint32_t i, const Ins& in)
    {
        Label& bad = slow(i, &helperThunk<jitPromiseNew>);
        CellHeader h{};
        h.shape = bi::promiseCellShape(vm_);
        h.cls = std::uint8_t(ObjClass::Promise);
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
        allocCellHere(sizeof(JSPromise), h, bad, false);
        a_.mov(mem(RAX, kObjSlots), 0);
        for (const std::size_t at : {offsetof(JSPromise, first), offsetof(JSPromise, onFulfilled), offsetof(JSPromise, onRejected)})
            a_.mov(mem(RAX, std::int32_t(at)), std::int32_t(kUndefined));
        write(in.a, RAX);
        for (int which = 0; which < 2; ++which) {
            if (!(in.b & (1u << which))) {
                a_.movImm(RAX, kUndefined);
                write(in.a + 1u + unsigned(which), RAX);
                continue;
            }
            void* shared = nullptr;
            CellHeader f{};
            f.shape = bi::resolverCellImage(vm_, which, &shared);
            f.cls = std::uint8_t(ObjClass::Function);
            f.flags = cellflags::kHasRare;
            f.own16 = 1;
            f.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
            allocCellHere(JSFunction::bytesFor(1), f, bad, false);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(shared));
            a_.mov(mem(RAX, kObjSlots), RCX);
            a_.mov(mem(RAX, std::int32_t(offsetof(JSFunction, code))), 0);
            static_assert(offsetof(JSFunction, root) == offsetof(JSFunction, flags) + 4, "written together");
            a_.movImm(RCX, std::uint64_t(JSFunction::kLazyProps | JSFunction::kNative | (1u << JSFunction::kPairShift) | vm_.realmBits));
            a_.mov(mem(RAX, std::int32_t(offsetof(JSFunction, flags))), RCX);
            a_.mov(RCX, R(in.a));
            a_.mov(mem(RAX, std::int32_t(sizeof(JSFunction))), RCX);
            write(in.a + 1u + unsigned(which), RAX);
        }
    }
    /// An empty array of `Array.prototype`, its elements in place, made as `VM::newArray` does; else `slow`. The array,
    /// owned, in rax; clobbers rcx, rdx, rsi. False when it cannot be done here at all. `cls`: its kind, and `site`:
    /// the place that makes it (`JSArray::site`). `places`: for how many elements, up to `kMostSmall`. `shape`: of a class
    /// of arrays. `more`: bytes of the cell behind the elements, which the caller writes.
    bool allocArray(Label& slow, ObjClass cls = ObjClass::Array, std::uint32_t site = 0, std::uint32_t places = JSArray::kSmall, std::uint32_t shape = 0, std::size_t more = 0)
    {
        CellHeader h{};
        if (shape)
            h.shape = shape;
        else if (seen_)
            h.shape = cls == ObjClass::Arguments ? seen_->argumentsShape : seen_->arrayShape;
        else
            h.shape = vm_.rootShapeFor(cls == ObjClass::Arguments ? vm_.protos.arguments : vm_.protos.array, 0)->id;
        h.cls = std::uint8_t(cls);
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
        allocCellHere(JSArray::bytesFor(places) + more, h, slow, false);
        static_assert(offsetof(JSArray, capacity) == offsetof(JSArray, length) + 4, "length and capacity in one store");
        a_.mov(mem(RAX, kObjSlots), 0);
        a_.lea(RDX, mem(RAX, std::int32_t(offsetof(JSArray, small))));
        a_.mov(mem(RAX, kArrayElems), RDX);
        a_.movImm(RDX, std::uint64_t(places) << 32);
        a_.mov(mem(RAX, kArrayLength), RDX);
        static_assert(offsetof(JSArray, site) == offsetof(JSArray, packed) + 4, "packed and site in one store");
        a_.movImm(RDX, std::uint64_t(site) << 32);
        a_.mov(mem(RAX, kArrayPacked), RDX);
        return true;
    }
    /// `JSArray::noteStore` for a value that is no number, stored at the index in `index`: the numbers end there at the
    /// latest.
    void unpackAt(Reg array, Reg index)
    {
        Label keep;
        a_.alu32(7, index, mem(array, kArrayPacked));
        a_.jcc(CAE, keep);
        a_.mov32(mem(array, kArrayPacked), index);
        a_.bind(keep);
    }
    /// `JSArray::noteStore` for a number stored at the index in `index` of an array that is not frozen: one more number
    /// when it comes right after those known.
    /// The value in rsi, counted, behind the last element of the array in rax, whose index rcx is that of; no room: `bad`.
    /// Uses rdx. As a store into a hole, only where nothing can intercept it (`plainHoleGuard` for element site `i`).
    void appendAt(bool number, Label& bad, std::uint32_t i)
    {
        a_.alu32(7, RCX, mem(RAX, kArrayLength));
        a_.jcc(CNE, bad);
        a_.alu32(7, RCX, mem(RAX, kArrayCapacity));
        a_.jcc(CAE, bad);
        if (!plainHoleGuard(RDX, bad, i)) {
            a_.jmp(bad);
            return;
        }
        if (number) {
            packAt(RAX, RCX);
        } else {
            retain(RSI);
            Label stored;
            a_.test(RSI, R14);
            a_.jcc(CE, stored);
            packAt(RAX, RCX);
            a_.bind(stored);
        }
        a_.mov(RDX, mem(RAX, kArrayElems));
        a_.mov(mem(RDX, RCX, 8), RSI);
        a_.inc32(mem(RAX, kArrayLength));
    }
    void packAt(Reg array, Reg index)
    {
        Label keep;
        a_.alu32(7, index, mem(array, kArrayPacked));
        a_.jcc(CNE, keep);
        a_.inc32(mem(array, kArrayPacked));
        a_.bind(keep);
    }
    /// A cell of `bytes` with header `h` (its shape or-ed with r8 when `shapeInR8`), made here as `VM::allocCell` does, when
    /// the heap has a run of free slots for its size; else `slow`. The cell in rax; clobbers rcx, rdx, rsi. The only place
    /// that knows how a cell is made; what is in the cell is the caller's to write, before anything can collect
    /// (docs/vm-core.md, "Allocating a cell").
    void allocCellHere(std::size_t bytes, const CellHeader& h, Label& slow, bool shapeInR8)
    {
        TraceHeap::Room& room = *vm_.ctx.traced->room(TraceHeap::Space::Cells, bytes);
        if (sitesWritten_) {
            a_.mov(RCX, mem(R12, vmOffset(&vm_.siteHeap)));
            a_.aluI(0, RCX, std::int32_t(reinterpret_cast<char*>(&room) - reinterpret_cast<char*>(vm_.ctx.traced)));
        } else {
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&room));
        }
        a_.mov(RAX, mem(RCX, std::int32_t(offsetof(TraceHeap::Room, bump))));
        a_.cmp(RAX, mem(RCX, std::int32_t(offsetof(TraceHeap::Room, end))));
        a_.jcc(CE, slow);
        a_.lea(RSI, mem(RAX, std::int32_t(TraceHeap::usableSize(bytes))));
        a_.mov(mem(RCX, std::int32_t(offsetof(TraceHeap::Room, bump))), RSI);
        std::uint64_t word;
        std::memcpy(&word, &h, sizeof word);
        a_.movImm(RSI, word);
        if (shapeInR8)
            a_.or_(RSI, R8);
        a_.mov(mem(RAX, 0), RSI);
        std::memcpy(&word, reinterpret_cast<const char*>(&h) + sizeof word, sizeof word);
        if (word) {
            a_.movImm(RSI, word);
            a_.mov(mem(RAX, 8), RSI);
        } else {
            a_.mov(mem(RAX, 8), 0);
        }
    }
    /// The value in `v` is a string (a cell of the core's own kind String), else `bad`.
    void needString(Reg v, Label& bad)
    {
        a_.test(v, R15);
        a_.jcc(CNE, bad);
        a_.testI8(mem(v, 7), 0x80);
        a_.jcc(CNE, bad);
        a_.cmpI8(mem(v, kGcKind), std::uint8_t(detail::CellKind::String));
        a_.jcc(CNE, bad);
    }
    /// The characters of the string in `s`, into `dst`; a rope not yet joined, or a string kept as bytes, goes to `bad`.
    void stringChars(Reg s, Reg dst, Label& bad)
    {
        Label outOfLine, done;
        a_.testI8(mem(s, kStrBits), StringCell::kOutOfLine);
        a_.jcc(CNE, outOfLine);
        a_.lea(dst, mem(s, kStrChars));
        a_.jmp(done);
        a_.bind(outOfLine);
        a_.testI8(mem(s, kStrBits), StringCell::kRope | StringCell::kLatin1);  // neither has its units yet
        a_.jcc(CNE, bad);
        a_.mov(dst, mem(s, kStrChars));
        a_.bind(done);
    }
    /// The index of the global `name`'s slot, for `globalSlot`, where the interpreter reads it (`VM::globalVar`: a
    /// lexical binding, which the global object keeps under a key of its own, comes before a property of the name). False
    /// when there is none, or it is an accessor: no index to give, and the read is left to the code that follows the guard.
    /// `lexical` is whether it is a binding of that kind, which holds the mark of its dead zone until it is initialized.
    bool globalIndexOf(Key name, std::uint32_t& index, bool& lexical)
    {
        JSObject* g = vm_.global;
        std::uint8_t attrs = 0;
        Key at = nullptr;
        JSValue* slot = vm_.globalVar(*code_, name, &attrs, &at);
        if (!slot || (attrs & attr::kAccessor))
            return false;
        JSValue* inl = g->inl();
        index = slot >= inl && slot < inl + g->h.aux ? std::uint32_t(slot - inl) : std::uint32_t(slot - g->slots) + g->h.aux;
        lexical = at != name;
        return true;
    }
    /// The address of slot `index` of the global object, into rdx: its inline slots never change in number, so only a
    /// slot outside them needs a load (of where they are now).
    void globalSlot(std::uint32_t index)
    {
        JSObject* g = vm_.global;
        if (index < g->h.aux) {
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&g->inl()[index]));
        } else {
            // The buffer moves when it grows: where it is now is read each time.
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&g->slots));
            a_.mov(RDX, mem(RDX, 0));
            if (index != g->h.aux)
                a_.lea(RDX, mem(RDX, std::int32_t(8 * (index - g->h.aux))));
        }
    }
    /// The compiled code reads this cell: it must outlive the code, whatever the inline cache does next.
    void hold(ValidityCell* cell)
    {
        if (look_)
            return;  // (`CodeLook::cells`)
        vm_.retainValidity(cell);
        validities_.push_back(cell);
    }
    Label step_, tail_, dispatch_, exit_, call_, throw_, tier2_, tick_;
    LazyDeque<std::pair<std::uint32_t, Label>> throws_;
    struct Slow
    {
        std::uint32_t index;
        Label label;
        HelperFn helper;
        bool saved;  ///< the template has already saved the variables (and a C call since has clobbered the registers)
        Label* back;  ///< where it goes on (null: at the next instruction)
        Label* way;   ///< where a jump goes (null: the interpreter has set where)
    };
    LazyDeque<Slow> slows_;

    // ---- the optimizing compiler's side (opt_emit.inc); `plan_` is null when this is the baseline compiler ----
    const opt::Plan* plan_ = nullptr;
    Tier1Code* base_ = nullptr;        ///< the baseline code a failed guard goes back to
    std::int32_t spill_ = 0;           ///< bytes of stack for the typed variables, above the baseline frame
    std::vector<std::uint8_t> dirty_;  ///< per typed web: the frame's register is behind the variable
    /// What straight-line optimized code has already proven about a frame register: it holds an object of this shape
    /// (0: nothing known) with this many inline slots (-1: not known). Forgotten at block heads, when the register is written,
    /// and at any instruction the optimizing compiler does not do itself.
    std::vector<std::uint32_t> factShape_;
    std::vector<std::int32_t> factAux_;
    /// Also: more inline slots than this (an object's count never changes), and one of these shapes (0 ends the list).
    std::vector<std::int32_t> factInl_;
    std::vector<std::array<std::uint32_t, 4>> factSet_;
    /// And: a function of this code (null: not known). That cannot change while the register is not written, so a loop
    /// that writes none of them has the ones checked before it all through it (`loopFacts_`).
    std::vector<const CodeBlock*> factCode_;
    struct LoopFact
    {
        std::uint32_t from, to;  ///< the loop: its header and its last back edge
        unsigned reg;
        const CodeBlock* code;
    };
    std::vector<LoopFact> loopFacts_;
    std::map<std::uint32_t, Label> preLoop_;  ///< a loop header with checks made before it: where they start
    std::uint32_t factAt_ = 0;               ///< the instruction being emitted
    /// Validity cells checked since the facts were last forgotten.
    std::set<const ValidityCell*> factValid_;
    /// Slots (register, property index) seen holding a number: only a typed store (a number) writes a slot without the
    /// facts being forgotten, so a store over one has nothing to let go of.
    /// What it holds: 1 a number, 2 an int32.
    std::map<std::pair<unsigned, std::uint32_t>, std::uint8_t> factNum_;
    struct LoopNum
    {
        std::uint32_t from, to;
        unsigned reg;
        std::uint32_t index;
        bool int32;  ///< every store of the loop to such a slot stores an int32
    };
    std::vector<LoopNum> loopNums_;
    /// A frame register's object is an array (1), and one that may be stored to: neither frozen nor closed to growth (2).
    std::vector<std::uint8_t> factArr_;
    /// What is known where a forward jump leaves, for its target when nothing else reaches that (`singlePred_`).
    struct FactSnap
    {
        std::vector<std::uint32_t> shape;
        std::vector<std::int32_t> aux, inl;
        std::vector<std::array<std::uint32_t, 4>> set;
        std::vector<const CodeBlock*> code;
        std::set<const ValidityCell*> valid;
        std::map<std::pair<unsigned, std::uint32_t>, std::uint8_t> num;
        std::vector<std::uint8_t> arr;
        std::vector<std::uint8_t> dirty;  ///< `dirty_` as the jump leaves: the frame registers it wrote are right there
    };
    std::map<std::uint32_t, FactSnap> factSnaps_;
    std::vector<std::int64_t> singlePred_;  ///< per leader: the one forward jump that reaches it, or -1
    std::vector<std::uint8_t> fallInOnly_;  ///< per leader: reached only by falling in from the instruction before
    void planSinglePreds();
    /// Steps of an int32 by one that cannot overflow: on every way to them the variable was just found below an int32.
    std::vector<std::uint8_t> noOverflow_;
    void planBoundedSteps();
    struct LoopArr
    {
        std::uint32_t from, to;
        unsigned reg;
        std::uint8_t bits;
    };
    std::vector<LoopArr> loopArrs_;
    /// A global read at the head of a read chain, read once before the loop into a stack slot (and checked to be an array
    /// when the chain indexes it); a `Math` call whose function is checked once before the loop.
    struct LoopGlobal
    {
        std::uint32_t from, to, read;
        std::int32_t slot;  ///< rsp-relative
        bool array;
        std::uint32_t taker;  ///< the chain's link that reads it
    };
    std::vector<LoopGlobal> loopGlobals_;
    struct LoopMath
    {
        std::uint32_t from, to, call;
    };
    std::vector<LoopMath> loopMaths_;
    /// A number read from a slot of an object of known shape that nothing in the loop stores to: read and unboxed before the
    /// loop (as its variable's kind) into a stack slot.
    struct LoopRead
    {
        std::uint32_t from, to, read;
        std::int32_t slot;  ///< rsp-relative
        bool dup = false;   ///< another read of the loop fills the slot
        int xreg = -1;      ///< a double kept in a register a call keeps, instead of the slot (`Asm::kKeptXmm`)
    };
    /// Of the registers a call keeps, the first half hold hoisted reads, the second half the values of reads used again
    /// in their block (`savedXmm_`).
    static constexpr int kKeptFirst = 23, kKeptForLoops = Asm::kKeptXmm / 2;
    int keptLoopRegs_ = 0;
    std::map<std::uint32_t, int> savedXmm_;  ///< read -> the register its value is kept in for the reads that reuse it
    std::vector<LoopRead> loopReads_;
    /// A number slot of an object in a register the loop does not write, read and stored by the loop through that register:
    /// kept as a double in a stack slot (`slot`), loaded before the loop and written back on every way out of it. Other
    /// registers that may hold the object are compared with it, once before the loop (`fixed`) or where they get a value
    /// (`promoGuards_`).
    struct LoopPromo
    {
        std::uint32_t from, to;
        unsigned reg;
        std::uint32_t index;
        std::int32_t slot;
        std::vector<unsigned> fixed;
        int xreg = -1;  ///< a register of its own instead of the stack slot, where the assembler has spare ones
        bool i32 = false;  ///< an int32 in integer register `xreg` (the loop reads and stores int32 variables there)
    };
    std::vector<LoopPromo> loopPromos_;
    /// The assembler's spare registers given to promotions so far. The integer ones are the two between the pool of the
    /// typed variables (R16 to R18, opt_analysis.cpp) and R21, R22, which a call gives back as it got them. (Four from
    /// R17 on, as it was, took R17 and R18 from a variable that lives across the loop.)
    int intPromos = 0, doublePromos = 0;
    static constexpr int kIntPromoRegs = Asm::kExtraGpr >= 7 ? 2 : 0;
    static_assert(Asm::kExtraGpr < 7 || 16 + Asm::kExtraGpr - 2 - kIntPromoRegs > 18, "a promotion in a register of the variables' pool");
    /// The promoted value into xmm`x`, and from it.
    void promoLoad(int x, const LoopPromo& lp)
    {
        if (lp.xreg < 0)
            a_.movsdLoad(x, mem(RSP, lp.slot));
        else if (x != lp.xreg)
            a_.movaps(x, lp.xreg);
    }
    void promoStore(const LoopPromo& lp, int x)
    {
        if (lp.xreg < 0)
            a_.movsdStore(mem(RSP, lp.slot), x);
        else if (x != lp.xreg)
            a_.movaps(lp.xreg, x);
    }
    std::int64_t emittingGuards_ = -1;  ///< the loop whose checks are being made: its promoted slots are not loaded yet
    std::map<std::uint32_t, std::size_t> promoAccess_;               ///< read or store -> its promotion
    std::map<std::uint32_t, std::vector<std::size_t>> promoGuards_;  ///< element read -> promotions to compare with
    std::vector<std::size_t> promosAt(std::uint32_t at) const
    {
        std::vector<std::size_t> out;
        for (std::size_t k = 0; k < loopPromos_.size(); ++k)
            if (loopPromos_[k].from <= at && at <= loopPromos_[k].to)
                out.push_back(k);
        return out;
    }
    void writeBack(const std::vector<std::size_t>& promos)
    {
        for (std::size_t k : promos) {
            const LoopPromo& lp = loopPromos_[k];
            if (lp.i32) {
                a_.mov32(RDX, Reg(lp.xreg));
                a_.or_(RDX, R14);
            } else {
                promoLoad(0, lp);
                boxDoubleTo(RDX, 0);
            }
            a_.mov(RAX, R(lp.reg));
            a_.mov(mem(RAX, kObjInline + std::int32_t(8 * lp.index)), RDX);
        }
    }
    /// A method read from a prototype for an inlined call, in a loop that changes neither the receiver, nor its shape, nor
    /// the chain, nor that slot: read and compared once before the loop; inside, its window slot gets the function as a
    /// constant and the call needs no look at it.
    struct LoopWin
    {
        std::uint32_t from, to, read;
        JSValue known;
    };
    std::vector<LoopWin> loopWins_;
    const LoopWin* hoistedWin(std::uint32_t read) const
    {
        for (const LoopWin& w : loopWins_)
            if (w.read == read && w.from <= factAt_ && factAt_ <= w.to)
                return &w;
        return nullptr;
    }
    bool calleeChecked_ = false;  ///< the inlined call being compiled has its callee checked already (before its loop)
    const LoopRead* hoistedRead(std::uint32_t read) const
    {
        for (const LoopRead& r : loopReads_)
            if (r.read == read && r.from <= factAt_ && factAt_ <= r.to)
                return &r;
        return nullptr;
    }
    std::int32_t hoistBase_ = -1;  ///< rsp-relative: the slots of `loopReads_` and `loopGlobals_`
    std::uint32_t hoistSlots_ = 0;  ///< of those, taken so far (every loop's its own)
    const LoopGlobal* hoistedGlobal(std::uint32_t read) const
    {
        for (const LoopGlobal& g : loopGlobals_)
            if (g.read == read && g.from <= factAt_ && factAt_ <= g.to)
                return &g;
        return nullptr;
    }
    bool hoistedMath(std::uint32_t call) const
    {
        for (const LoopMath& m : loopMaths_)
            if (m.call == call && m.from <= factAt_ && factAt_ <= m.to)
                return true;
        return false;
    }
    /// The object in frame register `reg` (in RAX) is an array the way `bits` says, else `bad`; proved for the code after.
    void provenArray(unsigned reg, std::uint8_t bits, Label& bad)
    {
        if (reg < factArr_.size() && (factArr_[reg] & bits) == bits)
            return;
        needObject(RAX, bad);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, bad);
        if (bits & 2) {
            a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
            a_.jcc(CNE, bad);
        }
        if (reg < factArr_.size())
            factArr_[reg] |= bits;
    }
    /// A loop that nothing in calls out of the optimized code (`sideDoors_`) keeps every object's shape and every chain as
    /// they were at its start: the shapes of the objects in registers it does not write, and the chains its reads rely on,
    /// are checked before it and known inside it. Should a way out turn up in its code after all, the function is compiled
    /// again without that (`hoistBroken_`, then `noHoist_`).
    struct LoopShape
    {
        std::uint32_t from, to;
        unsigned reg;
        std::uint32_t shape;
        std::int32_t aux;  ///< its inline slot count (-1: not checked)
        /// When the loop's hoisted reads of it are all of slots in place: at least this many slots in place is what is
        /// checked (objects of one shape can be made with more), not `aux` itself (-1: `aux` is).
        std::int32_t atLeast = -1;
    };
    std::vector<LoopShape> loopShapes_;
    struct LoopValid
    {
        std::uint32_t from, to;
        ValidityCell* cell;
    };
    std::vector<LoopValid> loopValids_;
    std::uint64_t sideDoors_ = 0;  ///< code emitted so far that may run script or call into the runtime
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint64_t>> hoistWatch_;  ///< header: its end, `sideDoors_` there
public:
    std::set<std::uint32_t> noHoist_;
    std::set<std::uint32_t> hoistBroken_;
private:
    void sideDoor()
    {
        ++sideDoors_;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("T2DOORS"))
            std::fprintf(stderr, "side door at %u\n", unsigned(factAt_));
#endif
    }
    /// `bad` unless validity cell `c` still holds; nothing to do when it was checked already.
    void checkValidity(ValidityCell* c, Label& bad, bool remember = true)
    {
        if (factValid_.count(c))
            return;
        hold(c);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(c));
        a_.cmpI32(mem(RCX, kValidityValid), 0);
        a_.jcc(CE, bad);
        if (remember)
            factValid_.insert(c);
    }
    void planLoopFacts();
    void emitLoopGuards(std::uint32_t h, bool covered = false);
    bool encloses(std::uint32_t from, std::uint32_t to, std::uint32_t h) const;
    bool numCheckedHere(std::uint32_t h, const LoopNum& x) const;
    bool coveredShape(std::uint32_t h, const LoopShape& x) const;
    bool coveredMath(std::uint32_t h, const LoopMath& x) const;
    bool coveredArr(std::uint32_t h, const LoopArr& x) const;
    bool coveredNum(std::uint32_t h, const LoopNum& x) const;
    bool coveredValid(std::uint32_t h, const LoopValid& x) const;
    bool guardsCovered(std::uint32_t h) const;
    /// A loop header whose checks leave out what enclosing loops check: the way in for a jump from elsewhere (an entry
    /// from the interpreter, the return from an interrupt), which makes those checks first.
    std::map<std::uint32_t, Label> preLoopFull_;
    /// A frame register that a loop (with its checks before it, so that nothing in it runs script or changes an array) only
    /// sets to elements of arrays it does not write, and only reads as the object of a property: it holds them without a
    /// count, as the arrays keep them. It is let go of and set to undefined before the loop (it is dead there), and counted
    /// again on the way out of the loop, and on every way out to the interpreter.
    struct Borrow
    {
        std::uint32_t from, to;
        unsigned reg;
    };
    std::vector<Borrow> borrows_;
    std::set<std::uint32_t> slowNext_;  ///< instructions a slow path comes back to
    /// `o.#x` whose name the `GetUpval` just before reads into a register nothing else reads: the read takes the name from
    /// the upvalue itself (by read: the upvalue's index), the `GetUpval` writes nothing, an exit runs from it.
    std::map<std::uint32_t, std::uint16_t> privKeyUpval_;
    void planPrivateReads();
    bool privateReadSite(std::uint32_t i) const
    {
        const Ins& in = code_->code[i];
        const auto& uw = plan_->useWebs[i];
        const PrivateCache* const found = code_->privCacheAt(i);
        return in.opcode() == Op::GetElem && (code_->flags & CodeBlock::kPrivate) && found && found->key && found->shape && uw.size() >= 2 && uw[0] < 0 && uw[1] < 0 &&
               !(i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed));
    }
    /// Code that seldom runs, emitted after the function's own (`emitTails`), so that the code that runs stays together.
    /// Each block is made with the variables' state as it was where it is entered.
    graph::Later cold_;
    LazyDeque<Label> coldLabels_;
    template <class F>
    void deferCold(std::uint32_t i, F body)
    {
        sideDoor();  // counted where it is reached from, for the loops around it
        cold_.push_back([this, i, dirty = dirty_, body = std::move(body)]() {
            dirty_ = dirty;
            factAt_ = i;
            forgetFacts();
            raxObj_ = -1;
            raxHolds_ = carried_ = -1;
            body();
        });
    }
    /// `x = o.p; y = null; if (x !== y)` with both registers dead after the jump: the jump reads the property itself and
    /// compares its bits (by jump: the read), and neither register is written (`quietDefs_`).
    std::map<std::uint32_t, std::uint32_t> testReads_;
    std::set<std::uint32_t> quietDefs_;
    void planTestReads();
    void planBorrows();
    bool borrowed(std::uint32_t at, unsigned reg) const
    {
        for (const Borrow& b : borrows_)
            if (b.reg == reg && b.from <= at && at <= b.to)
                return true;
        return false;
    }
    /// The registers held without a count at instruction `at`.
    std::vector<unsigned> borrowedAt(std::uint32_t at) const
    {
        std::vector<unsigned> regs;
        for (const Borrow& b : borrows_)
            if (b.from <= at && at <= b.to)
                regs.push_back(b.reg);
        return regs;
    }
    void ownRegs(const std::vector<unsigned>& regs)
    {
        if (def_)
            return;  // no frame holds a count
        for (unsigned r : regs) {
            a_.mov(RAX, R(r));
            retain(RAX);
        }
    }
    Label& loopEntry(std::uint32_t h)
    {
        if (auto f = preLoopFull_.find(h); f != preLoopFull_.end())
            return f->second;
        return preLoop_.at(h);
    }
    void forgetFacts()
    {
        std::fill(factShape_.begin(), factShape_.end(), 0u);
        std::fill(factAux_.begin(), factAux_.end(), -1);
        std::fill(factInl_.begin(), factInl_.end(), 0);
        std::fill(factSet_.begin(), factSet_.end(), std::array<std::uint32_t, 4>{});
        std::fill(factCode_.begin(), factCode_.end(), nullptr);
        factValid_.clear();
        factNum_.clear();
        for (const LoopNum& ln : loopNums_)
            if (ln.from <= factAt_ && factAt_ <= ln.to)
                factNum_[{ln.reg, ln.index}] = ln.int32 ? 2 : 1;
        std::fill(factArr_.begin(), factArr_.end(), std::uint8_t(0));
        for (const LoopArr& la : loopArrs_)
            if (la.from <= factAt_ && factAt_ <= la.to && la.reg < factArr_.size())
                factArr_[la.reg] = la.bits;
        for (const LoopFact& lf : loopFacts_)
            if (lf.from <= factAt_ && factAt_ <= lf.to && lf.reg < factCode_.size())
                factCode_[lf.reg] = lf.code;
        for (const LoopShape& ls : loopShapes_)
            if (ls.from <= factAt_ && factAt_ <= ls.to && ls.reg < factShape_.size()) {
                factShape_[ls.reg] = ls.shape;
                if (ls.atLeast >= 0) {
                    factAux_[ls.reg] = -1;
                    factInl_[ls.reg] = ls.atLeast;
                } else {
                    factAux_[ls.reg] = ls.aux;
                }
            }
        for (const LoopValid& lv : loopValids_)
            if (lv.from <= factAt_ && factAt_ <= lv.to)
                factValid_.insert(lv.cell);
    }
    void forgetFact(unsigned r)
    {
        if (r < factShape_.size()) {
            factShape_[r] = 0;
            factAux_[r] = -1;
            factInl_[r] = 0;
            factSet_[r] = {};
            factCode_[r] = nullptr;
            factArr_[r] = 0;
            for (auto it = factNum_.lower_bound({r, 0}); it != factNum_.end() && it->first.first == r;)
                it = factNum_.erase(it);
        }
    }
    /// Make the object in frame register `reg` (left in RAX) be of shape `shape`, else `bad`. Proved for the code after it.
    /// Rax holds frame register `raxObj_`'s object while nothing has been emitted since `raxObjAt_` but what is known to
    /// leave rax and the frame alone; a jump target ends it.
    int raxObj_ = -1;
    std::int32_t raxObjAt_ = -1;
    bool raxHoldsObj(unsigned reg) const { return raxObj_ == int(reg) && a_.here() == raxObjAt_; }
    void keepRax(unsigned reg)
    {
        raxObj_ = int(reg);
        raxObjAt_ = a_.here();
    }
    /// Code emitted from `start` left rax and the frame as they were.
    void passRax(std::int32_t start)
    {
        if (raxObjAt_ == start)
            raxObjAt_ = a_.here();
    }
    void provenShape(unsigned reg, std::uint32_t shape, Label& bad)
    {
        if (!raxHoldsObj(reg))
            a_.mov(RAX, R(reg));
        if (factShape_[reg] == shape)
            return;
        needCell(RAX, bad);
        a_.cmpI32(mem(RAX, 0), std::int32_t(shape));
        a_.jcc(CNE, bad);
        factShape_[reg] = shape;
        factAux_[reg] = -1;
    }
    /// The address of slot `index` of the object of shape `shape` in frame register `reg`, in RDX (the object in RAX), `bad`
    /// when it is another. `aux` is the inline slot count the cache saw, plus one (0: unknown): with it the address is fixed.
    /// As `provenSlot`, for a read: the slot as a memory operand (on rax or rdx) instead of its address.
    Mem provenSlotMem(unsigned reg, std::uint32_t shape, std::uint32_t index, std::uint8_t aux, Label& bad)
    {
        (void)aux;
        provenShape(reg, shape, bad);
        return slotMem(shape, index);
    }
    void provenSlot(unsigned reg, std::uint32_t shape, std::uint32_t index, std::uint8_t aux, Label& bad)
    {
        (void)aux;
        provenShape(reg, shape, bad);
        slotAddress(shape, index);
    }
    bool delivered_ = false;           ///< the template just emitted put a typed destination in its variable
    /// The int32 web whose value rax still holds from the instruction just emitted (-1: none); `carried_` is it as the
    /// current instruction began, when nothing can have jumped in between.
    std::int32_t raxHolds_ = -1, carried_ = -1;
    struct ExitReq
    {
        std::uint32_t index;
        int kind;  ///< 0: run the instruction in the interpreter; 1: go on after it (it has run)
        Label label;
        std::vector<unsigned> own;  ///< registers held without a count where the exit is taken (`borrows_`)
        std::vector<std::size_t> promos;  ///< promoted slots to write back first (`loopPromos_`)
        bool preOwned = false;  ///< what the frame holds without a count was counted already (`scriptVmBorrowGate`)
    };
    LazyDeque<ExitReq> exits_;
    std::map<std::uint64_t, Label*> exitIndex_;
    LazyDeque<std::pair<std::uint32_t, Label>> osrEntries_;
    LazyDeque<std::pair<std::uint32_t, Label>> tickStubs_;
    LazyDeque<Label> tickBack_;
    Label tailBase_, exitBase_, dispBase_, freeAll_, entryFail_;
    Label lazyExit_;                              ///< the SSA code's one routine for its ways out (`emitSsaTails`)
    Vec<std::uint64_t> exitBlock_;  ///< their records, the code's once it is made (moved: the buffer stays where it is)
    struct CounterStub
    {
        std::uint32_t index;
        std::int64_t target;  ///< a loop header (the way into optimized code), or -1 for the function's entry
        Label stub;
        Label back;
    };
    LazyDeque<CounterStub> counterStubs_;
    bool optimizing() const noexcept { return plan_ != nullptr; }
    Tier2Code* compileOptimized();
    void emitOpt(std::uint32_t i);
    bool emitTyped(std::uint32_t i);
    // inlining (opt_inline.inc)
    struct InlineCtx
    {
        std::uint32_t at = 0;  ///< the caller's instruction: where a failed guard sends it
        bool emit = false;     ///< the second pass; the first only decides
        bool sideEffect = false;
        std::uint32_t epoch = 0;
        std::int32_t nextSlot = 0;
        Label dummy;
        Label* fail(Baseline* b);
    };
    Mem inlineSlot(std::int32_t s) const;
    bool inlinable(const CodeBlock* C) const;
    IVal callerValue(std::uint32_t i, unsigned reg, std::size_t k, std::uint8_t hint) const;
    void inlineBits(const IVal& v, Reg dst);
    void inlineI32(const IVal& v, Reg dst, Label* bad);
    void inlineF64(const IVal& v, int x, Reg tmp, Label* bad);
    void inlineBoxed(const IVal& v);
    bool truncInt32(bool wanted, Reg dst, int x, Label& bad);
    bool inlineCall(std::uint32_t i, bool decideOnly = false);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> inlined_;  ///< `Tier2Code::inlined` in the making
    bool inlineGetter(std::uint32_t i);
    bool inlineNew(std::uint32_t i, bool decideOnly = false);
    std::set<std::uint32_t> newWinDefs_;  ///< instructions left out that fill a `new` made in place (written by its long way only)
    std::map<std::uint32_t, std::uint32_t> newCallee_;  ///< a `new` whose constructor's global read writes nothing: that read
    bool inlineTop(std::uint32_t i, CodeBlock* C, const IVal& callee, JSValue known, const std::vector<IVal>& args,
                   unsigned dst, bool decideOnly);
    // direct calls (opt_inline.inc)
    struct DirectCall
    {
        JSValue fn;
        CodeBlock* code;
        std::uint32_t globalIndex;  ///< the global's slot index
        bool thisSkipped;
        std::uint32_t read;  ///< the `GetGlobal` of the callee
        bool thisNull;       ///< the skipped `this` is null (else undefined)
        /// The callee is whatever the register holds, checked to be a function of `code` (by its uid) at the call: no
        /// global read is skipped, and the long way is the plain call.
        bool byCode = false;
        /// A site that has called more functions (`byCode`): the codes of the others, compared after `code` (null past
        /// the last).
        std::array<CodeBlock*, 3> more{};
        /// `code` and those of `more`.
        template <class F> bool all(F f) const
        {
            if (!f(code))
                return false;
            for (CodeBlock* m : more)
                if (m && !f(m))
                    return false;
            return true;
        }
        /// The read is a `GetUpval` (else a `GetGlobal`): a variable that holds the function the frame runs, compared with
        /// it at the call (no constant: nothing is held).
        bool upval = false;
    };
    void planCodeCall(std::uint32_t i);
    /// A `JNotCallee` of a block `selfInline` made, whose callee is the global read before the jump to it: the read is
    /// skipped (and the `this` after it), the guard checks the global's slot and the frame's function, and the call the
    /// long way reads the global then.
    struct SelfGuard
    {
        JSValue fn;
        std::uint32_t globalIndex;
        std::uint32_t read;    ///< the `GetGlobal`
        std::int64_t thisAt;   ///< the skipped `LoadUndef`/`LoadNull` of `this` (-1: not skipped)
        /// A `GetUpval` read (else a `GetGlobal`): the variable the function the frame runs has, which the guard compares
        /// with that function (no constant: nothing is held).
        bool upval = false;
    };
    std::map<std::uint32_t, SelfGuard> selfGuards_;
    /// For each instruction, whether every way to it passed a self guard with nothing since that may run script: the
    /// global still holds the running function (`selfFn_`), so a guard or a direct call of it need not look again.
    std::vector<std::uint8_t> selfChecked_;
    JSValue selfFn_ = JSValue::undefined();
    bool fnAtEntry_ = false;  ///< the frame's function is checked at the entry, not by each self guard
    /// The self guards read a variable (`SelfGuard::upval`), this one: the function the frame runs is the callee.
    std::int32_t selfUpval_ = -1;
    std::int64_t selfGlobal_ = -1;  ///< the global the self guards read (their `globalIndex`), when that is what they read
    /// A direct call that reads the variable the self guards read: where they checked it, it holds the callee still.
    bool selfVar(const DirectCall& dc) const
    {
        return !dc.byCode && dc.fn == selfFn_ &&
               (dc.upval ? selfUpval_ >= 0 && std::int32_t(code_->code[dc.read].b) == selfUpval_
                         : selfGlobal_ >= 0 && std::int64_t(dc.globalIndex) == selfGlobal_);
    }
    std::set<std::uint32_t> newInline_;     ///< `new` sites made in place
    std::vector<std::uint8_t> newChecked_;  ///< per instruction: a `new` whose constructor an earlier one checked
    void planNewChecked();
    bool pureFn_ = false;  ///< changes no object it did not make and no global, calls only itself (`planNewChecked`)
    std::set<unsigned> fnBorrow_;  ///< registers that hold their cells without a count all through the call
    /// `pureFn_`, and its calls of itself pass the gate (`scriptVmBorrowGate`): when one comes back here, nothing else ran.
    bool gated_ = false;
    void planFnBorrows();
    /// (read, new): a `new` whose constructor's global read writes nothing (`gated_`: no other code runs between); an
    /// exit between them makes the read first.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> calleeReads_;
    void planCalleeReads();
    bool fnBorrowed(unsigned reg) const { return optimizing() && fnBorrow_.count(reg) != 0; }
    /// A strict test against null, undefined or a boolean loaded just before: it compares bits and runs nothing.
    bool bitTestAt(std::uint32_t i) const
    {
        const Ins& in = code_->code[i];
        if ((in.opcode() != Op::JStrictEq && in.opcode() != Op::JStrictNe) || i == 0 || plan_->isLeader[i])
            return false;
        const Ins& p = code_->code[i - 1];
        const Op pop = p.opcode();
        return (pop == Op::LoadNull || pop == Op::LoadUndef || pop == Op::LoadTrue || pop == Op::LoadFalse) &&
               ((p.a == in.a) != (p.a == in.b));
    }
    void planSelfChecked();
    /// Number reads of a property that an earlier read in the block made of the same object, with nothing between that
    /// may change it: the later read takes the earlier one's value from its home slot (`reuseRead_`: later -> earlier;
    /// `saveRead_`: earlier reads whose value goes to the home slot too).
    std::map<std::uint32_t, std::uint32_t> reuseRead_;
    std::set<std::uint32_t> saveRead_;
    void planReadReuse();
    void saveReadValue(std::uint32_t i);
    /// Whether the read at `i` is one `inlineGetter` would take (a getter's body in place).
    bool inlineGetterSite(std::uint32_t i) const
    {
        const std::uint16_t cacheId = code_->code[i + 1].a;
        if (cacheId == kNoCache || cacheId >= code_->caches.size())
            return true;
        const InlineCache& ic = code_->caches[cacheId];
        return ic.shape == 0;
    }
    void emitSelfGuard(std::uint32_t i);
    /// Whether the `Call` at `i` is the long way of a guarded call run in place, which this code never reaches.
    bool fallbackOf(std::uint32_t i) const
    {
        for (const auto& [g, sg] : selfGuards_)
            if (opt::jumpTarget(*code_, g) == std::int64_t(i))
                return true;
        return false;
    }
    std::vector<std::int32_t> exitRedirect_;  ///< an exit at an instruction runs from here instead (nothing between has effects)
    /// Inlined calls whose window registers are not written: what the inlined body reads for each (by call, then operand).
    std::map<std::uint32_t, std::map<std::size_t, IVal>> windowVal_;
    std::map<std::uint32_t, std::pair<std::int32_t, unsigned>> windowRead_;  ///< a GetProp of a window: its slot, its receiver
    JSValue windowMethod(std::uint32_t i, std::int32_t slot, const CodeBlock* C, std::int64_t* read = nullptr) const;
    std::int32_t windowBase_ = -1;
    void planWindows();
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> mathWin_;  ///< Math call: (its GetGlobal, its GetProp)
    void planMathCalls();
    void emitReadInto(std::uint32_t i, bool fromRax, Label& bad);
    void emitWindowRead(std::uint32_t i);
    std::map<std::uint32_t, DirectCall> directCalls_;
    std::vector<std::uint8_t> skipDef_;  ///< instructions whose result a direct call keeps out of the frame
    std::map<std::uint32_t, std::vector<std::pair<unsigned, JSValue>>> pendingAt_;  ///< what an exit there writes first
    void planDirectCalls();
    // read chains (opt_inline.inc)
    std::vector<std::uint8_t> chainRole_;  ///< 1: the result goes to the chain slot; 2: the receiver comes from it
    std::vector<std::int32_t> chainHead_;  ///< for an instruction inside a chain: where a failed guard restarts
    std::int32_t chainSlot_ = -1;          ///< rsp-relative
    std::int32_t chainLeft_ = -1;  ///< where the code was when a chain link last left its value in rax
    /// Where on the stack the last link's value is kept (the chain's slot, or the slot of a global read before the loop);
    /// -1 when only rax has it (the next link comes right after).
    std::int32_t chainFrom_ = -1;
    void planChains();
    bool regDeadAfter(std::uint32_t i, unsigned r);
    /// Whether an exit at `at`, sent back to `from` (`exitRedirect_`), finds every variable live at `from` where it was:
    /// each is still live at `at`. One that died between may have had its register taken by another.
    bool websKept(std::uint32_t from, std::uint32_t at) const
    {
        for (const opt::LiveWeb& lw : plan_->liveBefore[from]) {
            bool kept = false;
            for (const opt::LiveWeb& lx : plan_->liveBefore[at])
                kept = kept || (lx.web == lw.web && lx.reg == lw.reg);
            if (!kept)
                return false;
        }
        return true;
    }
    bool chainable(std::uint32_t i, bool asConsumer);
    void emitChain(std::uint32_t i);
    void emitDirectCall(std::uint32_t i);
    void writePending(std::uint32_t point);
    bool inlineDeliver(InlineCtx& cx, const IVal& v, unsigned dst);
    bool inlineBody(InlineCtx& cx, CodeBlock* C, const IVal& callee, JSValue known, const std::vector<IVal>& args,
                    IVal& result, int depth);
    std::int32_t inlineBase_ = -1;
    /// Optimized code: registers that only ever hold numbers and other plain values while it runs, so clearing one is a
    /// store. Not those a call passes arguments in (the callee may assign its parameters) nor with exception handlers.
    std::vector<std::uint8_t> plainRegs_;
    /// For each instruction, the frame registers that may hold a cell as it begins (flow-sensitive; empty: never reached).
    std::vector<std::vector<bool>> cellAt_;
    std::set<std::uint32_t> movedOut_;  ///< `LoadUndef`s whose register a move already let go of
    bool emitMove(std::uint32_t i);
    void findCells();
    void planTame();
    std::vector<std::uint8_t> tame_;  ///< per web: its NaNs box without the test (`planTame`)
    bool tame(std::int32_t w) const { return w >= 0 && std::size_t(w) < tame_.size() && tame_[std::size_t(w)]; }
    /// Whether register `reg` cannot hold a cell as instruction `i` begins.
    bool plainAt(std::uint32_t i, unsigned reg) const
    {
        if (!optimizing() || i >= cellAt_.size() || cellAt_[i].empty() || reg >= cellAt_[i].size())
            return false;
        return !cellAt_[i][reg];
    }
    std::map<std::uint32_t, std::vector<unsigned>> windowCleanup_;  ///< a direct call's slow path lets these go after it
    void findPlainRegs();  ///< where the slots of inlined calls start in the optimized frame (rsp-relative)
    void emitExits();
    void emitOptTails();
    // variables
    const opt::Web& web(std::int32_t w) const { return plan_->webs[std::size_t(w)]; }
    Mem home(std::int32_t w) const { return mem(RSP, 8 + 8 * web(w).slot); }
    bool inReg(std::int32_t w) const { return web(w).loc.kind == opt::Loc::Reg; }
    Reg gpr(std::int32_t w) const { return Reg(web(w).loc.reg); }
    int xmmOf(std::int32_t w) const { return web(w).loc.reg; }
    bool isI32(std::int32_t w) const { return web(w).rep == opt::Rep::I32; }
    Reg useI32(std::int32_t w, Reg tmp);
    void defI32(std::int32_t w, Reg src);
    int operandF64(std::int32_t w, int xtmp, Reg gtmp);
    void defF64(std::int32_t w, int x);
    void setConstI32(std::int32_t w, std::int32_t v);
    void spillToFrame(unsigned reg, std::int32_t w);
    void materializeReads(std::uint32_t i);
    void materializeLive(std::uint32_t i);
    void loadFromFrame(unsigned reg, std::int32_t w, Label& fail);
    void unboxRax(std::int32_t w, Label& fail, bool number = false);
    void loadTypedAfter(std::uint32_t i);
    /// Typed variables in registers a call does not keep go to their slots and come back. Only those wanted after
    /// instruction `i`, unless `all`: for a call made part way through the instruction, before it has read its operands.
    void savePool(std::uint32_t i, bool all = false);
    void restorePool(std::uint32_t i, bool all = false);
    bool liveAcross(std::uint32_t i, std::int32_t w) const;
    bool plainReadable(std::uint32_t i) const;
    /// What a read site has found, of the kinds compiled code answers from: data properties, and (`absent`) no property.
    struct ReadEntry
    {
        std::uint32_t shape, index;
        JSObject* holder;
        ValidityCell* validity;
        bool absent;
        bool watched = false;  ///< good while the epoch stands: what a getter found on a prototype reads (`ssaGetterRead`)
        /// A native getter, read here (`ssaViewGetter`): a DataView's 1 `byteLength`, 2 `byteOffset`; a typed array's
        /// 3 `byteLength`, 4 `byteOffset`, 8 `buffer`; 5 a Map's `size`, 6 a Set's; 7 an ArrayBuffer's `byteLength`.
        std::uint8_t view = 0;
        std::uint64_t constant = 0;  ///< the function found on a prototype, good while the epoch stands (the graph tier's; 0: none)
        bool operator==(const ReadEntry& o) const
        {
            return shape == o.shape && index == o.index && holder == o.holder && validity == o.validity && absent == o.absent &&
                   watched == o.watched && view == o.view && constant == o.constant;
        }
    };
    std::uint8_t ssaViewGetter(const PolyEntry& pe) const;
    /// Whether the accessor of `pe` is a function that only reads a data property of `this` (or a private field), which objects
    /// of the entry's shape have: the property's index. The accessor is watched then.
    bool ssaGetterRead(const PolyEntry& pe, std::uint32_t* index) const;
    std::vector<ReadEntry> ssaReadEntries(std::uint32_t i, bool failedToo = false) const;
    bool ssaColdRead(std::uint32_t i) const;
    static constexpr std::uint32_t kColdReadMisses = 256;
    /// The value of the global `GetGlobal` `i` reads, when it is taken for a constant (and watched from now on).
    bool ssaGlobalConst(std::uint32_t i, std::uint64_t* bits);
    /// The method `GetProp` `i` always finds on a prototype, when it is taken for a constant (and watched from now on).
    bool ssaMethodConst(std::uint32_t i, std::uint64_t* bits);
    /// The same of a captured variable, in the code of one function only.
    bool ssaUpvalConst(std::uint32_t i, std::uint64_t* bits);
    /// What this code takes for constant still is, at instruction `i`: one look between two things that could change it.
    void ssaAddHeld(std::uint32_t i, std::vector<unsigned>& regs) const;
    void ssaEpochCheck(std::uint32_t i);
    void ssaEpochSite(Label& bad);
    std::vector<std::pair<std::int32_t, Label*>> epochSites_;
    std::vector<std::pair<std::int32_t, Label*>> pollSites_;  ///< `Tier2Code::pollSites`, as they are made
    bool epochSeen_ = false;
    /// The typed array that value `v` is known to be, of kind `kind`, whose memory stays where it is; null when not known.
    JSTypedArray* ssaKnownTyped(std::uint32_t v, ElemKind kind) const;
    Label& exitLabel(std::uint32_t i, int kind);
    Label& exitBefore(std::uint32_t i) { return exitLabel(i, 0); }
    Label& exitAfter(std::uint32_t i) { return exitLabel(i, 1); }
    /// After instruction `i`, in a frame `scriptVmBorrowGate` has counted the registers of (`kOwned`).
    Label& exitOwnedAfter(std::uint32_t i)
    {
        const std::uint64_t key = (std::uint64_t(1) << 63) | (std::uint64_t(i) << 2) | 1u;
        if (auto it = exitIndex_.find(key); it != exitIndex_.end())
            return *it->second;
        exits_.push_back(ExitReq{i, 1, Label{}, {}, {}, true});
        exitIndex_[key] = &exits_.back().label;
        return exits_.back().label;
    }
    /// Code that holds registers without a count (`fnBorrow_`): the frame (`self`) and those up from it counted.
    void borrowGate(bool self)
    {
        a_.mov(RDI, R12);
        a_.mov(RSI, R13);
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(borrowInfo_));
        a_.movImm(RCX, self ? 1 : 0);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmBorrowGate));
        a_.callC(RAX);
    }
    BorrowInfo* borrowInfo_ = nullptr;
    Label selfEntry_;  ///< the optimized code's entry, which its calls of itself call directly (`borrowInfo_`)
    /// A site that knew nothing when this code was made: after a while the code makes way for one made with what the
    /// baseline code has learned since (exit kind 2: the instruction runs in the interpreter, nothing is marked failed).
    void immature(std::uint32_t i)
    {
        if (!optimizing())
            return;
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&code_->tier2Budget));
        a_.dec32(mem(RAX, 0));
        a_.jcc(CE, exitLabel(i, 2));
    }
    void deliver(std::uint32_t i, unsigned dst);
    void deliverInt(std::uint32_t i, unsigned dst);
    void deliverDouble(std::uint32_t i, unsigned dst);
    void afterGeneric(std::uint32_t i);
    void globalRecSlot(std::uint32_t i, Label& bad, bool write = false);
    void int32OfWeb(std::int32_t w, Reg dst, std::uint32_t exitAt);
    bool typedSiteKind(std::uint32_t i, bool put, ElemKind* kind);
    void typedAccess(std::uint32_t i, const Ins& in, ElemKind kind, bool put, std::int32_t vw, Label& bad, std::uint32_t exitAt);
    void typedJump(std::uint32_t i, const Ins& in);
    void emitCounter(std::uint32_t i, std::int64_t target);

    std::uint32_t length(std::uint32_t i) const noexcept
    {
        return (i + 1 < n_ && code_->code[i + 1].opcode() == Op::Cache) ? 2 : 1;
    }
    static Mem R(unsigned r) { return mem(RBX, std::int32_t(r) * 8); }
    /// A label that runs instruction `i` in the interpreter and then goes on after it.
    Label& slow(std::uint32_t i, HelperFn helper = nullptr, bool saved = false)
    {
        sideDoor();
        slows_.push_back(Slow{i, Label{}, helper, saved, back_, way_});
        if (plan_)
            slowNext_.insert(i + length(i));
        return slows_.back().label;
    }
    /// The flags of a callee that may want an array of a call's `argc` arguments (`capturesArgs`).
    static std::int32_t capturing(unsigned argc) { return std::int32_t(CodeBlock::kNeedsArgs | (argc > CodeBlock::kRestRoom ? std::uint32_t(CodeBlock::kRestRegs) : 0u)); }
    /// In a call sequence, the callee's function in RAX, its code in RCX, its baseline code in RDX and its registers in R9:
    /// a callee with `kNeedsArgs` goes to `cap`, where `captureArgs` follows.
    void captureTest(Label& cap, Label& back, unsigned argc)
    {
        a_.testI32(mem(RCX, kCbFlags), capturing(argc));
        a_.jcc(CNE, cap);
        a_.bind(back);
    }
    /// Out of the way of the call sequence: the array made (`scriptVmJitCaptureArgs`), then on at `back` with the four
    /// registers of `captureTest` loaded again.
    void captureArgs(std::uint32_t i, unsigned base, unsigned argc, Label& exc, Label& back)
    {
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
        a_.mov(mem(R13, kFramePc), RDI);
        a_.mov(RDI, R12);
        a_.mov(RSI, RCX);
        a_.mov(RDX, R9);
        a_.movImm(RCX, argc);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitCaptureArgs));
        a_.callC(RAX);
        a_.test(RAX, RAX);
        a_.jcc(CE, exc);
        a_.mov(RAX, R(base));
        a_.mov(RCX, mem(RAX, kFnCode));
        a_.mov(RDX, mem(RCX, kCbTier1));
        a_.lea(R9, R(base + 1));
        a_.jmp(back);
    }
    Label& exception(std::uint32_t i)
    {
        throws_.emplace_back(i, Label{});
        return throws_.back().second;
    }
    /// Run the instruction's helper from here; no template.
    void keysOf(std::uint32_t i, const Ins& in);
    void helperOp(std::uint32_t i, HelperFn fn)
    {
        if (Site s; sites_ && siteOf(fn, s)) {
            site(s, i);
            return;
        }
        sideDoor();
        savePool(i);
        a_.mov(RDI, R12);
        a_.movImm(RSI, i);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(fn));
        a_.callC(RAX);
        a_.aluI32(7, RAX, 1);
        a_.jcc(CNE, exception(i));
        restorePool(i);
        afterGeneric(i);
    }

    /// `helperOp` for a helper that may answer 2: not taken, run the instruction in the interpreter instead.
    void helperOrStep(std::uint32_t i, HelperFn fn)
    {
        if (Site s; sites_ && siteOf(fn, s)) {
            site(s, i);
            return;
        }
        sideDoor();
        savePool(i);
        Label done;
        a_.mov(RDI, R12);
        a_.movImm(RSI, i);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(fn));
        a_.callC(RAX);
        a_.aluI32(7, RAX, 1);
        a_.jcc(CE, done);
        a_.aluI32(7, RAX, 2);
        a_.jcc(CNE, exception(i));
        callStep(i);
        a_.cmpI(RAX, std::int32_t(kStepFall));
        a_.jcc(CNE, tail_);
        a_.bind(done);
        restorePool(i);
        afterGeneric(i);
    }

    // ---- storing references ----
    // A reference from cell to cell, or from a frame, is not counted, and the old value of a slot needs nothing: these say
    // where a barrier would go (docs/vm-core.md, "Storing a reference").
    void retain(Reg) {}
    void release(Reg) {}
    /// [rdx] = rcx, a slot of the object in rax.
    void storeSlot() { a_.mov(mem(RDX, 0), RCX); }
    /// The value of the box in rax = rcx.
    void storeBox() { a_.mov(mem(RAX, kBoxValue), RCX); }
    /// Where a field of the VM is from r12.
    std::int32_t vmOffset(const void* field) const
    {
        return std::int32_t(reinterpret_cast<const char*>(field) - reinterpret_cast<const char*>(&vm_));
    }
    /// The count a frame register holds of the value in `r`, about to go there: none in a deferred frame (`def_`).
    void retainF(Reg r)
    {
        if (!def_)
            retain(r);
    }
    /// R[dst] = the value in rax, not yet counted: counted, and the old value let go, unless the register holds the same
    /// value already (a read of what it read before), which then has its count. Clobbers rdx, rdi.
    void writeCounting(unsigned dst)
    {
        if (def_) {
            a_.mov(R(dst), RAX);
            return;
        }
        if (fnBorrowed(dst)) {
            write(dst, RAX);
            return;
        }
        if (dst < plainRegs_.size() && plainRegs_[dst]) {
            retain(RAX);
            write(dst, RAX);
            return;
        }
        Label same;
        a_.mov(RDX, R(dst));
        a_.cmp(RDX, RAX);
        a_.jcc(CE, same);
        retain(RAX);
        a_.mov(R(dst), RAX);
        release(RDX);
        a_.bind(same);
    }
    /// R[dst] = the value in `v`, whose count the caller has taken; the old value is let go. Clobbers rdx, rdi.
    void write(unsigned dst, Reg v, bool oldIsNumber = false)
    {
        if (def_) {
            a_.mov(R(dst), v);
            return;
        }
        if (oldIsNumber || (dst < plainRegs_.size() && plainRegs_[dst]) || fnBorrowed(dst)) {
            a_.mov(R(dst), v);
            return;
        }
        a_.mov(RDX, R(dst));
        a_.mov(R(dst), v);
        release(RDX);
    }

    // ---- value tests; a failed test jumps to `bad` ----
    /// Whether the element sites of this function keep a `PrivateCache` (it names `#x`); made here the first time.
    bool privateSites()
    {
        if (!(code_->flags & CodeBlock::kPrivate))
            return false;
        code_->ensurePrivCaches();
        return true;
    }
    /// `base[#name]` as site `i` last found it: the object in rax, the key in rcx; the slot's address in rdx, else `bad`.
    /// Clobbers rsi, rdi.
    /// Another shape than the site found last: `other`, with rax and rcx as they were.
    void privateSlot(std::uint32_t i, Label& bad, Label* other = nullptr)
    {
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_->privCacheAt(i)));
        a_.cmp(RCX, mem(RDX, kPrivKey));
        a_.jcc(CNE, bad);
        needObject(RAX, bad);
        a_.mov32(RSI, mem(RDX, kPrivShape));
        a_.alu32(7, RSI, mem(RAX, 0));
        a_.jcc(CNE, other ? *other : bad);
        // A slot in place (objects of one shape can have fewer of those).
        a_.mov32(RSI, mem(RDX, kPrivIndex));
        a_.movzx8(RDI, mem(RAX, kHdrAux));
        a_.alu32(7, RSI, RDI);
        a_.jcc(CAE, bad);
        a_.lea(RDX, mem(RAX, RSI, 8, kObjInline));
    }
    /// The variable whose box is in `box` is about to be written: optimized code that takes it for a constant is done for.
    void boxWrite(Reg box)
    {
        Label plain;
        a_.testI8(mem(box, kHdrAux), Box::kWatched);
        a_.jcc(CE, plain);
        if (sites_ && box == RAX)
            siteCall(Site::BoxWritten);
        else
            watchedWrite(box);
        a_.bind(plain);
    }
    void watchedWrite(Reg box)
    {
        a_.andI8(mem(box, kHdrAux), std::uint8_t(~Box::kWatched));
        a_.orI8(mem(box, kHdrAux), Box::kNotConstant);
        if (Asm::kPatches) {
            a_.mov(mem(R12, std::int32_t(offsetof(VM, movedBox))), box);
            a_.callStub(stubs().boxMoved);
        } else
            a_.inc32(mem(R12, kVmGlobalEpoch));
    }
    void needInt(Reg v, Label& bad)
    {
        a_.cmp(v, R14);
        a_.jcc(CB, bad);
    }
    /// Both `x` and `y` are int32 (clobbers rdx).
    void needInts(Reg x, Reg y, Label& bad)
    {
        a_.mov(RDX, x);
        a_.and_(RDX, y);
        a_.cmp(RDX, R14);
        a_.jcc(CB, bad);
    }
    void needObject(Reg v, Label& bad)
    {
        a_.test(v, R15);
        a_.jcc(CNE, bad);
        a_.cmpI8(mem(v, kHdrKind), kObjectKind);
        a_.jcc(CNE, bad);
    }
    /// To `bad` unless typed array `o` reads `length` from its cell (`typedLengthPlain`): a shape with no names, whose
    /// prototype is one of `VM::typedLengthProto` as of the current epoch. `t1` and `t2` are lost.
    void typedLengthGuard(Reg o, Reg t1, Reg t2, Label& bad)
    {
        a_.mov32(t1, mem(o, 0));
        a_.aluI32(4, t1, std::int32_t(kShapeIndexMask));
        a_.movImm(t2, reinterpret_cast<std::uint64_t>(vm_.shapeTable()));
        a_.mov(t1, mem(t2, t1, 8));
        a_.cmpI32(mem(t1, kShapeCount), 0);
        a_.jcc(CNE, bad);
        a_.testI8(mem(t1, kShapeFlags), Shape::kDictionary);
        a_.jcc(CNE, bad);
        Label known;
        a_.mov(t1, mem(t1, kShapeProto));
        a_.cmp(t1, mem(R12, kVmTypedLengthProto));
        a_.jcc(CE, known);
        a_.cmp(t1, mem(R12, kVmTypedLengthProto + 8));
        a_.jcc(CNE, bad);
        a_.bind(known);  // (neither entry is null while the epoch is current: a null prototype is no entry's)
        a_.mov32(t1, mem(R12, kVmTypedLengthEpoch));
        a_.alu32(7, t1, mem(R12, kVmGlobalEpoch));
        a_.jcc(CNE, bad);
    }
    /// Only that it is a cell: a compare of its first word with a shape's id follows, which only an object passes
    /// (`VM::newShape`).
    void needCell(Reg v, Label& bad)
    {
        a_.test(v, R15);
        a_.jcc(CNE, bad);
    }
    /// `JNotArgs`'s test of v (`argsListIs`): to `no` when it fails, or when it cannot tell (the array root shape not made
    /// yet, the iteration's epoch not current: the call the long way sees to those). rax and rdx are lost.
    void argsListTest(Reg v, std::uint32_t want, Label& no)
    {
        const std::uint32_t root = seen_ ? seen_->arrayShape : look_ ? look_->realm.arrayRoot : vm_.arrayRootShape;
        if (!root) {
            a_.jmp(no);
            return;
        }
        a_.test(v, R15);
        a_.jcc(CNE, no);
        // (Only an object has a shape id in its first word.)
        Label rootShape, array;
        a_.cmpI32(mem(v, 0), std::int32_t(root));
        if (!(want & 0x8000u)) {
            // Or, for `apply`, an arguments object with no property of its own (`argsListIs`).
            a_.jcc(CE, rootShape);
            a_.cmpI32(mem(v, 0), std::int32_t(seen_ ? seen_->argumentsShape : realm().argumentsRoot));
            a_.jcc(CNE, no);
            a_.cmpI8(mem(v, kHdrCls), std::uint8_t(ObjClass::Arguments));
            a_.jcc(CNE, no);
            a_.cmpI32(mem(v, kArrayLength), std::int32_t(want));
            a_.jcc(CNE, no);
            a_.jmp(array);
        } else {
            a_.jcc(CNE, no);
        }
        a_.bind(rootShape);
        a_.cmpI32(mem(v, kArrayLength), std::int32_t(want & 0x7FFFu));
        a_.jcc(CNE, no);
        a_.cmpI8(mem(v, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CE, array);
        a_.cmpI8(mem(v, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CE, array);
        a_.cmpI8(mem(v, kHdrCls), std::uint8_t(ObjClass::NumArray));
        a_.jcc(CNE, no);
        a_.bind(array);
        if (want & 0x8000u) {
            a_.mov32(RAX, mem(R12, kVmGlobalEpoch));
            a_.mov32(RDX, mem(R12, kVmArrayIterEpoch));
            a_.cmp(RAX, RDX);
            a_.jcc(CNE, no);
        }
    }
    /// `JNotGetter`'s test of v at instruction `i` (`getterIs`), its cache word next: to `no` when it fails. The holder,
    /// the slot and the validity are the cache's, read now; a cache that holds anything else always fails. rax and rdx are
    /// lost.
    /// Entry `k` of the cache that `getterTest` of instruction `i` tests against, or null when that would always fail.
    const PolyEntry* getterEntry(std::uint32_t i, std::uint32_t k = 0) const { return getterEntry(vm_, code_, i, k); }
    static const PolyEntry* getterEntry(const VM& vm, const CodeBlock* code, std::uint32_t i, std::uint32_t k)
    {
        const std::uint16_t id = i + 1 < code->code.size() ? code->code[i + 1].a : kNoCache;
        const InlineCache* ic = id != kNoCache && id < code->caches.size() ? &code->caches[id] : nullptr;
        const PolyCache* const pc = ic && !ic->shape && ic->pad && ic->pad <= code->poly.size() ? &code->poly[ic->pad - 1] : nullptr;
        if (!pc || k >= pc->n)
            return nullptr;
        const PolyEntry* const e = &pc->e[k];
        if (e->kind == PolyEntry::OwnAccessor) {
            const Shape* const s = vm.shapeById(e->shape);
            return s && s->id == e->shape ? e : nullptr;
        }
        if (e->kind != PolyEntry::ProtoAccessor || !e->validity || !e->validity->valid || !e->holder)
            return nullptr;
        return e;
    }
    void getterTest(Reg v, std::uint32_t i, Label& no)
    {
        const Ins& in = code_->code[i];
        const CodeLook::Prop p = propAt(i);
        if (!p.n) {
            a_.jmp(no);
            return;
        }
        a_.test(v, R15);
        a_.jcc(CNE, no);
        Label found;
        for (unsigned k = 0; k < p.n; ++k) {
            const CodeLook::Way& w = p.ways[k];
            Label next;
            const bool last = k + 1 == p.n;
            a_.cmpI32(mem(v, 0), std::int32_t(w.shape));
            a_.jcc(CNE, last ? no : next);
            if (!w.holder) {
                a_.mov(RAX, slotMemOf(w.aux, w.index, v));
            } else {
                hold(w.validity);
                a_.movImm(RDX, reinterpret_cast<std::uint64_t>(w.validity));
                a_.cmpI32(mem(RDX, kValidityValid), 0);
                a_.jcc(CE, no);
                // The holder's slot (its inline slots are as many as it was made with), its accessor pair, the getter.
                const std::uint32_t inl = std::uint32_t(w.aux);
                a_.movImm(RDX, reinterpret_cast<std::uint64_t>(w.holder));
                if (w.index < inl) {
                    a_.mov(RAX, mem(RDX, kObjInline + std::int32_t(8 * w.index)));
                } else {
                    a_.mov(RDX, mem(RDX, kObjSlots));
                    a_.mov(RAX, mem(RDX, std::int32_t(8 * (w.index - inl))));
                }
            }
            if (!last) {
                a_.jmp(found);
                a_.bind(next);
            }
        }
        a_.bind(found);
        a_.mov(RAX, mem(RAX, in.opcode() == Op::JNotSetter ? kGsSetter : kGsGetter));
        a_.movImm(RDX, code_->consts[in.b].bits);
        a_.cmp(RAX, RDX);
        a_.jcc(CNE, no);
    }
    void needArray(Reg v, Label& bad)
    {
        needObject(v, bad);
        a_.cmpI8(mem(v, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, bad);
    }
    /// The shape with that id, if there is one now.
    const Shape* liveShape(std::uint32_t id) const
    {
        const Shape* s = vm_.shapeById(id);
        return s && s->id == id ? s : nullptr;
    }
    /// Slot `index` of the object in rax, which has shape `shape`: where it is follows from that. May use rdx.
    Mem slotMem(std::uint32_t shape, std::uint32_t index, Reg o = RAX)
    {
        const Shape* s = liveShape(shape);
        return slotMemOf(s ? s->aux : -1, index, o);
    }
    /// The same of an object with `aux` slots in it (-1: not known).
    Mem slotMemOf(std::int32_t aux, std::uint32_t index, Reg o = RAX)
    {
        if (aux < 0) {
            if (o != RAX)
                a_.mov(RAX, o);
            slotAddress(index);
            return mem(RDX, 0);
        }
        if (index < std::uint32_t(aux))
            return mem(o, kObjInline + std::int32_t(8 * index));
        a_.mov(RDX, mem(o, kObjSlots));
        return mem(RDX, std::int32_t(8 * (index - std::uint32_t(aux))));
    }
    /// The same, its address in rdx.
    void slotAddress(std::uint32_t shape, std::uint32_t index)
    {
        a_.lea(RDX, slotMem(shape, index));
    }
    /// The address of slot `index` of the object in rax, into rdx. Clobbers rcx, rsi.
    void slotAddress(std::uint32_t index)
    {
        Label out, done;
        a_.movzx8(RCX, mem(RAX, kHdrAux));
        a_.aluI32(7, RCX, std::int32_t(index));
        a_.jcc(CBE, out);
        a_.lea(RDX, mem(RAX, kObjInline + std::int32_t(8 * index)));
        a_.jmp(done);
        a_.bind(out);
        a_.mov(RDX, mem(RAX, kObjSlots));
        a_.movImm(RSI, index);
        a_.alu32(5, RSI, RCX);
        a_.lea(RDX, mem(RDX, RSI, 8));
        a_.bind(done);
    }

    struct PolySeen
    {
        std::uint32_t shape, index;
        JSObject* holder;
        ValidityCell* validity;
        std::uint8_t aux;  ///< as `PolyEntry::aux`
    };
    /// The value in slot `index` of `holder` (a prototype, whose chain a checked validity cell vouches for), into rax. Its
    /// inline slots never move, and its others move only when it gains a property, which changes the chain.
    void holderRead(const JSObject* holder, std::uint32_t index) { holderRead(holder, index, holder->h.aux); }
    /// A cache does not keep its holder alive: only a valid cell says that `holder` is still one. (The code of a cell that is
    /// not valid does not come here.)
    void holderRead(const JSObject* holder, std::uint32_t index, const ValidityCell* validity)
    {
        holderRead(holder, index, validity->valid ? std::uint32_t(holder->h.aux) : 0u);
    }
    void holderRead(const JSObject* holder, std::uint32_t index, std::uint32_t aux)
    {
        if (index < aux) {
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(holder) + std::uint64_t(kObjInline) + 8u * index);
            a_.mov(RAX, mem(RAX, 0));
        } else {
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(holder));
            a_.mov(RDX, mem(RAX, kObjSlots));
            a_.mov(RAX, mem(RDX, std::int32_t(8 * (index - aux))));
        }
    }
    /// The access of one entry, on the object in rax (of its shape), into rax.
    void polyEntryRead(const PolySeen& s, Label& bad, int factReg)
    {
        if (s.holder) {
            checkValidity(s.validity, bad, factReg >= 0);
            holderRead(s.holder, s.index, s.validity);
            return;
        }
        a_.mov(RAX, slotMem(s.shape, s.index));
    }
    /// The slot one of `seen` names, of the value in rax, into rax; `bad` when it is not an object of one of their shapes.
    /// Shapes reached the same way (an own slot at the same place) share one load. `factReg` is the frame register the
    /// value came from (-1: none), whose proven shape spares the checks and which learns the shape when there is one.
    /// Clobbers rcx, rdx, rsi.
    void polyRead(const PolySeen* seen, int count, Label& bad, int factReg = -1)
    {
        if (factReg >= 0 && factShape_[unsigned(factReg)] != 0) {
            for (int k = 0; k < count; ++k)
                if (seen[k].shape == factShape_[unsigned(factReg)]) {
                    polyEntryRead(seen[k], bad, factReg);
                    return;
                }
        }
        // How entry k reaches its slot: entries that agree on it share the code.
        auto key = [&](int k) -> std::uint64_t {
            const PolySeen& s = seen[k];
            if (s.holder)
                return ~std::uint64_t(k);
            if (s.aux && std::int32_t(s.index) < std::int32_t(s.aux) - 1)
                return std::uint64_t(s.index) << 2 | 1;
            return std::uint64_t(s.index) << 10 | std::uint64_t(s.aux) << 2 | 2;
        };
        if (factReg >= 0 && factSet_[unsigned(factReg)][0] != 0) {
            // One of a few shapes, proven: when all of them are read the same way, that is the read.
            const auto& set = factSet_[unsigned(factReg)];
            int common = -1;
            bool same = true;
            for (std::uint32_t sh : set) {
                if (!sh)
                    break;
                int at = -1;
                for (int k = 0; k < count; ++k)
                    if (seen[k].shape == sh)
                        at = k;
                if (at < 0 || (common >= 0 && key(at) != key(common)))
                    same = false;
                else if (common < 0)
                    common = at;
            }
            if (same && common >= 0 && !seen[common].holder) {
                polyEntryRead(seen[common], bad, factReg);
                return;
            }
        }
        needCell(RAX, bad);
        bool one = true;
        for (int k = 1; k < count; ++k)
            one = one && seen[k].shape == seen[0].shape;
        if (one) {
            a_.cmpI32(mem(RAX, 0), std::int32_t(seen[0].shape));
            a_.jcc(CNE, bad);
            if (factReg >= 0 && factShape_[unsigned(factReg)] != seen[0].shape) {
                factShape_[unsigned(factReg)] = seen[0].shape;
                factAux_[unsigned(factReg)] = -1;
            }
            polyEntryRead(seen[0], bad, factReg);
            return;
        }
        int group[5];
        Label labels[5];
        int groups = 0;
        int leader[5];
        for (int k = 0; k < count; ++k) {
            group[k] = -1;
            for (int g = 0; g < groups; ++g)
                if (key(leader[g]) == key(k))
                    group[k] = g;
            if (group[k] < 0) {
                leader[groups] = k;
                group[k] = groups++;
            }
        }
        // The last entry falls through to its group's code, which comes first.
        const int first = group[count - 1];
        for (int k = 0; k + 1 < count; ++k) {
            a_.cmpI32(mem(RAX, 0), std::int32_t(seen[k].shape));
            a_.jcc(CE, labels[group[k]]);
        }
        a_.cmpI32(mem(RAX, 0), std::int32_t(seen[count - 1].shape));
        a_.jcc(CNE, bad);
        if (factReg >= 0 && factShape_[unsigned(factReg)] == 0) {
            std::array<std::uint32_t, 4> set{};
            int n = 0;
            bool fits = true;
            for (int k = 0; k < count; ++k) {
                bool dup = false;
                for (int m = 0; m < n; ++m)
                    dup = dup || set[std::size_t(m)] == seen[k].shape;
                if (dup)
                    continue;
                if (n == 4)
                    fits = false;
                else
                    set[std::size_t(n++)] = seen[k].shape;
            }
            if (fits)
                factSet_[unsigned(factReg)] = set;
        }
        Label got;
        for (int n = 0; n < groups; ++n) {
            const int g = n == 0 ? first : (n <= first ? n - 1 : n);
            a_.bind(labels[g]);
            polyEntryRead(seen[leader[g]], bad, -1);
            if (n + 1 < groups)
                a_.jmp(got);
        }
        a_.bind(got);
    }

    /// Both `x` and `y` are numbers (int32 or double), else jump to `bad`.
    void needNumber(Reg v, Label& bad)
    {
        a_.test(v, R14);
        a_.jcc(CE, bad);
    }
    /// The number in `v` (known to be one) as a double in xmm`x`; `tmp` is clobbered.
    void loadNumber(int x, Reg v, Reg tmp)
    {
        Label dbl, done;
        a_.cmp(v, R14);
        a_.jcc(CB, dbl);
        a_.cvtsi2sd32(x, v);
        a_.jmp(done);
        a_.bind(dbl);
        a_.mov(tmp, v);
        a_.sub(tmp, RBP);
        a_.movqToX(x, tmp);
        a_.bind(done);
    }
    /// The number in `v` as a double in xmm`x`, else `bad` (null: known to be a number). A double falls straight through;
    /// an int32 is converted out of line. `tmp` (not `v`) is clobbered.
    struct ColdInt
    {
        Label entry, back;
        int x;
        Reg v;
    };
    LazyDeque<ColdInt> coldInts_;
    /// An int32 variable that overflowed when stepped in place: stepped back, then out by `bad`.
    struct ColdUndo
    {
        Label entry;
        Reg r;
        std::int32_t step;
        Label* bad;
    };
    LazyDeque<ColdUndo> coldUndos_;
    /// As `unboxDouble`, with `v` itself clobbered: an int32 is told from its bits first (the cold way converts them), then
    /// the offset taken off in place.
    void unboxDoubleInPlace(int x, Reg v, Label* bad)
    {
        a_.cmp(v, R14);
        coldInts_.emplace_back();
        ColdInt& c = coldInts_.back();
        c.x = x;
        c.v = v;
        a_.jcc(CAE, c.entry);
        a_.sub(v, RBP);
        if (bad)
            a_.jcc(CB, *bad);  // below the first double: not a number
        a_.movqToX(x, v);
        a_.bind(c.back);
    }
    void unboxDouble(int x, Reg v, Reg tmp, Label* bad)
    {
        a_.mov(tmp, v);
        a_.sub(tmp, RBP);
        if (bad)
            a_.jcc(CB, *bad);  // below the first double: not a number
        a_.cmp(v, R14);
        coldInts_.emplace_back();
        ColdInt& c = coldInts_.back();
        c.x = x;
        c.v = v;
        a_.jcc(CAE, c.entry);
        a_.movqToX(x, tmp);
        a_.bind(c.back);
    }
    /// The int32 a number in `src` converts to, into `dst`: a plain int32, or a double that truncates without going out of
    /// range (NaN and the rest go to `bad`). Clobbers rdx and xmm0.
    void int32From(Reg dst, Reg src, Label& bad)
    {
        Label dbl, done, other;
        a_.cmp(src, R14);
        a_.jcc(CB, dbl);
        a_.mov32(dst, src);
        a_.jmp(done);
        a_.bind(other);
        primToInt32(dst, src, bad);
        a_.jmp(done);
        a_.bind(dbl);
        a_.test(src, R14);
        a_.jcc(CE, other);
        a_.mov(RDX, src);
        a_.sub(RDX, RBP);
        a_.movqToX(0, RDX);
        if (Asm::hasToInt32()) {
            a_.toInt32(dst, 0);
            a_.bind(done);
            return;
        }
        // ToInt32 of a double that fits 64 bits is the low half of its truncation; NaN, infinities and what does not fit give
        // the "indefinite" value and are left to the helper.
        a_.cvttsd2si64(dst, 0);
        a_.movImm(RDX, std::uint64_t(1) << 63);
        a_.cmp(dst, RDX);
        a_.jcc(CE, bad);
        a_.mov32(dst, dst);
        a_.bind(done);
    }
    /// `src`, which is no number, as an int32 in `dst` when it is a boolean, undefined or null; else `bad`.
    void primToInt32(Reg dst, Reg src, Label& bad)
    {
        // (Of 2, 6, 7 and 10 only `true` is odd: a cell is far above.)
        static_assert(kNull == 2 && kFalse == 6 && kTrue == 7 && kUndefined == 10, "");
        a_.cmpI(src, std::int32_t(kUndefined));
        a_.jcc(CA, bad);
        a_.mov32(dst, src);
        a_.aluI32(4, dst, 1);
    }
    /// xmm0 as the number `JSValue::boxNumber` makes of it, in rax: an int32 when it is one, else a double.
    /// The double in xmm`x` as an int32 in `r`, when it is one, else `no`. Clobbers xmm1 and rax.
    void exactInt32(Reg r, int x, Label& no)
    {
        if (Asm::hasToInt32()) {
            a_.toInt32Exact(r, x);
            a_.jcc(CNE, no);
            return;
        }
        Label ok;
        a_.cvttsd2si32(r, x);
        a_.cvtsi2sd32(1, r);
        a_.ucomisd(x, 1);
        a_.jcc(CNE, no);
        a_.jcc(CP, no);
        a_.test32(r, r);
        a_.jcc(CNE, ok);
        a_.movqFromX(r == RAX ? RDX : RAX, x);  // a zero is an int unless it is a negative zero
        a_.test(r == RAX ? RDX : RAX, r == RAX ? RDX : RAX);
        a_.jcc(CS, no);
        a_.bind(ok);
    }
    void boxNumber0()
    {
        Label asDouble, done;
        exactInt32(RDX, 0, asDouble);
        a_.mov32(RAX, RDX);
        a_.or_(RAX, R14);
        a_.jmp(done);
        a_.bind(asDouble);
        boxDouble0();
        a_.bind(done);
    }
    /// xmm0 as a boxed double in rax; every NaN becomes the canonical one.
    void boxDouble0() { boxDouble(0); }
    /// Whether double arithmetic takes three operands.
    static bool hasAvx()
    {
#if defined(__x86_64__)
        static const bool avx = __builtin_cpu_supports("avx");
        return avx;
#else
        return true;
#endif
    }
    /// xmm`x` as a boxed double in rax; every NaN becomes the canonical one.
    void boxDouble(int x) { boxDoubleTo(RAX, x); }
    void boxDoubleTo(Reg dst, int x, bool tame = false)
    {
        Label ok;
        a_.movqFromX(dst, x);
        if (tame) {
            a_.add(dst, RBP);
            return;
        }
        a_.ucomisd(x, x);
        a_.jcc(CNP, ok);
        a_.movImm(dst, kCanonicalNaN);
        a_.bind(ok);
        a_.add(dst, RBP);
    }

    void callStep(std::uint32_t i)
    {
        a_.movImm(RSI, i);
        callShared(Site::Step, step_);
    }
    void emitStep(std::uint32_t i)
    {
        sideDoor();
        savePool(i);
        callStep(i);
        a_.cmpI(RAX, std::int32_t(kStepFall));
        a_.jcc(CNE, tail_);
        restorePool(i);
        afterGeneric(i);
    }
    /// For a taken backward jump: count down to the next look at the interrupt flag, in the interpreter when it is time.
    void tick(std::uint32_t i)
    {
        if (optimizing()) {
            // The optimizing code may not leave for the interpreter here (its variables are in registers): a stub makes the
            // call that looks at the flag, sets the count again and comes back.
            // Only while the host has an interrupt handler is there anything to count down to: one word says whether
            // it has, and the stub counts.
            tickStubs_.emplace_back(i, Label{});
            Label& stub = tickStubs_.back().second;
            a_.mov(RDX, mem(R12, kVmInterruptSet));
            a_.cmpI32(mem(RDX, 0), 0);
            a_.jcc(CNE, stub);
            tickBack_.emplace_back(Label{});
            a_.bind(tickBack_.back());
            return;
        }
        a_.mov32(RDX, mem(R12, kVmTicks));
        a_.aluI32(5, RDX, 1);
        a_.jcc(CE, slow(i));
        a_.mov32(mem(R12, kVmTicks), RDX);
    }
    /// Go to instruction `target` from the jump at `i`.
    /// A forward jump to an instruction nothing else reaches: what is known as it leaves holds there (the first such jump
    /// of an instruction knows the least).
    void snapFacts(std::uint32_t i, std::uint32_t target)
    {
        if (optimizing() && target > i && target < singlePred_.size() && singlePred_[target] == std::int64_t(i) &&
            !factSnaps_.count(target))
            factSnaps_[target] = FactSnap{factShape_, factAux_, factInl_, factSet_, factCode_, factValid_, factNum_, factArr_, dirty_};
    }
    void go(std::uint32_t i, std::uint32_t target)
    {
        if (way_) {
            a_.jmp(*way_);
            return;
        }
        snapFacts(i, target);
        if (target <= i) {
            tick(i);
            if (!optimizing() && vm_.tier2Threshold > 0)
                emitCounter(i, target);
        }
        a_.jmp(at_[target]);
    }
    /// Jump to `target` if `cond` holds.
    void goIf(Cond cond, std::uint32_t i, std::uint32_t target)
    {
        if (way_) {
            a_.jcc(cond, *way_);
            return;
        }
        if (target > i) {
            snapFacts(i, target);
            a_.jcc(cond, at_[target]);
            return;
        }
        Label skip;
        a_.jcc(Cond(cond ^ 1), skip);
        go(i, target);
        a_.bind(skip);
    }
    /// The flags at `m` those of a function of the program (not a native one) of the realm this code is of: equal when so.
    /// In the first realm that is one test, of the native bit and the realm's bits together; `scratch` is written in another.
    void testScriptHere(const Mem& m, Reg scratch)
    {
        const std::uint32_t realm = seen_ ? seen_->realmBits : look_ ? look_->realm.bits : vm_.realmBits;
        if (!realm) {
            a_.testI32(m, JSFunction::kNative | JSFunction::kRealmMask);
            return;
        }
        a_.mov32(scratch, m);
        a_.aluI32(4, scratch, std::int32_t(JSFunction::kNative | JSFunction::kRealmMask));
        a_.aluI32(7, scratch, std::int32_t(realm));
    }
    /// To `no` unless `r` holds a function in JavaScript of this realm (`JNotScriptFn`). Uses rdi.
    void scriptFnTest(Reg r, Label& no)
    {
        needObject(r, no);
        a_.cmpI8(mem(r, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, no);
        testScriptHere(mem(r, kFnFlags), RDI);
        a_.jcc(CNE, no);
    }

    /// To `no` unless `r` holds an ordinary object or a proxy (`JNotPlainIter`). Uses rdi.
    void plainIterTest(Reg r, Label& no)
    {
        needObject(r, no);
        Label yes;
        a_.movzx8(RDI, mem(r, kHdrCls));
        a_.aluI32(7, RDI, std::int32_t(ObjClass::Plain));
        a_.jcc(CE, yes);
        a_.aluI32(7, RDI, std::int32_t(ObjClass::Proxy));
        a_.jcc(CNE, no);
        a_.bind(yes);
    }

    /// The callee in register `base` (in rax) a bound function whose target is a script function and which has `k` bound
    /// arguments: the target, the bound `this` and the bound arguments put in the window (the call's `argc` arguments moved
    /// up by `k`), as `unwrapBound` does. Anything else goes to `bad` with the window as it was. Clobbers every
    /// caller-saved register.
    void boundIntoWindow(std::uint32_t i, unsigned base, unsigned argc, unsigned k, Label& bad)
    {
        auto rare = [&] {
            a_.mov(RCX, mem(RAX, kObjSlots));
            a_.mov(RCX, mem(RCX, -16));
        };
        a_.mov(RAX, R(base));
        a_.testI32(mem(RAX, kFnFlags), JSFunction::kBound);
        a_.jcc(CE, bad);
        a_.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
        a_.jcc(CE, bad);
        rare();
        a_.mov(RSI, mem(RCX, kRareBoundArgs));
        if (k == 0) {
            a_.test(RSI, RSI);
            a_.jcc(CNE, bad);
        } else {
            a_.test(RSI, RSI);
            a_.jcc(CE, bad);
            a_.cmpI32(mem(RSI, kArrayLength), std::int32_t(k));
            a_.jcc(CNE, bad);
        }
        a_.mov(RDX, mem(RCX, kRareBoundTarget));
        needObject(RDX, bad);
        a_.cmpI8(mem(RDX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, bad);
        testScriptHere(mem(RDX, kFnFlags), RDI);
        a_.jcc(CNE, bad);
        if (k && base + 2 + argc + k > code_->nregs) {
            // Past the frame's registers: only where the stack is filled (`VM::fillStack`), as for the callee's frame.
            a_.lea(RDI, R(base + 2 + argc + k));
            a_.alu(7, RDI, mem(R12, kVmStackInit));
            a_.jcc(CA, bad);
        }
        if (!def_) {
            // What the moved arguments land on, and the `this` the call had, let go (each left undefined, so the long way
            // can still be taken). The bound function itself keeps its count in `base` till the end.
            bool released = false;
            for (unsigned j = 0; j < k; ++j) {
                const unsigned reg = base + 2 + argc + j;
                if (windowPlain(i, reg))
                    continue;
                a_.mov(RSI, R(reg));
                a_.mov(R(reg), std::int32_t(kUndefined));
                release(RSI);
                released = true;
            }
            a_.mov(RSI, R(base + 1));
            a_.mov(R(base + 1), std::int32_t(kUndefined));
            release(RSI);
            released = true;
            if (released) {
                a_.mov(RAX, R(base));
                rare();
            }
        }
        for (unsigned j = argc; j-- > 0;) {
            a_.mov(RSI, R(base + 2 + j));
            a_.mov(R(base + 2 + k + j), RSI);
        }
        if (k) {
            a_.mov(RDX, mem(RCX, kRareBoundArgs));
            a_.mov(RDX, mem(RDX, kArrayElems));
            for (unsigned j = 0; j < k; ++j) {
                a_.mov(RSI, mem(RDX, std::int32_t(8 * j)));
                if (!def_)
                    retain(RSI);
                a_.mov(R(base + 2 + j), RSI);
            }
        }
        a_.mov(RSI, mem(RCX, kRareBoundThis));
        if (!def_)
            retain(RSI);
        a_.mov(R(base + 1), RSI);
        a_.mov(RSI, mem(RCX, kRareBoundTarget));
        if (!def_)
            retain(RSI);
        a_.mov(R(base), RSI);
        if (!def_)
            release(RAX);
    }
    bool windowPlain(std::uint32_t i, unsigned reg) const
    {
        if (ssa_)
            return reg < ssaPlainWin_.size() && ssaPlainWin_[reg];
        return optimizing() && ((reg < plainRegs_.size() && plainRegs_[reg]) || plainAt(i, reg));
    }
    /// The SSA tier, at a call: the frame registers whose slots hold no cell (`windowPlain`).
    std::vector<std::uint8_t> ssaPlainWin_;
    /// The registers of a call's parameters that it has no argument for, `r9` the callee's registers.
    void clearWindow(unsigned argc)
    {
        // Dead temporaries of the caller: nothing counted to let go of. The parameters there is no argument for (`rcx`
        // the callee's block) become undefined; its code sees to its other registers.
        Label next, done;
        a_.movzx16(RDI, mem(RCX, kCbNparams));
        a_.bind(next);
        a_.aluI32(7, RDI, std::int32_t(argc));
        a_.jcc(CBE, done);
        a_.mov(mem(R9, RDI, 8), std::int32_t(kUndefined));
        a_.aluI32(5, RDI, 1);
        a_.jmp(next);
        a_.bind(done);
    }
    void clearReg(unsigned r)
    {
        if (def_ || (r < plainRegs_.size() && plainRegs_[r])) {
            a_.mov(R(r), std::int32_t(kUndefined));  // never a cell here (`plainRegs_`)
            return;
        }
        a_.mov(RDX, R(r));
        a_.mov(R(r), std::int32_t(kUndefined));
        release(RDX);
    }

    void emit(std::uint32_t i);
    void emitTails();
    void arith(std::uint32_t i, const Ins& in);
    void append(std::uint32_t i, const Ins& in);
    bool truncatedUse(std::uint32_t i);
    void arithImm(std::uint32_t i, const Ins& in);
    void compare(std::uint32_t i, const Ins& in);
    void jumps(std::uint32_t i, const Ins& in);
    bool big_ = false;  ///< BigInts have been met in this function: code for them in line
    bool bigCall(std::uint32_t i, const Ins& in, Label& bad, Label& done);
    void needBigInts(Label& no);
    void bigEqual(Label& eq, Label& neq, Label& bad);
    void bigOrder(Op op, Label& yes, Label& no, Label& bad);
    void strictCore(Label& eq, Label& neq, Label& bad);
    void strictJump(std::uint32_t i, const Ins& in);
    void looseCore(Label& eq, Label& neq, Label& bad);
    void truth(Reg v, Label& yes, Label& no);
    void typeOf(std::uint32_t i, const Ins& in);
    void strictValue(std::uint32_t i, const Ins& in);
    void instanceOfOp(std::uint32_t i, const Ins& in);
    void getProp(std::uint32_t i, const Ins& in);
    void putProp(std::uint32_t i, const Ins& in);
    void getElem(std::uint32_t i, const Ins& in);
    void getSuperProp(std::uint32_t i, const Ins& in);
    void callSpread(std::uint32_t i, const Ins& in);
    void accessorCall(std::uint32_t i, const Ins& in, const CodeLook::Prop& p, bool set);
    void putElem(std::uint32_t i, const Ins& in);
    void defPrivate(std::uint32_t i, const Ins& in);
    void cachedRead(std::uint32_t i, const Ins& in, const InlineCache* ic, Label& bad);
    void megaProbe(std::uint32_t i, const Ins& in, const InlineCache* ic, Key key, Label& bad, bool cached = false);
    bool megaTable();
    void megaFind(Label& bad);
    void wordName();
    void slotLoad();
    void cachedWrite(std::uint32_t i, const Ins& in, const InlineCache* ic, Label& done, Label& bad);
    void megaPut(std::uint32_t i, const Ins& in, Label& bad);
    void trapCall(std::uint32_t i, Label& join);
    /// The one trap that instruction `at`, an operation on a proxy, has run: the function by `CodeBlock::rootId`, and where the handler has it.
    struct TrapSite
    {
        std::uint32_t at, root;
        VM::TrapPlace place;
        std::uint16_t params;
        bool newTarget;
    };
    std::vector<TrapSite> trapSites_;
    std::uint32_t trapSite(std::uint32_t i);
    void trapDirect(std::uint32_t i, const TrapSite& t, unsigned which, Label& other, Label& done);
    void putPropKnown(const Ins& in, std::uint32_t shape, std::uint32_t index, std::uint32_t next, ValidityCell* validity, Label& bad);
    void addSlot(std::uint32_t shape, std::uint32_t index, Label& bad);
    void addSlotOf(std::int32_t aux, std::uint32_t index, Label& bad);
    void ret(std::uint32_t i, const Ins& in, bool numberInRax = false, const std::vector<std::uint64_t>* dirty = nullptr);
    void retDeferred(std::uint32_t i, const Ins& in, bool numberInRax, bool constructs, const std::vector<std::uint64_t>* dirty);
    /// Per instruction: the registers that may have been written since the frame began (one bit each), or empty when
    /// that is not known (`planDirty`). Those that were not are undefined still, and a return leaves them be.
    std::vector<std::vector<std::uint64_t>> dirtyIn_;
    void planDirty();
    bool emitReturnCopy(std::uint32_t i);
    std::vector<std::uint8_t> paramWritten_;  ///< per parameter register: some instruction writes it
    /// R11 = the frame after the top one (R13): from the address, so that nothing waits on the top's last store.
    void topFrame() { a_.lea(R11, mem(R13, std::int32_t(sizeof(Frame)))); }
    void genStep(std::uint32_t i, const Ins& in, Label& other, Label& done);
    void genOp(std::uint32_t i, const Ins& in);
    void genEnd();
    void generatorTest(Reg gen, Reg next, JSValue uid, Label& no);
    void noteMade(std::uint32_t i);
    void noteCalled(std::uint32_t i);
    void needCallTables() { needCallTables(code_); }
    // ---- code all functions share (site_stubs.inc) ----
    bool sites_ = false;  ///< the baseline code of a block, whose sites call it
    bool sitesWritten_ = false;  ///< the shared code itself, which is no one VM's
    Label left_;
    bool sitesReady() { return sitesReady(vm_, code_); }
    void site(Site s, std::uint32_t i);
    void siteCall(Site s);
    void callShared(Site s, Label& own);
    void tailCode();
    void returnCode(bool constructs, bool numberInRax);
    static bool siteOf(HelperFn helper, Site& s);
    bool shortSite(std::uint32_t i, const Ins& in);
    static constexpr unsigned kNoReg = ~0u;
    unsigned have_ = kNoReg, made_ = kNoReg;  ///< the frame register whose value is in `haveIn_` too; what this instruction leaves so
    Reg haveIn_ = RAX, madeIn_ = RAX;
    void operands(unsigned x, unsigned y = kNoReg, unsigned z = kNoReg);
    void result(unsigned dst, Reg v = RAX);
    /// Register `dst` was written from rax.
    void makes(unsigned dst)
    {
        if (sites_)
            made_ = dst, madeIn_ = RAX;
    }
    bool takes(std::uint32_t i, unsigned r) const;
    bool spreadSite(std::uint32_t i, Label& exc);
    bool callSite(std::uint32_t i, Label& exc);
    bool shortGet(std::uint32_t i, const Ins& in);
    bool shortPut(std::uint32_t i, const Ins& in);
    bool shortElem(std::uint32_t i, const Ins& in);
    bool shortPrivate(std::uint32_t i, const Ins& in);
    bool shortCompare(std::uint32_t i, const Ins& in);
    bool shortArith(std::uint32_t i, const Ins& in);
    void emitLeft();
    void plainHoles(Reg tmp, Label& bad);
    void writeSites(void** table);
    void writeCallSite(std::int32_t* at, Label& interpreter, bool spread, bool apply = false);
    void writeElemSites(std::int32_t* at, Label& helper, Label& helperRead);
    friend void* const* siteTable(VM& vm, CodeBlock* code);
    void ssaGenOp(std::uint32_t i);
    static Mem genField(Reg obj, std::int32_t field);
    void yieldInLine(std::uint32_t i, const Ins& in);
    void awaitedValue(Reg v);
    void asyncEntered(Label& on);
    void asyncLeft();
    void awaitedTest(Reg v, Label& no, Label& yes);
    void resultAtOnce(Label& no);
    void call(std::uint32_t i, const Ins& in);
    void getGlobal(std::uint32_t i, const Ins& in);
    void putGlobal(std::uint32_t i, const Ins& in);
    void initProp(std::uint32_t i, const Ins& in);

    // ---- the SSA tier (ssa_emit.inc); `ssa_` is null otherwise ----
public:
    Tier2Code* compileSsa(ssa::Graph& g, Tier1Code* base);
    void lirBuild(const ssa::Graph& g, lir::Func& f);
    void lirPlan(const ssa::Graph& g);
    bool ssaQuietStore(std::uint32_t i, std::uint32_t vx) const;
    std::vector<std::uint8_t> lirGone_;     ///< per element access in place: its checks are not needed (`lir::checkElim`)
    std::vector<std::uint8_t> lirChecked_;  ///< per plain element read: a later access relies on its checks
    bool ssaSpecLoad(std::uint32_t i);
    bool ssaSpecCall(std::uint32_t i);
    bool ssaElemQuiet(std::uint32_t i) const;
    bool ssaElemMixed(std::uint32_t i) const;
    const char* ssaWhy_ = "";
    WaitingFrame waiting_;
    int ssaOn_ = 2;  ///< SCRIPT_VM_SSA: 1 every instruction through the frame, 2 the fast paths too

private:
    const ssa::Graph* ssa_ = nullptr;
    /// The graph tier (graph_emit.inc): a template that runs in its code, and where its long way comes back (an instruction
    /// may be there more than once).
    friend struct GraphLower;
    friend struct GraphEmit;
    friend struct GraphJob;
    bool graph_ = false;
    const GraphSeen* seen_ = nullptr;  ///< while a helper may be writing the code
    Label* back_ = nullptr;
    Label* way_ = nullptr;  ///< where the jump being emitted goes, for the graph tier (null: `at_` of its target)
    bool ssaCtor_ = false;  ///< made for frames `new` makes too
    /// Registers from the frame's first to past the largest frame a direct call pushes (`ssaDirectCall`); 0 for none.
    /// The ways in check the stack limits for that once, and the calls do not.
    std::uint32_t limitNeed_ = 0;
    void ssaEntryLimits(Reg regs, Reg frame, std::int32_t drop, Label& out);
    /// Per instruction: a read whose value is known from one before it (`ssaLoadElim`), which is its value then.
    std::vector<std::uint8_t> elim_;
    /// Per value, where it is first and last needed, and per instruction, where its operands are read (the plan's numbering).
    std::vector<std::int32_t> firstPos_, lastPos_, usePos_;
    /// What a loop's head is aligned to (0: not).
    std::int32_t loopAlign_ = []() {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (const char* e = std::getenv("SSA_LOOPALIGN"))
            return std::int32_t(std::atoi(e));
#endif
        return std::int32_t(16);  // (32 and 64 measured no better over the micro suite)
    }();
    /// A value that lives in a slot is in a register too, for instructions of one block that clobber none: from the
    /// instruction that makes it (`def`) or first reads it there to the last that reads it.
    struct Keep
    {
        std::uint32_t v;
        std::int32_t from, to;
        bool def;
        int reg;
    };
    std::vector<Keep> keeps_;          ///< by `from`
    std::size_t keepNext_ = 0;
    std::vector<std::size_t> keepOn_;  ///< those in their registers here
    std::vector<std::int32_t> blockEnd_;
    void ssaPlanKeeps(const ssa::Graph& g, const std::vector<std::int32_t>& first, const std::vector<std::int32_t>& last,
                      const std::vector<std::int32_t>& clob, const std::vector<std::pair<std::int32_t, std::int32_t>>& blockPos,
                      const std::vector<std::vector<std::int32_t>>& uses);
    void ssaKeepsDrop(std::int32_t pos);
    void ssaKeepsAt(std::int32_t pos);
    void ssaKeepsDefined(std::int32_t pos);
    void ssaKeepsEnd();
    std::uint32_t curIns_ = 0;  ///< the instruction being emitted
    /// A compare whose boolean only the jump that ends its block tests (`ssaFusedJump`): the jump (none: `~0u`), and the
    /// condition the flags hold for true. No code between the two changes the flags.
    std::uint32_t fusedAt_ = ~0u;
    Cond fusedCond_ = CE;
    std::uint32_t ssaFusedJump(std::uint32_t i) const;
    /// Finds those reads, given what `ssaPlan` decided, and makes the earlier values theirs in the graph; false when none.
    bool ssaLoadElim(ssa::Graph& g);
    /// Where an SSA value is: a constant (no code makes it), or a stack slot of this code's frame.
    struct SVal
    {
        std::int32_t slot = -1;
        bool isConst = false;
        std::uint64_t bits = 0;
        std::uint8_t rep = 0;   ///< kRepTagged, kRepI32 or kRepF64
        std::int8_t reg = -1;   ///< its register for its whole life (a Reg, or an xmm number for a double), or -1
    };
    static constexpr std::uint8_t kRepTagged = 0, kRepI32 = 1, kRepF64 = 2;
    std::int32_t moveRoom_ = 0;  ///< bytes pushed below the slots while a parallel move holds its values there
    std::vector<std::uint8_t> native_;   ///< per instruction: done in place (nothing is clobbered), as planned
    std::vector<std::uint8_t> intArith_, dblArith_;  ///< per instruction: planned int32 / double arithmetic
    /// Per register: its slot can never hold a cell (every value of it is a number, it is no call's argument; an OSR entry
    /// clears an old cell there). A return or a call window overwrites it without a look.
    std::vector<std::uint8_t> neverCell_;
    std::vector<std::uint8_t> nonNeg_;  ///< per value: an int32 that is never below zero (no -0 to make, no sign to check)
    std::vector<std::uint8_t> wrapOk_;  ///< per value: an int32 add whose every use truncates to int32 (it may wrap)
    /// Per value: an int32 step by one (`i++`, `i--`) that cannot overflow, as the loop's test bounds its operand
    /// (`i < n` with `n` an int32 on every way to the loop's head, or on the only way to the step).
    std::vector<std::uint8_t> noOvf_;
    std::vector<std::uint8_t> noBound_;  ///< per element read in place: the loop's test has put its index below the length
    /// (value, shape, slot) of objects whose slot holds a number now: read as one or stored into in this block, with
    /// nothing since that could store a cell there (`ssaForgetShapes`, a store of a value that may be one).
    std::vector<std::array<std::uint32_t, 3>> slotNum_;
    /// Per phi such a step relies on: 1 it is below the largest int32, 2 above the smallest. The ways in from other code
    /// at its loop's head test that (the ways from this code are the tests themselves).
    std::vector<std::uint8_t> ovfGuard_;
    std::vector<std::uint8_t> zeroOk_;  ///< per value: an int32 product no use of which tells a negative zero from zero
    bool hasLoc(std::uint32_t v) const { return sval_[v].slot >= 0 || sval_[v].reg >= 0; }
    void storeTagged(std::uint32_t v, Reg src);
    void loadI32(std::uint32_t v, Reg dst, Label* bad);
    void loadF64(std::uint32_t v, int x, Label* bad);
    /// An overflow of an add made over its first operand: the operand is put back before the exit.
    struct Undo
    {
        Label label;
        Label* bad;
        bool add;
        Reg to;
        int from;  ///< a register, or -1: `imm`
        std::int32_t imm;
    };
    LazyDeque<Undo> undos_;
    void ssaDefI32(std::uint32_t i, Reg from = RAX);
    Reg defI32Reg(std::uint32_t i) const;
    int defF64Reg(std::uint32_t i) const;
    void ssaDefF64(std::uint32_t i, int x, bool tame = false);
    bool ssaArithF64(std::uint32_t i);
    bool ssaNative(std::uint32_t i);
    bool ssaPutFast(std::uint32_t i) const;
    bool ssaGlobalFast(std::uint32_t i) const;
    bool ssaPlan(const std::vector<std::vector<ssa::Bits>>& liveAfter);
    int ssaElemPlan(std::uint32_t i, bool put, ElemKind* kind);
    std::uint8_t ssaElemKinds(std::uint32_t i) const;
    void ssaKindReads(std::uint32_t i, std::uint32_t vb, Reg o, Reg index, std::uint8_t kinds, Label& bad, Label& missing,
                      Label& other, Label& done);
    LazyDeque<std::function<void()>> ssaStubs_;  ///< short ways that seldom run, emitted after the function's code
    bool ssaGetElem(std::uint32_t i);
    bool ssaArrayIterPristine();
    void ssaIter(std::uint32_t i);
    Mem ssaIndexed(Reg base, Reg index, std::uint8_t scale) const;
    Reg ssaIndex(std::uint32_t v, Label& bad);
    void ssaNeedTyped(std::uint32_t v, Reg r, ElemKind kind, Label& bad);
    Mem ssaTypedPlace(std::uint32_t i, std::uint32_t vb, std::uint32_t vi, ElemKind kind, Label& bad);
    bool ssaPutElem(std::uint32_t i, const ssa::Bits& liveAfter);
    void ssaNeedArray(std::uint32_t v, Reg r, ObjClass cls, Label& bad);
    void ssaIn(std::uint32_t i);
    void loadToInt32(std::uint32_t v, Reg dst, Label& bad);
    std::vector<std::vector<std::pair<std::uint32_t, int>>> loopCache_;  ///< per loop header: (value, register)
    std::vector<std::uint32_t> loopLast_;                                ///< per cached loop header: its last block
    std::vector<std::pair<std::uint32_t, std::int8_t>> cacheSaved_;
    /// Per loop header with `LoopGuards::nums`: (boxed value, the xmm that holds it as a double from the head to the
    /// loop's last block); `numOn_`: those of the loop being made.
    std::vector<std::uint64_t> hoistedIs_;  ///< per value: the bits a read on the way into its loop checked it to be (0: none)
    std::vector<std::vector<std::pair<std::uint32_t, int>>> ssaLoopNums_;
    std::vector<std::pair<std::uint32_t, int>> numOn_;
    int numRegOf(std::uint32_t v) const
    {
        for (const auto& [n, x] : numOn_)
            if (n == v)
                return x;
        return -1;
    }
    std::uint32_t cacheEnd_ = 0;
    /// The SSA code keeps values in R21 and R22 (arm64 x25, x26), which the code that called it may keep its own in
    /// across the call: saved in two slots (from `keptSlot_`) where the code is entered, and put back on each way out. No
    /// other code writes them, so a value there stays across calls, helpers and templates (`ssaPlan`).
    bool usesKept_ = false;
    std::int32_t keptSlot_ = 0;
    bool usesX29_ = false;  ///< the same of x29, which only the graph tier's code has values in
    void ssaKeptSave()
    {
        if (usesKept_) {
            a_.mov(mem(RSP, 8 + 8 * keptSlot_), R21);
            a_.mov(mem(RSP, 16 + 8 * keptSlot_), R22);
        }
#if defined(__aarch64__)
        if (usesX29_)
            a_.rawMem(A64::At::StrX, 29, 28, 24 + 8 * keptSlot_);
#endif
    }
    void ssaKeptRestore()
    {
        if (usesKept_) {
            a_.mov(R21, mem(RSP, 8 + 8 * keptSlot_));
            a_.mov(R22, mem(RSP, 16 + 8 * keptSlot_));
        }
#if defined(__aarch64__)
        if (usesX29_)
            a_.rawMem(A64::At::LdrX, 29, 28, 24 + 8 * keptSlot_);
#endif
    }
    void ssaLoadLoopCache(std::uint32_t h, Label* bad = nullptr);
    /// Per loop header: checks on each way in from before the loop, whose facts hold in all of it (an SSA value's kind
    /// never changes). `ints`: phis made int32 whose input from before the loop is checked; `arrays`, `typed`: values the
    /// loop does not write that it reads elements of.
    using KindGuard = std::pair<std::uint32_t, std::uint8_t>;  ///< a value and `kVIntArr` or `kVNumArr`
    struct LoopGuards
    {
        std::vector<std::uint32_t> ints, arrays, typed;
        std::vector<std::uint32_t> intParams;  ///< parameters the loop reads and does not write, profiled int32 only
        /// Boxed values from before the loop, in registers it does not write, that its sums and products read as doubles:
        /// checked to be numbers on the way in and unboxed there once, into a register the loop keeps (`ssaLoopNums_`).
        std::vector<std::uint32_t> nums;
        std::vector<std::uint32_t> globals;    ///< `GetGlobal`s of the loop read once, on the way in (`ssaHoisted_`)
        /// Values the loop does not write that its string reads take for strings (`s[i]`, `s.charCodeAt(i)`): checked
        /// once on the way in, and the reads in the loop (and `s.length`) check nothing (`ssaStrKnown`).
        std::vector<std::uint32_t> strs;
        /// In a loop that changes no shape (`ssaLoopKeepsShapes`): the slots of String.prototype its method reads read,
        /// with what they hold now, checked once on the way in (the prototype's shape, then each slot); the reads in the
        /// loop are those values (`protoKnown_`).
        std::vector<std::pair<std::uint32_t, std::uint64_t>> protoSlots;
        /// Arrays of int32s or of doubles whose kind is checked on the way in. The loop's code reaches the runtime by its
        /// cold paths only, and each checks them again after its call (`emitColdPaths`).
        std::vector<KindGuard> kinds;
        /// Objects the loop reads a property of in one shape and does not replace, in a loop that changes no shape
        /// (`ssaLoopKeepsShapes`): the shape is checked once on the way in, and the reads in the loop check nothing.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> shapes;
        /// In such a loop too: own data properties of those objects the loop reads (it stores none), read once on the way
        /// in after the shape (`ssaHoisted_`); the reads in the loop are those values.
        /// As `Prop::index`: not a slot but the `length` of an array (`Prop::shape` is 0), read on the way in when the loop
        /// stores nothing and so changes no array.
        static constexpr std::uint32_t kLenIndex = 0xFFFFFFFFu;
        struct Prop
        {
            std::uint32_t at, obj, shape, index;
            /// A number slot the loop stores too, by one store of its head block after this read, of this object
            /// (`o.x = o.x + d`): the value stored, which is what the slot holds on each way back, so the read's value
            /// takes it there (as a phi would) and the slot is read on the way in only. The store stays where it is.
            std::uint32_t carry = ssa::kNone;
            /// The function the slot is checked to hold on the way in (0: none): the callee of a Math call the loop makes
            /// in place, which then compares nothing (`hoistedIs_`).
            std::uint64_t expect = 0;
        };
        std::vector<Prop> props;
        /// The `JNotCode`s of the loop that test such a value and leave the code when they fail: tested on the way in
        /// instead (`codeKnown_`).
        std::vector<std::uint32_t> codes;
        /// The `New`s made in place of a constant constructor in such a loop: their tests made on the way in (`newKnown_`).
        std::vector<std::uint32_t> news;
        /// The box the loop keeps in `kPromX` (`promBox_`): read there on the way in, checked unwatched and holding no cell.
        std::uint32_t box = ssa::kNone;
        /// In such a loop too: a value the loop does not replace and the `JNotGetter` that tests it (a prototype getter run
        /// in place). The test is made once on the way in (shape, validity, the holder's slot); the site tests nothing
        /// (`getterKnown_`).
        std::vector<std::pair<std::uint32_t, std::uint32_t>> getters;
        /// The instructions of the miss paths of the tested `JNotGetter`s in the loop (their own and an enclosing loop's), as
        /// [from, to): not run in the loop, so its scans pass over them (`ssaLoopNext`).
        std::vector<std::pair<std::uint32_t, std::uint32_t>> miss;
        /// The global object's epoch, checked once on the way in: the loop stores no global and runs only its own code
        /// (its cold paths check it again after their call), so its reads of constant globals check nothing.
        bool epoch = false;
    };
    /// The instructions of the loops whose epoch is checked on the way in (`LoopGuards::epoch`), as [start, end).
    std::vector<std::pair<std::uint32_t, std::uint32_t>> epochLoops_;
    bool ssaEpochKnownAt(std::uint32_t i) const
    {
        for (const auto& [from, to] : epochLoops_)
            if (from <= i && i < to)
                return true;
        return false;
    }
    std::vector<std::uint8_t> ssaHoisted_;  ///< per instruction: a `GetGlobal` or `GetProp` read before its loop
    std::vector<std::uint8_t> slotCarried_;  ///< per value: that of a read with `LoopGuards::Prop::carry`
    /// The other stores of a loop into a carried slot, through another value than the carried read's object, each with
    /// that object: the store leaves the code when the two are one object (`ssaNotSame`), so the register stays right.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> aliasChecks_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> notSame_;  ///< pairs of values checked in this block
    void ssaNotSame(std::uint32_t i, std::uint32_t v);
    /// A constant object (a global that stays, a function's own object) is a value of its own wherever it is read. Per
    /// instruction of a loop whose way in checks such an object's shape (`LoopGuards::shapes`, under the first value of
    /// the object the loop reads through): that value and the shape, which the read or store here takes as known.
    /// Per value: the value of its object that the checks and `slotNum_` go by.
    std::vector<std::uint32_t> constSiteRep_, constSiteShape_, constRep_;
    void ssaConstShape(std::uint32_t i, std::uint32_t v);
    std::uint32_t slotObj(std::uint32_t v) const { return v < constRep_.size() && constRep_[v] != ssa::kNone ? constRep_[v] : v; }
    std::vector<std::uint32_t> strLoops_;   ///< the loop headers that have `LoopGuards::strs`
    void ssaHoistedProp(const LoopGuards::Prop& p, Label& bad, bool checkShape);
    std::vector<std::uint8_t> codeKnown_;  ///< per instruction: a `JNotCode` tested on the way into its loop
    std::vector<std::uint8_t> newKnown_;   ///< per instruction: a `New` tested on the way into its loop
    void ssaCodeIs(std::uint32_t vf, CodeBlock* callee, std::uint64_t uid, Label& no);
    void ssaCodeTest(std::uint32_t j, Label& no);
    std::vector<std::uint8_t> protoKnown_;  ///< per instruction: a String.prototype method read of `LoopGuards::protoSlots`
    std::vector<std::uint8_t> getterKnown_;  ///< per instruction: a `JNotGetter` of `LoopGuards::getters`
    void ssaGetterGuard(std::uint32_t v, std::uint32_t i, Label& bad);
    bool ssaSureCodeTest(std::uint32_t p) const;
    bool ssaGetterMiss(std::uint32_t i, std::uint32_t& from, std::uint32_t& to) const;
    /// The instruction after `i` in a scan of loop `h`, past the miss paths its tests on the way in rule out.
    std::uint32_t ssaLoopNext(std::uint32_t h, std::uint32_t i) const
    {
        i = opt::nextOf(*code_, i);
        for (bool moved = true; moved;) {
            moved = false;
            for (const auto& [from, to] : loopGuards_[h].miss)
                if (i == from) {
                    i = to;
                    moved = true;
                }
        }
        return i;
    }
    void ssaProtoGuards(const LoopGuards& lg, Label& bad);
    bool ssaCalleeKnown(std::uint32_t v, JSFunction* f) const;
    /// Whether `v` is a string at the instruction being emitted: a loop around it checked that on the way in. (A string is
    /// a string for its life; joining a rope or widening its bytes changes the cell in place, not what it is.)
    bool ssaStrKnown(std::uint32_t v) const
    {
        for (std::uint32_t h : strLoops_) {
            const ssa::Block& hb = ssa_->blocks[h];
            if (hb.start <= curIns_ && curIns_ < hb.loopEnd &&
                std::find(loopGuards_[h].strs.begin(), loopGuards_[h].strs.end(), v) != loopGuards_[h].strs.end())
                return true;
        }
        return false;
    }
    /// `needString` of value `v` in `r`, unless `ssaStrKnown`.
    void needStringV(std::uint32_t v, Reg r, Label& bad)
    {
        if (!ssaStrKnown(v))
            needString(r, bad);
    }
    /// The value register `r` holds right before instruction `j` (kNone when that is not one value).
    std::uint32_t ssaValueBefore(std::uint32_t j, unsigned r) const;
    void ssaPlanStrings();
    /// The read of global `i` into its value's place; `bad` when the global object has changed (`ssaGetGlobal`).
    void ssaGlobalRead(std::uint32_t i, Label& bad);
    std::vector<LoopGuards> loopGuards_;
    void ssaLoopGuards(std::uint32_t from, std::uint32_t to);
    bool ssaSmall(std::uint32_t i, const ssa::Bits& liveAfter);
    void ssaEqualsCore(std::uint32_t i, bool loose, Label& bad, Label& eq, Label& ne);
    void ssaEqualsInt(std::uint32_t i, Reg x, std::int32_t k, bool loose, Label& bad, Label& eq, Label& ne);
    template <class Emit>
    void ssaEqualEdges(std::uint32_t b, bool eqTaken, Emit emit);
    bool intConst(std::uint32_t v) const { return sval_[v].isConst && JSValue::raw(sval_[v].bits).isInt32(); }
    bool ssaTypeOf(std::uint32_t i);
    bool ssaTypeofNumber(std::uint32_t i);
    /// Per `typeof`: whether this compile takes it for "number" (1) or not (2), decided once; 0: not asked yet.
    std::vector<std::uint8_t> typeofTaken_;
    /// Per block: the one way its conditional jump takes, decided before the code runs (`ssa::build`); -1: either.
    std::vector<std::int8_t> ssaWay_;
    /// The blocks whose way a guard stands for: where it fails, the baseline code may take the other one (`ssaDecide`).
    std::vector<std::uint8_t> ssaGuessed_;
    bool ssaDecide(const ssa::Graph& g);
    bool ssaMadeObject(const ssa::Graph& g, std::uint32_t v) const;
    std::uint64_t ssaMadeAs(std::uint32_t v) const;
    bool ssaAbsentConst(const ssa::Graph& g, std::uint32_t i, std::uint64_t* bits);
    void ssaTypeofGuard(std::uint32_t i);
    bool ssaConstStrings(std::uint32_t va, std::uint32_t vb, bool* same) const;
    bool ssaStringConst(std::uint32_t v) const;
    void ssaEqualsString(std::uint32_t i, JSValue k, Label& eq, Label& ne, std::uint32_t other = ssa::kNone);
    bool ssaTypeofConst(std::uint32_t va, std::uint32_t vb, std::uint32_t* v, std::uint64_t* bits);
    template <typename Then>
    void ssaRelation(std::uint32_t i, std::uint32_t va, std::uint32_t vb, std::int32_t imm, bool isImm, Label& bad,
                     Then then);
    void ssaSaveRegs();
    void ssaRestoreRegs();
    std::vector<int> ssaLiveRegs() const;
    std::int32_t ssaSaveRegs(const std::vector<int>& regs);
    void ssaRestoreRegs(const std::vector<int>& regs);
    std::vector<SVal> sval_;
    /// While emitting: the value each register holds (`name_`) and what its frame slot holds (`frame_`, kNone: not known).
    std::vector<std::uint32_t> name_, frame_;
    struct Fact
    {
        std::uint32_t v;
        std::uint8_t bits;
        std::uint32_t shape;
    };
    struct EdgeState
    {
        std::vector<std::uint32_t> frame;
        std::vector<Fact> facts;  ///< what is known of values as the edge leaves, by value
    };
    std::vector<Fact> ssaFacts();
    std::vector<std::vector<Fact>> headerFacts_;  ///< per loop header: what its code takes as known (OSR checks it)
    std::vector<std::vector<EdgeState>> edgeIn_;     ///< per block: the frame state of each forward edge into it
    std::vector<std::vector<std::uint32_t>> headerFrame_;  ///< per loop header: the frame state its code takes as given
    std::vector<Label> blockLabel_;
    bool ssaFailed_ = false;
    Mem slotOf(std::uint32_t v) const
    {
        if (v < virt_.size() && virt_[v])
            virtRead_ = true;  // (an object never made has no place: the code is not taken, `ssaPlanVirtual`)
        return mem(RSP, moveRoom_ + 8 + 8 * sval_[v].slot);
    }
    /// Per value: an object `new` makes in place that nothing reads but what it stored, in its block, and that no allocation
    /// or call meets alive (`ssaPlanVirtual`). It is never made; an exit that finds it live makes it (`scriptVmSsaExit`).
    std::vector<std::uint8_t> virt_;
    struct VirtField
    {
        std::uint32_t index, value;  ///< the slot, and the value stored (none: `bits`, a constant)
        std::uint64_t bits;
    };
    struct VirtObject
    {
        std::uint32_t at, shape, aux;
        std::vector<VirtField> fields;
        /// 0 an object; 1 a box (`fields[0]` what it holds); 2 a function of `child` (`boxes` the values of its variables'
        /// boxes, each a box never made, `fields` what they hold).
        std::uint8_t kind = 0;
        CodeBlock* child = nullptr;
        std::vector<std::uint32_t> boxes = {};
    };
    std::vector<VirtObject> virtObjs_;
    std::vector<std::uint32_t> virtOf_;  ///< per value: its `virtObjs_` entry
    mutable bool virtRead_ = false;
    bool ssaPlanVirtual(const ssa::Graph& g, const std::vector<std::vector<ssa::Bits>>& liveAfter);
    /// The arrays the block being made began to walk (`IterInit` of a plain array, anything else left the code), with no
    /// instruction since that could change one: `state` is the int32 `index`, the next element of `array` to give.
    struct IterFact
    {
        std::uint32_t state, array, index;
    };
    std::vector<IterFact> iterFacts_;
    bool ssaPlanVirtualClosures(const ssa::Graph& g, const std::vector<std::vector<ssa::Bits>>& liveAfter);
    /// A loop's head phi of objects never made (`ssaPlanLoopVirtual`): one of a shape made in place before the loop, one
    /// made in place in it. Its fields are phis; what reads it reads them; an exit makes it, the edge out of the loop too.
    bool ssaPlanLoopVirtual(ssa::Graph& g);
    /// Per value: the values an object made before such a loop stored, alive where it is (its fields' phis take them).
    std::vector<std::vector<std::uint32_t>> virtFeeds_;
    /// A phi of a block after the loop that takes an object never made: made on that edge (`ssaEdge`) into the slot of
    /// the phi's register, then moved.
    void ssaMakeVirtual(std::uint32_t from, std::uint32_t v, unsigned r);
    /// A box an innermost loop writes and reads, kept in `kPromX` (its raw bits) through the loop (`ssaPlanPromBox`):
    /// its reads there are that register, its writes store to it and to the box (the box always holds what it holds, so
    /// an exit needs nothing). No loop: kNone.
    static constexpr int kPromX = 15;
    /// The box a loop from `h` could keep in `kPromX` (`promBox_`), by what it reads and writes alone; kNone.
    std::uint32_t ssaPromCandidate(const ssa::Graph& g, std::uint32_t h);
    std::uint32_t promBox_ = ssa::kNone, promHead_ = 0, promFrom_ = 0, promTo_ = 0;
    std::vector<std::uint8_t> boxProm_;  ///< per instruction: a GetBox or PutBox of `promBox_` in its loop
    std::vector<std::uint8_t> boxF64_;   ///< per GetBox: read as a double (one of a box such a loop may keep; checked)
    void ssaPromBoxLoad(Label& bad);
    bool mayBeCell(std::uint32_t v) const
    {
        return !(vDef_[v] & (kVNotCell | kVInt | kVBool));
    }
    void loadValue(std::uint32_t v, Reg r);
    void ssaSync(std::vector<unsigned> regs, const ssa::Bits& live, const std::vector<std::uint8_t>& clobber);
    std::vector<unsigned> ssaSyncSet(std::vector<unsigned> regs, const ssa::Bits& live,
                                     const std::vector<std::uint8_t>& clobber);
    void ssaSyncEmit(const std::vector<unsigned>& set);
    struct ColdPath
    {
        std::uint32_t i;
        HelperFn helper;
        std::vector<std::uint32_t> name, frame;
        std::vector<unsigned> set;
        std::uint32_t def;
        unsigned dst;
        Label* entry;
        Label* join;
        ssa::Bits liveAfter;
        std::int8_t defReg;  ///< the register `def` is in here (`Keep`)
        struct More
        {
            std::uint32_t def;
            unsigned dst;
            std::int8_t reg;
        };
        std::vector<More> more;  ///< the values of the further registers the helper writes (boxed), as `def`, `dst` and `defReg`
        std::vector<KindGuard> kinds;  ///< what the loops around it take as known (`LoopGuards::kinds`)
        bool epoch = false;             ///< a loop around it takes the epoch as checked (`LoopGuards::epoch`)
        bool promBox = false;           ///< in the loop whose box is kept in a register (`promBox_`): read again after
    };
    std::vector<std::uint8_t> elemNum_;  ///< per GetElem: the elements are taken as int32s (1) or numbers (2)
    LazyDeque<ColdPath> coldPaths_;
    void ssaPairsTest(std::uint32_t i, Label& no);
    void ssaTableIter(Reg iterator, Reg next, std::uint8_t how, Label& other);
    void ssaTableStep(Reg state, Label& cold);
    void ssaIterPair(std::uint32_t i);
    void ssaAsyncRet(std::uint32_t i);
    void ssaColdCall(std::uint32_t i, HelperFn helper, const ssa::Bits& liveAfter, Label& entry, Label& join);
    void emitColdPaths();
    void ssaGeneric(std::uint32_t i, const ssa::Bits& liveAfter);
    void ssaStepJump(std::uint32_t b, std::uint32_t i);
    void ssaEdge(std::uint32_t from, std::uint32_t to, bool last = false);
    bool ssaPlainEdge(std::uint32_t from, std::uint32_t to) const;
    bool ssaPlainBackEdge(std::uint32_t from, std::uint32_t to) const;
    /// `stores`: a store into a property its object has is let be (shapes hold; what such slots hold may change).
    bool ssaLoopKeepsShapes(std::uint32_t h, bool stores = false) const;
    bool ssaPollAtHead() const noexcept { return Asm::kPollAtHead && Asm::kPatchesPoll && !*vm_.interruptSet; }
    void ssaTakePlainEdge(std::uint32_t to);
    bool ssaNextBlock(std::uint32_t from, std::uint32_t to) const;
    void ssaEdgeMoves(std::uint32_t from, std::uint32_t to);
    bool ssaWildCarry(std::uint32_t to, const LoopGuards::Prop& c) const;
    void ssaTameCarries(std::uint32_t to);
    void ssaEnterBlock(std::uint32_t b);
    void emitSsaTails();
    // M2: what is known of values, exits, and the instructions done in place.
    /// Per value: the kind of the typed array it is where `kVTyped` is known of it (0xFF: no such place).
    std::vector<std::uint8_t> typedKind_;
    static constexpr std::uint8_t kVInt = 1, kVObj = 2, kVBool = 4, kVNotCell = 8, kVArray = 16, kVTyped = 32;
    /// An array of int32s, of doubles: true only until the runtime runs, which can change the kind (`ssaForgetShapes`).
    static constexpr std::uint8_t kVIntArr = 64, kVNumArr = 128, kVKinds = kVIntArr | kVNumArr;
    std::vector<KindGuard> ssaKindGuardsAt(std::uint32_t i) const;
    std::vector<std::uint32_t> kindLoops_;  ///< the loop headers that have `LoopGuards::kinds`
    /// Per element access of a constant array whose kind its loop checks on the way in (`LoopGuards::kinds`, under the
    /// first value met for the array): that value and the kind, which the access takes as known (`ssaConstKind`).
    std::vector<std::uint32_t> constKindRep_;
    std::vector<std::uint8_t> constKindBit_;
    void ssaConstKind(std::uint32_t i, std::uint32_t v);
    std::uint8_t ssaKindsOf(std::uint32_t i, std::uint32_t v) const;
    std::vector<std::uint8_t> vDef_;     ///< per value: what its definition proves
    /// Per value that is a double in a register or a slot: 1 when its NaN, if it is one, is one that is boxed by adding
    /// the offset with no test (`boxDoubleTo`): the canonical NaN, and on x86-64 the processor's own as well (0xFFF8...,
    /// what an invalid operation makes there), each with either sign; none of them runs into the tags (`planTame` holds
    /// the older tier to the same). So: a number read from a boxed value, an int32 made a double, and what sums,
    /// differences, products, quotients and square roots make of such values. 2: not so on some way that makes the
    /// value (a double out of a typed array or a C function can be any NaN).
#if defined(__aarch64__)
    static constexpr bool kTameEitherSign = false;  // (a canonical NaN negated is not the canonical one)
#else
    static constexpr bool kTameEitherSign = true;
#endif
    std::vector<std::uint8_t> vTame_;
    bool tameIn(std::uint32_t v) const
    {
        return v == ssa::kNone || sval_[v].isConst || sval_[v].rep != kRepF64 || vTame_[v] == 1;
    }
    std::vector<std::uint8_t> vKnown_;   ///< per value: what is known of it here (forgotten at block heads)
    std::vector<std::uint32_t> vShape_;  ///< per value: its object's shape, known here (0: not known)
    std::vector<std::uint32_t> touched_; ///< values with something in vKnown_ or vShape_ beyond vDef_
    struct SsaExit
    {
        std::uint32_t i;
        std::vector<std::uint32_t> name, frame;
        ssa::Bits live;
        Label label;
        int kind = 0;  ///< 0: before instruction i (it runs in the interpreter); 1: after it (it has run); 2: the code makes way for a new compile; 3: on in the baseline code at i; 4: as 2, a value speculation failed; 7, 8: as 0 and 1, an array of another kind than a loop took as known
    };
    LazyDeque<SsaExit> ssaExits_;
    std::int64_t exitAt_ = -1;
    Label* exitLabel_ = nullptr;
    ssa::Bits liveBefore_;  ///< registers live before the instruction being emitted
    ssa::Bits curLiveAfter_;  ///< and after it
    Label& ssaExit(std::uint32_t i);
    Label& ssaGoOn(std::uint32_t i);
    void ssaImmature(std::uint32_t i);
    /// `new` made in place by the SSA tier: a plain constructor that only stores its arguments and constants into new
    /// properties of `this`.
    struct SsaNew
    {
        JSValue fn, proto;
        std::uint32_t fnShape = 0, shape = 0;
        std::uint8_t aux = 0;
        struct Store
        {
            std::uint32_t index;
            int arg;    ///< the argument (0-based), or -1: `c`, or -2: what `own` holds when it is stored
            JSValue c;
            JSValue* own = nullptr;  ///< a data property of the constructor itself (a static field)
        };
        std::vector<Store> stores;
        std::vector<ValidityCell*> cells;
        std::vector<const Box*> selfBoxes;  ///< upvalues that must hold the constructor
        std::vector<std::pair<const Box*, std::uint64_t>> keyBoxes;  ///< upvalues that must hold these private names
    };
    bool ssaNewPlan(std::uint32_t i, SsaNew* out, JSFunction* of = nullptr);
    bool ssaNew(std::uint32_t i, const ssa::Bits& liveAfter);
    void ssaNewGuards(std::uint32_t vf, SsaNew& p, Label& bad);
    JSValue ssaNewArrayPlan(std::uint32_t i);
    void ssaNewArray(std::uint32_t i, const ssa::Bits& liveAfter);
    /// `o.#x` (a `GetElem` whose site has found the private name): the name and the shape checked, the slot read.
    bool ssaPrivateSite(std::uint32_t i) const;
    bool ssaStringSite(std::uint32_t i) const;
    void ssaStringRead(std::uint32_t i);
    void ssaSmallStrings();
    /// Per instruction: a call of `Math.sqrt` and its kind (`mathOp`), the function the callee is, or was read as from a
    /// global object's own data property; null when the site is not one.
    std::vector<JSFunction*> mathOf_;
    /// Per instruction: a call of a `DataView` method done in place (`ssaViewCall`), the method.
    std::vector<JSFunction*> viewOf_;
    std::vector<JSFunction*> pushOf_;  ///< per Call: `Array.prototype.push` with one argument, or `pop` (`ssaArrayCall`)
    /// Per instruction: a call of a leaf native (`JSFunction::kLeaf`) the SSA code calls itself (`ssaLeafCall`).
    std::vector<JSFunction*> leafOf_;
    JSFunction* ssaLeafCallee(std::uint32_t i, std::uint32_t callee);
    void ssaLeafCall(std::uint32_t i, JSFunction* f);
    JSFunction* ssaViewCallee(std::uint32_t i);
    void ssaViewCall(std::uint32_t i, JSFunction* f);
    void ssaTableCall(std::uint32_t i, JSFunction* f);
    bool ssaTablePut(std::uint32_t i) const;
    void ssaTablePutCall(std::uint32_t i, JSFunction* f);
    bool ssaPromiseSite(std::uint32_t i) const;
    void ssaPromiseCall(std::uint32_t i, JSFunction* f, const ssa::Bits& liveAfter);
    void tableProbe(bool has, ObjClass cls, Label& call, Label& done);
    void arrayPushPop(std::uint32_t i, bool push, Label& cold);
    void ssaHasOwnCall(std::uint32_t i, JSFunction* f);
    JSFunction* ssaArrayCallee(std::uint32_t i);
    void ssaArrayCall(std::uint32_t i, JSFunction* f, const ssa::Bits& liveAfter);
    void ssaTypedSetCall(std::uint32_t i, JSFunction* f);
    /// The most arguments of a Math.min or Math.max that is done in place.
    static constexpr std::uint32_t kMostMinMax = 8;
    /// The most arguments of a leaf native the SSA code calls itself.
    static constexpr std::uint32_t kMostLeafArgs = 4;
    void ssaNumberCall(std::uint32_t i, const Context::NumberEntry& entry, Label& bad);
    JSFunction* ssaMathCallee(std::uint32_t i, std::uint32_t callee);
    /// `x.length` with an empty cache: of a string or an array, read here.
    bool ssaLengthSite(std::uint32_t i) const;
    /// The prototype a method read at `i` goes to when its base is no object: `Number.prototype` where the site's cache
    /// has learned a number (`primitiveMethodRead`), else `String.prototype`.
    JSObject* ssaPrimitiveProto(std::uint32_t i) const;
    /// `s.name` of a string or a number, `name` a data property of that prototype (a method): its index there; -1 when
    /// not one.
    std::int32_t ssaStringProtoIndex(std::uint32_t i) const;
    void ssaStringProtoRead(std::uint32_t i, std::uint32_t index);
    void ssaLength(std::uint32_t i);
    /// `s.charCodeAt(i)`: the function `String.prototype.charCodeAt` is now (`stringCharNative`); null when not one.
    JSFunction* ssaCharCodeCallee(std::uint32_t i);
    void ssaCharCode(std::uint32_t i, JSFunction* f);
    JSFunction* ssaStrTestCallee(std::uint32_t i);
    bool ssaStrTestConst(std::uint32_t i);
    void ssaStrTest(std::uint32_t i, JSFunction* f);
    /// `s.slice(a, b)` or `s.substring(a, b)` (the built-in ones) whose answer only a strict compare with a short constant
    /// string reads (`ssaPlan`): the call answers whether they are equal, and the compare reads that.
    JSFunction* ssaSubEqCallee(std::uint32_t i);
    void ssaSubEq(std::uint32_t i, JSFunction* f);
    std::vector<std::uint32_t> subEqOf_;  ///< per Call: the compare (+1) that alone reads its answer
    std::vector<std::uint32_t> subEqBy_;  ///< per compare: the call (+1) whose answer is whether the two are equal
    std::vector<std::uint64_t> subEqK_;   ///< per such call: the constant it is compared with
    void ssaMathCall(std::uint32_t i, JSFunction* f);
    void ssaPower(std::uint32_t va, std::uint32_t vb, Label& bad);
    /// A property added in place (`PutProp`, `InitProp`): the cache saw the transition, into an inline slot.
    bool ssaAddFast(std::uint32_t i) const;
    void ssaPutAdd(std::uint32_t i);
    void ssaPrivateRead(std::uint32_t i);
    /// The callee a `Call` has always called, by its code's uid (`callProf`), when its frame can be pushed from constants.
    CodeBlock* ssaDirectCallee(std::uint32_t i, bool arrays = false) const;
    static bool callsPlainly(const CodeBlock* C, std::uint32_t argc, bool arrays = false);
    void ssaDirectCall(std::uint32_t i, CodeBlock* C, Label& slow);
    JSObject* ssaInstanceProto(std::uint32_t i) const;
    void ssaInstanceOf(std::uint32_t i, JSObject* want);
    /// The `prototype` of the function in rcx, in slot 2, in place or past the inline slots: to rdx. Clobbers rsi.
    void prototypeSlot()
    {
        Label inPlace, have;
        a_.movzx8(RSI, mem(RCX, kHdrAux));
        a_.aluI32(7, RSI, 3);
        a_.jcc(CAE, inPlace);
        a_.movImm(RDX, 2);
        a_.alu32(5, RDX, RSI);
        a_.mov(RSI, mem(RCX, kObjSlots));
        a_.mov(RDX, mem(RSI, RDX, 8, 0));
        a_.jmp(have);
        a_.bind(inPlace);
        a_.mov(RDX, mem(RCX, kObjInline + 16));
        a_.bind(have);
    }
    void ssaArrayPush(std::uint32_t i);
    void ssaKnow(std::uint32_t v, std::uint8_t bits, std::uint32_t shape = 0);
    void ssaForgetShapes();
    void ssaResetFacts();
    bool known(std::uint32_t v, std::uint8_t bits) const { return (vKnown_[v] & bits) == bits; }
    void needObjV(std::uint32_t v, Reg r, Label& bad);
    void needCellV(std::uint32_t v, Reg r, Label& bad);
    Reg valueReg(std::uint32_t v);
    Reg i32Reg(std::uint32_t v, Reg tmp, Label* bad = nullptr);
    Reg defReg(std::uint32_t i) const;
    void ssaDefIn(std::uint32_t i, Reg d, std::uint8_t bits);
    void ssaDef(std::uint32_t i, std::uint8_t bits);
    void ssaCondEdges(std::uint32_t b, Cond taken, bool last = true);
    bool ssaBranch(std::uint32_t b, std::uint32_t i);
    bool ssaGetProp(std::uint32_t i);
    bool ssaPutProp(std::uint32_t i, const ssa::Bits& liveAfter);
    bool ssaArith(std::uint32_t i);
    bool ssaEquals(std::uint32_t i);
    bool ssaGetGlobal(std::uint32_t i);
    void ssaRet(std::uint32_t i);
    std::vector<std::uint8_t> ssaPlain_;  ///< for `ret`: registers whose slot holds no cell
};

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
        if (!s.saved)
            savePool(s.index);
        // The runtime may run other code: the code leaves after it. Not a `new` made in place, whose long way only
        // constructs with the constructor checked (`inlineNew`).
        const bool gated = optimizing() && borrowInfo_ && !newInline_.count(s.index);
        if (gated)
            borrowGate(true);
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
        restorePool(s.index);
        if (gated) {
            a_.jmp(exitOwnedAfter(s.index));
            continue;
        }
        afterGeneric(s.index);
        a_.jmp(s.back ? *s.back : at_[s.index + length(s.index)]);
    }
    emitLeft();
    if (optimizing())
        emitOptTails();
    if (ssa_)
        emitSsaTails();
    for (auto& stub : ssaStubs_)
        stub();
    for (ColdUndo& u : coldUndos_) {
        a_.bind(u.entry);
        a_.aluI32(5, u.r, u.step);
        a_.jmp(*u.bad);
    }
    for (ColdInt& c : coldInts_) {
        a_.bind(c.entry);
        a_.cvtsi2sd32(c.x, c.v);
        a_.jmp(c.back);
    }
    for (auto& t : throws_) {
        a_.bind(t.second);
        if (optimizing() && borrowInfo_) {
            // The unwinding lets go of every register: unless the gate counted them already.
            Label counted;
            a_.testI8(mem(R13, kFrameBorrow), Frame::kOwned);
            a_.jcc(CNE, counted);
            ownRegs(std::vector<unsigned>(fnBorrow_.begin(), fnBorrow_.end()));
            a_.bind(counted);
        }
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
    if (optimizing() || ssa_ || graph_) {
        // Leaving for the interpreter or the caller: back to the baseline frame first.
        a_.bind(tail_);
        ssaKeptRestore();
        a_.aluI(0, RSP, spill_);
        a_.bind(tailBase_);
        a_.cmpI(RAX, std::int32_t(kStepJump));
        a_.jcc(CE, dispBase_);
        a_.bind(exitBase_);
        a_.leave(RBX, R13, 8);
        a_.ret();
        a_.bind(dispBase_);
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
        if (!def_ || optimizing() || in.c > kMostRope || !ropeStubs(vm_)[in.c]) {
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
        if (void* const stub = def_ && !optimizing() ? appendAllStub(vm_) : nullptr) {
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
        savePool(i);
        a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitPower));
        restorePool(i);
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
        deliver(i, in.a);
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
        sideDoor();
        savePool(i);
        a_.mov(RDI, R12);
        a_.movImm(RSI, i);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&helperThunk<jitForInHas>));
        a_.callC(RAX);
        Label stay;
        a_.aluI32(7, RAX, 1);
        a_.jcc(CE, stay);
        a_.aluI32(7, RAX, 2);
        a_.jcc(CNE, exception(i));
        restorePool(i);
        go(i, target);
        a_.bind(stay);
        restorePool(i);
        a_.bind(fall);
        return;
    }
    case Op::AwaitVal:
        a_.mov(RAX, R(in.b));
        awaitedValue(RAX);
        deliver(i, in.a);
        return;
    case Op::AsyncRet: case Op::AsyncFail: helperOrStep(i, &helperThunk<jitAsyncEnd>); return;
    case Op::GenNew: genNew(i, in); return;
    case Op::AsyncStop: helperOrStep(i, &helperThunk<jitStartStopped>); return;
    case Op::AsyncEnter: {
        Label on;
        asyncEntered(on);
        savePool(i);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitAsyncEnter));
        a_.callC(RAX);
        restorePool(i);
        a_.bind(on);
        return;
    }
    case Op::AsyncLeave: asyncLeft(); return;
    case Op::IterPair: {
        if (!def_ || !tableLayout().ok) {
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
        const bool viaGen = def_;
        needInt(RCX, viaGen ? gen : bad);
        a_.mov(RSI, R(in.b));
        needObject(RSI, bad);
        Label set, ended;
        needBoxedArray(RSI, viaGen && tableLayout().ok ? set : bad);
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
        retainF(RAX);
        write(in.a, RAX);
        a_.jmp(done);
        a_.bind(end);
        if (in.c) {
            a_.movImm(RAX, JSValue::int32(kIterEnded).bits);
            a_.mov(R(in.b + 1u), RAX);
        }
        a_.movImm(RAX, in.c ? kUndefined : kHole);
        write(in.a, RAX);
        if (viaGen) {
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
        }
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
        if (def_)
            genStep(i, in, other, done);
        a_.bind(other);
        helperOrStep(i, &helperThunk<jitAsyncGenNext>);
        a_.bind(done);
        return;
    }
    case Op::DelegateCall: {
        Label other, done;
        if (def_) {
            a_.mov(RAX, R(in.c + 1u));
            a_.movImm(RCX, JSValue::int32(0).bits);
            a_.cmp(RAX, RCX);
            a_.jcc(CNE, other);
            genStep(i, in, other, done);
        }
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
        if (def_)
            generatorIterates(in, gen);
        helperOrStep(i, &helperThunk<jitGetIteratorObj>);
        if (def_) {
            a_.jmp(done);
            a_.bind(gen);
            noteElem(i, elemprof::kGenIter, RAX);
        }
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
        retainF(RAX);
        write(in.a, RAX);  // (letting go of an old value keeps no register)
        a_.mov(RCX, R14);  // the int32 zero
        write(in.a + 1u, RCX);
        a_.jmp(done);
        a_.bind(bad);
        if (def_ && i < code_->prof.size() && (profAt(i) & opt::kProfFailed)) {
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
        retainF(RAX);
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
        sideDoor();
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
            restorePool(i);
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
        if (!optimizing() && !ssa_ && !graph_ && i < code_->prof.size() && !(profAt(i) & 2)) {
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
            savePool(i);
            a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitMod));
            restorePool(i);
        }
        boxNumber0();
        write(in.a, RAX, in.a == in.b || in.a == in.c);
        a_.bind(done);
        return;
    }
    case Op::Append: append(i, in); return;
    case Op::Unshare: {
        if (!def_)
            return;
        Label done;
        a_.mov(RAX, R(in.a));
        needString(RAX, done);
        a_.testI8(mem(RAX, kStrBits), StringCell::kSole);
        a_.jcc(CE, done);
        a_.andI8(mem(RAX, kStrBits), std::uint8_t(~StringCell::kSole));
        a_.cmpI32(mem(RAX, std::int32_t(offsetof(detail::GCObject, cellBytes))), std::int32_t(TraceHeap::kMaxSmall));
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
        deliver(i, in.a);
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
        a_.testI8(mem(RAX, 7), 0x80);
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
        deliver(i, in.a);
        a_.jmp(done);
        a_.bind(none);
        a_.movImm(RAX, kUndefined);
        deliver(i, in.a);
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
        deliver(i, in.a);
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
        if (optimizing() && !dirtyIn_.empty() && i < dirtyIn_.size()) {
            std::vector<std::uint64_t> dirty = dirtyIn_[i];
            dirty[in.a / 64] |= std::uint64_t(1) << (in.a % 64);
            ret(i, in, false, &dirty);
        } else {
            ret(i, in);
        }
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
    if (!optimizing())
        return false;
    const unsigned r = code_->code[i].a;
    const std::uint32_t next = i + length(i);
    if (next >= n_ || plan_->isLeader[next])
        return false;
    const Ins& x = code_->code[next];
    switch (x.opcode()) {
    case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr:
        if (x.b != r && x.c != r)
            return false;
        break;
    case Op::BitAndI: case Op::BitOrI: case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI:
        if (x.b != r)
            return false;
        break;
    default:
        return false;
    }
    return x.a == r || regDeadAfter(next, r);
}

/// `s += t` where `s` builds a string: one character to a string that is this register's own and has room, in line.
void Baseline::append(std::uint32_t i, const Ins& in)
{
    Label& bad = slow(i, &helperThunk<jitAppend>);
    a_.mov(RAX, R(in.a));
    needString(RAX, bad);
    if (def_) {
        a_.testI8(mem(RAX, kStrBits), StringCell::kSole);
        a_.jcc(CE, bad);
    } else {
        a_.testI8(mem(RAX, kStrBits), StringCell::kOutOfLine);
        a_.jcc(CNE, bad);
        a_.cmpI8(mem(RAX, kStrInterned), 0);
        a_.jcc(CNE, bad);
    }
    a_.cmpI32(mem(RAX, std::int32_t(detail::kCellCountOffset)), def_ ? 0 : 1);
    a_.jcc(CNE, bad);
    a_.mov(RCX, R(in.b));
    needString(RCX, bad);
    a_.testI8(mem(RCX, kStrBits), StringCell::kOutOfLine);
    a_.jcc(CNE, bad);
    a_.cmpI32(mem(RCX, kStrLength), 1);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RAX, kStrLength));
    a_.lea(RDX, mem(RSI, RSI, 1, kStrChars + 2));
    a_.mov32(RDI, mem(RAX, std::int32_t(offsetof(detail::GCObject, cellBytes))));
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
    const BigEntry entry = def_ && !vm_.ctx.options.memoryLimit && i < code_->prof.size() && (profAt(i) & kProfBig) ? bigEntry(in.opcode()) : nullptr;
    if (!entry)
        return false;
    savePool(i);
    a_.mov(RSI, R(in.b));
    if (in.opcode() != Op::Inc && in.opcode() != Op::Dec && in.opcode() != Op::Neg)
        a_.mov(RDX, R(in.c));
    a_.lea(RCX, R(in.a));
    a_.mov(RDI, R12);
    a_.callAbs(reinterpret_cast<const void*>(entry));
    restorePool(i);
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
        if (op == Op::Add && in.a == in.b && !def_) {
            // `s += t` into a string only this register holds, with room: the characters copied in place.
            Label notCell;
            needString(RAX, notCell);  // (a BigInt, an object: not a string to append to)
            savePool(i);
            a_.lea(RDI, R(in.a));
            a_.mov(RSI, RCX);
            a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitAppendInPlace));
            restorePool(i);
            a_.aluI32(4, RAX, 0xFF);  // a bool comes back in al alone
            a_.jcc(CNE, done);
            a_.mov(RAX, R(in.b));
            a_.mov(RCX, R(in.c));
            a_.bind(notCell);
        }
        if (op == Op::Add) {
            // Two strings: joined by the runtime, called with them.
            Label notStrings;
            needString(RAX, notStrings);
            needString(RCX, notStrings);
            throws_.emplace_back(i, Label{});
            Label& exc = throws_.back().second;
            savePool(i);
            a_.mov(RDX, RAX);
            a_.mov(RDI, R12);
            a_.movImm(RSI, i);
            a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitConcat));
            restorePool(i);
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

namespace {

/// How a relation reads off the flags: after `cmp` of two int32, condition `ic`; after `ucomisd` (with the operands
/// swapped when `swap`) condition `dc`, which is false when either is NaN, except in the negated forms, which are true.
struct Relation
{
    Cond ic;
    bool swap;
    Cond dc;
    bool doubles;
};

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

}  // namespace

/// rax and rcx (any values): to `no` unless both are BigInts.
void Baseline::needBigInts(Label& no)
{
    a_.mov(RDX, RAX);
    a_.or_(RDX, RCX);
    a_.test(RDX, R15);
    a_.jcc(CNE, no);
    for (const Reg v : {RAX, RCX}) {
        a_.testI8(mem(v, 7), 0x80);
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
    a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
    a_.jcc(CNE, notString);
    a_.cmpI8(mem(RCX, kGcKind), std::uint8_t(detail::CellKind::String));
    a_.jcc(CNE, neq);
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
    a_.cmpI8(mem(v, kGcKind), std::uint8_t(detail::CellKind::String));
    a_.jcc(CNE, notString);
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
    a_.testI8(mem(RAX, 7), 0x80);
    a_.jcc(CNE, bad);
    a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
    a_.jcc(CE, string);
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
    retainF(RAX);
    write(in.a, RAX);
}

void Baseline::strictJump(std::uint32_t i, const Ins& in)
{
    const Op op = in.opcode();
    const bool imm = op == Op::JStrictEqI || op == Op::JStrictNeI;
    const bool wantEqual = op == Op::JStrictEq || op == Op::JStrictEqI;
    const std::uint32_t target = i + 1 + std::uint32_t(std::int32_t(in.jump16()));
    if (!imm && optimizing() && i > 0 && !plan_->isLeader[i]) {
        // One side null, undefined, true or false loaded just before: the same value only as the same bits.
        const Ins& p = code_->code[i - 1];
        std::int64_t k = -1;
        switch (p.opcode()) {
        case Op::LoadNull: k = std::int64_t(kNull); break;
        case Op::LoadUndef: k = std::int64_t(kUndefined); break;
        case Op::LoadTrue: k = std::int64_t(kTrue); break;
        case Op::LoadFalse: k = std::int64_t(kFalse); break;
        default: break;
        }
        if (p.opcode() == Op::LoadK && (p.a == in.a) != (p.a == in.b) && isString(code_->consts[p.kIndex()])) {
            // Against a string constant (interned): the same cell, or a string of other characters, or another kind of
            // value. A string not in the table is compared by the interpreter.
            const JSValue kv = code_->consts[p.kIndex()];
            Label& bad = slow(i);
            Label eq, neq;
            a_.mov(RAX, R(p.a == in.a ? in.b : in.a));
            a_.movImm(RCX, kv.bits);
            a_.cmp(RAX, RCX);
            a_.jcc(CE, eq);
            a_.cmp(RAX, RBP);
            a_.jcc(CAE, neq);
            a_.testI(RAX, 2);
            a_.jcc(CNE, neq);
            a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
            a_.jcc(CNE, neq);
            a_.mov32(RDX, mem(RAX, kStrLength));
            a_.alu32(7, RDX, mem(RCX, kStrLength));
            a_.jcc(CNE, neq);
            a_.cmpI8(mem(RAX, kStrInterned), 0);
            a_.jcc(CE, bad);
            a_.jmp(neq);  // two strings in the table are the same cell when they are equal
            a_.bind(wantEqual ? eq : neq);
            go(i, target);
            a_.bind(wantEqual ? neq : eq);
            return;
        }
        if (k >= 0 && (p.a == in.a) != (p.a == in.b)) {
            if (auto tr = testReads_.find(i); tr != testReads_.end()) {
                // The property read here, into no register.
                const Ins& g = code_->code[tr->second];
                const InlineCache& ic = code_->caches[code_->code[tr->second + 1].a];
                Label& bad = exitBefore(i);
                a_.mov(RAX, provenSlotMem(g.b, ic.shape, ic.index, ic.aux, bad));
            } else {
                a_.mov(RAX, R(p.a == in.a ? in.b : in.a));
            }
            a_.cmpI(RAX, std::int32_t(k));
            goIf(wantEqual ? CE : CNE, i, target);
            return;
        }
    }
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
        const bool thisKnown = optimizing() && self < factShape_.size() && factShape_[self] != 0;
        if (!anyThis && !thisKnown) {
            a_.mov(RAX, R(self));
            needObject(RAX, no);
        }
        a_.jmp(yes);
        a_.bind(no);
        if (!optimizing()) {
            // How often it failed here (`ssa::guardExits`): a function whose callees are its closure's own meets all of the
            // others in one call, and one compile knows them.
            if (code_->callProf.empty())
                code_->callProf.assign(code_->code.size(), 0);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&code_->callProf[i]));
            a_.inc32(mem(RCX, 0));
        }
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
        savePool(i);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitIsPairs));
        a_.callC(RAX);
        restorePool(i);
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
        savePool(i);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitAwaited));
        a_.callC(RAX);
        restorePool(i);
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
            immature(i);
            helperOp(i, &helperThunk<jitGetProp>);
            return;
        }
        // Nothing seen yet when this code was made: what the site's cache holds when it runs, or the table. Only a read
        // neither has counts as one the code knew nothing of (a site the table serves never learns more).
        Label& bad = slow(i, &helperThunk<jitGetProp>);
        if (optimizing()) {
            // A site that has learned since makes the code give way to a compile that knows it; one marked for the
            // table never learns more, and does not.
            Label marked;
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(ic));
            a_.testI8(mem(RCX, kIcFlags), InlineCache::kMegaSite);
            a_.jcc(CNE, marked);
            immature(i);
            a_.bind(marked);
        }
        a_.mov(RAX, R(in.b));
        needObject(RAX, bad);
        // The table's probe, which only a site the runtime marked takes, out of line.
        Label& probeIn = coldLabels_.emplace_back();
        Label& back = coldLabels_.emplace_back();
        cachedRead(i, in, ic, probeIn);
        a_.bind(back);
        deferCold(i, [this, i, in, ic, key, &probeIn, &back, &bad]() {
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
        deliver(i, in.a);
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
        deferCold(i, [this, i, in, ic, key, &probeIn, &back, &bad]() {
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
        deliverInt(i, in.a);
    }
    if (stringPath) {
        a_.jmp(done);
        a_.bind(stringRecv);
        needString(RAX, bad);
        if (isLength) {
            a_.mov32(RAX, mem(RAX, kStrLength));
            a_.test32(RAX, RAX);
            a_.jcc(CS, bad);
            deliverInt(i, in.a);
        } else {
            hold(protoCell);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(protoCell));
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, bad);
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(protoSlot));
            a_.mov(RAX, mem(RDX, 0));
            deliver(i, in.a);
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
    retainF(RAX);
    write(in.a, RAX);
    a_.mov(RAX, R(in.b));
    retainF(RAX);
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
void* flatStub(VM& vm, std::uint32_t n);  // (`TextStubs::flat`)
#endif

void* const* ropeStubs(VM& vm)
{
    static const auto result = [&vm] {
        std::array<void*, kMostRope + 1> st{};
        // What a string cell has between its context and its length, as `ContextImpl::newTraced` leaves it for a rope.
        static_assert(kGcKind % 4 == 1 && kStrBits == kGcKind + 2 && kStrLength == kGcKind + 3, "one word before the length");
        alignas(StringCell) char like[sizeof(StringCell)];
        StringCell* const sample = new (like) StringCell(StringView());
        sample->traced = 1;
        sample->young = 0;
        sample->bits = StringCell::kRope;
        std::uint32_t kinds;
        std::memcpy(&kinds, like + kGcKind - 1, 4);
        std::int32_t at[kMostRope + 2] = {};
        Asm a;
        for (std::uint32_t n = 2; n <= kMostRope; ++n) {
            Label no, small;
            const auto isText = [&] {
                a.testI8(mem(RAX, 7), 0x80);
                a.jcc(CNE, no);
                a.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
                a.jcc(CNE, no);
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
            a.mov(RCX, mem(RSI, 0));
            a.mov(RDX, mem(RCX, 0));
            a.mov(mem(RAX, 0), RDX);
            a.mov(RDX, mem(RCX, std::int32_t(offsetof(detail::GCObject, rt))));
            a.mov(mem(RAX, std::int32_t(offsetof(detail::GCObject, rt))), RDX);
            a.mov(mem(RAX, 8), 0);
            static_assert(offsetof(detail::GCObject, gcBytes) == offsetof(detail::GCObject, cellBytes) + 4, "both sizes in one store");
            a.movImm(RDX, std::uint64_t(bytes) << 32 | bytes);
            a.mov(mem(RAX, std::int32_t(offsetof(detail::GCObject, cellBytes))), RDX);
            a.movImm(RDX, kinds);
            a.mov32(mem(RAX, kGcKind - 1), RDX);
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
static void megaLoad(Asm& a)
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

/// A property read that the shapes compiled into its place do not cover: one routine for all places (process-wide; the
/// megamorphic table is the VM's in r12). The object in rax, the place's cache in rcx, the key in rdx. The value into rax
/// and 1 into rdx, or 0 into rdx when nothing has it. `full` looks at what the cache holds now (an own data property)
/// and then at the table; `table` at the table only, which only a place the runtime marked takes. Uses rcx, rsi, rdi.
struct ReadStubs
{
    void* full = nullptr;
    void* table = nullptr;
    void* plain = nullptr;  ///< as `table`, asked with no cache, and 0 where a getter answers
};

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
    a.cmpI8(mem(RDX, kGcKind), std::uint8_t(detail::CellKind::Symbol));
    a.jcc(CNE, string);
    a.cmpI8(mem(RDX, std::int32_t(offsetof(ecmascript::SymbolCell, isPrivate))), 0);
    a.jcc(CE, known);
    a.jmp(no);
    a.bind(string);
    a.cmpI8(mem(RDX, kGcKind), std::uint8_t(detail::CellKind::String));
    a.jcc(CNE, no);
    a.cmpI8(mem(RDX, kStrInterned), 0);
    a.jcc(CE, no);
    a.bind(known);
}

/// An operation on a proxy (rax) whose handler has a trap in script for it, called from here as a getter is
/// (`Baseline::accessorCall`): the key in rdx, for a store the value in rcx, the trap's registers at r9 (undefined up to
/// `VM::stackInit`), the caller's `pc` told. 1 into rdx and into rax what the operation gives (a store: whether it was done), or
/// 0 with an exception pending; or 0 into rdx where nothing has happened and the runtime has to do it. `any`: the key may be
/// any value. Uses every register a call may.
void* makeTrapStub(TrapSet::Which which, bool any)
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
void* trapStub(TrapSet::Which which, bool any)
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
    if (!def_ || !(optimizing() || ssa_ || graph_) || !(set || elem || has || op == Op::GetProp))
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
        a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
        a_.jcc(CNE, no);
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
    savePool(i);
    a_.mov(RCX, R(in.c));
    a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_->atoms[in.b]));
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(stub));
    a_.callReg(RDI);
    Label after;
    a_.bind(after);  // (what the assembler knew of the registers the routine uses is gone)
    restorePool(i);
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
    deliver(i, in.a);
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
    deliver(i, in.a);
}

/// A getter (`set` false: `a = b.key`) or a setter (`a.key = c`) where the site has found it, called like a script
/// function without the runtime.
void Baseline::accessorCall(std::uint32_t i, const Ins& in, const CodeLook::Prop& p, bool set)
{
    sideDoor();
    // The accessor's frame goes above this function's registers: `this` (not counted: the receiver register holds it until
    // the call is done) and a setter's argument (counted as a register's value is: the setter may assign its parameter),
    // nothing else but the parameters there is no value for.
    const unsigned recv = set ? in.a : in.b;
    Label& bad = slow(i, set ? &helperThunk<jitPutProp> : &helperThunk<jitGetProp>, true);
    throws_.emplace_back(i, Label{});
    Label& exc = throws_.back().second;
    const std::int32_t thisAt = std::int32_t(8 * code_->nregs);
    savePool(i);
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
        if (!def_)
            retain(RDI);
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
        if (!def_)
            release(RCX);
        a_.mov(RAX, mem(RBX, thisAt));
        a_.mov(mem(RBX, thisAt), std::int32_t(kUndefined));
        a_.test(RAX, RAX);
        a_.jcc(CE, exc);
        if (!def_)
            release(RAX);
        restorePool(i);
        return;
    }
    a_.mov(mem(RBX, thisAt), std::int32_t(kUndefined));
    a_.test(RAX, RAX);
    a_.jcc(CE, exc);
    write(in.a, RAX);
    restorePool(i);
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
    sideDoor();
    throws_.emplace_back(i, Label{});
    Label& exc = throws_.back().second;
    Label stepIt, native, done;
    savePool(i);
    if (in.opcode() == Op::CallSpread && spreadSite(i, exc)) {
        write(in.a, RAX);
        restorePool(i);
        afterGeneric(i);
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
    restorePool(i);
    afterGeneric(i);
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
    deferCold(i, [this, i, in, ic, &probeIn, &back, &bad]() {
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
    deliver(i, in.a);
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
    deliver(i, in.a);
    a_.jmp(done);
    // A hole, or past the end, of a plain array whose prototypes have no elements: undefined.
    a_.bind(holeRead);
    a_.mov(RAX, R(in.b));
    if (plainHoleGuard(RDX, bad, i)) {
        a_.movImm(RAX, kUndefined);
        deliver(i, in.a);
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
    deliverDouble(i, in.a);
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
    deliverInt(i, in.a);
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
        deliver(i, in.a);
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
    deliver(i, in.a);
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
        deliver(i, in.a);
        a_.jmp(done);
    } else {
        a_.jmp(bad);
    }
    a_.bind(notInt);
    if (priv) {
        Label another;
        privateSlot(i, bad, megaTable() ? &another : nullptr);
        a_.mov(RAX, mem(RDX, 0));
        deliver(i, in.a);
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
        deliver(i, in.a);
        a_.jmp(done);
        // Not there: an object of many names answers from its own table (a loop over thousands of names misses the
        // megamorphic table at every read), before the general read.
        a_.bind(dict);
        a_.mov(RDI, R12);
        a_.mov(RSI, RAX);
        a_.mov(RDX, RCX);
        savePool(i);
        a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitDictRead));
        restorePool(i);
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
        noteElem(i, elemprof::kOther, RDX);
        deliver(i, in.a);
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
        deliver(i, in.a);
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
    if (!optimizing()) {
        // Self-healing: where the property is now is kept in a record the helper rewrites, so the code stays good after the
        // global object grows or changes.
        Label& stale = slow(i, &helperThunk<jitGetGlobal>);
        globalRecSlot(i, stale);
        a_.mov(RAX, mem(RDX, 0));
        deliver(i, in.a);
        return;
    }
    // A data property the global object has now stays where it is until something deletes it or changes its attributes,
    // which the epoch counts.
    JSObject* g = vm_.global;
    std::uint8_t attrs = 0;
    JSValue* slot = vm_.globalVar(*code_, code_->atoms[in.b], &attrs);
    if (!slot || (attrs & attr::kAccessor)) {
        helperOp(i, &helperThunk<jitGetGlobal>);
        return;
    }
    std::uint32_t index;
    JSValue* inlineBase = g->inl();
    if (slot >= inlineBase && slot < inlineBase + g->h.aux)
        index = std::uint32_t(slot - inlineBase);
    else
        index = std::uint32_t(slot - g->slots) + g->h.aux;
    // Optimized code leaves when the epoch has moved (a global deleted or changed, which is rare) rather than reading
    // through the helper and going on: then a loop around the read keeps what it hoisted.
    Label& bad = optimizing() ? exitBefore(i) : slow(i, &helperThunk<jitGetGlobal>);
    a_.cmpI32(mem(R12, kVmGlobalEpoch), std::int32_t(vm_.globalEpoch));
    a_.jcc(CNE, bad);
    globalSlot(index);
    a_.mov(RAX, mem(RDX, 0));
    deliver(i, in.a);
}

void Baseline::putGlobal(std::uint32_t i, const Ins& in)
{
    if (!optimizing()) {
        Label& stale = slow(i, &helperThunk<jitPutGlobal>);
        globalRecSlot(i, stale, true);
        a_.mov(RCX, R(in.b));
        retain(RCX);
        a_.mov(RSI, mem(RDX, 0));
        a_.mov(mem(RDX, 0), RCX);
        release(RSI);
        return;
    }
    // As for a read: a writable data property of the global object stays where it is until the epoch moves. A name the global
    // object does not have yet, or one that cannot be written, is left to the interpreter.
    JSObject* g = vm_.global;
    std::uint8_t attrs = 0;
    JSValue* slot = vm_.globalVar(*code_, code_->atoms[in.a], &attrs);
    if (!slot || (attrs & attr::kAccessor) || !(attrs & attr::kWritable)) {
        emitStep(i);
        return;
    }
    std::uint32_t index;
    JSValue* inlineBase = g->inl();
    if (slot >= inlineBase && slot < inlineBase + g->h.aux)
        index = std::uint32_t(slot - inlineBase);
    else
        index = std::uint32_t(slot - g->slots) + g->h.aux;
    Label& bad = slow(i);
    a_.cmpI32(mem(R12, kVmGlobalEpoch), std::int32_t(vm_.globalEpoch));
    a_.jcc(CNE, bad);
    if (vm_.globalWatch && index < VM::kWatchable) {
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&vm_.globalWatch[index]));
        a_.testI8(mem(RDX, 0), VM::kWatched);
        a_.jcc(CNE, bad);
    }
    globalSlot(index);
    a_.mov(RCX, R(in.b));
    retain(RCX);
    a_.mov(RSI, mem(RDX, 0));
    a_.mov(mem(RDX, 0), RCX);
    release(RSI);
}

void Baseline::call(std::uint32_t i, const Ins& in)
{
    sideDoor();
    if (optimizing() && (i >= code_->callProf.size() || !code_->callProf[i]) && !isFunction(constantBefore(i, in.b)))
        immature(i);
    Label& bad = slow(i, nullptr, true);
    throws_.emplace_back(i, Label{});
    Label& exc = throws_.back().second;
    Label helper, enter, native, afterCall;
    savePool(i);
    const unsigned base = in.b, argc = in.c;
    const unsigned window = code_->nregs > base + 1 ? code_->nregs - (base + 1) : 0;
    // Caller registers past the arguments the callee's frame may cover: dead here (temporaries above a call's operands),
    // a plain one overwritten without a look, one that may hold a cell looked at.
    unsigned looked = 0;
    for (unsigned r = 1 + argc; r < window; ++r)
        looked += windowPlain(i, base + 1 + r) ? 0 : 1;
    // (A deferred frame's hold no counts: `clearWindow` leaves them, however many there are.)
    const bool roomy = def_ || window <= 1 + argc + 6 || (looked <= 6 && window <= 1 + argc + 40);
    // `super(...)` is such a call too, as a construction: the frame says so, and its `new.target` is this frame's.
    const bool isSuper = in.opcode() == Op::SuperCall;
    const bool fast = (in.opcode() == Op::Call || isSuper) && roomy;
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
    mathInPlace |= in.opcode() == Op::Call && argc == 1 && (optimizing() || ssa_ || graph_) && i < code_->callProf.size() && !code_->callProf[i];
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
            if (note && (optimizing() || ssa_ || graph_) && i < code_->callTargetAt.size() && code_->callTargetAt[i]) {
                const CodeBlock::CallTargets& t = code_->callTargets[code_->callTargetAt[i] - 1];
                note = optimizing() ? t.uid[1] == 0 : !t.more;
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
            const bool capture = def_ && !isSuper;
            const std::int32_t refused = (isSuper ? 0 : std::int32_t(CodeBlock::kClassConstructor)) | CodeBlock::kGenerator | CodeBlock::kAsync |
                                         CodeBlock::kAsyncGen;
            // (Tested after the checks, which are the same for it.)
            Label cap, back;
            a_.testI32(mem(RCX, kCbFlags), capture ? refused : refused | capturing(nargs));
            a_.jcc(CNE, miss);
            auto checks = [&] {
                // (Arguments past the parameters: in a deferred frame they sit in registers the callee's code sees to.)
                if (!def_) {
                    a_.movzx16(RSI, mem(RCX, kCbNparams));
                    a_.aluI32(7, RSI, std::int32_t(nargs));
                    a_.jcc(CB, miss);
                }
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
    if (in.opcode() == Op::Call && (optimizing() || ssa_ || graph_)) {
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
        const unsigned window2 = window ? window - 1 : 0;
        const bool roomy2 = def_ || window2 <= argc + 6;
        // A bound script function with the same number of bound arguments each time (only known when optimized code is
        // made): its target, `this` and arguments put in the window here, then the same sequence.
        const std::uint8_t vb = !isSuper && code_->tier1 && i < code_->callTargetAt.size() && code_->callTargetAt[i]
                                    ? code_->callTargets[code_->callTargetAt[i] - 1].viaBound
                                    : 0;
        const unsigned bk = vb && vb <= 5 ? vb - 1u : 0;
        // (A counted frame: the moved arguments within its own registers, as `unwrapBound` keeps them.)
        const bool viaBound = vb && vb <= 5 && (def_ || base + 2 + argc + bk <= code_->nregs);
        Label shifted, bound;
        Label& notPlain = viaBound ? bound : helper;
        if (isSuper) {
            Label some;
            a_.mov(RAX, R(base));
            a_.cmp(RAX, mem(R12, vmOffset(&vm_.emptySupers[VM::superSlot(code_->uid, i)])));
            a_.jcc(CNE, some);
            a_.mov(RAX, R(base + 1));
            if (!def_)
                retain(RAX);
            a_.jmp(native);
            a_.bind(some);
        }
        fastCall(base, argc, !isSuper, viaCall && roomy2 ? shifted : notPlain, helper);
        if (viaCall && roomy2) {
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
    if (in.opcode() == Op::New && roomy) {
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
        if (!optimizing()) {
            // The last one, for the merging inliner.
            if (code_->callProf.empty())
                code_->callProf.assign(code_->code.size(), 0);
            a_.mov(RDI, mem(RCX, kCbUid));
            a_.movImm(RSI, reinterpret_cast<std::uint64_t>(&code_->callProf[i]));
            a_.mov(mem(RSI, 0), RDI);
        }
        a_.mov(RDX, mem(RCX, kCbTier1));
        a_.test(RDX, RDX);
        a_.jcc(CE, helper);
        a_.movI8(mem(RCX, kCbAge), 0);
        // (A class with no constructor of its own takes the long way, which runs the constructor it inherits, or makes
        // the typed array of a class over one, with none of the constructors that only pass their arguments on.)
        a_.testI32(mem(RCX, kCbFlags), CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kImplicit |
                                           (def_ ? 0 : capturing(argc)));
        a_.jcc(CNE, helper);
        // (Arguments past the parameters: in a deferred frame they sit in registers the callee's code sees to.)
        if (!def_) {
            a_.movzx16(RSI, mem(RCX, kCbNparams));
            a_.aluI32(7, RSI, std::int32_t(argc));
            a_.jcc(CB, helper);
        }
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
        if (def_) {
            a_.mov(R(base + 1), RAX);
        } else {
            a_.mov(RDI, R(base + 1));
            a_.mov(R(base + 1), RAX);
            release(RDI);
        }
        a_.mov(RAX, R(base));
        a_.mov(RCX, mem(RAX, kFnCode));
        a_.mov(RDX, mem(RCX, kCbTier1));
        a_.lea(R9, R(base + 1));
        Label cap, back;
        if (def_)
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
        if (def_)
            { a_.bind(cap); captureArgs(i, base, argc, exc, back); }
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
        if (def_ && argc == 0)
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
        retainF(RAX);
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
    if (!optimizing() && !ssa_ && !graph_ && in.opcode() == Op::Call && i < code_->prof.size()) {
        // What the call made goes to its profile (`profBit`), as the interpreter notes it: the optimized code takes a
        // result that has been numbers only for one, and a loop that runs here for long would else never say that a
        // result has turned from an int32 into a double.
        noteMade(i);
    }
    write(in.a, RAX);
    a_.bind(afterCall);
    restorePool(i);
}

/// `yield` of a deferred frame, a generator's whose state is in its cell and keeps as many registers as the yield does:
/// what `suspendFrame` does, here, and the frame left with the value it yields. The same for a `yield*` that gives out a
/// value (`DelegateCall`) and not an inner result object. Anything else goes on to what follows.
void Baseline::yieldInLine(std::uint32_t i, const Ins& in)
{
    if (!def_ || optimizing() || ssa_ || graph_ || !code_->gen || code_->suspendMax > 24)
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
    savePool(i);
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
    if (!delegate && !optimizing() && i < code_->prof.size()) {
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(&code_->prof[i]));
        a_.orI8(mem(RDI, 0), opt::kProfFailed);  // (as `jitIterNext` notes it)
    }
    if (!optimizing())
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
    restorePool(i);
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
        restorePool(i);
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
    restorePool(i);
    a_.jmp(done);
    a_.bind(no);
    restorePool(i);
    a_.jmp(other);
}

/// `ret` of a deferred frame: the result goes back as the frame holds it, without a count (`enterTier1` takes one for C++),
/// and the registers stay as they are: a stale one names no cell that is gone (only a scan frees, and it clears what is above
/// the frames first).
void Baseline::retDeferred(std::uint32_t i, const Ins& in, bool numberInRax, bool constructs,
                           const std::vector<std::uint64_t>* dirty)
{
    (void)i;
    (void)dirty;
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

void Baseline::ret(std::uint32_t i, const Ins& in, bool numberInRax, const std::vector<std::uint64_t>* dirty)
{
    // Registers no path to here has written are undefined still: nothing to clear.
    // (The arguments object is put in its register by the call, not by an instruction.)
    const unsigned argsReg = (code_->flags & CodeBlock::kNeedsArgs) ? 1u + code_->nparams : ~0u;
    auto needs = [&](unsigned r) {
        return !dirty || r == argsReg || (r / 64 < dirty->size() && ((*dirty)[r / 64] >> (r % 64) & 1));
    };
    // `numberInRax`: the result is a number the optimized code has boxed in rax already, which needs no count.
    const unsigned first = 1 + code_->nparams;
    // A result in a register this frame clears on its way out goes with that register's count (optimized code).
    const bool taken = optimizing() && !numberInRax && in.a >= first && in.a < code_->nregs;
    // Optimized code that runs no frame `new` made returns what it returns.
    const bool constructs = ssa_ ? ssaCtor_ && def_ : !optimizing() && (code_->constructor || (code_->flags & CodeBlock::kClassConstructor));
    if (def_) {
        retDeferred(i, in, numberInRax, constructs, dirty);
        return;
    }
    Label have;
    if (!numberInRax)
        a_.mov(RAX, R(in.a));
    if (taken && constructs) {
        // A constructor's result that is not an object is `this`; the register's value is then let go.
        Label useThis, counted;
        a_.cmpI8(mem(R13, kFrameConstruct), 0);
        a_.jcc(CE, counted);
        a_.test(RAX, R15);
        a_.jcc(CNE, useThis);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CE, counted);
        a_.bind(useThis);
        a_.mov(RDX, R(in.a));
        a_.mov(R(in.a), std::int32_t(kUndefined));
        release(RDX);
        a_.mov(RAX, R(0));
        retain(RAX);
        a_.bind(counted);
    } else if (taken) {
    } else if (constructs) {
        // A constructor's result that is not an object is `this`.
        Label useThis;
        a_.cmpI8(mem(R13, kFrameConstruct), 0);
        a_.jcc(CE, have);
        if (!numberInRax) {
            a_.test(RAX, R15);
            a_.jcc(CNE, useThis);
            a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
            a_.jcc(CE, have);
        }
        a_.bind(useThis);
        a_.mov(RAX, R(0));
        if (numberInRax) {
            Label counted;
            retain(RAX);
            a_.jmp(counted);
            a_.bind(have);
            a_.bind(counted);
        }
    }
    if (!numberInRax && !taken) {
        a_.bind(have);
        retain(RAX);
    }
    // Registers a call put its arguments in belong to the caller; those the call did not fill and everything above the
    // parameters are this frame's to clear. When none can hold a cell, nothing here calls out and rax stays.
    auto isPlain = [&](unsigned r) {
        return (taken && r == in.a) || (r < plainRegs_.size() && plainRegs_[r]) || plainAt(i, r) || fnBorrowed(r) ||
               (r < ssaPlain_.size() && ssaPlain_[r]);
    };
    unsigned cells = 0;
    for (unsigned r = first; r < code_->nregs; ++r)
        cells += isPlain(r) || !needs(r) ? 0 : 1;
    // Inline: a dozen registers, or a few more when most need no look (two at a time).
    const bool inlineClear = code_->nregs <= first || code_->nregs - first <= 12 ||
                             (code_->nregs - first <= 40 && cells <= 8);
    bool plain = inlineClear;
    for (unsigned r = 1; r < code_->nregs && plain; ++r)
        plain = isPlain(r) || !needs(r);
    if (!plain)
        a_.mov(mem(RSP, 0), RAX);
    // A parameter the caller gave no argument for is this frame's, but undefined still unless the function writes it.
    if (paramWritten_.empty()) {
        paramWritten_.assign(code_->nparams + 1u, 0);
        for (std::uint32_t j = 0; j < n_; j += length(j)) {
            const opt::Effects e = opt::effectsOf(*code_, j);
            if (!e.ok || (code_->flags & CodeBlock::kNeedsArgs))
                std::fill(paramWritten_.begin(), paramWritten_.end(), std::uint8_t(1));
            for (std::uint16_t r : e.wr)
                if (r < paramWritten_.size())
                    paramWritten_[r] = 1;
        }
        paramWritten_[0] = 1;
    }
    for (unsigned p = 1; p <= code_->nparams; ++p) {
        if (!paramWritten_[p] || !needs(p))
            continue;
        Label skip;
        a_.cmpI32(mem(R13, kFrameArgc), std::int32_t(p));
        a_.jcc(CAE, skip);
        clearReg(p);
        a_.bind(skip);
    }
    if (code_->nregs > first) {
        const unsigned count = code_->nregs - first;
        if (inlineClear) {
            // Two registers that never hold a cell at a time, from xmm0 (two undefineds); a release calls out (xmm0 goes).
            bool pair = false;
            for (unsigned r = first; r < code_->nregs;) {
                if (!needs(r)) {
                    r += 1;
                    continue;
                }
                if (r + 1 < code_->nregs && isPlain(r) && isPlain(r + 1) && needs(r + 1)) {
                    if (!pair) {
                        a_.movImm(RDX, kUndefined);
                        a_.movqToX(0, RDX);
                        a_.punpcklqdq(0, 0);
                        pair = true;
                    }
                    a_.movupsStore(R(r), 0);
                    r += 2;
                } else {
                    pair = pair && isPlain(r);
                    if (isPlain(r))
                        a_.mov(R(r), std::int32_t(kUndefined));
                    else
                        clearReg(r);
                    r += 1;
                }
            }
        } else {
            if (taken)
                a_.mov(R(in.a), std::int32_t(kUndefined));  // its count went with the result
            a_.lea(RDI, R(first));
            a_.movImm(RSI, count);
            a_.callAbs(reinterpret_cast<const void*>(&scriptVmJitClear));
        }
    }
    // This frame is one past the top once it is gone.
    a_.mov(mem(R12, kVmFrameTop), R13);
    if (!plain)
        a_.mov(RAX, mem(RSP, 0));
    // The way out in place (as at exit_).
    ssaKeptRestore();
    a_.leave(RBX, R13, 8 + spill_);
    a_.ret();
}

#include "opt_emit.inc"
#include "opt_inline.inc"
#include "ssa_emit.inc"
#include "site_stubs.inc"
#include "lir_build.inc"
#if defined(__aarch64__)
#include "text_stubs.inc"
#include "graph_lower.inc"
#include "graph_emit.inc"
#endif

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
    // The SSA tier first; tier 2 compiles what it refuses (`ssaTierMode`).
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool noPrefer = std::getenv("SSA_NOPREFER") != nullptr;
#else
    static const bool noPrefer = false;
#endif
#if defined(__aarch64__)
    if (graphTierOn()) {
        const char* why = nullptr;
        if (Tier2Code* t = GraphEmit::compile(vm, code, frame, &why))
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
    const char* preferWhy = "";
    if (ssaTierMode() != 0 && !noPrefer && !(code->flags & CodeBlock::kGenerator) && ssa::preferTier2(*code, vm, &preferWhy)) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("SSA_REFUSED"))
            std::fprintf(stderr, "ssa leaves to tier 2 %s: %s\n",
                         code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon", preferWhy);
#endif
    } else if (ssaTierMode() != 0) {
        ssa::Graph g = ssa::build(*code);
        const char* why = g.why;
        if (g.ok) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
            if (std::getenv("SSA_DUMP"))
                std::fprintf(stderr, "== ssa %s\n%s", code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon",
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
                         code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon",
                         code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])), why,
                         g.whyAt < code->code.size() ? opName(code->code[g.whyAt].opcode()) : "");
#endif
        (void)why;
    }
    opt::Plan plan = opt::analyse(*code);
    if (!plan.ok) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("T2REFUSED")) {
            std::string why;
            for (std::uint32_t i = 0; i < code->code.size() && why.empty(); i = opt::nextOf(*code, i))
                if (!opt::effectsOf(*code, i).ok)
                    why = "op " + std::to_string(int(code->code[i].opcode())) + " at " + std::to_string(i);
            std::fprintf(stderr, "tier2 refused %s line %u: n=%zu nregs=%u %s\n",
                         code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon", code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])),
                         code->code.size(), unsigned(code->nregs), why.c_str());
        }
#endif
        return nullptr;
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("T2DBG")) {
        std::fprintf(stderr, "tier2 compile: %s n=%u tries=%d webs=%zu prof:", code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()).c_str() : "anon",
                     plan.n, int(code->tier2Tries), plan.webs.size());
        for (std::uint32_t i = 0; i < plan.n && i < 60; ++i)
            std::fprintf(stderr, " %u", unsigned(code->prof[i]));
        std::fprintf(stderr, "\n");
        for (std::size_t w = 0; w < plan.webs.size(); ++w)
            std::fprintf(stderr, "  web %zu reg %u rep %d loc %s%d [%u,%u]\n", w, plan.webs[w].reg, int(plan.webs[w].rep),
                         plan.webs[w].loc.kind == opt::Loc::Reg ? "r" : "s", int(plan.webs[w].loc.reg), plan.webs[w].first, plan.webs[w].last);
        std::fprintf(stderr, "%s\n", dump(*code).c_str());
    }
#endif
    // A loop whose shapes were taken as known turned out to call out: again, without that for it.
    std::set<std::uint32_t> noHoist;
    // Each round names at least one more loop, so there are at most as many rounds as loops.
    for (std::size_t attempt = 0; attempt <= plan.loopHeaders.size(); ++attempt) {
        Baseline compiler(vm, code);
        compiler.noHoist_ = noHoist;
        Tier2Code* t = compiler.optimize(plan, code->tier1);
        if (compiler.hoistBroken_.empty())
            return t;
        const std::size_t before = noHoist.size();
        noHoist.insert(compiler.hoistBroken_.begin(), compiler.hoistBroken_.end());
        if (noHoist.size() == before)
            break;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("T2HOIST"))
            std::fprintf(stderr, "hoist: a loop calls out; compiled again\n");
#endif
    }
    return nullptr;
}

}  // namespace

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
        delete code->borrow;
#if defined(__aarch64__)
        delete static_cast<GraphExits*>(code->graph);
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
        const std::string nm = code->name ? toUtf8(static_cast<StringCell*>(code->name)->text()) : std::string("anon");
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

#if defined(__aarch64__)
const std::vector<JSValue>& graphJobHeld(const void* job) noexcept { return static_cast<const GraphJob*>(job)->held(); }
#endif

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
    if (vm.deferred && bits)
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
#if defined(__aarch64__)
    return graphTierOn();
#else
    return false;
#endif
}

}  // namespace vm
}  // namespace internal
}  // namespace script
