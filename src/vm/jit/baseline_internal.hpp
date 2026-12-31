// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the files of the compilers share: the offsets of fields that compiled code reads, the routines it calls, and `Baseline`, which
// writes the code of tier 1 (baseline_x64.cpp, site_stubs.cpp) and of the SSA tier (ssa_emit.cpp), and helps the graph tier
// (graph_lower.cpp, graph_emit.cpp, text_stubs.cpp).
#pragma once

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

// An interpreter-only build (SCRIPT_VM_TIERS=0) compiles no back end: the functions at the end of baseline_x64.cpp stand in.
#include "script/config.hpp"
#include "base/utf16.hpp"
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
/// Whether there is a graph tier (graph_emit.cpp).
#if defined(SCRIPT_VM_BASELINE)
#define SCRIPT_VM_GRAPH_TIER 1
#else
#define SCRIPT_VM_GRAPH_TIER 0
#endif

namespace script {
namespace internal {
namespace vm {

#if defined(SCRIPT_VM_BASELINE)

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

void emitPrologue(Asm& a);
const Stubs& stubs();
extern thread_local std::exception_ptr pendingException;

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

int compareJump(VM& vm, Op op, JSValue a, JSValue b);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaCompareJump(VM* vm, std::uint64_t a, std::uint64_t b, std::uint32_t op);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitStep(VM* vm, std::uint32_t index);
extern "C" SCRIPT_JIT_ABI double scriptVmJitPower(double x, double y) noexcept;
extern "C" SCRIPT_JIT_ABI double scriptVmJitMod(double x, double y) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitThrow(VM* vm, std::uint32_t index);

/// Whether the block's optimized code is the one in use: the function's entry, or, for a block that has a copy with its
/// calls run in place (whose entry stays the baseline code's, `scriptVmJitTier2`), the code its loops are entered in.
inline bool tier2Current(const CodeBlock* code) noexcept
{
    return code->tier2 && code->tier1 && !code->tier2->retired &&
           (code->tier1->entry == code->tier2->entry || code->mergedCopy);
}

void retireTier2(VM& vm, CodeBlock* code) noexcept;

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

struct CallResult
{
    std::uint64_t a, b;
};

/// Bytes the SSA code's exit routine saves below its stack pointer: 24 general registers by number, then 24 doubles.
constexpr std::int32_t kSsaExitSave = 8 * 48;

extern "C" SCRIPT_JIT_ABI CallResult scriptVmSsaExit(VM* vm, std::uint64_t at, const std::uint64_t* saved, const std::uint64_t* block);
extern "C" SCRIPT_JIT_ABI void scriptVmOptLoopEntryFail(VM* vm, std::uint32_t header);

/// The frame that waits for optimized code: its registers, and the loop head it is at (~0u: at the function's entry, with
/// `args` arguments given). The compiler may read what is live there, for a guess that its code checks.
struct WaitingFrame
{
    const JSValue* R = nullptr;
    std::uint32_t at = ~0u;
    std::uint32_t args = 0;
    bool brief = false;  ///< the frame will not be in the loop long enough for a way in there to pay
};

/// What code written by a helper needs of the VM, looked up before by the VM's own thread (graph_emit.cpp).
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

/// What `compileOptimizedCode` gives while a helper is at the code: asked again in a while.
Tier2Code* const kCompileLater = reinterpret_cast<Tier2Code*>(std::uintptr_t(1));

void dropGraphJob(void* job, VM* vm) noexcept;

#if SCRIPT_VM_GRAPH_TIER
void sweepGraphJobs() noexcept;
bool graphJobDone(const void* job) noexcept;
bool graphJobHere(void* job) noexcept;
bool graphTierOn() noexcept;
#endif
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
void perfMapNote(const void* rx, std::size_t bytes, const CodeBlock* code, const char* tier);
#endif
std::string mapName(const CodeBlock* code);
bool installTier2(VM* vm, CodeBlock* code, const WaitingFrame& frame, bool* later);

/// The rounds of a loop in the baseline code, after optimized code was left there, until it is looked at again for a way in: a
/// frame often comes to a loop that has none.
constexpr std::int32_t kBackAfter = 60;

extern "C" SCRIPT_JIT_ABI void* scriptVmJitTier2(VM* vm, std::uint32_t header);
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

bool mayMergeLater(const CodeBlock* code, std::uint32_t index, std::uint64_t uid) noexcept;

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

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitNewThis(VM* vm, JSFunction* f);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitConcat(VM* vm, std::uint32_t index, std::uint64_t a, std::uint64_t b) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitNative(VM* vm, JSFunction* f, JSValue* thisAndArgs, std::uint32_t argc);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitCaptureArgs(VM* vm, const CodeBlock* c, JSValue* newR, std::uint32_t argc);

/// A `Call` whose window compiled code has rewritten as the call of a bound function's target, with `argc` arguments now
/// (`Baseline::boundIntoWindow`): run from here, as `callPrepare` runs the one it rewrote itself. With `kOtherCall` in `argc`
/// the profiles do not hear of it.
constexpr std::uint32_t kOtherCall = 0x80000000u;

extern "C" SCRIPT_JIT_ABI CallResult scriptVmJitCallWith(VM* vm, std::uint32_t index, std::uint32_t argc);
extern "C" SCRIPT_JIT_ABI CallResult scriptVmJitCallSpread(VM* vm, std::uint32_t index);
extern "C" SCRIPT_JIT_ABI void scriptVmJitArgsDone(VM* vm, JSValue* end) noexcept;
extern "C" SCRIPT_JIT_ABI CallResult scriptVmJitCall(VM* vm, std::uint32_t index);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaCompareStrings(std::uint64_t a, std::uint64_t b);
extern "C" SCRIPT_JIT_ABI void scriptVmSsaFlatten(StringCell* s);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaRegexpTest(VM* vm, std::uint64_t self, std::uint64_t s) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaParseInt(VM* vm, std::uint64_t s, std::uint64_t radix) noexcept;

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaSearch(VM* vm, std::uint64_t self, std::uint64_t needle, std::uint64_t from,
                                                          std::uintptr_t how) noexcept;

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaProxyPart(VM* vm, std::uint64_t v, std::uint32_t which) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaTrapOpen(VM* vm, std::uint64_t proxy, CellPtr key) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaCharAt(VM* vm, StringCell* s, std::uint32_t at) noexcept;
extern "C" SCRIPT_JIT_ABI JSArray* scriptVmSsaNewArray(VM* vm, std::uint32_t n, CodeBlock* code, std::uint32_t index);
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmSsaNewTable(VM* vm, JSFunction* f);
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmGraphNewTable(VM* vm, JSFunction* f, std::uint64_t init) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmGraphNewProxy(VM* vm, std::uint64_t target, std::uint64_t handler) noexcept;
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmGraphNewDate(VM* vm, std::uint64_t y, std::uint64_t m, std::uint64_t d, std::uint32_t argc);
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmSsaNewNative(VM* vm, JSFunction* f, std::uint64_t arg, std::uint32_t argc);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaPromiseCall(VM* vm, JSFunction* f, std::uint64_t self, std::uint64_t a, std::uint64_t b);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaDateTime(std::uint64_t self) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaDatePart(std::uint64_t self, std::uint64_t part) noexcept;
extern "C" SCRIPT_JIT_ABI int scriptVmSsaMadeAs(VM* vm, std::uint64_t bits, std::uint64_t what);
extern "C" SCRIPT_JIT_ABI JSObject* scriptVmSsaNewObject(VM* vm, std::uint32_t shape, std::uint32_t aux);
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
static_assert(offsetof(Frame, argc) == offsetof(Frame, retDst) + 4,
              "the return register and the count of arguments are one 64-bit store");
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
const KindStubs& kindStubs();
std::uint64_t genStopWord(std::uint32_t pc, std::uint32_t dst, bool delegating) noexcept;
JSFunction* onlyFunctionOf(const CodeBlock* c) noexcept;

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
#if SCRIPT_VM_GRAPH_TIER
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

    /// The first register that holds nothing of the caller's as the function begins.
    unsigned firstLocal() const noexcept { return 1u + code_->nparams + ((code_->flags & CodeBlock::kNeedsArgs) ? 1u : 0u); }
    /// A deferred frame's registers that may be read before they are written become undefined.
    /// Whether an instruction may read `this`.
    bool emitEntryUndefs()
    {
        bool readsThis = false;
        const std::vector<std::uint16_t> undefs = entryUndefs(*code_, &readsThis);
        for (std::uint16_t r : undefs)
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
            if (in.opcode() == Op::GetGlobal && in.a == reg) {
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
        Label& bad = slow(i, &helperThunk<jitStartStopped>);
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
        a_.testI8(mem(v, 7), StringCell::kTag);
        a_.jcc(CE, bad);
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
        Label* back;  ///< where it goes on (null: at the next instruction)
        Label* way;   ///< where a jump goes (null: the interpreter has set where)
    };
    LazyDeque<Slow> slows_;

    Tier1Code* base_ = nullptr;        ///< the baseline code a failed guard goes back to
    std::int32_t spill_ = 0;           ///< bytes of stack for the optimized code's values, above the baseline frame
    /// Code that seldom runs, emitted after the function's own (`emitTails`), so that the code that runs stays together.
    graph::Later cold_;
    LazyDeque<Label> coldLabels_;
    LazyDeque<std::pair<std::uint32_t, Label>> osrEntries_;
    Label tailBase_;
    struct CounterStub
    {
        std::uint32_t index;
        std::int64_t target;  ///< a loop header (the way into optimized code), or -1 for the function's entry
        Label stub;
        Label back;
    };
    LazyDeque<CounterStub> counterStubs_;
    Label lazyExit_;                              ///< the SSA code's one routine for its ways out (`emitSsaTails`)
    Vec<std::uint64_t> exitBlock_;  ///< their records, the code's once it is made (moved: the buffer stays where it is)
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
    void deliverInt(unsigned dst)
    {
        a_.or_(RAX, R14);
        write(dst, RAX);
    }
    void deliverDouble(unsigned dst)
    {
        boxDouble0();
        write(dst, RAX);
    }
    void globalRecSlot(std::uint32_t i, Label& bad, bool write = false);
    bool typedSiteKind(std::uint32_t i, bool put, ElemKind* kind);
    void emitCounter(std::uint32_t i, std::int64_t target);

    std::uint32_t length(std::uint32_t i) const noexcept
    {
        return (i + 1 < n_ && code_->code[i + 1].opcode() == Op::Cache) ? 2 : 1;
    }
    static Mem R(unsigned r) { return mem(RBX, std::int32_t(r) * 8); }
    /// A label that runs instruction `i` in the interpreter and then goes on after it.
    Label& slow(std::uint32_t i, HelperFn helper = nullptr)
    {
        slows_.push_back(Slow{i, Label{}, helper, back_, way_});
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
        a_.mov(RDI, R12);
        a_.movImm(RSI, i);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(fn));
        a_.callC(RAX);
        a_.aluI32(7, RAX, 1);
        a_.jcc(CNE, exception(i));
    }

    /// `helperOp` for a helper that may answer 2: not taken, run the instruction in the interpreter instead.
    void helperOrStep(std::uint32_t i, HelperFn fn)
    {
        if (Site s; sites_ && siteOf(fn, s)) {
            site(s, i);
            return;
        }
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
    /// R[dst] = the value in rax, not yet counted: counted, and the old value let go, unless the register holds the same
    /// value already (a read of what it read before), which then has its count. Clobbers rdx, rdi.
    void writeCounting(unsigned dst)
    {
        a_.mov(R(dst), RAX);
    }
    /// R[dst] = the value in `v`, whose count the caller has taken; the old value is let go. Clobbers rdx, rdi.
    void write(unsigned dst, Reg v, bool = false)
    {
        a_.mov(R(dst), v);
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
        a_.mov(mem(R12, std::int32_t(offsetof(VM, movedBox))), box);
        a_.callBoxMoved(stubs().boxMoved);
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
        callStep(i);
        a_.cmpI(RAX, std::int32_t(kStepFall));
        a_.jcc(CNE, tail_);
    }
    /// For a taken backward jump: count down to the next look at the interrupt flag, in the interpreter when it is time.
    void tick(std::uint32_t i)
    {
        a_.mov32(RDX, mem(R12, kVmTicks));
        a_.aluI32(5, RDX, 1);
        a_.jcc(CE, slow(i));
        a_.mov32(mem(R12, kVmTicks), RDX);
    }
    /// Go to instruction `target` from the jump at `i`.
    void go(std::uint32_t i, std::uint32_t target)
    {
        if (way_) {
            a_.jmp(*way_);
            return;
        }
        if (target <= i) {
            tick(i);
            if (vm_.tier2Threshold > 0)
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
        for (unsigned j = argc; j-- > 0;) {
            a_.mov(RSI, R(base + 2 + j));
            a_.mov(R(base + 2 + k + j), RSI);
        }
        if (k) {
            a_.mov(RDX, mem(RCX, kRareBoundArgs));
            a_.mov(RDX, mem(RDX, kArrayElems));
            for (unsigned j = 0; j < k; ++j) {
                a_.mov(RSI, mem(RDX, std::int32_t(8 * j)));
                a_.mov(R(base + 2 + j), RSI);
            }
        }
        a_.mov(RSI, mem(RCX, kRareBoundThis));
        a_.mov(R(base + 1), RSI);
        a_.mov(RSI, mem(RCX, kRareBoundTarget));
        a_.mov(R(base), RSI);
    }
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
        a_.mov(R(r), std::int32_t(kUndefined));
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
    void ret(std::uint32_t i, const Ins& in, bool numberInRax = false);
    void retDeferred(std::uint32_t i, const Ins& in, bool numberInRax, bool constructs);
    /// R11 = the frame after the top one (R13): from the address, so that nothing waits on the top's last store.
    void topFrame() { a_.lea(R11, mem(R13, std::int32_t(sizeof(Frame)))); }
    void genStep(std::uint32_t i, const Ins& in, Label& other, Label& done);
    void genOp(std::uint32_t i, const Ins& in);
    void genEnd();
    void generatorTest(Reg gen, Reg next, JSValue uid, Label& no);
    void noteMade(std::uint32_t i);
    void noteCalled(std::uint32_t i);
    void needCallTables() { needCallTables(code_); }
    // ---- code all functions share (site_stubs.cpp) ----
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

    // ---- the SSA tier (ssa_emit.cpp); `ssa_` is null otherwise ----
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
    /// The graph tier (graph_emit.cpp): a template that runs in its code, and where its long way comes back (an instruction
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
    /// what an invalid operation makes there), each with either sign; none of them runs into the tags. So: a number read from a boxed value, an int32 made a double, and what sums,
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

};

/// How a relation reads off the flags: after `cmp` of two int32, condition `ic`; after `ucomisd` (with the operands
/// swapped when `swap`) condition `dc`, which is false when either is NaN, except in the negated forms, which are true.
struct Relation
{
    Cond ic;
    bool swap;
    Cond dc;
    bool doubles;
};

Relation relationOf(Op op);

#if SCRIPT_VM_GRAPH_TIER
void* flatStub(VM& vm, std::uint32_t n);
#endif
void megaLoad(Asm& a);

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

const ReadStubs& readStubs();
void* storeStub();

void* const* siteTable(VM& vm, CodeBlock* code);
void noteAhead(CodeBlock& code, std::size_t i, std::uint8_t note) noexcept;
extern "C" SCRIPT_JIT_ABI void scriptVmSsaMoveBytes(std::uint8_t* to, const std::uint8_t* from, std::size_t count);
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaStrictEquals(std::uint64_t a, std::uint64_t b);

#if SCRIPT_VM_GRAPH_TIER
/// The joins of short strings, called with two strings in x14 and x15, whose cells they keep. x17: the string, or 0 when the
/// routine has not done it. They use x0-x3, x8 and x16.
struct TextStubs
{
    void* join = nullptr;    ///< `x14 + x15`
    void* append = nullptr;  ///< the same for a register that builds a string (`Op::Append`): its own string may grow in place
    void* order = nullptr;   ///< 1, 2 or 3 as `x14` comes before, is or comes behind `x15`
    void* locale = nullptr;  ///< the same by `localeCompare` with ICU (`compareLetters`)
    /// `[n]`: the text of the `n` strings at x1, `w2` of them empty and `x5` units in all, in one string, as `ropeStubs` answers: in
    /// x8, or 0.
    /// Uses x0, x2, x3 and x14-x17.
    void* flat[kMostRope + 1] = {};
    /// The `w2` pieces at x1, strings or small numbers, after the string in x8, a register's own with room for them: that string in x8,
    /// or 0. Uses x0-x5 and x14-x17.
    void* appendAll = nullptr;
};

SCRIPT_JIT_ABI std::uint64_t graphTextOrder(std::uint64_t x, std::uint64_t y) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphLocaleOrder(std::uint64_t x, std::uint64_t y) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphJoin(VM* vm, std::uint64_t x, std::uint64_t y) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphJoinUnit(VM* vm, std::uint64_t x, std::uint64_t unit) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphAppend(VM* vm, std::uint64_t x, std::uint64_t y) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphAppendUnit(VM* vm, std::uint64_t x, std::uint64_t unit) noexcept;
SCRIPT_JIT_ABI void graphTrim(VM* vm, std::uint64_t s) noexcept;
const TextStubs& textStubs(VM& vm);
SCRIPT_JIT_ABI double graphRemainder(double x, double y) noexcept;
SCRIPT_JIT_ABI double graphPower(double x, double y) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphReadAny(VM* vm, std::uint64_t cell, Key key) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphReadValue(VM* vm, std::uint64_t value, Key key) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphNextChar(VM* vm, std::uint64_t text, std::uint64_t index) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphCharCode(VM*, std::uint64_t text, std::uint32_t index, std::uint32_t pair) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphTypedRead(std::uint64_t cell, std::uint32_t i) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphReadBelow(VM* vm, std::uint64_t cell, std::int32_t i) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphNameOf(std::uint64_t cell, VM* vm) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphReadNamed(VM* vm, std::uint64_t cell, std::uint64_t name) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphReadKeyed(VM* vm, std::uint64_t cell, std::uint64_t name) noexcept;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
extern int graphCount;
#endif
SCRIPT_JIT_ABI std::uint64_t graphIsArray(std::uint64_t x) noexcept;
SCRIPT_JIT_ABI std::uint64_t graphOrder(std::uint64_t x, std::uint64_t y, std::uint64_t op) noexcept;

/// The nodes of `f` into `G`; `need`: registers from the frame's first to past the largest frame a direct call pushes. Why not, or null.
const char* lowerGraph(Baseline& base, const graph::Front& f, std::vector<std::uint8_t>& notes, const WaitingFrame& waiting, graph::Graph& G,
                       std::uint32_t& need);

/// The graph tier's code of `code`, or null and `why`, or `kCompileLater`.
Tier2Code* compileGraph(VM& vm, CodeBlock* code, const WaitingFrame& frame, const char** why);
void dropGraphExits(void* table) noexcept;
#endif

#endif  // SCRIPT_VM_BASELINE

}  // namespace vm
}  // namespace internal
}  // namespace script
