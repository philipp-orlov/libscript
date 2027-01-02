// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The graph tier's machine code. Registers and instructions are named as arm64's here; on x86-64 the assembler has the same
// ones for them (raw_x64.cpp). An int32 in a register says nothing of the register's high half; whoever boxes or widens it
// takes the low half.
//
// x14-x17 and v31 are free within a node. On arm64 x25, x26 and x29 keep their value over calls, and the rest of what the
// allocator hands out is x0-x13, x18 (not on macOS and Windows) and v0-v30. On x86-64 it is x0-x3, x8, v0-v7 and v16-v22.

#include "baseline_internal.hpp"

#if SCRIPT_VM_GRAPH_TIER

namespace script {
namespace internal {
namespace vm {

/// Where a register's value is when the code is left (`GraphExit`).
struct GraphSlot
{
    std::uint16_t reg;
    std::uint8_t rep;     ///< `graph::Rep`; None: a constant
    std::uint8_t truth;   ///< an int32 that is a truth value
    std::int32_t loc;     ///< a register (32 more for a double one), or -1 - offset from the stack pointer, or kGraphFrame - register
    std::uint64_t bits;
};
constexpr std::int32_t kGraphFrame = -10000000;
struct GraphExit
{
    std::uint32_t bc = 0;      ///< where the baseline code goes on
    std::uint8_t kind = 0;     ///< 0: runs `bc` again; 1: goes on there; 2: what the code took for constant has moved
    std::uint8_t note = 0;
    std::uint8_t undo = 0;     ///< `undoReg` has `undoBy` added already
    std::uint8_t undoReg = 0;
    bool index = false;        ///< `probe` is what `teach` works on, not what it reads, though `bc` is not `teach` (`Pass::holeTests`)
    std::int32_t undoBy = 0;
    std::uint32_t teach = 0;   ///< whose note
    std::uint32_t probe = ~0u; ///< the slot whose value says which note (an int32 was wanted, or without a note an array of a certain kind)
    std::uint32_t first = 0, count = 0;
    std::uint32_t made = 0, makes = 0;  ///< in `GraphExits::unmade`
    std::uint32_t walks = 0;   ///< in `GraphExits::walks`
    std::uint32_t taken = 0;
};
/// What `GraphSlot::rep` says of one that holds an object the exit makes: `bits` is its number there.
constexpr std::uint8_t kGraphMade = 0xFF;
/// Of one that holds a sum of int32s the exit makes: `bits` and what the slots after it hold, `loc & 0xFF` of them, each taken away
/// for which `loc >> 8` has a bit. `truth & 1`: it wraps, and is then shifted to the right by `truth >> 1`.
constexpr std::uint8_t kGraphSum = 0xFE;
struct GraphExits
{
    CodeBlock* code = nullptr;
    std::vector<graph::Unmade> unmade;  ///< (`first`: in `slots`)
    std::vector<std::vector<graph::ArrayWalk>> walks;  ///< (no `graph::List`: those are gone with the job)
    std::vector<GraphExit> exits;
    std::vector<GraphSlot> slots;
    std::vector<std::uint8_t> notes;  ///< `Tier1Code::graphNotes` as the code was made
    std::vector<std::unique_ptr<graph::PutRun>> runs;
    std::uint32_t total = 0;
    std::uint64_t leftAt = 0, lost = 0;  ///< ns: when it was last left, and about how long the baseline code ran after them all
    std::uint32_t news = 0;    ///< those that taught what the code was not made with
    std::uint32_t forgotAt = 0;  ///< `VM::collections` when the code last cleared the registers it leaves stale (`forgetDead`)
};

/// Bytes the exit routine saves below the stack pointer: x0-x30 and v0-v30 by number.
constexpr std::int32_t kGraphSave = 8 * 64;

/// The instruction at `i` was given a fraction in place of a whole number: when it came from a property, its name holds
/// fractions (`VM::fractionNames`); when it came from an array, the other reads of what that register holds are told too.
static void noteFractions(VM& vm, const CodeBlock& code, const JSValue* R, std::uint32_t i)
{
    for (std::uint16_t r : opt::effectsOf(code, i).rd) {
        if (!R[r].isDouble())
            continue;
        for (std::uint32_t k = i, left = 200; k-- > 0 && left--;) {
            const Ins& in = code.code[k];
            const opt::Effects e = opt::effectsOf(code, k);
            if (std::find(e.wr.begin(), e.wr.end(), r) == e.wr.end())
                continue;
            if (in.opcode() == Op::Mov) {
                r = in.b;
                continue;
            }
            if (in.opcode() == Op::GetProp) {
                const std::uint32_t bit = VM::nameBit(code.atoms[in.c]);
                vm.fractionNames[bit >> 6] |= std::uint64_t(1) << (bit & 63);
            } else if (in.opcode() == Op::GetElem) {
                for (std::uint32_t j = 0; j < code.code.size(); j = opt::nextOf(code, j))
                    if (code.code[j].opcode() == Op::GetElem && code.code[j].b == in.b)
                        code.tier1->graphNotes[j] |= graph::note::NotInt;
            }
            break;
        }
    }
}

/// New optimized code for `code`, whose frame `fr` has just left the code in use, which stays in use until then. False when there will be none.
static bool replaceTier2(VM& vm, CodeBlock* code, const Frame* fr)
{
    const auto& heads = code->tier1->graphHeads;
    // (The step of an async function takes in its calls in the baseline code, before the second is made: `mergeAgain`.)
    if (!code->tier1->graphJob && code->tier2Matured < 2 && code->gen)
        return false;
    bool later = false;
    const bool done = installTier2(&vm, code, {nullptr, heads.empty() ? ~0u : heads.back(), fr->argc, false}, &later);
    if (done && code->mergedCopy)
        code->tier1->entry = code->tier1->ctorEntry = code->argsEntry = code->tier1->rx;  // (`scriptVmJitTier2`)
    return done || later;
}

/// The boxes of a closure that a cell of 512 bytes holds.
constexpr std::uint32_t kMostBoxes = (512 - sizeof(JSFunction)) / 8;

/// An empty array for the literal at `bc`, or for the entry of a Map that is given there; null when there is no memory.
static JSArray* graphLiteral(VM* vm, CodeBlock* code, std::uint32_t bc) noexcept
{
    try {
        return vm->newArray(vm->protos.array, 0, code->code[bc].opcode() == Op::NewArray ? code->code[bc].b : 2);
    } catch (...) {
        return nullptr;
    }
}

/// A box for a variable; null when there is no memory.
static SCRIPT_JIT_ABI Box* graphBox(VM* vm, std::uint64_t value) noexcept
{
    try {
        return vm->newBox(JSValue::raw(value));
    } catch (...) {
        return nullptr;
    }
}

/// The closure of the instruction at `bc`; null when there is no memory.
static SCRIPT_JIT_ABI JSFunction* graphClosure(VM* vm, CodeBlock* code, std::uint32_t bc, Box* const* boxes) noexcept
{
    CodeBlock* const child = code->children[code->code[bc].b];
    const std::uint32_t n = std::uint32_t(child->upvals.size());  // (`newFunction` may replace `child`)
    try {
        JSFunction* const f = vm->newFunction(vm->protos.function, child, boxes, n);
        // (The compiled code's scratch array is a root: what stays in it would be kept for good.)
        std::fill_n(vm->closureBoxes, std::min<std::size_t>(n, std::size(vm->closureBoxes)), nullptr);
        return f;
    } catch (...) {
        return nullptr;
    }
}

extern "C" SCRIPT_JIT_ABI CallResult scriptVmGraphExit(VM* vm, GraphExits* table, std::uint32_t at, std::uint64_t* saved)
{
    SCRIPT_VM_CENSUS(Tier2Exit);
    GraphExit& x = table->exits[at];
    Frame* fr = vm->frameTop - 1;
    CodeBlock* const code = table->code;
    const LeavingTier2 leaving(code);  // (a collection in the step below frees no code this goes back into)
    const char* const sp = reinterpret_cast<const char*>(saved) + kGraphSave;
    if (x.undo)
        saved[x.undoReg] = JSValue::int32(std::int32_t(std::uint32_t(saved[x.undoReg]) - std::uint32_t(x.undoBy))).bits;  // (tagged: the state may have it as a value)
    auto valueOf = [&](const GraphSlot& s) noexcept {
        if (graph::Rep(s.rep) == graph::Rep::None)
            return JSValue::raw(s.bits);
        std::uint64_t bits;
        if (s.loc >= 0)
            bits = saved[s.loc];
        else if (s.loc <= kGraphFrame)
            return fr->R[kGraphFrame - s.loc].isDouble() ? JSValue::boxNumber(fr->R[kGraphFrame - s.loc].asDouble()) : fr->R[kGraphFrame - s.loc];
        else
            std::memcpy(&bits, sp + (-1 - s.loc), 8);
        if (graph::Rep(s.rep) == graph::Rep::Raw)
            return JSValue::raw(bits + kDoubleOffset);
        if (graph::Rep(s.rep) == graph::Rep::I32)
            return s.truth ? JSValue::boolean((bits & 1) != 0) : JSValue::int32(std::int32_t(std::uint32_t(bits)));
        if (graph::Rep(s.rep) == graph::Rep::F64 || graph::Rep(s.rep) == graph::Rep::I64) {
            double d;
            std::memcpy(&d, &bits, 8);
            // (A whole number as an int32: the code gone on in may have met no other.)
            return JSValue::boxNumber(graph::Rep(s.rep) == graph::Rep::I64 ? double(std::int64_t(bits)) : d);
        }
        return JSValue::raw(bits);
    };
    // The objects the code did not make, then what is in them.
    JSValue made[32];
    if (x.makes) {
        const VM::NoCollect noCollect(vm->ctx);
        for (std::uint32_t k = 0; k < x.makes; ++k) {
            const graph::Unmade& u = table->unmade[x.made + k];
            JSObject* o;
            if (u.shape == graph::Unmade::kBox) {
                Box* const box = graphBox(vm, JSValue::undefined().bits);
                if (!box) {
                    fr->pc = code->code.data() + x.bc;
                    return CallResult{0, 0};
                }
                made[k] = JSValue::cell(reinterpret_cast<CellPtr>(box));
                continue;
            }
            if (u.shape == graph::Unmade::kClosure) {
                Box* boxes[kMostBoxes];
                for (std::uint32_t i = 0; i < u.count; ++i) {
                    const GraphSlot& s = table->slots[u.first + i];
                    boxes[i] = reinterpret_cast<Box*>((s.rep == kGraphMade ? made[s.bits] : valueOf(s)).asCell());
                }
                o = graphClosure(vm, code, u.aux, boxes);
            } else if (u.shape == graph::Unmade::kArray) {
                o = graphLiteral(vm, code, u.aux);
            } else {
                o = scriptVmSsaNewObject(vm, u.shape, u.aux);
                if (o)
                    std::fill_n(o->inl(), u.aux, JSValue::undefined());  // (the last ones that are undefined are not in the list)
            }
            if (!o) {
                fr->pc = code->code.data() + x.bc;
                return CallResult{0, 0};
            }
            made[k] = toJSValue(o);
        }
        for (std::uint32_t k = 0; k < x.makes; ++k) {
            const graph::Unmade& u = table->unmade[x.made + k];
            for (std::uint32_t i = 0; i < u.count && u.shape != graph::Unmade::kClosure; ++i) {
                const GraphSlot& s = table->slots[u.first + i];
                const JSValue v = s.rep == kGraphMade ? made[s.bits] : valueOf(s);
                if (u.shape == graph::Unmade::kBox)
                    reinterpret_cast<Box*>(made[k].asCell())->value = v;
                else if (u.shape == graph::Unmade::kArray)
                    static_cast<JSArray*>(asObject(made[k]))->append(*vm, v);  // (there is room)
                else
                    asObject(made[k])->inl()[i] = v;
            }
        }
    }
    std::uint8_t note = x.note;
    bool kind = false;  // a site that reads or writes elements has met another kind of array
    if (x.probe != ~0u) {
        const JSValue v = valueOf(table->slots[x.probe]);
        if (!note) {
            kind = isObject(v) && (asObject(v)->cls() == ObjClass::Array || asObject(v)->cls() == ObjClass::TypedArray);
            if (kind) {
                const std::uint16_t before = code->elemProf[x.teach];
                noteElemBase(code, x.teach, v);
                if (code->elemProf[x.teach] == before)
                    note = graph::note::Overflow;  // (known, and taken to be gone)
            } else
                note = graph::note::Shape;
        } else if (x.bc != x.teach && !x.index && x.teach < std::min(code->code.size(), code->prof.size()) && code->code[x.teach].opcode() == Op::GetElem && !v.isNumber()) {
            // (Of a read of an element, the note would say that its index is no number.)
            code->prof[x.teach] |= profBit(v);
            kind = true;
            note = 0;
        } else if (note != graph::note::Miss) {
            note = v.isNumber() ? graph::note::NotInt : graph::note::NotNum;
            if (isBigInt(v) && x.teach < code->prof.size())
                code->prof[x.teach] |= profBit(v);
        } else if (v.isInt32() && v.asInt32() < 0 && code->code[x.teach].opcode() != Op::GetElem)
            note |= graph::note::Overflow;  // (a negative index: a name, which no write of an element adds)
    }
    std::vector<JSValue> sums;
    for (std::uint32_t k = x.first; k < x.first + x.count; ++k)
        if (const GraphSlot& s = table->slots[k]; s.rep == kGraphSum) {
            std::int64_t all = std::int64_t(s.bits);
            for (std::int32_t j = 0; j < (s.loc & 0xFF); ++j) {
                const std::int64_t part = valueOf(table->slots[k + 1 + std::uint32_t(j)]).asInt32();
                all += s.loc >> 8 >> j & 1 ? -part : part;
            }
            sums.push_back(s.truth & 1 ? JSValue::int32(std::int32_t(all) >> (s.truth >> 1)) : JSValue::boxNumber(double(all)));
        }
    // (Those that are in another register's place first.)
    std::size_t sum = 0;
    for (int round = 0; round < 2; ++round)
        for (std::uint32_t k = x.first; k < x.first + x.count; ++k)
            if (const GraphSlot& s = table->slots[k]; s.reg != graph::kSlotReg && (s.loc <= kGraphFrame) == (round == 0))
                fr->R[s.reg] = s.rep == kGraphMade ? made[s.bits] : s.rep == kGraphSum ? sums[sum++] : valueOf(s);
    fr->pc = code->code.data() + x.bc;
    if (x.walks)
        for (const graph::ArrayWalk& w : table->walks[x.walks]) {
            JSValue* const r = fr->R + w.reg;
            const std::uint64_t it = bi::arrayIteratorAt(vm, r[0].bits, w.kind, std::uint32_t(r[1].asInt32()));
            if (!it)
                return CallResult{0, 0};
            r[0] = JSValue::raw(it);
            r[1] = vm->origNativeNext[bi::kArrayIterator];
        }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool trace = std::getenv("GRAPH_EXITS") != nullptr;
    if (trace)
        std::fprintf(stderr, "%.2f graph exit%s %s:%u #%u @%u %s kind %d note %d teach @%u %s, tries %u\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                     tier2Current(code) && code->tier2->graph == table ? "" : " (old)",
                     code->name ? toUtf8(asStringCell(code->name)->text()).c_str() : "anon",
                     code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])), at, x.bc, opName(code->code[x.bc].opcode()), int(x.kind),
                     int(note), x.teach, x.teach < code->code.size() ? opName(code->code[x.teach].opcode()) : "entry", unsigned(code->tier2Tries));
#endif
    if (ssa::stops(code->code[x.bc].opcode())) {  // (`Leave`: a generator stops)
        code->tier2Counter = std::min<std::int32_t>(code->tier2Counter, kBackAfter);
        return CallResult{kStepFall, reinterpret_cast<std::uint64_t>(code->tier1->addressFor(x.bc))};
    }
    try {
        bool fresh = kind;  // it taught something
        if (const Ins& in = code->code[x.bc]; note == graph::note::Shape && x.teach == x.bc && in.opcode() == Op::GetProp && !isObject(fr->R[in.b]))
            if ((&in)[1].opcode() == Op::Cache && !fr->R[in.b].isNullish())
                code->caches[(&in)[1].a].flags |= InlineCache::kPrimitive;
        if (const Ins& in = code->code[x.bc]; (note & graph::note::Miss) && x.teach == x.bc &&
                                                (in.opcode() == Op::GetElem || in.opcode() == Op::PutElem || in.opcode() == Op::In)) {
            // A hole in an array of a class, or one with properties: the code made next knows its shape (`GraphSeen::holes`).
            const JSValue v = fr->R[in.opcode() == Op::GetElem ? in.b : in.opcode() == Op::In ? in.c : in.a];
            if (isObject(v) && asObject(v)->cls() == ObjClass::Array && vm->plainHoles(static_cast<JSArray*>(asObject(v))))
                vm->noteHoleShape(code, x.bc, static_cast<JSArray*>(asObject(v)));
        }
        if (note) {
            if (code->tier1->graphNotes.empty())
                code->tier1->graphNotes.assign(code->code.size() + code->nregs, 0);
            std::uint8_t& n = code->tier1->graphNotes[x.teach];
            fresh = (note & ~n) != 0;
            n |= note;
            if (fresh && note == graph::note::NotInt && x.teach < code->code.size())
                noteFractions(*vm, *code, fr->R, x.teach);
        }
        ++x.taken;
        ++table->total;
        const bool current = tier2Current(code) && code->tier2->graph == table;
        // What the code was not made with: made again the second time, whichever copy of the check failed the first.
        const bool news = kind || (note & ~(x.teach < table->notes.size() ? table->notes[x.teach] : 0)) != 0;
        // A compile costs as much as many ways out, by the size of the code: those a large function takes are heard together.
        // (A way that had not run is taken from now on, and all that follows it is in the baseline code.)
        const std::uint32_t pay = std::uint32_t(code->code.size() / (note & graph::note::Ran ? 16 : 8));
        table->news += news;
        // But one way out may cost a whole turn of a long loop in the baseline code: what they cost is about the time from one to the
        // next, and a compile the main thread less than a microsecond for each instruction.
        constexpr std::uint64_t kMostLost = 50000, kCompileNs = 1000;
        const std::uint64_t now = sys::monotonicNs();
        table->lost += std::min(now - table->leftAt, kMostLost);
        table->leftAt = now;
        const bool dear = table->total > 20 && table->lost > code->code.size() * kCompileNs;
        const bool enough = dear || (news ? table->news >= std::max<std::uint32_t>(fresh ? 2 : 1, pay) : x.taken >= std::max<std::uint32_t>(8, pay));
        if (current && x.kind != 2 && code->tier1->graphJob) {
            // What replaces it is being made, or ready.
            if (!graphJobDone(code->tier1->graphJob))
                code->tier2Counter = std::min<std::int32_t>(code->tier2Counter, kBackAfter);
            else if (!replaceTier2(*vm, code, fr))
                retireTier2(*vm, code);
        } else if (current && (x.kind == 2 || enough || table->total > 40 + 4 * pay)) {
            // A site that goes on failing after it has been heard: its caches have nothing more to say.
            // (A test for a callee hears of it in no other way, `guardExits`.)
            if ((!news || code->code[x.bc].opcode() == Op::JNotCode) && note && x.teach < code->prof.size())
                code->prof[x.teach] |= opt::kProfFailed;
            if (x.kind != 2 && code->tier2Tries < 15 && replaceTier2(*vm, code, fr))
                ++code->tier2Tries;
            else
                retireTier2(*vm, code);
            if ((news || x.kind == 2) && code->tier2Tries)
                --code->tier2Tries;
            code->tier2Counter = std::min<std::int32_t>(code->tier2Counter, kBackAfter);
        } else if (code->tier2Counter > kBackAfter) {
            code->tier2Counter = kBackAfter;  // a loop goes back in soon
        }
        if (x.kind == 0 || (x.kind == 2 && x.undoBy == 0)) {
            const std::uint64_t step = handOverStep(*vm, stepInstruction(*vm, x.bc));
            if (step != kStepFall)
                return CallResult{step, 0};
            const std::uint32_t next = opt::nextOf(*code, x.bc);
            return CallResult{step, reinterpret_cast<std::uint64_t>(code->tier1->addressFor(next))};
        }
        return CallResult{kStepFall, reinterpret_cast<std::uint64_t>(code->tier1->addressFor(x.bc))};
    } catch (...) {
        pendingException = std::current_exception();
        return CallResult{0, 0};
    }
}

/// `tst` of the byte of the cell in `cell` that says a string (`StringCell::kTag`), which it leaves in `t`: NE for one.
inline void testStringTag(A64& a, int t, int cell)
{
    a.rawMem(A64::At::LdrB, t, cell, std::int32_t(offsetof(StringCell, gcFlags)));
    std::uint32_t f = 0;
    A64::rawLogical(StringCell::kTag, false, &f);
    a.raw(0x72000000u | f | unsigned(t) << 5 | 31u);
}
struct GraphJob;
/// Ends a job. `helpers`: whether the context lets helpers work.
struct EndGraphJob
{
    bool helpers = false;
    void operator()(GraphJob* j) const noexcept;
};
using GraphJobPtr = std::unique_ptr<GraphJob, EndGraphJob>;

/// The megamorphic table of stores for the graph tier's code (`VM::megaStores`; the VM is in x21): called with the object in
/// x14 and the key in x15, a cell of any kind. Both registers stay.
struct GraphStubs
{
    void* store = nullptr;  ///< `x14[x15] = x16`. x17: 1 when it is done, else 0 and nothing is. Uses x1.
    /// The entry of the key x15 in the table x14, an object, of the class in x16 (`TabFind`): x17 as `scriptVmTableEntry` says.
    /// Uses x0-x3, x8 and x16.
    void* find = nullptr;
    /// `scriptVmTablePut` of a value, x16, for a table of the class in x0, whatever x14 is: x17 is 1 when it is done, else 0 and
    /// nothing is. Uses x0-x3, x8 and x16.
    void* put = nullptr;
    /// The iteration of the object x14, with the same registers to use. `walk`: of a Map or a Set, its state in x17, below 0 when it
    /// is not so simple (`Baseline::tableWalkStart`). `step`: the end of the entry after the one of number w15 in x17, 0 without
    /// one, 1 when it has to be looked for. `gen`: x17 is 1 for a generator that iterates as made (`generatorPristine`), else 0.
    void *walk = nullptr, *step = nullptr, *gen = nullptr;
    /// Whether the object x14 has a property x15 (a cell) of its own, by the megamorphic table, with the same registers to use:
    /// x17 is 1, 0, or -1 when the table does not say.
    void* own = nullptr;
    /// The same of a property of its own or of its prototypes (`key in o`).
    void* has = nullptr;
    /// What the array x14, an object, has under the name x15 when that is one digit or `length`, in x17; 0 when it is another case.
    /// Uses x16.
    void* named = nullptr;
    /// Whether the strings x14 and x15, of one length, have one text: x17 is 1 or 0, or 2 when the characters of one are not in
    /// its cell. Uses x14 to x16.
    void* texts = nullptr;
    /// The first element of the array x14, a value of any kind, that is x15: its index and 2 in x17, 1 when there is none, 0 when that is
    /// not known here (a long array, doubles, holes, strings that are no names). Uses x0-x3 and x16.
    void* among = nullptr;
};

/// What a key of a Map or a Set is, for the probe of its index (`KeyIndex::find`).
enum class TabKey { Int, Object, Text };

/// The probe itself, for the key in `key`, whose table's state is `off` bytes after `base`: x17 is the end of the entry at
/// `have`, and 0 at `none`, which are behind it. An entry of another key, which is in x16, goes to `other`, if there is one; the
/// search goes on at `next`. An object is looked for in the entry found last and the one after it first: a program goes through
/// the same objects in the same order again and again, and the index is all over memory. Uses x1-x3, x8 and x16.
void tableProbe(A64& a, TabKey kind, int base, std::int32_t off, int key, const TableLayout& l, Label& next, Label& none, Label& have, Label* other)
{
    using At = A64::At;
    constexpr int kHash = 1, kMask = 2, kSlots = 3, kEntries = 8, kGot = 16, kAt = 17;
    const auto rrr = [&a](std::uint32_t op, int d, int n, int m) { a.raw(op | unsigned(m) << 16 | unsigned(n) << 5 | unsigned(d)); };
    a.rawMem(At::LdrX, kSlots, base, off + l.slots);
    a.rawMem(At::LdrX, kMask, base, off + l.slots + 8);
    a.rawZero(false, true, kSlots, none);  // (no index yet)
    a.rawMem(At::LdrX, kEntries, base, off + l.entries);
    Label found, search;
    if (kind == TabKey::Object) {
        constexpr int kEnd = kGot;
        a.rawMem(At::LdrW, kAt, base, off + l.last);
        a.rawMem(At::LdrX, kEnd, base, off + l.entries + 8);
        rrr(0x8B001400u, kAt, kEntries, kAt);  // add x17, x8, x17, lsl #5
        for (Label* hit : {&have, &found}) {
            a.rawAdd(kAt, kAt, 32);
            rrr(0xEB000000u, 31, kAt, kEnd);
            a.rawCond(8, search);  // hi
            a.rawMem(At::LdrX, kHash, kAt, l.key - 32);
            rrr(0xEB000000u, 31, kHash, key);
            a.rawCond(0, *hit);
        }
        a.bind(search);
    }
    rrr(0xCB000000u, kMask, kMask, kSlots);
    a.rawAdd(kMask, kMask, -4);
    // `KeyIndex::spread`
    if (kind == TabKey::Text) {
        a.rawMem(At::LdrX, kHash, key, kStrHash);
        rrr(0x8A000800u, kHash, kMask, kHash);  // and x1, x2, x1, lsl #2
    } else {
        a.rawImm(kGot, base::kGoldenRatio64);
        if (kind == TabKey::Int)
            a.raw(0x93407C00u | unsigned(key) << 5 | kHash);  // sxtw
        rrr(0x9B007C00u, kHash, kind == TabKey::Object ? key : kHash, kGot);
        rrr(0xCA400000u | 32u << 10, kHash, kHash, kHash);  // eor x1, x1, x1, lsr #32
        rrr(0x9B007C00u, kHash, kHash, kGot);
        rrr(0x8A400000u | 30u << 10, kHash, kMask, kHash);  // and x1, x2, x1, lsr #30 (the high half, by four)
    }
    Label loop;
    a.bind(loop);
    a.raw(0xB8606800u | unsigned(kHash) << 16 | unsigned(kSlots) << 5 | unsigned(kAt));  // ldr w17, [x3, x1]
    a.rawZero(false, false, kAt, none);
    rrr(0x8B001400u, kAt, kEntries, kAt);  // add x17, x8, x17, lsl #5
    a.rawMem(At::LdrX, kGot, kAt, l.key - 32);
    rrr(0xEB000000u, 31, kGot, key);
    a.rawCond(0, kind == TabKey::Object ? found : have);  // (the key of an entry that was deleted is undefined)
    if (other)
        a.rawBranch(*other);
    a.bind(next);
    a.rawAdd(kHash, kHash, 4);
    rrr(0x8A000000u, kHash, kHash, kMask);
    a.rawBranch(loop);
    a.bind(none);
    a.rawImm(kAt, 0);
    if (kind == TabKey::Object) {
        a.rawBranch(have);
        a.bind(found);
        rrr(0xCB000000u, kGot, kAt, kEntries);
        a.raw(0xD345FC00u | unsigned(kGot) << 5 | unsigned(kGot));  // lsr x16, x16, #5
        a.rawAdd(kGot, kGot, -1);
        a.rawMem(At::StrW, kGot, base, off + l.last);
    }
    a.bind(have);
}


/// Whether there is `GraphStubs::put`: x86-64 has too few registers for it.
#if defined(__x86_64__)
constexpr bool kPutsInTable = false;
#else
constexpr bool kPutsInTable = true;
#endif

static const GraphStubs& graphStubs()
{
    static const GraphStubs result = [] {
        static_assert(offsetof(VM, megaStores) < 32760, "one load finds the table");
        GraphStubs st;
        A64 a;
        using At = A64::At;
        constexpr int kObj = 14, kKey = 15, kVal = 16, kOut = 17, kVm = 21;
        constexpr int EQ = 0, NE = 1, HS = 2;
        const auto rrr = [&a](std::uint32_t op, int d, int n, int m) { a.raw(op | unsigned(m) << 16 | unsigned(n) << 5 | unsigned(d)); };
        const auto cmpW = [&](int n, int m) { rrr(0x6B000000u, 31, n, m); };
#if defined(__x86_64__)
        constexpr int kP = 8, kQ = 2;  // two registers more, kept
        const auto enter = [&a] {
            a.push(RAX);
            a.push(RDX);
        };
        const auto leave = [&a] {
            a.pop(RDX);
            a.pop(RAX);
            a.ret();
        };
#else
        constexpr int kP = 12, kQ = 13;
        const auto enter = [&a] {
            a.raw(0xD10043FFu);  // sub sp, sp, #16
            a.raw(0xA93F378Cu);  // stp x12, x13, [x28, #-16]
        };
        const auto leave = [&a] {
            a.raw(0xA97F378Cu);  // ldp x12, x13, [x28, #-16]
            a.raw(0x910043FFu);  // add sp, sp, #16
            a.ret();
        };
#endif
        const auto logObj = [&] {
            Label logged, full;
            a.rawMem(At::LdrB, 1, kObj, kHdrGc);
            std::uint32_t f = 0;
            A64::rawLogical(kLoggedGc, false, &f);
            a.raw(0x72000000u | f | 1u << 5 | 31u);
            a.rawCond(NE, logged);
            a.raw(0x32000000u | f | 1u << 5 | 1u);
            a.rawMem(At::StrB, 1, kObj, kHdrGc);
            a.rawMem(At::LdrX, kP, kVm, std::int32_t(offsetof(VM, remBump)));
            a.rawMem(At::LdrX, 1, kVm, std::int32_t(offsetof(VM, remEnd)));
            rrr(0xEB000000u, 31, kP, 1);
            a.rawCond(HS, full);
            a.rawMem(At::StrX, kObj, kP, 0);
            a.rawAdd(kP, kP, 8);
            a.rawMem(At::StrX, kP, kVm, std::int32_t(offsetof(VM, remBump)));
            a.rawBranch(logged);
            a.bind(full);
            a.rawMem(At::StrX, kObj, kVm, std::int32_t(offsetof(VM, loggedCell)));
#if defined(__x86_64__)
            a.callBoxMoved(stubs().logCell);
#else
            a.raw(0xD10043FFu);  // sub sp, sp, #16
            a.raw(0xA93F3F8Eu);  // stp x14, x15, [x28, #-16]
            a.callBoxMoved(stubs().logCell);
            a.raw(0xA97F3F8Eu);  // ldp x14, x15, [x28, #-16]
            a.raw(0x910043FFu);  // add sp, sp, #16
#endif
            a.bind(logged);
        };
        // The entry for the shape in `shape`, in x12; `t` is free too.
        const auto entry = [&](int shape, int t, std::int32_t table, int log2, Label& miss) {
            a.rawImm(kP, 0x9E3779B1u);
            rrr(0x1B007C00u, kP, shape, kP);  // mul w12, shape, w12
            a.rawImm(t, 0x85EBCA6Bu);
            a.raw(0xD344FC00u | unsigned(kKey) << 5 | kQ);  // lsr x13, x15, #4
            rrr(0x1B007C00u, kQ, kQ, t);
            rrr(0x4A000000u, kP, kP, kQ);  // eor
            a.raw(0x53007C00u | unsigned(32 - VM::kMegaBits) << 16 | unsigned(kP) << 5 | kP);  // lsr w12, w12, #n
            a.rawMem(At::LdrX, t, kVm, table);
            a.rawZero(false, true, t, miss);
            a.raw(0x8B000000u | unsigned(kP) << 16 | unsigned(log2) << 10 | unsigned(t) << 5 | kP);  // add x12, t, x12, lsl #log2
        };
        {
            Label miss, write, chain, out, first, done;
            enter();
            a.rawMem(At::LdrW, 1, kObj, 0);
            entry(1, kOut, std::int32_t(offsetof(VM, megaStores)), 5, miss);
            a.rawMem(At::LdrW, kQ, kP, std::int32_t(offsetof(MegaStore, shape)));
            cmpW(kQ, 1);
            a.rawCond(NE, miss);
            a.rawMem(At::LdrX, kQ, kP, std::int32_t(offsetof(MegaStore, key)));
            rrr(0xEB000000u, 31, kQ, kKey);
            a.rawCond(NE, miss);
            // (A store to a prototype may be watched, and one that may not grow gains nothing.)
            a.rawMem(At::LdrB, 1, kObj, kHdrFlags);
            a.rawImm(kQ, cellflags::kIsProto | cellflags::kNotExtensible);
            rrr(0x6A000000u, 31, 1, kQ);
            a.rawMem(At::LdrW, kQ, kP, std::int32_t(offsetof(MegaStore, index)));
            a.rawMem(At::LdrW, kOut, kP, std::int32_t(offsetof(MegaStore, next)));
            a.rawCond(NE, miss);
            a.rawZero(false, false, kOut, write);
            a.rawMem(At::LdrX, 1, kP, std::int32_t(offsetof(MegaStore, validity)));
            a.rawZero(false, true, 1, chain);
            a.rawMem(At::LdrW, 1, 1, kValidityValid);
            a.rawZero(false, false, 1, miss);
            a.bind(chain);
            a.rawMem(At::LdrB, 1, kObj, kHdrAux);
            rrr(0x6B000000u, 1, kQ, 1);
            a.rawAdd(kP, kObj, kObjInline);
            a.rawCond(HS, out);
            a.rawMemAt(At::StrX, kVal, kP, kQ);
            a.bind(done);
            a.rawMem(At::StrW, kOut, kObj, 0);
            logObj();
            a.rawImm(kOut, 1);
            leave();
            a.bind(out);
            a.rawMem(At::LdrX, kP, kObj, kObjSlots);
            a.rawZero(false, true, kP, first);
            a.rawMem(At::LdrW, kQ, kP, -8);  // (`SlotsHeader::capacity`)
            cmpW(1, kQ);
            a.rawCond(HS, miss);
            a.rawMemAt(At::StrX, kVal, kP, 1);
            a.rawBranch(done);
            // The first property outside the object: a buffer for four, as `JSObject::growSlots` makes it.
            a.bind(first);
            a.rawZero(true, false, 1, miss);
            constexpr std::size_t kFirst = sizeof(SlotsHeader) + 4 * sizeof(JSValue);
            a.rawMem(At::LdrX, kQ, kVm, std::int32_t(offsetof(VM, siteHeap)));
            a.rawAdd(kQ, kQ, TraceHeap::roomAt(TraceHeap::Space::Buffers, kFirst));
            a.rawMem(At::LdrX, kP, kQ, std::int32_t(offsetof(TraceHeap::Room, bump)));
            a.rawMem(At::LdrX, 1, kQ, std::int32_t(offsetof(TraceHeap::Room, end)));
            rrr(0xEB000000u, 31, kP, 1);
            a.rawCond(EQ, miss);
            a.rawAdd(1, kP, std::int64_t(kFirst));
            a.rawMem(At::StrX, 1, kQ, std::int32_t(offsetof(TraceHeap::Room, bump)));
            a.rawMem(At::StrX, 31, kP, std::int32_t(offsetof(SlotsHeader, rare)));
            a.rawImm(kQ, 4);
            a.rawMem(At::StrX, kQ, kP, std::int32_t(offsetof(SlotsHeader, capacity)));  // (and `pad`)
            a.rawAdd(kP, kP, std::int64_t(sizeof(SlotsHeader)));
            a.rawImm(kQ, kUndefined);
            a.rawMem(At::StrX, kVal, kP, 0);
            for (int k = 1; k < 4; ++k)
                a.rawMem(At::StrX, kQ, kP, 8 * k);
            a.rawMem(At::StrX, kP, kObj, kObjSlots);
            a.rawBranch(done);
            a.bind(write);
            a.rawMem(At::LdrB, 1, kObj, kHdrAux);
            rrr(0x6B000000u, 1, kQ, 1);
            a.rawAdd(kP, kObj, kObjInline);
            a.rawImm(kOut, 1);
            Label far;
            a.rawCond(HS, far);
            a.rawMemAt(At::StrX, kVal, kP, kQ);
            logObj();
            a.rawImm(kOut, 1);
            leave();
            a.bind(far);
            a.rawMem(At::LdrX, kP, kObj, kObjSlots);
            a.rawMemAt(At::StrX, kVal, kP, 1);
            logObj();
            a.rawImm(kOut, 1);
            leave();
            a.bind(miss);
            a.rawImm(kOut, 0);
            leave();
        }
        const auto cmpX = [&](int n, int m) { rrr(0xEB000000u, 31, n, m); };
        const auto cmpWI = [&](int r, unsigned v) { a.raw(0x7100001Fu | v << 10 | unsigned(r) << 5); };
        std::size_t own = 0, has = 0;
        for (const bool chain : {false, true}) {
            (chain ? has : own) = a.buf.size();
            Label ask;
            a.rawMem(At::LdrW, 16, kObj, 0);
            a.raw(0xD344FC00u | unsigned(kKey) << 5 | 0);  // lsr x0, x15, #4
            rrr(0x8B000000u, 1, 16, 0);  // (`VM::megaKeyPart`)
            rrr(0x8B000000u | 6u << 10, 1, 1, 0);
            rrr(0x8B400000u | 32u << 10, 1, 1, 0);
            rrr(0xAA000000u | 32u << 10, 16, 16, 0);
            a.rawMem(At::LdrX, 2, kVm, std::int32_t(offsetof(VM, megaRead)));
            a.rawZero(false, true, 2, ask);
            a.raw(0xD3400000u | (VM::kMegaBits - 1) << 10 | 1u << 5 | 1);  // ubfx x1, x1, #0, #kMegaBits
            static_assert(sizeof(MegaPlace) == 16, "");
            rrr(0x8B000000u | 4u << 10, 3, 2, 1);  // add x3, x2, x1, lsl #4
            a.rawMem(At::LdrX, 3, 3, std::int32_t(offsetof(MegaPlace, tag)));
            cmpX(3, 16);
            a.rawCond(NE, ask);
            a.rawImm(3, sizeof(MegaEntry));
            rrr(0x9B007C00u, 1, 1, 3);
            a.rawAdd(2, 2, std::int64_t(offsetof(VM::MegaTable, entry)));
            rrr(0x8B000000u, 1, 1, 2);
            Label mine;
            if (chain) {
                a.rawMem(At::LdrW, 2, 1, std::int32_t(offsetof(MegaEntry, index)));
                static_assert(VM::kMegaAbsent == 0xFFFFFFFFu, "");
                a.raw(0x3100045Fu);  // cmn w2, #1
                a.raw(0x9A9F07E0u | unsigned(kOut));  // cset x17, ne
                a.ret();
                a.bind(ask);
                a.rawImm(kOut, ~std::uint64_t(0));
                a.ret();
                continue;
            }
            a.rawMem(At::LdrX, 2, 1, std::int32_t(offsetof(MegaEntry, holder)));
            a.rawZero(false, true, 2, mine);
            a.rawImm(kOut, 0);
            a.ret();
            a.bind(mine);
            a.rawMem(At::LdrW, 2, 1, std::int32_t(offsetof(MegaEntry, getter)));
            a.rawZero(true, false, 2, ask);
            a.rawMem(At::LdrW, 2, 1, std::int32_t(offsetof(MegaEntry, index)));
            a.raw(0x3100085Fu);  // cmn w2, #2
            a.rawCond(HS, ask);  // (`VM::kMegaValue`, `kMegaAbsent`)
            a.rawImm(kOut, 1);
            a.ret();
            a.bind(ask);
            a.rawImm(kOut, ~std::uint64_t(0));
            a.ret();
        }
        const std::size_t named = a.buf.size();
        {
            constexpr int kTag = 23, kNotCell = 24;
            Label no, name;
            a.rawMem(At::LdrB, kVal, kObj, kHdrCls);
            cmpWI(kVal, unsigned(ObjClass::Array));
            a.rawCond(NE, no);
            rrr(0xEA000000u, 31, kKey, kNotCell);
            a.rawCond(NE, no);
            a.rawMem(At::LdrX, kVal, kVm, std::int32_t(offsetof(VM, atoms.length)));
            cmpX(kKey, kVal);
            a.rawCond(NE, name);
            a.rawMem(At::LdrW, kOut, kObj, kArrayLength);
            a.raw(0x7201001Fu | unsigned(kOut) << 5);  // tst w17, #0x80000000
            a.rawCond(NE, no);
            rrr(0xAA000000u, kOut, kOut, kTag);
            a.ret();
            a.bind(name);
            testStringTag(a, kVal, kKey);
            a.rawCond(EQ, no);
            a.rawMem(At::LdrW, kVal, kKey, kStrLength);
            cmpWI(kVal, 1);
            a.rawCond(NE, no);
            a.rawMem(At::LdrB, kVal, kKey, kStrBits);
            a.rawImm(kOut, StringCell::kOutOfLine);
            rrr(0xEA000000u, 31, kVal, kOut);
            a.rawCond(NE, no);
            a.rawMem(At::LdrH, kOut, kKey, kStrChars);
            a.raw(0x51000000u | unsigned('0') << 10 | unsigned(kOut) << 5 | kOut);  // sub w17, w17, #'0'
            cmpWI(kOut, 10);
            a.rawCond(HS, no);
            a.rawMem(At::LdrW, kVal, kObj, kArrayLength);
            cmpW(kOut, kVal);
            a.rawCond(HS, no);
            a.rawMem(At::LdrX, kVal, kObj, kArrayElems);
            a.rawMemAt(At::LdrX, kOut, kVal, kOut);
            a.rawImm(kVal, kHole);
            cmpX(kOut, kVal);
            a.rawCond(EQ, no);
            a.ret();
            a.bind(no);
            a.rawImm(kOut, 0);
            a.ret();
        }
        const std::size_t among = a.buf.size();
        {
            constexpr int kTag = 23, kNotCell = 24, kFrom = 0, kAt = 1, kEnd = 2, kGot = 3;
            constexpr int LO = 3, HI = 8, LT = 11;
            const auto tstCell = [&](int r) { rrr(0xEA000000u, 31, r, kNotCell); };
            const auto isName = [&](int r, Label& no) {
                testStringTag(a, kVal, r);
                a.rawCond(EQ, no);
                a.rawMem(At::LdrB, kVal, r, kStrInterned);
                a.rawZero(false, false, kVal, no);
            };
            Label no, none, found, number, object, one;
            tstCell(kObj);
            a.rawCond(NE, no);
            a.rawMem(At::LdrB, kVal, kObj, kHdrCls);
            a.rawMem(At::LdrW, kEnd, kObj, kArrayLength);
            cmpWI(kEnd, 32);
            a.rawCond(HI, no);
            // (Only an object has a class but `Plain`.)
            cmpWI(kVal, unsigned(ObjClass::Array));
            Label values;
            a.rawCond(EQ, values);
            cmpWI(kVal, unsigned(ObjClass::IntArray));
            a.rawCond(NE, no);
            cmpX(kKey, kTag);
            a.rawCond(LO, no);
            a.bind(values);
            a.rawMem(At::LdrX, kFrom, kObj, kArrayElems);
            rrr(0x8B000000u | 3u << 10, kEnd, kFrom, kEnd);  // add x2, x0, x2, lsl #3
            a.rawAdd(kAt, kFrom, 0);
            cmpX(kKey, kTag);
            a.rawCond(HS, number);
            tstCell(kKey);
            a.rawCond(NE, no);
            a.rawMem(At::LdrSB, kVal, kKey, kHdrKind);
            cmpWI(kVal, 0);
            a.rawCond(LT, object);  // (a cell of the VM)
            isName(kKey, no);
            {
                Label loop;
                a.bind(loop);
                cmpX(kAt, kEnd);
                a.rawCond(EQ, none);
                a.rawMem(At::LdrX, kGot, kAt, 0);
                a.rawAdd(kAt, kAt, 8);
                cmpX(kGot, kKey);
                a.rawCond(EQ, found);
                tstCell(kGot);
                a.rawCond(NE, one);
                a.rawMem(At::LdrSB, kVal, kGot, kHdrKind);
                cmpWI(kVal, 0);
                a.rawCond(LT, loop);
                isName(kGot, no);
                a.rawBranch(loop);
                a.bind(one);
                a.raw(0xF100001Fu | unsigned(kHole) << 10 | unsigned(kGot) << 5);  // cmp x3, #kHole
                a.rawCond(NE, loop);
                a.rawBranch(no);
            }
            a.bind(object);
            {
                Label loop;
                a.bind(loop);
                cmpX(kAt, kEnd);
                a.rawCond(EQ, none);
                a.rawMem(At::LdrX, kGot, kAt, 0);
                a.rawAdd(kAt, kAt, 8);
                cmpX(kGot, kKey);
                a.rawCond(EQ, found);
                a.raw(0xF100001Fu | unsigned(kHole) << 10 | unsigned(kGot) << 5);
                a.rawCond(NE, loop);
                a.rawBranch(no);
            }
            a.bind(number);
            {
                Label loop;
                a.bind(loop);
                cmpX(kAt, kEnd);
                a.rawCond(EQ, none);
                a.rawMem(At::LdrX, kGot, kAt, 0);
                a.rawAdd(kAt, kAt, 8);
                cmpX(kGot, kKey);
                a.rawCond(EQ, found);
                cmpX(kGot, kTag);
                a.rawCond(HS, loop);
                tstCell(kGot);
                a.rawCond(EQ, loop);
                a.raw(0xF100001Fu | 0x3Fu << 10 | unsigned(kGot) << 5);  // cmp x3, #63: a double, or undefined, null, false or true, or a hole
                a.rawCond(HI, no);
                a.raw(0xF100001Fu | unsigned(kHole) << 10 | unsigned(kGot) << 5);
                a.rawCond(NE, loop);
                a.rawBranch(no);
            }
            a.bind(found);
            rrr(0xCB000000u, kOut, kAt, kFrom);
            a.raw(0xD343FC00u | unsigned(kOut) << 5 | unsigned(kOut));  // lsr x17, x17, #3: one more than the index
            a.rawAdd(kOut, kOut, 1);
            a.ret();
            a.bind(none);
            a.rawImm(kOut, 1);
            a.ret();
            a.bind(no);
            a.rawImm(kOut, 0);
            a.ret();
        }
        // The state of the Map or the Set x14, in x0 (`Baseline::tableState`). Uses x17.
        const auto stateOf = [&](Label& unknown) {
            Label inCell, state;
            a.rawMem(At::LdrB, kOut, kObj, kHdrFlags);
            a.rawImm(0, cellflags::kHasRare);
            rrr(0xEA000000u, 31, kOut, 0);
            a.rawCond(0, inCell);
            a.rawMem(At::LdrX, kOut, kObj, kObjSlots);
            a.rawMem(At::LdrX, kOut, kOut, -16);
            a.rawMem(At::LdrX, 0, kOut, kRareExt);
            a.rawZero(true, true, 0, state);
            a.bind(inCell);
            a.rawMem(At::LdrB, kOut, kObj, kHdrAux);
            cmpWI(kOut, 3);
            a.rawCond(NE, unknown);
            a.rawAdd(0, kObj, std::int64_t(JSObject::bytesFor(3)));
            a.bind(state);
        };
        const std::int32_t stored = a.here();
        a.align(16);
        const std::int32_t find = a.here();
        if (const TableLayout l = tableLayout(); l.ok) {
            constexpr int kKeyOf = 16, LO = 3, LT = 11, kTag = 23, kNotCell = 24;
            Label unknown, object;
            const auto tst = [&](int n, int m) { rrr(0xEA000000u, 31, n, m); };
            a.rawMem(At::LdrB, kOut, kObj, kHdrCls);
            cmpW(kOut, 16);
            a.rawCond(NE, unknown);
            stateOf(unknown);
            {
                // Two int32s are one key only as one value; a double may be the same number.
                Label number, next, none, have, other;
                tst(kKey, kTag);
                a.rawCond(EQ, number);
                rrr(0xEB000000u, 31, kKey, kTag);
                a.rawCond(LO, unknown);
                tableProbe(a, TabKey::Int, 0, 0, kKey, l, next, none, have, &other);
                a.ret();
                a.bind(other);
                tst(kKeyOf, kTag);
                a.rawCond(EQ, next);
                rrr(0xEB000000u, 31, kKeyOf, kTag);
                a.rawCond(HS, next);
                a.rawBranch(unknown);
                a.bind(number);
            }
            tst(kKey, kNotCell);
            a.rawCond(NE, unknown);
            a.rawMem(At::LdrSB, kOut, kKey, 7);
            cmpWI(kOut, 0);
            a.rawCond(LT, object);
            testStringTag(a, kOut, kKey);
            a.rawCond(EQ, unknown);
            a.rawMem(At::LdrX, kOut, kKey, kStrHash);
            a.rawZero(false, true, kOut, unknown);
            {
                Label next, none, have, other, four, last, same;
                tableProbe(a, TabKey::Text, 0, 0, kKey, l, next, none, have, &other);
                a.ret();
                a.bind(other);
                tst(kKeyOf, kNotCell);
                a.rawCond(NE, next);
                testStringTag(a, 0, kKeyOf);
                a.rawCond(EQ, next);
                a.rawMem(At::LdrX, 0, kKeyOf, kStrHash);
                a.rawMem(At::LdrX, 17, kKey, kStrHash);
                rrr(0xEB000000u, 31, 0, 17);
                a.rawCond(NE, next);
                // Of one hash: of one text, as good as always. The entry again, in x1.
                a.raw(0xB8606800u | 1u << 16 | 3u << 5 | 1u);  // ldr w1, [x3, x1]
                rrr(0x8B001400u, 1, 8, 1);
                a.rawMem(At::LdrW, 0, kKeyOf, kStrLength);
                a.rawMem(At::LdrW, 2, kKey, kStrLength);
                cmpW(0, 2);
                a.rawCond(NE, unknown);
                a.rawMem(At::LdrB, 2, kKeyOf, kStrBits);
                a.rawMem(At::LdrB, 3, kKey, kStrBits);
                rrr(0x2A000000u, 2, 2, 3);
                a.rawImm(3, StringCell::kOutOfLine);
                tst(2, 3);
                a.rawCond(NE, unknown);
                a.rawAdd(kKeyOf, kKeyOf, kStrChars);
                a.rawAdd(3, kKey, kStrChars);
                a.bind(four);
                a.raw(0x71001000u);  // subs w0, w0, #4
                a.rawCond(LO, last);
                a.raw(0xF8408400u | unsigned(kKeyOf) << 5 | 2u);  // ldr x2, [x16], #8
                a.raw(0xF8408400u | 3u << 5 | 8u);
                rrr(0xEB000000u, 31, 2, 8);
                a.rawCond(EQ, four);
                a.rawBranch(unknown);
                a.bind(last);
                // (One to three more: a cell takes whole words.)
                a.raw(0x31001000u);  // adds w0, w0, #4
                a.rawCond(EQ, same);
                a.rawMem(At::LdrX, 2, kKeyOf, 0);
                a.rawMem(At::LdrX, 8, 3, 0);
                rrr(0xCA000000u, 2, 2, 8);
                a.raw(0x4B0013E0u);  // neg w0, w0, lsl #4
                rrr(0x9AC02000u, 2, 2, 0);  // lsl x2, x2, x0
                a.rawZero(true, true, 2, unknown);
                a.bind(same);
                a.rawAdd(kOut, 1, 0);
                a.ret();
            }
            a.bind(object);
            {
                Label next, none, have;
                tableProbe(a, TabKey::Object, 0, 0, kKey, l, next, none, have, nullptr);
                a.ret();
            }
            a.bind(unknown);
        }
        a.rawImm(kOut, 1);
        a.ret();
        const std::int32_t found = a.here();
        a.align(16);
        const std::int32_t put = a.here();
        if (const TableLayout l = tableLayout(); l.ok && kPutsInTable) {
            constexpr int LO = 3, HI = 8, GE = 10, LT = 11, kTag = 23, kNotCell = 24;
            Label slow, number, object, look, done, append;
            const auto tst = [&](int n, int m) { rrr(0xEA000000u, 31, n, m); };
            const auto strong = [&] {  // (a weak table takes objects, and symbols of some kinds)
                a.rawMem(At::LdrB, 13, kObj, kHdrCls);
                cmpWI(13, unsigned(ObjClass::WeakMap));
                a.rawCond(HS, slow);
            };
            enter();
            a.rawAdd(12, kVal, 0);
            tst(kObj, kNotCell);
            a.rawCond(NE, slow);
            a.rawMem(At::LdrSB, kOut, kObj, 7);
            cmpWI(kOut, 0);
            a.rawCond(GE, slow);
            a.rawMem(At::LdrB, kOut, kObj, kHdrCls);
            cmpW(kOut, 0);
            a.rawCond(NE, slow);
            stateOf(slow);
            a.rawMem(At::LdrX, 13, 0, l.slots);
            a.rawZero(false, true, 13, slow);  // (the first entry)
            a.rawMem(At::LdrW, 13, 0, l.dead);
            cmpWI(13, 32);
            a.rawCond(HI, slow);
            {
                Label next, none, have, other;
                tst(kKey, kTag);
                a.rawCond(EQ, number);
                rrr(0xEB000000u, 31, kKey, kTag);
                a.rawCond(LO, slow);
                strong();
                tableProbe(a, TabKey::Int, 0, 0, kKey, l, next, none, have, &other);
                a.rawBranch(look);
                a.bind(other);  // (a double may be the same number)
                tst(kVal, kTag);
                a.rawCond(EQ, next);
                rrr(0xEB000000u, 31, kVal, kTag);
                a.rawCond(HS, next);
                a.rawBranch(slow);
            }
            a.bind(number);
            tst(kKey, kNotCell);
            a.rawCond(NE, slow);
            a.rawMem(At::LdrSB, kOut, kKey, 7);
            cmpWI(kOut, 0);
            a.rawCond(LT, object);
            {
                // A short string that is an atom is another key than all with other bits (`storedKey`).
                Label next, none, have;
                testStringTag(a, kOut, kKey);
                a.rawCond(EQ, slow);
                a.rawMem(At::LdrB, kOut, kKey, kStrInterned);
                a.rawZero(false, false, kOut, slow);
                a.rawMem(At::LdrW, kOut, kKey, kStrLength);
                cmpWI(kOut, unsigned(ContextImpl::kInternedLength));
                a.rawCond(HI, slow);
                a.rawMem(At::LdrX, kOut, kKey, kStrHash);
                a.rawZero(false, true, kOut, slow);
                strong();
                tableProbe(a, TabKey::Text, 0, 0, kKey, l, next, none, have, nullptr);
                a.rawBranch(look);
            }
            a.bind(object);
            {
                Label next, none, have;
                tableProbe(a, TabKey::Object, 0, 0, kKey, l, next, none, have, nullptr);
            }
            a.bind(look);
            a.rawZero(false, true, kOut, append);
            a.rawMem(At::StrX, 12, kOut, l.value - 32);
            a.bind(done);
            logObj();
            a.rawImm(kOut, 1);
            leave();
            // `TableState::set`: x8 has the entries, x3 the index, x1 the bytes to the slot the search ended at, x2 those to its last.
            a.bind(append);
            a.rawMem(At::LdrX, kVal, 0, l.entries + 8);
            a.rawMem(At::LdrX, kOut, 0, l.entries + 16);
            rrr(0xCB000000u, 13, kVal, 8);
            a.raw(0xD345FC00u | 13u << 5 | 13u);  // lsr x13, x13, #5
            rrr(0xEB000000u, 31, 13, kOut);
            a.rawCond(HS, slow);
            rrr(0x8B000000u, 1, 3, 1);
            a.rawMem(At::LdrX, kOut, 0, l.used);
            a.raw(0xD1002000u | unsigned(kOut) << 5 | 3u);  // sub x3, x17, #8
            a.raw(0xF100E07Fu);  // cmp x3, #56
            a.raw(0x9A9F27E3u);  // cset x3, lo
            a.rawAdd(3, 3, 3);
            a.rawAdd(kOut, kOut, 1);
            rrr(0x9AC02000u, 3, kOut, 3);  // lsl x3, x17, x3
            a.rawAdd(2, 2, 4);
            rrr(0xEB000000u, 31, 3, 2);
            a.rawCond(HI, slow);
            a.rawMem(At::StrX, kOut, 0, l.used);
            a.rawMem(At::StrX, kKey, kVal, l.key);
            a.rawMem(At::StrX, 12, kVal, l.value);
            a.rawMem(At::LdrX, 3, 0, l.nextSeq);
            a.rawMem(At::StrX, 3, kVal, l.seq);
            a.rawAdd(3, 3, 1);
            a.rawMem(At::StrX, 3, 0, l.nextSeq);
            a.rawImm(3, 1);
            a.rawMem(At::StrX, 3, kVal, l.live);
            a.rawAdd(kVal, kVal, 32);
            a.rawMem(At::StrX, kVal, 0, l.entries + 8);
            a.rawAdd(13, 13, 1);
            a.rawMem(At::StrW, 13, 1, 0);
            a.rawBranch(done);
            a.bind(slow);
            a.rawImm(kOut, 0);
            leave();
        } else {
            a.rawImm(kOut, 0);
            a.ret();
        }
        const std::int32_t putEnd = a.here();
        a.align(16);
        const std::int32_t walk = a.here();
        const TableLayout t = tableLayout();
        const auto number = [&](int x, Label& bad) {  // (a state is an int32)
            a.raw(0xD35FFC00u | unsigned(x) << 5 | 16u);  // lsr x16, x, #31
            a.rawZero(true, true, 16, bad);
        };
        {
            Label map, pristine, empty, bad;
            a.rawAdd(1, kVm, std::int64_t(offsetof(VM, globalEpoch)));
            a.rawMem(At::LdrW, 1, 1, 0);
            a.rawMem(At::LdrW, 2, kObj, 0);
            a.rawMem(At::LdrB, kOut, kObj, kHdrCls);
            cmpWI(kOut, unsigned(ObjClass::Map));
            a.rawCond(0, map);
            cmpWI(kOut, unsigned(ObjClass::Set));
            a.rawCond(NE, bad);
            for (const bool isMap : {false, true}) {
                if (isMap)
                    a.bind(map);
                a.rawAdd(3, kVm, std::int64_t(offsetof(VM, tableEpoch)) + 4 * isMap);
                a.rawMem(At::LdrW, 3, 3, 0);
                cmpW(1, 3);
                a.rawCond(NE, bad);
                a.rawAdd(3, kVm, std::int64_t(offsetof(VM, tableShapes)) + 8 * isMap);
                a.rawMem(At::LdrW, 0, 3, 0);
                cmpW(2, 0);
                a.rawCond(0, pristine);
                a.rawMem(At::LdrW, 0, 3, 4);
                cmpW(2, 0);
                a.rawCond(isMap ? NE : 0, isMap ? bad : pristine);
                if (!isMap)
                    a.rawBranch(bad);
            }
            a.bind(pristine);
            stateOf(bad);
            a.rawImm(16, 1);
            a.rawMem(At::StrB, 16, 0, t.walked);
            a.rawMem(At::LdrX, 2, 0, t.entries);
            a.rawMem(At::LdrX, 3, 0, t.entries + 8);
            a.rawMem(At::LdrX, kOut, 0, t.nextSeq);
            cmpX(2, 3);
            a.rawCond(0, empty);
            // The numbers from the first entry to the last: as many as there are entries.
            a.rawMem(At::LdrX, kOut, 2, t.seq);
            a.rawMem(At::LdrX, 16, 3, t.seq - 32);
            rrr(0xCB000000u, 16, 16, kOut);
            rrr(0xCB000000u, 3, 3, 2);
            a.rawAdd(3, 3, -32);
            rrr(0xEB001400u, 31, 3, 16);  // cmp x3, x16, lsl #5
            a.rawCond(NE, bad);
            a.bind(empty);
            a.rawAdd(kOut, kOut, -1);
            number(kOut, bad);
            a.ret();
            a.bind(bad);
            a.rawImm(kOut, ~std::uint64_t(0));
            a.ret();
        }
        a.align(16);
        const std::int32_t step = a.here();
        {
            Label end, bad;
            stateOf(bad);
            a.rawMem(At::LdrX, 2, 0, t.entries);
            a.rawMem(At::LdrX, 3, 0, t.entries + 8);
            cmpX(2, 3);
            a.rawCond(0, end);
            a.raw(0x2A0003E0u | unsigned(kKey) << 16 | 1u);  // mov w1, w15
            a.rawAdd(1, 1, 1);
            a.rawMem(At::LdrX, 16, 3, t.seq - 32);
            cmpX(1, 16);
            a.rawCond(8, end);  // (HI)
            a.rawMem(At::LdrX, 16, 2, t.seq);
            rrr(0xEB000000u, 16, 1, 16);
            a.rawCond(3, bad);  // (LO)
            rrr(0x8B001400u, 2, 2, 16);  // add x2, x2, x16, lsl #5
            cmpX(2, 3);
            a.rawCond(HS, bad);
            a.rawMem(At::LdrX, 16, 2, t.seq);
            cmpX(1, 16);
            a.rawCond(NE, bad);
            a.rawMem(At::LdrB, 16, 2, t.live);
            a.rawZero(false, false, 16, bad);
            number(1, bad);
            a.rawAdd(kOut, 2, 32);
            a.ret();
            a.bind(end);
            a.rawImm(kOut, 0);
            a.ret();
            a.bind(bad);
            a.rawImm(kOut, 1);
            a.ret();
        }
        a.align(16);
        const std::int32_t gen = a.here();
        {
            using Entry = std::remove_reference_t<decltype(std::declval<VM&>().pristineGenerators[0])>;
            static_assert(sizeof(Entry) == 16 && std::size(decltype(VM::pristineGenerators){}) == 256);
            Label no;
            a.rawMem(At::LdrB, kOut, kObj, kHdrCls);
            cmpWI(kOut, unsigned(ObjClass::Generator));
            a.rawCond(NE, no);
            a.rawAdd(1, kVm, std::int64_t(offsetof(VM, globalEpoch)));
            a.rawMem(At::LdrW, 1, 1, 0);
            a.rawAdd(2, kVm, std::int64_t(offsetof(VM, generatorEpoch)));
            a.rawMem(At::LdrW, 2, 2, 0);
            cmpW(1, 2);
            a.rawCond(NE, no);
            a.rawMem(At::LdrW, 1, kObj, 0);
            a.raw(0xD37C1C22u);  // ubfiz x2, x1, #4, #8
            a.rawAdd(3, kVm, std::int64_t(offsetof(VM, pristineGenerators)));
            rrr(0x8B000000u, 3, 3, 2);
            a.rawMem(At::LdrW, 2, 3, std::int32_t(offsetof(Entry, shape)));
            cmpW(1, 2);
            a.rawCond(NE, no);
            a.rawMem(At::LdrX, 2, 3, std::int32_t(offsetof(Entry, proto)));
            a.rawMem(At::LdrW, 2, 2, 0);
            a.rawMem(At::LdrW, 3, 3, std::int32_t(offsetof(Entry, protoShape)));
            cmpW(2, 3);
            a.rawCond(NE, no);
            a.rawImm(kOut, 1);
            a.ret();
            a.bind(no);
            a.rawImm(kOut, 0);
            a.ret();
        }
        const std::int32_t texts = a.here();
        {
            // (Eight bytes a time: the last ones may be past the text, not past the cell.)
            Label loop, tail, same, no, out;
            a.rawMem(At::LdrB, 16, kObj, kStrBits);
            a.rawMem(At::LdrB, kOut, kKey, kStrBits);
            rrr(0x2A000000u, 16, 16, kOut);
            a.rawImm(kOut, StringCell::kOutOfLine);
            rrr(0x6A000000u, 31, 16, kOut);
            a.rawImm(kOut, 2);
            a.rawCond(NE, out);
            enter();
            a.rawMem(At::LdrW, 16, kObj, kStrLength);
            rrr(0x8B000400u, 16, 31, 16);  // add x16, xzr, x16, lsl #1
            a.rawZero(false, true, 16, same);
            a.bind(loop);
            a.rawMem(At::LdrX, kP, kObj, kStrChars);
            a.rawMem(At::LdrX, kQ, kKey, kStrChars);
            rrr(0xCA000000u, kP, kP, kQ);
            a.raw(0xF1002210u);  // subs x16, x16, #8
            a.rawCond(9, tail);  // ls
            a.rawAdd(kObj, kObj, 8);
            a.rawAdd(kKey, kKey, 8);
            a.rawZero(false, true, kP, loop);
            a.bind(no);
            a.rawImm(kOut, 0);
            leave();
            a.bind(tail);
            rrr(0xCB000C00u, 16, 31, 16);  // neg x16, x16, lsl #3: the bits past the text
            rrr(0x9AC02000u, kP, kP, 16);    // lsl
            a.rawZero(true, true, kP, no);
            a.bind(same);
            a.rawImm(kOut, 1);
            leave();
            a.bind(out);
            a.ret();
        }
        const CodeSpan span = allocateCode(a.buf.size());
        if (!span)
            return st;
        commitCode(span, a.buf.data(), a.buf.size());
        st.store = span.rx;
        st.find = span.rx + find;
        perfMapStub(st.store, own, "megaStore");
        perfMapStub(span.rx + own, std::size_t(stored) - own, "hasOwn");
        perfMapStub(st.find, std::size_t(found - find), "tableFind");
        st.put = span.rx + put;
        perfMapStub(st.put, std::size_t(putEnd - put), "tablePut");
        st.walk = span.rx + walk;
        st.step = span.rx + step;
        st.gen = span.rx + gen;
        st.own = span.rx + own;
        st.has = span.rx + has;
        st.named = span.rx + named;
        st.texts = span.rx + texts;
        st.among = span.rx + among;
        perfMapStub(st.walk, a.buf.size() - std::size_t(walk), "iterate");
        return st;
    }();
    return result;
}

struct GraphEmit
{
    using Id = graph::Id;
    using NOp = graph::NOp;
    using Rep = graph::Rep;
    using Node = graph::Node;
    using Loc = graph::Loc;
    using Move = graph::Move;
    using At = A64::At;
    static constexpr Id kNo = graph::kNo;
    static constexpr int kT0 = 14, kT1 = 15, kT2 = 16, kT3 = 17, kRegs = 19, kOff = 20, kVm = 21, kFr = 22, kTag = 23, kNotCell = 24, kSp = 28, kZ = 31;
    static constexpr int kVT = 31;
#if defined(__x86_64__)
    static constexpr int kMod = 20;  ///< the first of three registers `ModF` works in
    static constexpr int kFillReg = 16;  ///< free while a call's frame is made: x17 has an argument here, x16 something of the assembler's on arm64
    static constexpr std::uint64_t kFree = 0x007F00FF00000000ull | 0x10Fu;
    static constexpr std::uint64_t kKept = 0;
#else
    static constexpr int kMod = 28;
    static constexpr int kFillReg = 17;
#if defined(__APPLE__) || defined(_WIN32)
    static constexpr std::uint32_t kX18 = 0;  ///< macOS and Windows keep x18 for themselves
#else
    static constexpr std::uint32_t kX18 = 1u << 18;
#endif
    static constexpr std::uint64_t kFree = 0x7FFFFFFF00000000ull | 0x3FFFu | kX18 | (1u << 25) | (1u << 26) | (1u << 29);
    static constexpr std::uint64_t kKept = (1u << 25) | (1u << 26) | (1u << 29);
#endif

    Baseline& B;
    A64& a;
    const CodeBlock& code;
    const graph::Front& front;
    graph::Graph& G;
    GraphExits& X;
    std::uint32_t root;
    graph::Allocation A;
    graph::List<Label> at_;
    std::uint32_t place_ = 0;
    const char* why = nullptr;
    struct Out { std::uint32_t exit; Label label; };
    std::deque<Out>& outs;
    graph::Later& later;
    graph::Later& last;  ///< the pieces that look at the VM: its thread writes them (`finish`)
    const GraphSeen& seen;
    std::deque<Label>& labels;
    Label& exit;

    /// The constant length a bounds check compares with in one instruction.
    static bool boundImm(const graph::Graph& g, const Node& n, std::uint32_t* k)
    {
        const Node& l = g.nodes[n.in[1]];
        *k = std::uint32_t(l.imm);
        return l.op == NOp::KI32 && *k > 1 && (!(*k & (*k - 1)) || *k < 4096 || (!(*k & 4095) && *k >> 24 == 0));
    }
    /// Its index is a constant such a comparison takes.
    static bool indexImm(const graph::Graph& g, const Node& n)
    {
        return g.nodes[n.in[0]].op == NOp::KI32 && g.nodes[n.in[0]].imm < 4096;
    }
    static graph::Wants wants(const graph::Graph& g, const Node& n)
    {
        using namespace graph;
        constexpr std::uint64_t caller = kFree & ~kKept;
        auto bit = [](int r) { return std::uint64_t(1) << r; };
        Wants w;
        switch (n.op) {
        case NOp::AddIO: case NOp::SubIO: w.stateLate = true; break;
        case NOp::MulIO: case NOp::DivIO: case NOp::ModIO: case NOp::AbsIO: w.outEarly = true; break;
        case NOp::TruncTag: case NOp::WholeTag: case NOp::WholeL: w.outEarly = true; break;
        case NOp::StFrame: case NOp::StLit: w.regIn = 3; break;
        case NOp::CkBound: {
            std::uint32_t k;
            if (boundImm(g, n, &k))
                w.regIn &= ~2u;
            else if (indexImm(g, n))
                w.regIn &= ~1u;
            break;
        }
        case NOp::Generic: case NOp::BrGen: w.early = caller; w.regIn = 0; break;
        case NOp::CallJs: w.late = caller; w.regIn = 0; w.out = 8; break;
        case NOp::CallF1: case NOp::CallF2: w.regIn = 0; w.out = 32; break;
        case NOp::ModF: case NOp::MoveB: w.early = bit(32 + kMod) | bit(33 + kMod) | bit(34 + kMod); break;
        case NOp::TypeOf: w.outEarly = true; break;
        case NOp::LooseEq: w.outEarly = true; break;  // (its way out is taken after the call: what it was given is still there)
        case NOp::ArrCall: w.early = bit(8) | bit(3) | bit(2) | bit(1) | bit(0) | bit(32) | bit(33); w.outEarly = true; break;
        case NOp::TabFind: case NOp::TabWalk: case NOp::TabStep: case NOp::CkGenIter: case NOp::HasOwn: w.early = bit(8) | bit(3) | bit(2) | bit(1) | bit(0); w.outEarly = true; break;
        case NOp::Join: case NOp::Append: case NOp::StrOrder: w.early = bit(8) | bit(3) | bit(2) | bit(1) | bit(0); w.outEarly = true; w.regIn = 0; break;
        case NOp::CallC:
            w.outEarly = true;
            w.regIn = 0;
            if (g.callees[n.aux].regexp)
                w.early = bit(8);
            else if (putsInTable(g.callees[n.aux]) || looksAmong(g, n))
                w.early = bit(8) | bit(3) | bit(2) | bit(1) | bit(0);
            break;
        case NOp::PureC: case NOp::LdC: case NOp::CallN: w.outEarly = true; w.regIn = 0; break;
        case NOp::PxPart: case NOp::IsArray: w.outEarly = true; break;
        case NOp::IsTest: case NOp::BrTest: w.early = bit(8) | bit(2) | bit(0); break;
        case NOp::NewObj: w.early = bit(8) | bit(3) | bit(2) | bit(1); w.out = 8; w.regIn = 0; break;
        case NOp::NewBox: case NOp::NewArr: case NOp::NewClos: w.early = bit(8) | bit(3) | bit(2) | bit(1); w.outEarly = true; w.regIn = n.op == NOp::NewArr ? 1 : 0; break;
        case NOp::PutElem: w.early = bit(1) | bit(2) | bit(3); break;
        case NOp::PushLit: w.early = bit(1) | bit(2); break;
        case NOp::StPoly: w.early = bit(1); break;
        case NOp::LdDict: case NOp::LdInt: case NOp::LdNth: w.outEarly = true; break;
        case NOp::StInt: w.early = bit(1) | bit(2); break;
        case NOp::LdElemAny: case NOp::LdPoly: case NOp::LdChar: case NOp::NextChar: case NOp::MinF: case NOp::MaxF: case NOp::RoundF:
        case NOp::LdLenAny: case NOp::LdFnId: w.outEarly = true; break;
        case NOp::Ret: w.regIn = 0; break;
        default: break;
        }
#if defined(__x86_64__)
        // Five registers: what a node is given stays where it is and comes by way of `kT0` and `kT1`, and the result is written last.
        switch (n.op) {
        case NOp::Join: case NOp::StrOrder: w.early = 0; break;  // (the runtime's: there are no text stubs)
        case NOp::Append:
            if (!n.aux) {
                w.early = 0;
                break;
            }
            [[fallthrough]];
        case NOp::ArrCall: case NOp::TabFind: case NOp::TabWalk: case NOp::TabStep: case NOp::CkGenIter: case NOp::HasOwn: w.regIn = 0; w.outEarly = false; break;
        case NOp::CallC: w.outEarly = !looksAmong(g, n); break;
        case NOp::NewArr: w.regIn = 0; break;
        case NOp::PutElem: w.regIn = 3; break;
        case NOp::StInt: w.regIn = 14; break;
        default: break;
        }
#endif
        (void)g;
        return w;
    }

    // ---- where things are ----
    static std::int32_t slotAt(Loc l) { return 8 + 8 * (-1 - l); }
    std::int32_t moved_ = 0;  ///< how far the stack is below where `slotAt` counts from (`coldWays`)
    static bool dreg(Loc l) { return l >= 32; }
    const Node& nd(Id v) const { return G.nodes[v]; }
    static bool isK(NOp op) { return op == NOp::KTag || op == NOp::KI32 || op == NOp::KF64 || op == NOp::KPtr; }
    void loadLoc(int r, Loc l, bool dbl)
    {
        const At w = dbl ? At::LdrD : At::LdrX;
        if (l <= graph::kFrameLoc)
            a.rawMem(w, r, kRegs, 8 * (graph::kFrameLoc - l));
        else
            a.rawMem(w, r, kSp, slotAt(l) + moved_);
    }
    void storeLoc(Loc l, int r, bool dbl) { a.rawMem(dbl ? At::StrD : At::StrX, r, kSp, slotAt(l)); }
    /// The general register the value `v` is in at the node in hand; one that has none goes into `tmp`.
    int gpr(Id v, int tmp)
    {
        const Node& n = nd(v);
        const Loc l = A.in(v, place_);
        if (l >= 0)
            return l;
        if (isK(n.op)) {
            a.rawImm(tmp, n.imm);
            return tmp;
        }
        if (l == graph::kNowhere) {
            why = "a value is nowhere";
            return tmp;
        }
        loadLoc(tmp, l, false);
        return tmp;
    }
    int fpr(Id v, int tmp = kVT)
    {
        const Node& n = nd(v);
        const Loc l = A.in(v, place_);
        if (l >= 32)
            return l - 32;
        if (isK(n.op)) {
            constDbl(tmp, n.imm);
            return tmp;
        }
        if (l == graph::kNowhere) {
            why = "a double is nowhere";
            return tmp;
        }
        loadLoc(tmp, l, true);
        return tmp;
    }
    void constDbl(int d, std::uint64_t bits)
    {
        if (!bits) {
            a.raw(0x9E6703E0u | unsigned(d));  // fmov d, xzr
            return;
        }
        // One of the 256 doubles an instruction holds.
        const std::uint64_t e = (bits >> 54) & 0x1FF;
        if (!(bits & 0xFFFFFFFFFFFFull) && (e == 0x100 || e == 0x0FF)) {
            const std::uint32_t imm8 = std::uint32_t(((bits >> 63) << 7) | ((bits >> 48) & 0x7F));
            a.raw(0x1E601000u | (imm8 << 13) | unsigned(d));
            return;
        }
        if (bits == kDoubleOffset) {
            fmovDX(d, kOff);
            return;
        }
        a.rawImm(kT3, bits);
        a.raw(0x9E670000u | (kT3 << 5) | unsigned(d));
    }
    /// Where the result goes: its register, or `tmp`, which `done` stores.
    int outG(Id v, int tmp = kT3)
    {
        const Loc l = A.out(v);
        return l >= 0 ? l : tmp;
    }
    int outF(Id v)
    {
        const Loc l = A.out(v);
        return l >= 32 ? l - 32 : kVT;
    }

    /// `Pass::floats`: the value of the double `x` as it is kept in memory, and back (`off`: the offset as a double's bits).
    void boxTo(int d, Id x, Id off) { a.raw(0x5EE08400u | unsigned(offsetIn(off)) << 16 | unsigned(fpr(x)) << 5 | unsigned(d)); }  // add d, d, d
    void unoffset(int d, Id off) { a.raw(0x7EE08400u | unsigned(offsetIn(off)) << 16 | unsigned(kVT) << 5 | unsigned(d)); }         // sub d, d31, d
    int offsetIn(Id off)
    {
        const Loc l = A.in(off, place_);
        if (l < 32)
            why = "no register for the offset";
        return l - 32;
    }

    // ---- instructions ----
    void rrr(std::uint32_t op, int d, int n, int m) { a.raw(op | unsigned(m) << 16 | unsigned(n) << 5 | unsigned(d)); }
    /// `d = n + k`, `k` not negative. Clobbers x16 when `k` is large.
    void addXI(int d, int n, std::int32_t k)
    {
        if (k < 4096) {
            a.raw(0x91000000u | unsigned(k) << 10 | unsigned(n) << 5 | unsigned(d));
        } else {
            a.rawImm(kT2, std::uint64_t(k));
            rrr(0x8B000000u, d, n, kT2);
        }
    }
    void movX(int d, int n)
    {
        if (d != n)
            a.raw(0xAA0003E0u | unsigned(n) << 16 | unsigned(d));
    }
    void movD(int d, int n)
    {
        if (d != n)
            a.raw(0x1E604000u | unsigned(n) << 5 | unsigned(d));
    }
    void cmpW(int n, int m) { rrr(0x6B000000u, kZ, n, m); }
    void cmpX(int n, int m) { rrr(0xEB000000u, kZ, n, m); }
    void cmpWI(int n, std::int32_t k)
    {
        if (k >= 0 && k < 4096) {
            a.raw(0x71000000u | unsigned(k) << 10 | unsigned(n) << 5 | kZ);
        } else if (k < 0 && k > -4096) {
            a.raw(0x31000000u | unsigned(-k) << 10 | unsigned(n) << 5 | kZ);
        } else {
            if (n == kT3)
                why = "a comparison of the register its constant goes to";
            a.rawImm(kT3, std::uint32_t(k));
            cmpW(n, kT3);
        }
    }
    void cmpXI(int n, std::uint64_t k)
    {
        if (k < 4096) {
            a.raw(0xF1000000u | unsigned(k) << 10 | unsigned(n) << 5 | kZ);
        } else {
            if (n == kT3)
                why = "a comparison of the register its constant goes to";
            a.rawImm(kT3, k);
            cmpX(n, kT3);
        }
    }
    void tstX(int n, int m) { rrr(0xEA000000u, kZ, n, m); }
    void cset(int d, int cond) { a.raw(0x1A9F07E0u | unsigned(cond ^ 1) << 12 | unsigned(d)); }
    void fcmp(int n, int m) { a.raw(0x1E602000u | unsigned(m) << 16 | unsigned(n) << 5); }
    void fcmp0(int n) { a.raw(0x1E602008u | unsigned(n) << 5); }
    void fmovXD(int d, int n) { a.raw(0x9E660000u | unsigned(n) << 5 | unsigned(d)); }
    void fmovDX(int d, int n) { a.raw(0x9E670000u | unsigned(n) << 5 | unsigned(d)); }
    void ld(At w, int t, int base, std::int32_t disp) { a.rawMem(w, t, base, disp); }
    void cond(int c, Label& l) { a.rawCond(c, l); }

    // ---- ways out ----
    static std::uint8_t noteOf(const graph::Graph& g, const Node& n)
    {
        using namespace graph;
        switch (n.op) {
        case NOp::F2I: {
            const Op op = n.bc < g.code->code.size() ? g.code->code[n.bc].opcode() : Op::Mov;
            return op == Op::GetElem || op == Op::PutElem ? note::NotInt | note::Other : note::NotInt;  // (a fraction is no index)
        }
        case NOp::UnboxNum: case NOp::TruncTag: return note::NotNum;
        case NOp::CkType: {
            const Op op = n.bc < g.code->code.size() ? g.code->code[n.bc].opcode() : Op::Mov;
            return n.aux == ty::Str && (op == Op::IterInit || op == Op::IterNext) ? note::Other : op == Op::In ? note::Miss : note::Shape;  // (`alongString`, `inObject`)
        }
        case NOp::CkInt: return n.bc < g.code->code.size() && g.code->code[n.bc].opcode() == Op::Call ? note::NotInt : note::Shape;
        case NOp::WholeTag: case NOp::WholeL: return note::Miss;
        case NOp::AddIO: case NOp::SubIO: return n.flag & kFOrdered ? note::Other : note::Overflow;
        case NOp::MulIO: case NOp::DivIO: case NOp::ModIO: case NOp::NonNeg: case NOp::AbsIO: return note::Overflow;
        case NOp::CkHoleF: return n.flag & kFFirst ? note::Ran : note::Miss;
        case NOp::CkShape: return n.flag & kFFirst ? note::Other : note::Shape;
        case NOp::CkTyped: return n.bc < g.code->code.size() && g.code->code[n.bc].opcode() == Op::Call ? note::NotInt : note::Shape;
        // (An array walked is not of values, has a hole, or in a pattern no element there: `GraphLower::walked`.)
        case NOp::CkCls: case NOp::CkBound: case NOp::CkNotBits: {
            const Op op = n.bc < g.code->code.size() ? g.code->code[n.bc].opcode() : Op::Mov;
            return (op == Op::IterInit || op == Op::IterNext) && !(n.op == NOp::CkCls && (n.aux & 255) != std::uint32_t(ObjClass::Array)) ? note::Ran
                   : n.op == NOp::CkCls                                                                                           ? note::Shape
                                                                                                                                  : note::Miss;
        }
        case NOp::CkOther: case NOp::CkFill: case NOp::StElemN: case NOp::LdChar: case NOp::LdText: case NOp::CharStr: case NOp::HasText: return note::Miss;
        case NOp::StPoly: return n.flag & kFRun ? note::Other : note::Miss;
        case NOp::CallC: case NOp::Join: case NOp::Append: case NOp::StrOrder: return note::Shape | note::Miss;
        case NOp::CallN: return note::NotNum;
        case NOp::PutElem: return n.aux & 2 ? note::Shape | note::Miss : note::Shape;
        case NOp::HasOwn: return n.cond == 2 ? note::Miss : note::Shape;
        case NOp::LdPoly: return n.cond == kLengths ? note::Other : n.flag & kFMega ? note::Shape | note::Miss : note::Shape;
        case NOp::LdElemAny: return note::Miss | note::Overflow;
        case NOp::StTypedAny: return note::Miss;
        case NOp::CkShapes: return note::Shape | (n.bc < g.code->code.size() && g.code->code[n.bc].opcode() == Op::PutProp ? note::Other : note::Miss);
        case NOp::CkListed: case NOp::NextChar: return note::Other;
        case NOp::CkI: {
            const Op op = n.bc < g.code->code.size() ? g.code->code[n.bc].opcode() : Op::Mov;
            return op == Op::Neg ? note::Overflow : (n.flag & kFFirst) || (op >= Op::Lt && op <= Op::Ge) || (op >= Op::JLt && op <= Op::JNotGeI) ? note::Other : note::Shape;
        }
        case NOp::CkEpoch: case NOp::Jump: case NOp::CallJs: case NOp::NewObj: case NOp::NewBox: case NOp::NewClos: return 0;
        case NOp::LdLenAny: return n.cond ? note::Miss : note::Shape;
        case NOp::PxOpen: case NOp::TabSize: return note::Miss;
        case NOp::Leave: return std::uint8_t(n.aux);
        default: return note::Shape;
        }
    }
    Label& out(Id v) { return outWith(v, noteOf(G, nd(v)), 0xFF); }
    static bool isElem(Op op) { return op == Op::GetElem || op == Op::PutElem; }
    Label& outWith(Id v, std::uint8_t what, std::uint8_t kind)
    {
        const Node& n = nd(v);
        const graph::State& s = G.states[n.state];
        const graph::Wants w = wants(G, n);
        GraphExit e;
        e.bc = s.bc;
        e.kind = kind != 0xFF ? kind : n.op == NOp::CkEpoch ? 2 : s.kind;
        if (e.kind == 2)
            e.undoBy = s.kind == 1 ? 1 : 0;  // (whether `bc` has begun)
        e.note = what;
        e.teach = n.bc;
        if (n.flag & graph::kFHoisted) {
            e.note = graph::note::NoHoist;
            e.teach = s.bc;
            if (n.op == NOp::CkBound && n.aux) {
                e.note = graph::note::Ran;
                e.teach = n.bc;
            }
        }
        e.first = std::uint32_t(X.slots.size());
        const bool late = w.stateLate;
        const Loc made = late ? A.out(v) : graph::kNowhere;
        slotsOf(s, e, [&](std::uint16_t r, Id x) {
            Loc l;
            if (late && (n.flag & graph::kFImm) && x == n.in[0]) {
                l = A.at(x, 4 * place_ + 1);
                if (l == made && l >= 0) {
                    e.undo = 1;
                    e.undoReg = std::uint8_t(l);
                    e.undoBy = n.op == NOp::AddIO ? std::int32_t(std::uint32_t(n.imm)) : std::int32_t(0 - std::uint32_t(n.imm));
                }
            } else {
                l = A.at(x, 4 * place_ + (late ? 3 : 1));
            }
            slot(r, x, l);
        });
        e.count = std::uint32_t(X.slots.size()) - e.first;
        if ((n.op == NOp::UnboxI32 || n.op == NOp::CkInt || (n.op == NOp::CkBound && what == graph::note::Miss)) && !(n.flag & graph::kFHoisted)) {
            e.probe = std::uint32_t(X.slots.size());
            slot(0, n.in[0], A.at(n.in[0], 4 * place_ + 1), true);
            e.index = n.flag & graph::kFFirst;
        }
        if ((n.op == NOp::CkCls || n.op == NOp::CkTyped) && n.bc < code.elemProf.size() && isElem(code.code[n.bc].opcode())) {
            // (Of a check before a loop too: the kind says more than that it failed there.)
            e.note = 0;
            e.teach = n.bc;
            e.probe = std::uint32_t(X.slots.size());
            slot(0, n.in[0], A.at(n.in[0], 4 * place_ + 1), true);
        }
        X.exits.push_back(e);
        outs.push_back(Out{std::uint32_t(X.exits.size() - 1), {}});
        return outs.back().label;
    }
    /// `f` for each register of `s` and each slot of the objects the way out makes, in their order; those that hold such an
    /// object go in here.
    template <class F>
    void slotsOf(const graph::State& s, GraphExit& e, F&& f)
    {
        e.made = std::uint32_t(X.unmade.size());
        e.makes = s.makes;
        e.walks = s.walks ? G.walksAt + s.walks : 0;
        graph::List<std::uint32_t> at(s.count + 1);
        for (std::uint32_t k = 0; k < s.count; ++k) {
            at[k] = std::uint32_t(X.slots.size());
            const auto [r, x] = G.regs[s.first + k];
            if (graph::unmade(x)) {
                X.slots.push_back(GraphSlot{r, kGraphMade, 0, 0, x - graph::kUnmade});
            } else if (const Node& m = nd(x); m.op == NOp::Sum) {
                const graph::List<Id>& parts = G.lists[m.ext];
                X.slots.push_back(GraphSlot{r, kGraphSum, std::uint8_t(m.cond | m.flag << 1), std::int32_t(std::uint32_t(parts.size()) | m.aux << 8), m.imm});
                for (Id part : parts) {
                    f(graph::kSlotReg, part);
                    X.slots.back().truth = 0;
                }
            } else {
                f(r, x);
            }
        }
        at[s.count] = std::uint32_t(X.slots.size());
        for (std::uint32_t k = 0; k < s.makes; ++k) {
            graph::Unmade u = G.unmade[s.made + k];
            u.first = at[u.first];
            X.unmade.push_back(u);
        }
    }
    void slot(std::uint16_t r, Id x, Loc l, bool always = false)
    {
        const Node& k = nd(x);
        GraphSlot s{r, std::uint8_t(k.rep), std::uint8_t(k.type == graph::ty::Bool), 0, 0};
        if (isK(k.op)) {
            s.rep = std::uint8_t(Rep::None);
            double d;
            std::memcpy(&d, &k.imm, 8);
            s.bits = k.op == NOp::KTag ? k.imm : k.op == NOp::KF64 ? JSValue::raw((d != d ? kCanonicalNaN : k.imm) + kDoubleOffset).bits
                     : k.type == graph::ty::Bool ? JSValue::boolean(k.imm != 0).bits : JSValue::int32(std::int32_t(std::uint32_t(k.imm))).bits;
        } else if (l <= graph::kFrameLoc) {
            // In the frame: in its own place, or in another register's.
            if (graph::kFrameLoc - l == r && !always)
                return;
            s.loc = kGraphFrame - (graph::kFrameLoc - l);
        } else if (l >= 0) {
            s.loc = l;
        } else if (l == graph::kNowhere) {
            why = "a register's value is nowhere";
        } else {
            s.loc = -1 - slotAt(l);
        }
        X.slots.push_back(s);
    }

    // ---- moves in parallel ----
    void one(Loc to, Loc from, Id v)
    {
        if (from == graph::kNowhere) {
            const Node& n = nd(v);
            if (!isK(n.op)) {
                why = "a move from nowhere";
                return;
            }
            if (dreg(to)) {
                constDbl(to - 32, n.imm);
            } else if (to >= 0) {
                a.rawImm(to, n.imm);
            } else {
                a.rawImm(kT3, n.imm);
                storeLoc(to, kT3, false);
            }
            return;
        }
        if (to >= 0) {
            if (from < 0)
                loadLoc(dreg(to) ? to - 32 : to, from, dreg(to));
            else if (dreg(to) != dreg(from))
                why = "a move between kinds";
            else if (dreg(to))
                movD(to - 32, from - 32);
            else
                movX(to, from);
        } else if (from >= 0) {
            storeLoc(to, dreg(from) ? from - 32 : from, dreg(from));
        } else {
            loadLoc(kT3, from, false);
            storeLoc(to, kT3, false);
        }
    }
    void moves(graph::List<Move> m)
    {
        // Those of a register first, each once nothing wants what it overwrites; a ring goes through a spare one.
        graph::List<Move> lastOne;
        for (std::size_t k = 0; k < m.size();) {
            if (m[k].from == graph::kNowhere) {
                lastOne.push_back(m[k]);
                m[k] = m.back();
                m.pop_back();
            } else {
                ++k;
            }
        }
        while (!m.empty()) {
            bool some = false;
            for (std::size_t k = 0; k < m.size();) {
                bool wanted = false;
                for (std::size_t j = 0; j < m.size() && !wanted; ++j)
                    wanted = j != k && m[j].from == m[k].to;
                if (wanted) {
                    ++k;
                    continue;
                }
                if (m[k].from != m[k].to)
                    one(m[k].to, m[k].from, m[k].value);
                m[k] = m.back();
                m.pop_back();
                some = true;
            }
            if (some || m.empty())
                continue;
            const Loc from = m[0].from;
            const Loc spare = dreg(from) || (from < 0 && graph::inFloats(nd(m[0].value).rep)) ? 32 + kVT : kT2;
            one(spare, from, m[0].value);
            for (Move& x : m)
                if (x.from == from)
                    x.from = spare;
        }
        for (const Move& x : lastOne)
            one(x.to, x.from, x.value);
    }

    // ---- calls of C with registers kept ----
    graph::List<int> kept(std::uint64_t mask) const
    {
        graph::List<int> r;
        for (int k = 0; k < 63; ++k)
            if (mask >> k & 1 & ~(kKept >> k))
                r.push_back(k);
        return r;
    }
    /// The registers a C call in `v` must keep: those of what lives on, and, for a way out taken after the call, those of
    /// its state (a value may have its last use there).
    std::uint64_t keptFor(Id v) const
    {
        std::uint64_t live = A.across[place_];
        if (nd(v).state != kNo)
            G.eachState(nd(v), [&](std::uint16_t, Id x) {
                if (const Loc l = isK(nd(x).op) ? graph::kNowhere : A.at(x, 4 * place_ + 1); l >= 0)
                    live |= 1ull << l;
            });
        const Loc o = A.out(v);
        return o >= 0 ? live & ~(1ull << o) : live;
    }
    std::int32_t save(const graph::List<int>& r)
    {
        const std::int32_t room = std::int32_t((8 * r.size() + 15) & ~std::size_t(15));
        if (room) {
            a.reserveStack(room);
            for (std::size_t k = 0; k < r.size(); ++k)
                a.rawMem(r[k] >= 32 ? At::StrD : At::StrX, r[k] & 31, kSp, std::int32_t(8 * k));
        }
        return room;
    }
    void restore(const graph::List<int>& r, std::int32_t room)
    {
        if (!room)
            return;
        for (std::size_t k = 0; k < r.size(); ++k)
            a.rawMem(r[k] >= 32 ? At::LdrD : At::LdrX, r[k] & 31, kSp, std::int32_t(8 * k));
        a.aluI(0, RSP, room);
    }

    // ---- nodes ----
    void checkFn(int f, std::uint64_t want, Label& no)
    {
        ld(At::LdrB, kT3, f, kHdrCls);
        cmpWI(kT3, int(ObjClass::Function));
        cond(graph::NE, no);
        ld(At::LdrW, kT1, f, kFnRoot);
        a.rawImm(kT2, want);
        cmpX(kT1, kT2);
        cond(graph::NE, no);
    }
    void checkType(int r, std::uint16_t set, bool cellKnown, Label& bad)
    {
        using namespace graph;
        std::uint32_t f = 0;
        if (set == ty::Num) {
            cmpX(r, kOff);
            cond(LO, bad);
            return;
        }
        if (set == ty::Int) {
            cmpX(r, kTag);
            cond(LO, bad);
            return;
        }
        if (set == ty::Bool) {
            A64::rawLogical(~std::uint64_t(1), true, &f);
            a.raw(0x92000000u | f | unsigned(r) << 5 | kT3);
            cmpXI(kT3, 6);
            cond(NE, bad);
            return;
        }
        if (set == ty::Prim) {
            Label fine;
            if (!cellKnown) {
                tstX(r, kNotCell);
                cond(NE, fine);
            }
            ld(At::LdrB, kT3, r, kHdrKind);
            cmpWI(kT3, kObjectKind);
            cond(EQ, bad);
            a.bind(fine);
            return;
        }
        if (set == (ty::Str | ty::Num) || set == (ty::Prim & ~(ty::Sym | ty::Big))) {
            // A piece of a template: a string, or a number or any value but a cell.
            Label fine;
            if (!cellKnown) {
                if (set & ty::Undef) {
                    tstX(r, kNotCell);
                    cond(NE, fine);
                } else {
                    cmpX(r, kOff);
                    cond(HS, fine);
                }
            }
            checkType(r, ty::Str, cellKnown || (set & ty::Undef), bad);
            a.bind(fine);
            return;
        }
        if (set != ty::Obj && set != ty::Str && set != ty::Big && set != ty::Cell) {
            why = "a check of a type it has no code for";
            return;
        }
        if (!cellKnown) {
            tstX(r, kNotCell);
            cond(NE, bad);
        }
        if (set == ty::Cell)
            return;
        ld(At::LdrB, kT3, r, kHdrKind);
        if (set == ty::Obj) {
            cmpWI(kT3, kObjectKind);
            cond(NE, bad);
            return;
        }
        if (set == ty::Str) {
            testStringTag(a, kT3, r);
            cond(EQ, bad);
            return;
        }
        ld(At::LdrB, kT3, r, kHdrKind);
        cmpWI(kT3, 0);
        cond(NE, bad);
        ld(At::LdrB, kT3, r, kGcKind);
        cmpWI(kT3, int(detail::CellKind::BigInt));
        cond(NE, bad);
    }
    /// The holes of the array in `arr` read as undefined, as far as the prototypes go; else `bad`.
    void holes(int arr, std::uint32_t i, Label& bad, bool rests = false)
    {
        ValidityCell* const cell = seen.holeCell;
        if (!cell) {
            a.rawBranch(bad);
            return;
        }
        // (Or of the class whose arrays the site has met, by its record: `VM::noteHoleShape`.)
        const auto rec = std::find_if(seen.holes.begin(), seen.holes.end(), [&](const GraphSeen::Holes& h) { return h.bc == i; });
        const bool other = rec != seen.holes.end();
        Label& known = labels.emplace_back();
        Label& of = labels.emplace_back();
        ld(At::LdrW, kT3, arr, 0);
        a.rawImm(kT2, seen.arrayShape);
        cmpW(kT3, kT2);
        cond(graph::NE, other ? of : bad);
        if (rests && !other)
            return;  // (the code is left when they change)
        a.rawImm(kT2, reinterpret_cast<std::uint64_t>(cell));
        if (other) {
            a.rawBranch(known);
            a.bind(of);
            a.rawImm(kT2, rec->shape);
            cmpW(kT3, kT2);
            cond(graph::NE, bad);
            a.rawImm(kT2, reinterpret_cast<std::uint64_t>(rec->cell));
            a.bind(known);
        }
        ld(At::LdrW, kT3, kT2, kValidityValid);
        a.rawZero(false, false, kT3, bad);
        if (seen.protoIsArray) {
            a.rawImm(kT2, reinterpret_cast<std::uint64_t>(seen.arrayProto));
            ld(At::LdrW, kT3, kT2, kArrayLength);
            a.rawZero(true, false, kT3, bad);
        }
    }
    /// The tagged value in `r` as a double in `d`; not a number: `bad` (null: it is one).
    void unboxNum(int d, int r, std::uint16_t type, Label* bad)
    {
        using namespace graph;
        if (type == ty::Dbl) {
            rrr(0xCB000000u, kT3, r, kOff);
            fmovDX(d, kT3);
            return;
        }
        Label& whole = labels.emplace_back();
        Label& back = labels.emplace_back();
        rrr(0xEB000000u, kT3, r, kOff);  // subs
        if (bad && (type & ~ty::Num))
            cond(LO, *bad);
        fmovDX(d, kT3);
        cmpX(r, kTag);
        cond(HS, whole);
        a.bind(back);
        later.push_back([this, d, r, &whole, &back] {
            a.bind(whole);
            a.raw(0x1E620000u | unsigned(r) << 5 | unsigned(d));  // scvtf d, w
            a.rawBranch(back);
        });
    }
    void boxF64(int d, int x, bool dirty)
    {
        fmovXD(d, x);
        rrr(0x8B000000u, d, d, kOff);
        if (dirty) {
            fcmp(x, x);
            Label& nan = labels.emplace_back();
            Label& back = labels.emplace_back();
            cond(graph::VS, nan);
            a.bind(back);
            later.push_back([this, d, &nan, &back] {
                a.bind(nan);
                a.rawImm(d, kCanonicalNaN + kDoubleOffset);
                a.rawBranch(back);
            });
        }
    }
    /// The comparison of a node, its answer in the flags: the condition.
    int compare(const Node& n)
    {
        const bool imm = n.flag & graph::kFImm;
        if (n.op == NOp::CmpI || n.op == NOp::BrI || n.op == NOp::CkI || n.op == NOp::PickI) {
            if (imm)
                cmpWI(gpr(n.in[0], kT0), std::int32_t(std::uint32_t(n.imm)));
            else
                cmpW(gpr(n.in[0], kT0), gpr(n.in[1], kT1));
        } else if (n.op == NOp::CmpT || n.op == NOp::BrT) {
            if (imm)
                cmpXI(gpr(n.in[0], kT0), n.imm);
            else
                cmpX(gpr(n.in[0], kT0), gpr(n.in[1], kT1));
        } else {
            const Node& y = nd(n.in[1]);
            if (y.op == NOp::KF64 && y.imm == 0)
                fcmp0(fpr(n.in[0]));
            else
                fcmp(fpr(n.in[0], 31), fpr(n.in[1], 31));
        }
        return n.cond;
    }

    void done(Id v)
    {
        const Node& n = nd(v);
        if (n.rep == Rep::None || n.op == NOp::Phi)
            return;
        const Loc l = A.out(v);
        const Loc s = A.spill[v];
        const bool dbl = graph::inFloats(n.rep);
        if (l < 0 && l != graph::kNowhere && l > graph::kFrameLoc)
            storeLoc(l, dbl ? kVT : kT3, dbl);
        else if (l >= 0 && s != graph::kNowhere && s > graph::kFrameLoc)
            storeLoc(s, dbl ? l - 32 : l, dbl);
    }

    void node(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const bool imm = n.flag & kFImm;
        const std::int32_t ik = std::int32_t(std::uint32_t(n.imm));
        auto A3 = [&](std::uint32_t op, std::uint32_t opImm, bool sub) {
            // An addition or a subtraction, its second operand a register or a constant.
            const int d = outG(v), x = gpr(n.in[0], kT0);
            if (imm) {
                const bool neg = ik < 0;
                const std::uint32_t u = neg ? std::uint32_t(-std::int64_t(ik)) : std::uint32_t(ik);
                const std::uint32_t adds = opImm & 0x20000000u;
                if (u < 4096) {
                    a.raw((sub != neg ? 0x51000000u : 0x11000000u) | adds | u << 10 | unsigned(x) << 5 | unsigned(d));
                    return;
                }
                a.rawImm(kT3, std::uint32_t(ik));
                rrr(op, d, x, kT3);
                return;
            }
            rrr(op, d, x, gpr(n.in[1], kT1));
        };
        auto logic = [&](std::uint32_t op, std::uint32_t opImm) {
            const int d = outG(v), x = gpr(n.in[0], kT0);
            std::uint32_t f = 0;
            if (imm && A64::rawLogical(std::uint32_t(ik), false, &f)) {
                a.raw(opImm | f | unsigned(x) << 5 | unsigned(d));
                return;
            }
            if (imm) {
                a.rawImm(kT3, std::uint32_t(ik));
                rrr(op, d, x, kT3);
                return;
            }
            rrr(op, d, x, gpr(n.in[1], kT1));
        };
        auto f3 = [&](std::uint32_t op) {
            const int d = outF(v), x = fpr(n.in[0], 31), y = fpr(n.in[1], 31);
#if defined(__x86_64__)
            if (d == y && d != x && d != kVT) {  // (where the result goes the first one has to be)
                rrr(op, kVT, x, y);
                movD(d, kVT);
                return;
            }
#endif
            rrr(op, d, x, y);
        };
        auto f1 = [&](std::uint32_t op) { a.raw(op | unsigned(fpr(n.in[0])) << 5 | unsigned(outF(v))); };
        switch (n.op) {
        case NOp::KTag: case NOp::KI32: case NOp::KPtr: case NOp::TyBase: a.rawImm(outG(v), n.imm); break;
        case NOp::KF64: constDbl(outF(v), n.imm); break;
        case NOp::Param: {
            const Loc l = A.out(v);
            if (l >= 0) {
                if (root == 0 && n.aux < 3 && argsInRegs)
                    movX(l, kT0 + int(n.aux));
                else
                    ld(At::LdrX, l, kRegs, std::int32_t(8 * n.aux));
            }
            if (l >= 0 && A.spill[v] != kNowhere && A.spill[v] > kFrameLoc)
                storeLoc(A.spill[v], l, false);
            return;
        }
        case NOp::Proof: case NOp::Phi: case NOp::Dead: return;
        case NOp::LdFrame:
            if (n.rep == Rep::Raw) {
                ld(At::LdrD, kVT, kRegs, std::int32_t(8 * n.aux));
                unoffset(outF(v), n.in[2]);
                break;
            }
            ld(At::LdrX, outG(v), kRegs, std::int32_t(8 * n.aux));
            break;
        case NOp::StFrame: {
            const Node& x = nd(n.in[0]);
            const std::int32_t to = std::int32_t(8 * n.aux);
            if (x.op == NOp::KTag && x.imm == 0) {
                ld(At::StrX, kZ, kRegs, to);
            } else if (x.rep == Rep::F64) {
                boxTo(kVT, n.in[0], n.in[1]);
                ld(At::StrD, kVT, kRegs, to);
            } else {
                ld(At::StrX, gpr(n.in[0], kT0), kRegs, to);
            }
            return;
        }
        case NOp::StTarget: ld(At::StrX, gpr(n.in[0], kT0), kFr, kFrameNewTarget); return;
        case NOp::BoxI32: a.raw(0x8B204000u | unsigned(gpr(n.in[0], kT0)) << 16 | unsigned(kTag) << 5 | unsigned(outG(v))); break;  // add x, tag, w, uxtw
        case NOp::Unhole: {
            const int x = gpr(n.in[0], kT0);
            a.rawImm(kT3, kUndefined);
            cmpXI(x, int(kHole));
            a.raw(0x9A800000u | unsigned(x) << 16 | std::uint32_t(EQ) << 12 | unsigned(kT3) << 5 | unsigned(outG(v)));  // csel d, x17, x, eq
            break;
        }
        case NOp::BoxBool: {
            const int d = outG(v);
            std::uint32_t f = 0;
            A64::rawLogical(6, true, &f);
            // (0 or 1 in the low bit; the rest of the half is clear, the other half may hold anything.)
            a.raw(0x2A0003E0u | unsigned(gpr(n.in[0], kT0)) << 16 | unsigned(d));  // mov w, w
            a.raw(0xB2000000u | f | unsigned(d) << 5 | unsigned(d));                // orr x, x, 6
            break;
        }
        case NOp::BoxF64: {
            const int x = fpr(n.in[0]), d = outG(v);
            if (!(n.flag & kFWhole)) {
                boxF64(d, x, n.flag & kFDirty);
                break;
            }
            Label& fraction = labels.emplace_back();
            Label& end = labels.emplace_back();
            a.rawExactInt32(kT3, x);
            cond(NE, fraction);
            a.raw(0x8B204000u | unsigned(kT3) << 16 | unsigned(kTag) << 5 | unsigned(d));  // add d, tag, w17, uxtw
            a.bind(end);
            later.push_back([this, d, x, dirty = (n.flag & kFDirty) != 0, &fraction, &end] {
                a.bind(fraction);
                boxF64(d, x, dirty);
                a.rawBranch(end);
            });
            break;
        }
        case NOp::CkInt:
            cmpX(gpr(n.in[0], kT0), kTag);
            cond(LO, out(v));
            return;
        case NOp::UnboxI32: {
            const int x = gpr(n.in[0], kT0);
            cmpX(x, kTag);
            cond(LO, out(v));
            movX(outG(v), x);
            break;
        }
        case NOp::UntagI32: movX(outG(v), gpr(n.in[0], kT0)); break;
        case NOp::UntagBool: a.raw(0x12000000u | unsigned(gpr(n.in[0], kT0)) << 5 | unsigned(outG(v))); break;  // and w, w, 1
        case NOp::UnboxNum:
            if (nd(n.in[0]).rep == Rep::Raw) {
                const int x = fpr(n.in[0]), d = outF(v);
                const std::uint16_t type = nd(n.in[0]).type;
                Label* const bad = type & ~ty::Num ? &out(v) : nullptr;
                Label& odd = labels.emplace_back();
                Label& back = labels.emplace_back();
                fcmp(x, x);
                cond(VS, odd);
                if (d != x)
                    a.raw(0x1E604000u | unsigned(x) << 5 | unsigned(d));
                a.bind(back);
                later.push_back([this, d, x, bad, &odd, &back] {
                    // An int32, no number, or a NaN.
                    a.bind(odd);
                    Label nan;
                    fmovXD(kT3, x);
                    rrr(0x8B000000u, kT3, kT3, kOff);
                    if (bad) {
                        cmpX(kT3, kOff);
                        cond(LO, *bad);
                    }
                    cmpX(kT3, kTag);
                    cond(LO, nan);
                    a.raw(0x1E620000u | unsigned(kT3) << 5 | unsigned(d));  // scvtf d, w
                    a.rawBranch(back);
                    a.bind(nan);
                    if (d != x)
                        a.raw(0x1E604000u | unsigned(x) << 5 | unsigned(d));
                    a.rawBranch(back);
                });
                break;
            }
            unboxNum(outF(v), gpr(n.in[0], kT0), nd(n.in[0]).type, (nd(n.in[0]).type & ~ty::Num) ? &out(v) : nullptr); break;
        case NOp::I2F: a.raw(0x1E620000u | unsigned(gpr(n.in[0], kT0)) << 5 | unsigned(outF(v))); break;
        case NOp::U2F: a.raw(0x1E630000u | unsigned(gpr(n.in[0], kT0)) << 5 | unsigned(outF(v))); break;
        case NOp::F2I: {
            const int x = fpr(n.in[0], 30 + 1), d = outG(v);
            if (n.flag & kFDirty) {
                a.raw(0x1E780000u | unsigned(x) << 5 | unsigned(kT3));       // fcvtzs w17
                a.raw(0x1E620000u | unsigned(kT3) << 5 | unsigned(kVT));     // scvtf
                if (x == kVT) {
                    why = "a double in the spare register";
                    return;
                }
                fcmp(x, kVT);
                cond(NE, out(v));
                movX(d, kT3);
            } else {
                a.rawExactInt32(kT3, x);
                cond(NE, out(v));
                movX(d, kT3);
            }
            break;
        }
        case NOp::TruncF: a.rawToInt32(outG(v), fpr(n.in[0])); break;
        case NOp::TruncTag: {
            const int x = gpr(n.in[0], kT0), d = outG(v);
            Label& dbl = labels.emplace_back();
            Label& back = labels.emplace_back();
            Label* bad = (nd(n.in[0]).type & ~ty::Num) ? &out(v) : nullptr;
            cmpX(x, kTag);
            cond(LO, dbl);
            movX(d, x);
            a.bind(back);
            later.push_back([this, x, d, bad, &dbl, &back] {
                a.bind(dbl);
                rrr(0xEB000000u, kT3, x, kOff);
                Label prim;
                if (bad)
                    cond(LO, prim);
                fmovDX(kVT, kT3);
                a.rawToInt32(d, kVT);
                a.rawBranch(back);
                if (!bad)
                    return;
                // True is 1, and false, undefined and null are 0: of the four only true is odd, and a cell is far above.
                a.bind(prim);
                cmpXI(x, unsigned(kUndefined));
                cond(HI, *bad);
                a.raw(0x12000000u | unsigned(x) << 5 | unsigned(d));  // and d, x, 1
                a.rawBranch(back);
            });
            break;
        }
        case NOp::SxL: a.raw(0x93407C00u | unsigned(gpr(n.in[0], kT0)) << 5 | unsigned(outG(v))); break;
        case NOp::UxL: a.raw(0x2A0003E0u | unsigned(gpr(n.in[0], kT0)) << 16 | unsigned(outG(v))); break;
        case NOp::TruncL: movX(outG(v), gpr(n.in[0], kT0)); break;
        case NOp::AddL: rrr(0x8B000000u, outG(v), gpr(n.in[0], kT0), gpr(n.in[1], kT1)); break;
        case NOp::SubL: rrr(0xCB000000u, outG(v), gpr(n.in[0], kT0), gpr(n.in[1], kT1)); break;
        case NOp::MulL: rrr(0x9B007C00u, outG(v), gpr(n.in[0], kT0), gpr(n.in[1], kT1)); break;
        case NOp::WholeTag: case NOp::WholeL: {
            // The low bits of a number that is whole and below 2^47.
            const int x = gpr(n.in[0], kT0), d = outG(v);
            Label& dbl = labels.emplace_back();
            Label& back = labels.emplace_back();
            Label& bad = out(v);
            cmpX(x, kTag);
            cond(LO, dbl);
            if (n.op == NOp::WholeL)
                a.raw(0x93407C00u | unsigned(x) << 5 | unsigned(d));  // sxtw
            else
                movX(d, x);
            a.bind(back);
            later.push_back([this, x, d, &bad, &dbl, &back] {
                a.bind(dbl);
                rrr(0xEB000000u, kT3, x, kOff);
                cond(LO, bad);
                fmovDX(kVT, kT3);
                a.raw(0x9E780000u | unsigned(kVT) << 5 | unsigned(d));  // fcvtzs x, d
                a.raw(0x9E620000u | unsigned(d) << 5 | unsigned(kVT));  // scvtf d, x
                fmovXD(kT2, kVT);
                cmpX(kT2, kT3);
                cond(NE, bad);
                a.raw(0x9340BC00u | unsigned(d) << 5 | kT3);  // sbfx x17, x, 0, 48
                cmpX(d, kT3);
                cond(NE, bad);
                a.rawBranch(back);
            });
            break;
        }
        case NOp::AddI: A3(0x0B000000u, 0, false); break;
        case NOp::SubI: A3(0x4B000000u, 0, true); break;
        case NOp::AddIO: A3(0x2B000000u, 0x20000000u, false); cond(VS, out(v)); break;
        case NOp::SubIO: A3(0x6B000000u, 0x20000000u, true); cond(VS, out(v)); break;
        case NOp::MulI: {
            const int x = gpr(n.in[0], kT0);
            if (imm)
                a.rawImm(kT1, std::uint32_t(ik));
            rrr(0x1B007C00u, outG(v), x, imm ? kT1 : gpr(n.in[1], kT1));
            break;
        }
        case NOp::MulIO: {
            const int x = gpr(n.in[0], kT0);
            if (imm)
                a.rawImm(kT1, std::uint32_t(ik));
            const int y = imm ? kT1 : gpr(n.in[1], kT1), d = outG(v);
            rrr(0x9B207C00u, kT3, x, y);  // smull
            a.raw(0xEB20C000u | unsigned(kT3) << 16 | unsigned(kT3) << 5 | kZ);  // cmp x17, w17, sxtw
            Label& bad = out(v);
            cond(NE, bad);
            if (!(n.flag & kFDirty) && !(imm && ik > 0)) {
                // Zero: of a negative number, minus zero.
                Label& zero = labels.emplace_back();
                Label& back = labels.emplace_back();
                a.rawZero(false, false, kT3, zero);
                a.bind(back);
                later.push_back([this, x, y, &zero, &back, &bad] {
                    a.bind(zero);
                    rrr(0x2A000000u, kT2, x, y);
                    cmpWI(kT2, 0);
                    cond(LT, bad);
                    a.rawBranch(back);
                });
            } else if (imm && ik > 0 && !(n.flag & kFDirty)) {
                // (A positive constant: the product is zero only of zero.)
            }
            movX(d, kT3);
            break;
        }
        case NOp::DivIO: {
            const int x = gpr(n.in[0], kT0);
            if (imm)
                a.rawImm(kT1, std::uint32_t(ik));
            const int y = imm ? kT1 : gpr(n.in[1], kT1), d = outG(v);
            Label& bad = out(v);
            if (!imm || !ik)
                a.rawZero(false, false, y, bad);
            if (!imm || ik < 0) {
                // 0 / -n is minus zero, the least int32 / -1 is too large.
                Label fine;
                cmpWI(y, 0);
                cond(GT, fine);
                a.rawZero(false, false, x, bad);
                a.rawImm(kT3, 0x80000000u);
                cmpW(x, kT3);
                cond(EQ, bad);
                a.bind(fine);
            }
            rrr(0x1AC00C00u, kT3, x, y);
            a.raw(0x1B008000u | unsigned(y) << 16 | unsigned(x) << 10 | unsigned(kT3) << 5 | kT2);  // msub
            a.rawZero(true, false, kT2, bad);
            movX(d, kT3);
            break;
        }
        case NOp::ModIO: {
            const int x = gpr(n.in[0], kT0), d = outG(v);
            Label& bad = out(v);
            if (imm && ik > 0 && (ik & (ik - 1)) == 0) {
                // A power of two: the low bits; of a negative number the runtime's (minus zero may come of it).
                cmpWI(x, 0);
                cond(LT, bad);
                std::uint32_t f = 0;
                if (ik == 1)
                    a.raw(0x2A1F03E0u | unsigned(d));
                else if (A64::rawLogical(std::uint32_t(ik - 1), false, &f))
                    a.raw(0x12000000u | f | unsigned(x) << 5 | unsigned(d));
                break;
            }
            if (imm)
                a.rawImm(kT1, std::uint32_t(ik));
            const int y = imm ? kT1 : gpr(n.in[1], kT1);
            if (imm && ik > 2) {
                // The quotient of one that is not negative is the high part of a product: with 2^n the first power that is no less
                // than the divisor, the factor is off by at most 2^n / 2^(31+n), too little for a number below 2^31 to show.
                const int bits = 31 + (32 - __builtin_clz(std::uint32_t(ik)));
                Label& negative = labels.emplace_back();
                Label& done = labels.emplace_back();
                cmpWI(x, 0);
                cond(LT, negative);
                a.rawImm(kT3, (std::uint64_t(1) << bits) / std::uint32_t(ik) + 1);
                a.raw(0x9BA07C00u | unsigned(kT3) << 16 | unsigned(x) << 5 | unsigned(kT3));                       // umull x17, x, w17
                a.raw(0xD340FC00u | unsigned(bits) << 16 | unsigned(kT3) << 5 | unsigned(kT3));                    // lsr x17
                a.raw(0x1B008000u | unsigned(y) << 16 | unsigned(x) << 10 | unsigned(kT3) << 5 | unsigned(d));  // msub
                a.bind(done);
                later.push_back([this, x, y, d, &negative, &done, &bad] {
                    a.bind(negative);
                    rrr(0x1AC00C00u, kT3, x, y);
                    a.raw(0x1B008000u | unsigned(y) << 16 | unsigned(x) << 10 | unsigned(kT3) << 5 | unsigned(d));
                    a.rawZero(true, false, d, done);
                    a.rawBranch(bad);  // (minus zero)
                });
                break;
            }
            if (!imm || ik <= 0) {
                cmpWI(y, 0);
                cond(LE, bad);
            }
            rrr(0x1AC00C00u, kT3, x, y);
            a.raw(0x1B008000u | unsigned(y) << 16 | unsigned(x) << 10 | unsigned(kT3) << 5 | unsigned(d));
            // Zero of a negative number: minus zero.
            Label& zero = labels.emplace_back();
            Label& back = labels.emplace_back();
            a.rawZero(false, false, d, zero);
            a.bind(back);
            later.push_back([this, x, &zero, &back, &bad] {
                a.bind(zero);
                cmpWI(x, 0);
                cond(LT, bad);
                a.rawBranch(back);
            });
            break;
        }
        case NOp::NonNeg: {
            const int x = gpr(n.in[0], kT0);
            cmpWI(x, 0);
            cond(LT, out(v));
            movX(outG(v), x);
            break;
        }
        case NOp::AbsIO: {
            const int x = gpr(n.in[0], kT0), d = outG(v);
            cmpWI(x, 0);
            a.raw(0x5A800400u | unsigned(x) << 16 | 10u << 12 | unsigned(x) << 5 | unsigned(kT3));  // csneg w17, x, x, ge
            cmpWI(kT3, 0);
            cond(LT, out(v));
            movX(d, kT3);
            break;
        }
        case NOp::MAddI: case NOp::MSubI: {
            const int x = gpr(n.in[0], kT0);
            if (imm)
                a.rawImm(kT1, std::uint32_t(ik));
            a.raw((n.op == NOp::MAddI ? 0x1B000000u : 0x1B008000u) | unsigned(imm ? kT1 : gpr(n.in[1], kT1)) << 16 | unsigned(gpr(n.in[2], kT2)) << 10 |
                  unsigned(x) << 5 | unsigned(outG(v)));
            break;
        }
        case NOp::ShArith: {
            // `cond`: which; `aux`: the shift of the second, and how far.
            static constexpr std::uint32_t ops[] = {0x0B000000u, 0x4B000000u, 0x0A000000u, 0x2A000000u, 0x4A000000u};
            const int x = gpr(n.in[0], kT0);
            rrr(ops[n.cond] | (n.aux >> 5) << 22 | (n.aux & 31) << 10, outG(v), x, gpr(n.in[1], kT1));
            break;
        }
        case NOp::Bits: a.raw(0x53000000u | (n.aux & 31) << 16 | ((n.aux & 31) + (n.aux >> 5) - 1) << 10 | unsigned(gpr(n.in[0], kT0)) << 5 | unsigned(outG(v))); break;  // ubfx
        case NOp::AndI: logic(0x0A000000u, 0x12000000u); break;
        case NOp::OrI: logic(0x2A000000u, 0x32000000u); break;
        case NOp::XorI: logic(0x4A000000u, 0x52000000u); break;
        case NOp::ShlI: case NOp::ShrI: case NOp::UShrI: {
            const int d = outG(v), x = gpr(n.in[0], kT0);
            const unsigned s = unsigned(ik) & 31;
            if (!imm)
                rrr(n.op == NOp::ShlI ? 0x1AC02000u : n.op == NOp::ShrI ? 0x1AC02800u : 0x1AC02400u, d, x, gpr(n.in[1], kT1));
            else if (n.op == NOp::ShlI)
                a.raw(0x53000000u | ((32 - s) & 31) << 16 | (31 - s) << 10 | unsigned(x) << 5 | unsigned(d));
            else
                a.raw((n.op == NOp::ShrI ? 0x13000000u : 0x53000000u) | s << 16 | 31u << 10 | unsigned(x) << 5 | unsigned(d));
            break;
        }
        case NOp::MinI: case NOp::MaxI: {
            const int x = gpr(n.in[0], kT0);
            if (imm)
                a.rawImm(kT1, std::uint32_t(ik));
            const int y = imm ? kT1 : gpr(n.in[1], kT1);
            cmpW(x, y);
            a.raw(0x1A800000u | unsigned(y) << 16 | unsigned(n.op == NOp::MinI ? LE : GE) << 12 | unsigned(x) << 5 | unsigned(outG(v)));
            break;
        }
        case NOp::ClzI: a.raw(0x5AC01000u | unsigned(gpr(n.in[0], kT0)) << 5 | unsigned(outG(v))); break;
        case NOp::AddF: f3(0x1E602800u); break;
        case NOp::SubF: f3(0x1E603800u); break;
        case NOp::MulF: f3(0x1E600800u); break;
        case NOp::DivF: f3(0x1E601800u); break;
        case NOp::MinF: f3(0x1E605800u); break;
        case NOp::MaxF: f3(0x1E604800u); break;
        case NOp::NegF: f1(0x1E614000u); break;
        case NOp::PickI: {
            const int c = compare(n), x = gpr(n.in[2], kT2), y = gpr(n.in[3], kT3);
            a.raw(0x1A800000u | unsigned(y) << 16 | unsigned(c) << 12 | unsigned(x) << 5 | unsigned(outG(v)));  // csel w, x, y, cond
            break;
        }
        case NOp::NegIfF: {
            const int x = fpr(n.in[0]), d = outF(v);
            a.raw(0x1E602008u | unsigned(x) << 5);  // fcmp x, 0.0
            if (x != kVT) {
                a.raw(0x1E614000u | unsigned(x) << 5 | kVT);  // fneg v31, x
                a.raw(0x1E600C00u | unsigned(x) << 16 | unsigned(n.cond) << 12 | unsigned(kVT) << 5 | unsigned(d));  // fcsel d, v31, x, cond
                break;
            }
            Label& end = labels.emplace_back();
            if (d != x)
                a.raw(0x1E604000u | unsigned(x) << 5 | unsigned(d));
            cond(n.cond ^ 1, end);
            a.raw(0x1E614000u | unsigned(x) << 5 | unsigned(d));
            a.bind(end);
            break;
        }
        case NOp::CopyF: f1(0x1E604000u); break;
        case NOp::AbsF: f1(0x1E60C000u); break;
        case NOp::SqrtF: f1(0x1E61C000u); break;
        case NOp::FloorF: f1(0x1E654000u); break;
        case NOp::CeilF: f1(0x1E64C000u); break;
        case NOp::TruncFF: f1(0x1E65C000u); break;
        case NOp::RoundF: {
            // The next whole one, or the one below it when that is a half or more away.
            const int x = fpr(n.in[0]), d = outF(v);
            if (x == kVT || d == kVT) {
                why = "no register to round in";
                return;
            }
            a.raw(0x1E64C000u | unsigned(x) << 5 | unsigned(d));    // frintp d, x
            a.raw(0x1E6C1000u | kVT);                                // fmov v31, 0.5
            rrr(0x1E603800u, kVT, d, kVT);
            fcmp(kVT, x);
            a.raw(0x1E6E1000u | kVT);                                // fmov v31, 1.0
            rrr(0x1E603800u, kVT, d, kVT);
            a.raw(0x1E600C00u | unsigned(d) << 16 | 12u << 12 | unsigned(kVT) << 5 | unsigned(d));  // fcsel d, v31, d, gt
            break;
        }
        case NOp::ModF: remainder(v); break;
        case NOp::FroundF: {
            const int d = outF(v);
            a.raw(0x1E624000u | unsigned(fpr(n.in[0])) << 5 | unsigned(d));
            a.raw(0x1E22C000u | unsigned(d) << 5 | unsigned(d));
            break;
        }
        case NOp::RandomF: {
            // As `mathRandom` does it.
            a.rawImm(kT0, reinterpret_cast<std::uint64_t>(mathRandomState()));
            ld(At::LdrX, kT1, kT0, 0);
            rrr(0xCA000000u | 13u << 10, kT1, kT1, kT1);              // eor t1, t1, t1, lsl #13
            rrr(0xCA400000u | 7u << 10, kT1, kT1, kT1);               // eor t1, t1, t1, lsr #7
            rrr(0xCA000000u | 17u << 10, kT1, kT1, kT1);              // eor t1, t1, t1, lsl #17
            a.rawMem(At::StrX, kT1, kT0, 0);
            a.raw(0xD34BFC00u | unsigned(kT1) << 5 | unsigned(kT1));  // lsr t1, t1, #11
            a.raw(0x9E432C00u | unsigned(kT1) << 5 | unsigned(outF(v)));  // ucvtf d, t1, #53
            break;
        }
        case NOp::MathFn: {
            // Of a function of `Math` that takes a number (`mathUnaryNative`): the C function behind it.
            const int f = gpr(n.in[0], kT0);
            Label& bad = out(v);
            tstX(f, kNotCell);
            cond(NE, bad);
            ld(At::LdrB, kT3, f, kHdrCls);
            cmpWI(kT3, int(ObjClass::Function));
            cond(NE, bad);
            ld(At::LdrB, kT3, f, kHdrFlags);
            a.rawImm(kT2, cellflags::kHasRare);
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(EQ, bad);
            ld(At::LdrX, kT1, f, kObjSlots);
            ld(At::LdrX, kT1, kT1, -16);
            ld(At::LdrX, kT2, kT1, kRareNative);
            a.rawImm(kT3, reinterpret_cast<std::uint64_t>(mathUnaryNative()));
            cmpX(kT2, kT3);
            cond(NE, bad);
            ld(At::LdrX, outG(v), kT1, kRareData);
            break;
        }
        case NOp::CallF1: case NOp::CallF2: {
            if (smallPower(v))
                break;
            const graph::List<int> r = kept(A.across[place_] & ~(1ull << (A.out(v) >= 0 ? A.out(v) : 63)));
            const std::int32_t room = save(r);
            graph::List<Move> m;
            for (int k = 0; k < (n.op == NOp::CallF2 ? 2 : 1); ++k) {
                Loc l = A.in(n.in[k], place_);
                if (l < 0 && l > kFrameLoc && l != kNowhere)
                    l -= room / 8;  // (the stack has moved)
                if (l != 32 + k)
                    m.push_back({l, 32 + k, n.in[k]});
            }
            moves(m);
            if (n.flag & kFImm) {
                // (After the number: a constant one comes through kT3.)
                Loc l = A.in(n.in[1], place_);
                if (l < 0 && l > kFrameLoc && l != kNowhere)
                    l -= room / 8;
                m.clear();
                m.push_back({l, kT3, n.in[1]});
                moves(m);
            }
            if (!(n.flag & kFImm))
                a.rawImm(kT3, n.imm);
            a.rawCallC(kT3);
            const int d = outF(v);
            movD(d, 0);
            if (d == kVT && room) {
                // (Kept in the spare register while the others come back.)
            }
            restore(r, room);
            break;
        }
        case NOp::CmpI: case NOp::CmpF: case NOp::CmpT: {
            const int c = compare(n);
            cset(outG(v), c);
            break;
        }
        case NOp::IsCls:
            ld(At::LdrB, kT3, gpr(n.in[0], kT0), kHdrCls);
            if (n.aux & 256) {
                static_assert(kClassMask == 0x1F, "");
                a.raw(0x12001000u | unsigned(kT3) << 5 | unsigned(kT3));  // and w17, w17, #0x1f
            }
            cmpWI(kT3, std::int32_t(n.aux & 255));
            cset(outG(v), EQ);
            break;
        case NOp::IsArray: isArray(v); break;
        case NOp::NotB: a.raw(0x52000000u | unsigned(gpr(n.in[0], kT0)) << 5 | unsigned(outG(v))); break;  // eor w, w, 1
        case NOp::Nullish: case NOp::Truth: case NOp::IsType: case NOp::StrictEq: case NOp::LooseEq: case NOp::IsTypeOf: case NOp::IsTest:
        case NOp::IsFn: case NOp::InstOf: case NOp::IsShape: case NOp::IsGen: testValue(v); break;
        case NOp::LdFnId: {  // (`functionUid`; 0 for a number that does not fit)
            const int x = gpr(n.in[0], kT1), d = outG(v);
            a.raw(0xD35FFC00u | unsigned(x) << 5 | unsigned(kT3));  // lsr x17, x, #31
            cmpXI(kT3, 0);
            a.raw(0x1A800000u | unsigned(kZ) << 16 | unsigned(x) << 5 | unsigned(d));  // csel w, w, wzr, eq
            break;
        }
        case NOp::TypeOf: typeOfValue(v); break;
        case NOp::CkType: {
            const std::uint16_t t = nd(n.in[0]).type;
            checkType(gpr(n.in[0], kT0), std::uint16_t(n.aux), t && !(t & ~ty::Cell), out(v));
            return;
        }
        case NOp::CkShape: {
            ld(At::LdrW, kT3, gpr(n.in[0], kT0), 0);
            const std::uint32_t s = std::uint32_t(n.imm);
            if (s < 4096) {
                cmpWI(kT3, std::int32_t(s));
            } else {
                a.rawImm(kT2, s);
                cmpW(kT3, kT2);
            }
            cond(NE, out(v));
            return;
        }
        case NOp::CkShapes: {
            Label found;
            cond(oneOf(gpr(n.in[0], kT0), G.sets[n.aux], found) ^ 1, out(v));
            a.bind(found);
            return;
        }
        case NOp::CkCls:
            ld(At::LdrB, kT3, gpr(n.in[0], kT0), kHdrCls);
            if (n.aux & 256) {
                static_assert(kClassMask == 0x1F, "");
                a.raw(0x12001000u | unsigned(kT3) << 5 | unsigned(kT3));  // and w17, w17, #0x1f
            }
            cmpWI(kT3, std::int32_t(n.aux & 255));
            cond(NE, out(v));
            return;
        case NOp::CkOther:
            cmpX(gpr(n.in[0], kT0), gpr(n.in[1], kT1));
            cond(EQ, out(v));
            return;
        case NOp::CkBits: case NOp::CkNotBits:
            if (nd(n.in[0]).rep == Rep::Raw) {
                const int x = fpr(n.in[0]);
                Label& bad = out(v);
                Label& odd = labels.emplace_back();
                Label& back = labels.emplace_back();
                fcmp(x, x);
                cond(VS, odd);
                a.bind(back);
                later.push_back([this, x, bits = n.imm, &bad, &odd, &back] {
                    a.bind(odd);
                    fmovXD(kT3, x);
                    rrr(0x8B000000u, kT3, kT3, kOff);
                    cmpXI(kT3, bits);
                    cond(EQ, bad);
                    a.rawBranch(back);
                });
                return;
            }
            cmpXI(gpr(n.in[0], kT0), n.imm);
            cond(n.op == NOp::CkBits ? NE : EQ, out(v));
            return;
        case NOp::CkFn: checkFn(gpr(n.in[0], kT0), n.imm, out(v)); return;
        case NOp::CkPair:
            ld(At::LdrX, kT2, gpr(n.in[0], kT0), std::int32_t(n.aux));
            cmpXI(kT2, n.imm);
            cond(NE, out(v));
            return;
        case NOp::CkMem:
            a.rawImm(kT2, n.imm);
            ld(At::LdrX, kT2, kT2, 0);
            cmpXI(kT2, G.callees[n.aux].fn);
            cond(NE, out(v));
            return;
        case NOp::CkValid:
            a.rawImm(kT2, n.imm);
            ld(At::LdrW, kT3, kT2, kValidityValid);
            a.rawZero(false, false, kT3, out(v));
            return;
        case NOp::CkEpoch:
            B.epochSites_.emplace_back(a.patchSite(), &out(v));
            a.nop();
            return;
        case NOp::CkBound:
            if (std::uint32_t k; boundImm(G, n, &k)) {
                const int x = gpr(n.in[0], kT0);
                std::uint32_t f = 0;
                if (k & (k - 1)) {
                    a.raw(0x71000000u | (k < 4096 ? k << 10 : 1u << 22 | k >> 12 << 10) | unsigned(x) << 5 | kZ);
                    cond(HS, out(v));
                } else {
                    (void)A64::rawLogical(~(k - 1), false, &f);
                    a.raw(0x72000000u | f | unsigned(x) << 5 | kZ);  // tst w, the bits past it
                    cond(NE, out(v));
                }
                return;
            }
            if (indexImm(G, n)) {
                cmpWI(gpr(n.in[1], kT1), std::int32_t(nd(n.in[0]).imm));
                cond(LS, out(v));
                return;
            }
            cmpW(gpr(n.in[0], kT0), gpr(n.in[1], kT1));
            cond(HS, out(v));
            return;
        case NOp::CkTyped: {
            const int o = gpr(n.in[0], kT0);
            Label& bad = out(v);
            ld(At::LdrB, kT3, o, kHdrCls);
            cmpWI(kT3, int(ObjClass::TypedArray));
            cond(NE, bad);
            ld(At::LdrB, kT3, o, kTypedKind);
            cmpWI(kT3, std::int32_t(n.aux));
            cond(NE, bad);
            return;
        }
        case NOp::CkFlags: {
            ld(At::LdrB, kT3, gpr(n.in[0], kT0), kHdrFlags);
            a.rawImm(kT2, n.aux);
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(NE, out(v));
            return;
        }
        case NOp::CkI: {
            const int c = compare(n);
            cond(c ^ 1, out(v));
            return;
        }
        case NOp::CkHoleF: {
            const int x = fpr(n.in[0]);
            fcmp(x, x);
            cond(VS, out(v));
            return;
        }
        // The element a store is to replace: a hole may be filled if nothing intercepts the store.
        case NOp::CkFill: {
            const int o = gpr(n.in[1], kT0);
            Label& hole = labels.emplace_back();
            Label& back = labels.emplace_back();
            if (n.aux) {
                const int x = fpr(n.in[0]);
                fcmp(x, x);
                cond(VS, hole);
            } else {
                cmpXI(gpr(n.in[0], kT1), kHole);
                cond(EQ, hole);
            }
            a.bind(back);
            later.push_back([this, o, bc = n.bc, &bad = out(v), &hole, &back] {
                a.bind(hole);
                holes(o, bc, bad);
                a.rawBranch(back);
            });
            return;
        }
        case NOp::LdSlot: {
            const std::uint32_t index = std::uint32_t(n.imm);
            const bool raw = n.rep == Rep::Raw;
            if (n.in[3] != kNo)
                ld(raw ? At::LdrD : At::LdrX, raw ? kVT : outG(v), gpr(n.in[3], kT0), std::int32_t(8 * (index - n.aux)));
            else
                ld(raw ? At::LdrD : At::LdrX, raw ? kVT : outG(v), gpr(n.in[0], kT0), kObjInline + std::int32_t(8 * index));
            if (raw)
                unoffset(outF(v), n.in[2]);
            break;
        }
        case NOp::LdOut: ld(At::LdrX, outG(v), gpr(n.in[0], kT0), kObjSlots); break;
        case NOp::LdLen: ld(At::LdrW, outG(v), gpr(n.in[0], kT0), kArrayLength); break;
        case NOp::LdElems: ld(At::LdrX, outG(v), gpr(n.in[0], kT0), kArrayElems); break;
        case NOp::LdElem:
            if (n.rep == Rep::Raw) {
                elem(At::LdrD, kVT, n);
                unoffset(outF(v), n.in[2]);
                break;
            }
            elem(At::LdrX, outG(v), n);
            break;
        case NOp::LdElemF: elem(At::LdrD, outF(v), n); break;
        case NOp::Address: {
            const int data = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1);
            a.raw(0x8B20C000u | unsigned(i) << 16 | n.aux << 10 | unsigned(data) << 5 | unsigned(outG(v)));  // add x, x, w, sxtw #
            break;
        }
        case NOp::LdTyLen: ld(At::LdrW, outG(v), gpr(n.in[0], kT0), kTypedLength); break;
        case NOp::LdTyData: ld(At::LdrX, outG(v), gpr(n.in[0], kT0), kTypedData); break;
        case NOp::LdTypedOr: {
            Label &past = labels.emplace_back(), &end = labels.emplace_back();
            cmpW(gpr(n.in[1], kT0), gpr(n.in[2], kT1));
            cond(HS, past);
            const int d = outF(v);
            if (ElemKind(n.aux) == ElemKind::Float64) {
                elem(At::LdrD, d, n);
            } else {
                elem(At::LdrS, d, n);
                a.raw(0x1E22C000u | unsigned(d) << 5 | unsigned(d));
            }
            a.bind(end);
            later.push_back([this, d, &past, &end] {
                a.bind(past);
                a.rawImm(kT3, kCanonicalNaN);
                a.raw(0x9E670000u | unsigned(kT3) << 5 | unsigned(d));  // fmov d, x17
                a.rawBranch(end);
            });
            break;
        }
        case NOp::NumOrUndef: {
            Label &past = labels.emplace_back(), &end = labels.emplace_back();
            cmpW(gpr(n.in[1], kT0), gpr(n.in[2], kT1));
            cond(HS, past);
            const int d = outG(v);
            boxF64(d, fpr(n.in[0]), true);
            a.bind(end);
            later.push_back([this, d, &past, &end] {
                a.bind(past);
                a.rawImm(d, kUndefined);
                a.rawBranch(end);
            });
            break;
        }
        case NOp::LdTyped:
            switch (ElemKind(n.aux)) {
            case ElemKind::Int8: elem(At::LdrSB, outG(v), n); break;
            case ElemKind::Uint8: case ElemKind::Uint8Clamped: elem(At::LdrB, outG(v), n); break;
            case ElemKind::Int16: elem(At::LdrSH, outG(v), n); break;
            case ElemKind::Uint16: elem(At::LdrH, outG(v), n); break;
            case ElemKind::Int32: case ElemKind::Uint32: elem(At::LdrW, outG(v), n); break;
            case ElemKind::Float64: elem(At::LdrD, outF(v), n); break;
            case ElemKind::Float32: {
                const int d = outF(v);
                elem(At::LdrS, d, n);
                a.raw(0x1E22C000u | unsigned(d) << 5 | unsigned(d));
                break;
            }
            default: why = "a kind of element"; return;
            }
            break;
        case NOp::CkView: {
            // A DataView that does not follow its buffer's size, on a buffer that is there and holds it.
            const int o = gpr(n.in[0], kT0);
            Label& bad = out(v);
            ld(At::LdrB, kT3, o, kHdrCls);
            cmpWI(kT3, int(ObjClass::DataView));
            cond(NE, bad);
            ld(At::LdrB, kT3, o, kHdrFlags);
            a.rawImm(kT2, cellflags::kHasRare);
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(EQ, bad);
            viewState(kT1, o);
            ld(At::LdrB, kT3, kT1, kViewTracking);
            a.rawZero(true, false, kT3, bad);
            ld(At::LdrX, kT2, kT1, kViewBuffer);
            tstX(kT2, kNotCell);
            cond(NE, bad);
            viewState(kT2, kT2);
            ld(At::LdrB, kT3, kT2, kBufferDetached);
            a.rawZero(true, false, kT3, bad);
            ld(At::LdrW, kT3, kT1, kViewLength);
            ld(At::LdrW, kT1, kT1, kViewOffset);
            rrr(0x8B000000u, kT3, kT3, kT1);
            ld(At::LdrX, kT2, kT2, kBufferSize);
            cmpX(kT3, kT2);
            cond(HI, bad);
            return;
        }
        case NOp::LdViewLen: {
            // At how many indexes an element of `aux` bytes begins.
            const int d = outG(v);
            viewState(kT1, gpr(n.in[0], kT0));
            ld(At::LdrW, kT3, kT1, kViewLength);
            a.rawImm(kT2, n.aux - 1);
            rrr(0xEB000000u, kT3, kT3, kT2);  // subs
            a.raw(0x9A800000u | unsigned(kT3) << 16 | std::uint32_t(LT) << 12 | unsigned(kZ) << 5 | unsigned(d));  // csel d, xzr, x17, lt
            a.raw(0x7100001Fu | unsigned(d) << 5);  // cmp w, 0
            cond(LT, out(v));  // (past int32)
            break;
        }
        case NOp::LdViewData: {
            const int d = outG(v);
            viewState(kT1, gpr(n.in[0], kT0));
            ld(At::LdrW, kT3, kT1, kViewOffset);
            ld(At::LdrX, kT2, kT1, kViewBuffer);
            viewState(kT2, kT2);
            ld(At::LdrX, kT2, kT2, kBufferData);
            rrr(0x8B000000u, d, kT2, kT3);
            break;
        }
        case NOp::LdView: {
            const ElemKind kind = ElemKind(n.aux);
            const int size = int(kElemSize[std::size_t(kind)]), data = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1);
            const bool flt = n.rep == Rep::F64;
            const int d = flt ? kT2 : outG(v);
            static constexpr std::uint32_t load[] = {0x38604800u, 0x78604800u, 0, 0xB8604800u, 0, 0, 0, 0xF8604800u};  // ldr[bh] rt, [rn, wm, uxtw]
            a.raw((load[size - 1] & ~0x6000u) | 0x4000u | unsigned(i) << 16 | unsigned(data) << 5 | unsigned(kT2));
            viewOrder(kT2, size, n);
            if (kind == ElemKind::Float64) {
                fmovDX(outF(v), kT2);
            } else if (kind == ElemKind::Float32) {
                a.raw(0x1E270000u | unsigned(kT2) << 5 | kVT);  // fmov s31, w16
                a.raw(0x1E22C000u | unsigned(kVT) << 5 | unsigned(outF(v)));
            } else if (kind == ElemKind::Int8) {
                a.raw(0x13001C00u | unsigned(kT2) << 5 | unsigned(d));  // sxtb
            } else if (kind == ElemKind::Int16) {
                a.raw(0x13003C00u | unsigned(kT2) << 5 | unsigned(d));  // sxth
            } else {
                a.raw(0x2A0003E0u | unsigned(kT2) << 16 | unsigned(d));  // mov w, w
            }
            break;
        }
        case NOp::StView: {
            const ElemKind kind = ElemKind(n.aux);
            const int size = int(kElemSize[std::size_t(kind)]);
            if (kind == ElemKind::Float64) {
                fmovXD(kT2, fpr(n.in[2]));
            } else if (kind == ElemKind::Float32) {
                a.raw(0x1E624000u | unsigned(fpr(n.in[2])) << 5 | kVT);
                a.raw(0x1E260000u | unsigned(kVT) << 5 | unsigned(kT2));  // fmov w16, s31
            } else {
                a.raw(0x2A0003E0u | unsigned(gpr(n.in[2], kT2)) << 16 | unsigned(kT2));
            }
            viewOrder(kT2, size, n);
            const int data = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1);
            static constexpr std::uint32_t store[] = {0x38204800u, 0x78204800u, 0, 0xB8204800u, 0, 0, 0, 0xF8204800u};
            a.raw(store[size - 1] | unsigned(i) << 16 | unsigned(data) << 5 | unsigned(kT2));
            return;
        }
        case NOp::StTyped: case NOp::StTypedOr: {
            Label past;
            if (n.op == NOp::StTypedOr) {
                cmpW(gpr(n.in[1], kT0), gpr(n.in[3], kT1));
                cond(HS, past);
            }
            const At w = [&] {
                switch (ElemKind(n.aux)) {
                case ElemKind::Int8: case ElemKind::Uint8: return At::StrB;
                case ElemKind::Int16: case ElemKind::Uint16: return At::StrH;
                case ElemKind::Float64: return At::StrD;
                case ElemKind::Float32: return At::StrS;
                default: return At::StrW;
                }
            }();
            int x;
            if (w == At::StrD) {
                x = fpr(n.in[2]);
            } else if (w == At::StrS) {
                a.raw(0x1E624000u | unsigned(fpr(n.in[2])) << 5 | kVT);
                x = kVT;
            } else {
                x = gpr(n.in[2], kT1);
            }
            elem(w, x, n);
            a.bind(past);
            return;
        }
        case NOp::MoveB: {
            // 16 to 64 bytes here: all of them read before the first is written.
            const auto quad = [&](std::uint32_t op, int t, int base, int disp) { a.raw(op | (unsigned(disp) & 0x1FF) << 12 | unsigned(base) << 5 | unsigned(t)); };
            constexpr std::uint32_t kLd = 0x3CC00000u, kSt = 0x3C800000u;  // ldur, stur q, [x, #]
            const int count = gpr(n.in[2], kT2);
            a.raw(0xD3400000u | (64 - n.aux) % 64 << 16 | 31u << 10 | unsigned(count) << 5 | unsigned(kT3));  // ubfiz x17, x, #aux, #32
            const int to = gpr(n.in[0], kT0), from = gpr(n.in[1], kT1);
            if (n.in[3] != kNo)
                a.raw(0x8B204000u | unsigned(gpr(n.in[3], kT2)) << 16 | n.aux << 10 | unsigned(to) << 5 | unsigned(kT0));  // add x14, x, w, uxtw #
            else
                movX(kT0, to);
            Label &other = labels.emplace_back(), &more = labels.emplace_back(), &end = labels.emplace_back();
            a.raw(0xD1004000u | unsigned(kT3) << 5 | unsigned(kT2));  // sub x16, x17, #16
            cmpXI(kT2, 48);
            cond(HI, other);
            rrr(0x8B000000u, kT2, from, kT3);
            quad(kLd, kMod, from, 0);
            quad(kLd, kMod + 1, kT2, -16);
            cmpXI(kT3, 32);
            cond(HI, more);
            rrr(0x8B000000u, kT2, kT0, kT3);
            quad(kSt, kMod, kT0, 0);
            quad(kSt, kMod + 1, kT2, -16);
            a.bind(end);
            later.push_back([this, from, r = kept(keptFor(v)), quad, &other, &more, &end] {
                a.bind(more);
                quad(kLd, kMod + 2, from, 16);
                quad(kLd, kVT, kT2, -32);
                rrr(0x8B000000u, kT2, kT0, kT3);
                quad(kSt, kMod, kT0, 0);
                quad(kSt, kMod + 2, kT0, 16);
                quad(kSt, kVT, kT2, -32);
                quad(kSt, kMod + 1, kT2, -16);
                a.rawBranch(end);
                a.bind(other);
                movX(kT1, from);
                const std::int32_t room = save(r);
                movX(0, kT0);
                movX(1, kT1);
                movX(2, kT3);
                cCall(reinterpret_cast<std::uint64_t>(&scriptVmSsaMoveBytes));
                restore(r, room);
                a.rawBranch(end);
            });
            return;
        }
        case NOp::StTypedAny: {
            const int o = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1);
            Label other, end;
            ld(At::LdrB, kT3, o, kHdrCls);
            typedPlace(o, i, int(ElemKind::Uint8), other);
            a.rawMemAt(At::StrB, gpr(n.in[2], kT3), kT2, i);
            a.rawBranch(end);
            a.bind(other);
            ld(At::LdrB, kT3, o, kHdrCls);
            typedPlace(o, i, int(ElemKind::Int32), out(v));
            a.rawMemAt(At::StrW, gpr(n.in[2], kT3), kT2, i);
            a.bind(end);
            return;
        }
        case NOp::StElemI:
            a.raw(0x8B204000u | unsigned(gpr(n.in[2], kT1)) << 16 | unsigned(kTag) << 5 | unsigned(kT1));
            elem(At::StrX, kT1, n);
            return;
        case NOp::StElemN: {
            Label& bad = out(v);
            Label& hole = labels.emplace_back();
            Label& back = labels.emplace_back();
            elem(At::LdrX, kT3, n);
            if (const std::uint16_t type = nd(n.in[2]).type; type && !(type & ~ty::Num)) {
                // A number over a number: `packed` is told of the others.
                cmpX(kT3, kOff);
                cond(LO, hole);
                elem(At::StrX, gpr(n.in[2], kT2), n);
                a.bind(back);
                later.push_back([this, v, place = place_, &bad, &hole, &back] {
                    const std::uint32_t was = place_;
                    place_ = place;
                    const graph::Node& store = nd(v);
                    Label full;
                    a.bind(hole);
                    cmpXI(kT3, kHole);
                    cond(NE, full);
                    holes(gpr(store.in[3], kT0), store.bc, bad, store.flag & kFRest);
                    a.bind(full);
                    const int x = gpr(store.in[2], kT2);
                    elem(At::StrX, x, store);
                    packed(gpr(store.in[3], kT0), gpr(store.in[1], kT1), x, nd(store.in[2]).type);
                    place_ = was;
                    a.rawBranch(back);
                });
                return;
            }
            cmpXI(kT3, kHole);
            cond(EQ, hole);
            a.bind(back);
            later.push_back([this, v, place = place_, &bad, &hole, &back] {
                const std::uint32_t was = place_;
                place_ = place;
                a.bind(hole);
                holes(gpr(nd(v).in[3], kT0), nd(v).bc, bad, nd(v).flag & kFRest);
                place_ = was;
                a.rawBranch(back);
            });
            const int x = gpr(n.in[2], kT2), arr = gpr(n.in[3], kT0);
            elem(At::StrX, x, n);
            packed(arr, gpr(n.in[1], kT1), x, nd(n.in[2]).type);
            if (!nd(n.in[2]).type || (nd(n.in[2]).type & ty::Cell))
                writeBarrier(arr);
            return;
        }
        case NOp::StElemF: {
            const int x = fpr(n.in[2]);
            if (n.flag & kFDirty) {
                Label& nan = labels.emplace_back();
                Label& back = labels.emplace_back();
                fcmp(x, x);
                cond(VS, nan);
                elem(At::StrD, x, n);
                a.bind(back);
                later.push_back([this, v, place = place_, &nan, &back] {
                    const std::uint32_t was = place_;
                    place_ = place;
                    a.bind(nan);
                    a.rawImm(kT3, kCanonicalNaN);
                    fmovDX(kVT, kT3);
                    elem(At::StrD, kVT, nd(v));
                    place_ = was;
                    a.rawBranch(back);
                });
                return;
            }
            elem(At::StrD, x, n);
            return;
        }
        case NOp::LdStrLen: ld(At::LdrW, outG(v), gpr(n.in[0], kT0), kStrLength); break;
        case NOp::BigSign: {  // -1, 0 or 1
            const int x = gpr(n.in[0], kT0), d = outG(v);
            ld(At::LdrB, kT2, x, std::int32_t(offsetof(ecmascript::BigIntCell, negative)));
            ld(At::LdrW, kT3, x, kBigCount);
            cmpWI(kT3, 0);
            a.raw(0x1A9F07E0u | unsigned(kT3));  // cset kT3, ne
            a.raw(0x4B000400u | unsigned(kT2) << 16 | unsigned(kT3) << 5 | unsigned(d));  // sub d, kT3, kT2, lsl #1
            break;
        }
        case NOp::LdText: loadText(v); break;
        case NOp::LdUnit: a.rawMemAt(At::LdrH, outG(v), gpr(n.in[0], kT0), gpr(n.in[1], kT1)); break;
        case NOp::LdChar: loadChar(v); break;
        case NOp::NextChar: nextChar(v); break;
        case NOp::HasText: hasText(v); break;
        case NOp::CharStr: {
            const int c = gpr(n.in[0], kT0);
            if (!(n.flag & kFKnown)) {
                cmpWI(c, 255);
                cond(HI, out(v));
            }
            a.rawImm(kT2, reinterpret_cast<std::uint64_t>(&B.vm_.smallStrings[0]));
            const int d = outG(v);
            a.rawMemAt(At::LdrX, kT3, kT2, c);
            a.raw(0xF1000000u | unsigned(kUndefined) << 10 | unsigned(kT3) << 5 | kZ);
            cond(EQ, out(v));
            movX(d, kT3);
            break;
        }
        case NOp::Append:
            if (n.aux) {
                appendUnit(v);
                break;
            }
            [[fallthrough]];
        case NOp::Join: joinTexts(v); break;
        case NOp::StrOrder: orderTexts(v); break;
        case NOp::Unshare: {
            const int s = gpr(n.in[0], kT0);
            ld(At::LdrB, kT3, s, kStrBits);
            std::uint32_t f = 0;
            A64::rawLogical(~std::uint32_t(StringCell::kSole), false, &f);
            Label& end = labels.emplace_back();
            Label& large = labels.emplace_back();
            a.raw(0x12000000u | f | unsigned(kT3) << 5 | unsigned(kT2));
            cmpW(kT3, kT2);
            cond(EQ, end);
            ld(At::StrB, kT2, s, kStrBits);
            ld(At::LdrW, kT3, s, std::int32_t(offsetof(StringCell, cellBytes)));
            a.rawImm(kT2, StringCell::Bytes::kNoShape | TraceHeap::kMaxSmall);
            cmpW(kT3, kT2);
            cond(HI, large);
            a.bind(end);
            later.push_back([this, s, r = kept(keptFor(v)), &end, &large] {
                // (The room it had to grow goes back.)
                a.bind(large);
                movX(kT0, s);
                const std::int32_t room = save(r);
                movX(0, kVm);
                movX(1, kT0);
                cCall(reinterpret_cast<std::uint64_t>(&graphTrim));
                restore(r, room);
                a.rawBranch(end);
            });
            return;
        }
        case NOp::LdUpBox:
            ld(At::LdrX, kT3, kFr, kFrameFn);
            ld(At::LdrX, outG(v), kT3, kFnUpvals + std::int32_t(8 * n.imm));
            break;
        case NOp::LdFnBox: ld(At::LdrX, outG(v), gpr(n.in[0], kT0), kFnUpvals + std::int32_t(8 * n.imm)); break;
        case NOp::LdFn: ld(At::LdrX, outG(v), kFr, kFrameFn); break;
        case NOp::LdTarget: ld(At::LdrX, outG(v), kFr, kFrameNewTarget); break;
        case NOp::LdBox:
            if (n.rep == Rep::Raw) {
                ld(At::LdrD, kVT, gpr(n.in[0], kT0), kBoxValue);
                unoffset(outF(v), n.in[2]);
                break;
            }
            ld(At::LdrX, outG(v), gpr(n.in[0], kT0), kBoxValue);
            break;
        case NOp::LdGen: {  // (`cond`: a number of 32 bits, 2: of 8, made a value)
            const std::int32_t field = std::int32_t(JSObject::kHeaderBytes) + std::int32_t(n.aux);
            ld(n.cond == 2 ? At::LdrB : n.cond ? At::LdrW : At::LdrX, outG(v), gpr(n.in[0], kT0), field);
            if (n.cond)
                rrr(0xAA000000u, outG(v), outG(v), kTag);
            break;
        }
        case NOp::LdPoly: loadPoly(v); break;
        case NOp::LdLenAny: lengthAny(v); break;
        case NOp::LdElemAny: elemAny(v); break;
        case NOp::StSlot: {
            const std::uint32_t index = std::uint32_t(n.imm);
            const int o = gpr(n.in[0], kT0);
            const bool outside = n.in[3] != kNo, dbl = nd(n.in[1]).rep == Rep::F64;
            const int x = dbl ? kVT : value(n.in[1], kT2);
            const int base = outside ? gpr(n.in[3], kT0) : o;
            if (outside && base == kT0 && o == kT0) {
                why = "no register for a store";
                return;
            }
            if (dbl)
                boxTo(kVT, n.in[1], n.in[2]);
            ld(dbl ? At::StrD : At::StrX, x, base, outside ? std::int32_t(8 * (index - n.aux)) : kObjInline + std::int32_t(8 * index));
            if (!dbl && (!nd(n.in[1]).type || (nd(n.in[1]).type & ty::Cell)))
                writeBarrier(o);
            return;
        }
        case NOp::StPoly: {
            // The slot's address by the shape, in x1; one store.
            const int o = gpr(n.in[0], kT0);
            const graph::List<graph::PutEntry>& es = G.puts[n.aux];
            Label found;
            Label& end = labels.emplace_back();
            if ((n.flag & (graph::kFMega | graph::kFAll)) == graph::kFMega) {
                // The table at once.
                Label& slow = labels.emplace_back();
                const bool byKey = !n.imm;
                movX(kT2, value(n.in[1], kT2));
                if (byKey)
                    movX(kT1, value(n.in[3], kT1));
                else
                    a.rawImm(kT1, putKey(n));
                movX(kT0, o);
                if (byKey && !(nd(n.in[3]).type & ty::Cell))
                    a.rawBranch(slow);
                else
                    tableCall(graphStubs().store, slow);
                a.bind(end);
                putSlow(v, slow, end);
                return;
            }
            Label& other = labels.emplace_back();
            ld(At::LdrW, kT1, o, 0);
            for (std::size_t k = 0; k < es.size(); ++k) {
                const graph::PutEntry& e = es[k];
                Label next;
                if (k + 1 < es.size() || !(n.flag & graph::kFAll)) {
                    a.rawImm(kT2, e.shape);
                    cmpW(kT1, kT2);
                    cond(NE, k + 1 == es.size() ? other : next);
                }
                if (e.next) {
                    // It gains the property: no setter on the way, an object that may grow and is no prototype.
                    if (e.valid) {
                        a.rawImm(kT2, reinterpret_cast<std::uint64_t>(e.valid));
                        ld(At::LdrW, kT3, kT2, kValidityValid);
                        a.rawZero(false, false, kT3, other);
                    }
                    ld(At::LdrB, kT3, o, kHdrFlags);
                    a.rawImm(kT2, cellflags::kIsProto | cellflags::kNotExtensible);
                    rrr(0x6A000000u, kZ, kT3, kT2);
                    cond(NE, other);
                }
                if (e.index < e.aux) {
                    addXI(1, o, kObjInline + std::int32_t(8 * e.index));
                } else {
                    ld(At::LdrX, 1, o, kObjSlots);
                    if (e.index > e.aux)
                        addXI(1, 1, std::int32_t(8 * (e.index - e.aux)));
                }
                if (e.next) {
                    a.rawImm(kT2, e.next);
                    ld(At::StrW, kT2, o, 0);
                    a.rawImm(kT2, kUndefined);  // (nothing was in the slot)
                    ld(At::StrX, kT2, 1, 0);
                }
                if (k + 1 < es.size())
                    a.rawBranch(found);
                a.bind(next);
            }
            a.bind(found);
            const int x = value(n.in[1], kT2);
            ld(At::StrX, x, 1, 0);
            if (!nd(n.in[1]).type || (nd(n.in[1]).type & ty::Cell))
                writeBarrier(o);
            a.bind(end);
            const bool grows = std::any_of(es.begin(), es.end(), [](const graph::PutEntry& e) { return e.next != 0; });
            if (!(n.flag & graph::kFAll) || grows) {
                Label& slow = labels.emplace_back();
                later.push_back([this, o, in1 = n.in[1], key = putKey(n), place = place_, &other, &slow, &end] {
                    a.bind(other);
                    const std::uint32_t was = place_;
                    place_ = place;
                    const int from = value(in1, kT2);  // (before anything moves)
                    place_ = was;
                    movX(kT2, from);
                    movX(kT0, o);
                    a.rawImm(kT1, key);
                    tableCall(graphStubs().store, slow);
                    a.rawBranch(end);
                });
                putSlow(v, slow, end);
            }
            return;
        }
        case NOp::StAdd: {
            const int o = gpr(n.in[0], kT0), x = value(n.in[1], kT2);
            ld(At::StrX, x, o, kObjInline + std::int32_t(8 * std::uint32_t(n.imm)));
            a.rawImm(kT3, n.aux);
            ld(At::StrW, kT3, o, 0);
            if (!nd(n.in[1]).type || (nd(n.in[1]).type & ty::Cell))
                writeBarrier(o);
            return;
        }
        case NOp::StGen: {  // (`cond`: how many bytes)
            const std::int32_t field = std::int32_t(JSObject::kHeaderBytes) + std::int32_t(n.aux);
            const int o = gpr(n.in[0], kT0);
            int x = kT2;
            if (n.in[1] != kNo)
                x = value(n.in[1], kT2);
            else
                a.rawImm(kT2, n.imm);
            ld(n.cond == 1 ? At::StrB : n.cond == 4 ? At::StrW : At::StrX, x, o, field);
            if (n.cond == 8 && n.in[1] != kNo && (!nd(n.in[1]).type || (nd(n.in[1]).type & ty::Cell)))
                writeBarrier(o);
            return;
        }
        case NOp::StBox: {
            const bool dbl = nd(n.in[1]).rep == Rep::F64;
            const int box = gpr(n.in[0], kT0), x = dbl ? kVT : value(n.in[1], kT2);
            // One the code somewhere takes for constant: that code goes.
            Label& watched = labels.emplace_back();
            Label& back = labels.emplace_back();
            ld(At::LdrB, kT3, box, kHdrAux);
            a.rawImm(kT1, Box::kWatched);
            rrr(0x6A000000u, kZ, kT3, kT1);
            cond(NE, watched);
            a.bind(back);
            later.push_back([this, box, &watched, &back] {
                a.bind(watched);
                ld(At::LdrB, kT3, box, kHdrAux);
                a.rawImm(kT1, std::uint32_t(~Box::kWatched) & 0xFF);
                rrr(0x0A000000u, kT3, kT3, kT1);
                a.rawImm(kT1, Box::kNotConstant);
                rrr(0x2A000000u, kT3, kT3, kT1);
                ld(At::StrB, kT3, box, kHdrAux);
                a.reserveStack(8 * 48);
                saveCaller(true);
                ld(At::StrX, box, kVm, std::int32_t(offsetof(VM, movedBox)));
                a.callStub(stubs().boxMoved);
                saveCaller(false);
                a.aluI(0, RSP, 8 * 48);
                a.rawBranch(back);
            });
            if (dbl)
                boxTo(kVT, n.in[1], n.in[2]);
            ld(dbl ? At::StrD : At::StrX, x, box, kBoxValue);
            if (!dbl && (!nd(n.in[1]).type || (nd(n.in[1]).type & ty::Cell)))
                writeBarrier(box);
            return;
        }
        case NOp::NewObj: newObj(v); break;
        case NOp::NewBox: newBox(v); break;
        case NOp::NewArr: newArr(v); break;
        case NOp::NewClos: newClos(v); break;
        case NOp::StLit: stLit(v); return;
        case NOp::PushLit: pushLit(v); return;
        case NOp::LdArgc: ld(At::LdrW, outG(v), kFr, kFrameArgc); break;
        case NOp::ArrCall: arrCall(v); break;
        case NOp::TabFind: tabFind(v); break;
        case NOp::TabVal: tabValue(v); break;
        case NOp::TabSize: tabSize(v); break;
        case NOp::TabWalk: case NOp::TabStep: tableStep(v); break;
        case NOp::TabSeq: {
            // As a rule one more than the last: a guess, so that no round waits for the number that the round before read.
            const int e = gpr(n.in[0], kT3), w = gpr(n.in[1], kT1);
            Label& none = labels.emplace_back();
            Label& other = labels.emplace_back();
            Label& end = labels.emplace_back();
            a.rawZero(false, true, e, none);
            ld(At::LdrW, kT2, e, tableLayout().seq - 32);
            a.raw(0x11000400u | unsigned(w) << 5 | unsigned(kT3));  // add w17, w, #1
            cmpW(kT2, kT3);
            a.rawCond(NE, other);
            a.bind(end);
            movX(outG(v), kT3);
            later.push_back([this, w, &none, &other, &end] {
                a.bind(none);
                a.raw(0x2A0003E0u | unsigned(w) << 16 | unsigned(kT3));  // mov w17, w
                a.rawBranch(end);
                a.bind(other);
                movX(kT3, kT2);
                a.rawBranch(end);
            });
            break;
        }
        case NOp::HasOwn: hasOwn(v); break;
        case NOp::CkGenIter:
            movX(kT0, gpr(n.in[0], kT0));
            stub(graphStubs().gen);
            a.rawZero(false, false, kT3, out(v));
            return;
        case NOp::LdDict: dictOf(v); break;
        case NOp::LdShape: ld(At::LdrW, outG(v), gpr(n.in[0], kT0), 0); break;
        case NOp::CkListed:
            a.raw(0x12000000u | unsigned(kShapeIndexBits - 1) << 10 | unsigned(gpr(n.in[0], kT0)) << 5 | unsigned(kT3));  // and w17, w, #kShapeIndexMask
            a.rawImm(kT2, reinterpret_cast<std::uint64_t>(B.vm_.shapeTable()));
            a.raw(0xF8607800u | unsigned(kT3) << 16 | unsigned(kT2) << 5 | unsigned(kT3));  // ldr x17, [x16, x17, lsl #3]
            ld(At::LdrB, kT3, kT3, std::int32_t(offsetof(Shape, marks)));
            a.rawImm(kT2, Shape::kListed);
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(EQ, out(v));
            return;
        case NOp::CkChain:
            a.rawImm(kT3, n.imm);
            a.raw(0x8B204000u | unsigned(gpr(n.in[0], kT0)) << 16 | unsigned(kT3) << 5 | unsigned(kT3));  // add x17, x17, w, uxtw
            cmpX(gpr(n.in[1], kT1), kT3);
            cond(NE, out(v));
            return;
        case NOp::LdNth: loadNth(v); break;
        case NOp::LdInt: loadInt(v); break;
        case NOp::StInt: storeInt(v); return;
        case NOp::CallC: case NOp::PureC: case NOp::LdC: callC(v); break;
        case NOp::CallN: callN(v); break;
        case NOp::FnUid: functionUid(v); break;
        case NOp::PxPart: proxyPartOf(v); break;
        case NOp::PxOpen: proxyOpen(v); return;
        case NOp::PutElem: putElem(v); return;
        case NOp::Generic: generic(v); return;
        case NOp::CallJs: callJs(v); break;
        default:
            why = kOps[std::size_t(n.op)].name;
            return;
        }
        done(v);
    }
    /// A constant that is no cell.
    bool plain(Id v) const { return nd(v).op == NOp::KTag && !JSValue::raw(nd(v).imm).isCell(); }
    int value(Id v, int tmp) { return gpr(v, tmp); }
    /// The native state (`Rare::ext`) of the object `o`, which has one.
    void viewState(int d, int o)
    {
        ld(At::LdrX, d, o, kObjSlots);
        ld(At::LdrX, d, d, -16);
        ld(At::LdrX, d, d, kRareExt);
    }
    /// The bytes of `r` in the order a DataView's read or write asks for.
    void viewOrder(int r, int size, const Node& n)
    {
        if (size == 1 || n.cond == 1)
            return;
        const std::uint32_t rev = size == 2 ? 0x5AC00400u : size == 4 ? 0x5AC00800u : 0xDAC00C00u;
        a.raw(rev | unsigned(r) << 5 | unsigned(kT3));
        if (n.cond == 2) {
            movX(r, kT3);
            return;
        }
        // (True and false differ in the lowest bit.)
        const int l = gpr(n.in[3], kT0);
        a.raw(0xF2400000u | unsigned(l) << 5 | kZ);  // tst l, 1
        a.raw(0x9A800000u | unsigned(kT3) << 16 | std::uint32_t(graph::NE) << 12 | unsigned(r) << 5 | unsigned(r));  // csel r, r, x17, ne
    }
    void elem(At w, int t, const Node& n)
    {
        const int base = gpr(n.in[0], kT0);
        if (n.flag & graph::kFImm) {
            a.rawMem(w, t, base, std::int32_t(std::uint32_t(n.imm) << A64::sizeOf(w)));
            return;
        }
        const Node& x = nd(n.in[1]);
        if (x.op == NOp::KI32 && std::uint32_t(x.imm) < 4096) {
            a.rawMem(w, t, base, std::int32_t(std::uint32_t(x.imm)) << A64::sizeOf(w));
            return;
        }
        a.rawMemAt(w, t, base, gpr(n.in[1], kT3));
    }
    /// Every register but those a C function keeps, to the stack or back from it (48 words).
    void saveCaller(bool out)
    {
        int k = 0;
#if defined(__x86_64__)
        constexpr std::uint64_t all = kFree | std::uint64_t(15) << kT0;
#else
        constexpr std::uint64_t all = 0x7FFF00FF0007FFFFull;
#endif
        for (int r = 0; r < 63; ++r)
            if (all >> r & 1)
                a.rawMem(r >= 32 ? out ? At::StrD : At::LdrD : out ? At::StrX : At::LdrX, r & 31, kSp, 8 * k++);
    }

    void writeBarrier(int owner)
    {
        Label& cold = labels.emplace_back();
        Label& back = labels.emplace_back();
        ld(At::LdrB, kT3, owner, kHdrGc);
        std::uint32_t f = 0;
        A64::rawLogical(kLoggedGc, false, &f);
        a.raw(0x72000000u | f | unsigned(kT3) << 5 | 31u);
        cond(graph::EQ, cold);
        a.bind(back);
        later.push_back([this, owner, f, &cold, &back] {
            Label full;
            a.bind(cold);
            ld(At::LdrB, kT3, owner, kHdrGc);
            a.raw(0x32000000u | f | unsigned(kT3) << 5 | unsigned(kT3));
            ld(At::StrB, kT3, owner, kHdrGc);
            ld(At::LdrX, kT3, kVm, std::int32_t(offsetof(VM, remBump)));
            ld(At::LdrX, kT2, kVm, std::int32_t(offsetof(VM, remEnd)));
            cmpX(kT3, kT2);
            cond(graph::HS, full);
            ld(At::StrX, owner, kT3, 0);
            a.rawAdd(kT3, kT3, 8);
            ld(At::StrX, kT3, kVm, std::int32_t(offsetof(VM, remBump)));
            a.rawBranch(back);
            a.bind(full);
            ld(At::StrX, owner, kVm, std::int32_t(offsetof(VM, loggedCell)));
            a.reserveStack(8 * 48);
            saveCaller(true);
            a.callBoxMoved(stubs().logCell);
            saveCaller(false);
            a.aluI(0, RSP, 8 * 48);
            a.rawBranch(back);
        });
    }

    // ---- tests ----
    // A test ends in the flags, or has gone to `yes` or `no`: the condition under which it holds here (`kAlways`: it does).
    // Both labels live as long as the code does.
    static constexpr int kAlways = 14;
    int test(Id v, Label& yes, Label& no)
    {
        using namespace graph;
        const Node& n = nd(v);
        const NOp op = testOf(n.op) != NOp::Dead ? testOf(n.op) : n.op;
        const int x = gpr(n.in[0], kT0);
        const std::uint16_t t = nd(n.in[0]).type;
        switch (op) {
        case NOp::Nullish: {
            std::uint32_t f = 0;
            A64::rawLogical(~std::uint64_t(8), true, &f);
            a.raw(0x92000000u | f | unsigned(x) << 5 | unsigned(kT3));
            a.raw(0xF1000000u | unsigned(kNull) << 10 | unsigned(kT3) << 5 | kZ);
            return EQ;
        }
        case NOp::Truth: return truth(x, std::uint16_t(n.aux), yes, no);
        case NOp::IsType: checkType(x, std::uint16_t(n.aux), t && !(t & ~ty::Cell), no); return kAlways;
        case NOp::IsTypeOf: return isTypeOf(x, n.aux, yes, no);
        case NOp::IsTest:
            movX(8, x);
            if (n.aux == 0) {
                Label& there = labels.emplace_back();
                a.rawBranch(there);
                last.push_back([this, bc = n.bc, &there, &yes, &no] {
                    a.bind(there);
                    B.getterTest(RAX, bc, no);
                    a.rawBranch(yes);
                });
            } else if (n.aux == 1)
                B.scriptFnTest(RAX, no);
            else if (n.aux == 3)
                B.plainIterTest(RAX, no);
            else
                B.argsListTest(RAX, std::uint32_t(n.imm), no);
            return kAlways;
        case NOp::IsFn:
            if (t != ty::Obj)
                checkType(x, ty::Cell, t && !(t & ~ty::Cell), no);
            checkFn(x, n.imm, no);
            return kAlways;
        case NOp::IsShape: return oneOf(x, G.sets[n.aux], yes);
        case NOp::InstOf: return instOf(v, x, no);
        case NOp::IsGen: {  // (`Baseline::generatorTest`)
            const GenLayout& L = genLayout();
            const std::int32_t at = std::int32_t(JSObject::kHeaderBytes);
            a.rawImm(kT2, seen.generatorNext);
            cmpX(value(n.in[1], kT1), kT2);
            cond(NE, no);
            if (t != ty::Obj)
                checkType(x, ty::Cell, t && !(t & ~ty::Cell), no);
            ld(At::LdrB, kT3, x, kHdrCls);
            cmpWI(kT3, std::int32_t(ObjClass::Generator));
            cond(NE, no);
            ld(At::LdrB, kT3, x, kHdrFlags);
            a.rawImm(kT2, cellflags::kHasRare);
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(NE, no);
            ld(At::LdrB, kT3, x, at + L.state);
            cmpWI(kT3, L.suspended);  // (or not started)
            cond(HI, no);
            ld(At::LdrX, kT3, x, at + L.resumeCode);
            ld(At::LdrX, kT3, kT3, kCbUid);
            a.rawImm(kT2, n.imm);
            cmpX(kT3, kT2);
            return EQ;
        }
        default: return equal(v, op == NOp::LooseEq, x, yes, no);
        }
    }
    /// Whether the shape of the cell in `x` is one of `set`: off to `yes`, or the condition left.
    int oneOf(int x, const graph::List<std::uint32_t>& set, Label& yes)
    {
        ld(At::LdrW, kT1, x, 0);
        for (std::size_t k = 0; k < set.size(); ++k) {
            if (k)
                cond(graph::EQ, yes);
            a.rawImm(kT2, set[k]);
            cmpW(kT1, kT2);
        }
        return graph::EQ;
    }
    /// A test whose answer is wanted as a value: 1 or 0.
    void testValue(Id v)
    {
        Label& yes = labels.emplace_back();
        Label& no = labels.emplace_back();
        Label& end = labels.emplace_back();
        const int c = test(v, yes, no), d = outG(v);
        if (c == kAlways)
            a.rawImm(d, 1);
        else
            cset(d, c);
        a.bind(end);
        later.push_back([this, d, &yes, &no, &end] {
            a.bind(yes);
            a.rawImm(d, 1);
            a.rawBranch(end);
            a.bind(no);
            a.rawImm(d, 0);
            a.rawBranch(end);
        });
    }
    /// Whether `x` counts as true. `t`: what it may be (0: anything).
    int truth(int x, std::uint16_t t, Label& yes, Label& no)
    {
        using namespace graph;
        t = t ? std::uint16_t(t & ~(ty::Hole | ty::Uninit)) : std::uint16_t(ty::Any);
        // (A hole or a variable not set too: it may be asked before the check that finds one, and is no address.)
        static_assert(kNull < kUninit && kFalse < kUninit && kTrue < kUninit && kUndefined < kUninit && kHole < kUninit, "false or no address up to there");
        const bool big = (t & (ty::Num | ty::Str | ty::Big)) != 0;
        if (!(t & ~ty::Num)) {
            Label& dbl = labels.emplace_back();
            cmpX(x, kTag);
            cond(LO, dbl);
            cmpWI(x, 0);
            later.push_back([this, x, &dbl, &yes, &no] {
                a.bind(dbl);
                truthOfDouble(x, yes, no);
            });
            return NE;
        }
        cmpXI(x, kUninit);
        if (!big && !(t & ty::Bool))
            return HI;
        if (!big) {
            cond(HI, yes);
        } else {
            Label& more = labels.emplace_back();
            cond(HI, more);
            later.push_back([this, x, t, &more, &yes, &no] {
                Label number, str;
                a.bind(more);
                if (t & ty::Num) {
                    cmpX(x, kOff);
                    cond(HS, number);
                }
                testStringTag(a, kT3, x);
                cond(NE, str);
                std::uint32_t f = 0;
                A64::rawLogical(0x80, false, &f);
                a.raw(0x72000000u | f | unsigned(kT3) << 5 | kZ);
                cond(NE, yes);
                ld(At::LdrB, kT3, x, kGcKind);
                cmpWI(kT3, int(detail::CellKind::BigInt));
                cond(NE, yes);
                ld(At::LdrW, kT3, x, kBigCount);
                a.rawZero(false, false, kT3, no);
                a.rawBranch(yes);
                a.bind(str);
                ld(At::LdrW, kT3, x, kStrLength);
                a.rawZero(false, false, kT3, no);
                a.rawBranch(yes);
                a.bind(number);
                if (t & ty::Num) {
                    Label dbl;
                    cmpX(x, kTag);
                    cond(LO, dbl);
                    a.rawZero(false, false, x, no);
                    a.rawBranch(yes);
                    a.bind(dbl);
                    truthOfDouble(x, yes, no);
                }
            });
        }
        cmpXI(x, kTrue);
        return EQ;
    }
    void truthOfDouble(int x, Label& yes, Label& no)
    {
        rrr(0xCB000000u, kT3, x, kOff);
        fmovDX(kVT, kT3);
        a.raw(0x1E60C000u | unsigned(kVT) << 5 | kVT);  // fabs
        fcmp0(kVT);
        cond(graph::GT, yes);
        a.rawBranch(no);
    }
    /// `typeof v`: the VM's own string for it.
    void typeOfValue(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int x = gpr(n.in[0], kT0), d = outG(v);
        const auto name = [&](unsigned k) {
            a.rawImm(d, seen.typeNames[k]);  // (kept by the VM for its life)
        };
        Label end, notCell, notObject;
        name(3);
        cmpX(x, kOff);
        cond(HS, end);
        tstX(x, kNotCell);
        cond(NE, notCell);
        ld(At::LdrB, kT3, x, kHdrKind);
        cmpWI(kT3, kObjectKind);
        cond(NE, notObject);
        name(7);
        ld(At::LdrB, kT3, x, kHdrCls);
        cmpWI(kT3, int(ObjClass::Function));
        cond(EQ, end);
        name(1);
        a.rawBranch(end);
        a.bind(notObject);
        {
            testStringTag(a, kT3, x);
            name(4);
            cond(NE, end);
            const graph::List<int> r = kept(keptFor(v));
            movX(kT0, x);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            cCall(reinterpret_cast<std::uint64_t>(&graphTypeOf));
            cAnswer(r, room);
            movX(d, kT3);
            a.rawBranch(end);
        }
        a.bind(notCell);
        name(1);
        cmpXI(x, kNull);
        cond(EQ, end);
        name(2);
        std::uint32_t f = 0;
        A64::rawLogical(~std::uint64_t(1), true, &f);
        a.raw(0x92000000u | f | unsigned(x) << 5 | unsigned(kT3));
        cmpXI(kT3, kFalse);
        cond(EQ, end);
        name(0);
        a.bind(end);
    }
    static SCRIPT_JIT_ABI std::uint64_t graphTypeOf(VM* vm, std::uint64_t v) noexcept
    {
        return typeOf(*vm, JSValue::raw(v)).bits;
    }
    int isTypeOf(int x, std::uint32_t which, Label& yes, Label& no)
    {
        using namespace graph;
        std::uint32_t f = 0;
        switch (which) {
        case 0: cmpXI(x, kUndefined); return EQ;
        case 2:
            A64::rawLogical(~std::uint64_t(1), true, &f);
            a.raw(0x92000000u | f | unsigned(x) << 5 | unsigned(kT3));
            cmpXI(kT3, kFalse);
            return EQ;
        case 3: cmpX(x, kOff); return HS;
        case 4: checkType(x, ty::Str, false, no); return kAlways;
        default:
            if (which == 1) {
                cmpXI(x, kNull);
                cond(EQ, yes);
            }
            checkType(x, which == 1 ? ty::Obj : ty::Cell, false, no);
            ld(At::LdrB, kT3, x, kHdrCls);
            cmpWI(kT3, int(ObjClass::Function));
            return which == 1 ? NE : EQ;
        }
    }
    /// `Array.isArray(x)`: of a proxy the runtime says what its target is.
    void isArray(Id v)
    {
        using namespace graph;
        const int x = gpr(nd(v).in[0], kT0), d = outG(v);
        Label& end = labels.emplace_back();
        Label& other = labels.emplace_back();
        a.rawImm(d, 0);
        checkType(x, ty::Cell, false, end);
        ld(At::LdrB, kT3, x, kHdrCls);
        std::uint32_t f = 0;
        A64::rawLogical(kClassMask, false, &f);
        a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT3);
        cmpWI(kT3, int(ObjClass::Proxy));
        cond(EQ, other);
        cmpWI(kT3, int(ObjClass::SparseArray));
        cond(EQ, other);
        cmpWI(kT3, int(ObjClass::Array));
        cset(d, EQ);
        a.bind(end);
        const graph::List<int> r = kept(keptFor(v));
        later.push_back([this, x, d, r, &end, &other, &leave = out(v)] {
            a.bind(other);
            const std::int32_t room = save(r);
            movX(0, x);
            cCall(reinterpret_cast<std::uint64_t>(&graphIsArray));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, leave);
            cmpXI(kT3, std::int32_t(kTrue));
            cset(d, EQ);
            a.rawBranch(end);
        });
    }
    int equal(Id v, bool loose, int x, Label& yes, Label& no)
    {
        using namespace graph;
        const Node& n = nd(v);
        const bool imm = n.flag & kFImm;
        const Node* ky = !imm && nd(n.in[1]).op == NOp::KTag ? &nd(n.in[1]) : nullptr;
        const std::uint64_t bits = imm ? n.imm : ky ? ky->imm : 0;
        const bool known = imm || ky;
        const std::uint16_t ty2 = known ? typeOf(JSValue::raw(bits)) : nd(n.in[1]).type;
        const std::uint16_t both = nd(n.in[0]).type & ty2;
        int y = kT1;
        if (known)
            a.rawImm(kT1, bits);
        else
            y = gpr(n.in[1], kT1);
        cmpX(x, y);
        const bool nan = (nd(n.in[0]).type & ty::Dbl) && (ty2 & ty::Dbl);
        const bool numbers = (nd(n.in[0]).type & ty::Num) && (ty2 & ty::Num);
        const bool cells = !loose && (both & (ty::Str | ty::Big)) != 0;
        if (!loose && !numbers && !cells)
            return EQ;
        Label& same = labels.emplace_back();
        Label& differ = labels.emplace_back();
        Label* const bad = loose ? &out(v) : nullptr;
        cond(NE, differ);
        if (nan)
            a.rawBranch(same);
        const std::uint64_t live = loose ? keptFor(v) : A.across[place_];
        const Loc ol = A.out(v);
        later.push_back([this, x, y, nan, numbers, loose, bad, cells, live, ol, &same, &differ, &yes, &no] {
            if (nan) {
                // The same bits are equal, but for a double that is no number.
                a.bind(same);
                cmpX(x, kOff);
                cond(LO, yes);
                cmpX(x, kTag);
                cond(HS, yes);
                rrr(0xCB000000u, kT3, x, kOff);
                fmovDX(kVT, kT3);
                fcmp(kVT, kVT);
                cond(EQ, yes);
                a.rawBranch(no);
            }
            a.bind(differ);
            Label notNumbers;
            if (numbers) {
                Label xi, yi, xd, yd;
                cmpX(x, kOff);
                cond(LO, notNumbers);
                cmpX(y, kOff);
                cond(LO, loose ? notNumbers : no);
                // (Two int32s that differ in their bits differ.)
                rrr(0x8A000000u, kT3, x, y);
                cmpX(kT3, kTag);
                cond(HS, no);
                a.reserveStack(16);
                a.rawMem(At::StrD, 0, kSp, 0);
                cmpX(x, kTag);
                cond(HS, xi);
                rrr(0xCB000000u, kT3, x, kOff);
                fmovDX(kVT, kT3);
                a.rawBranch(xd);
                a.bind(xi);
                a.raw(0x1E620000u | unsigned(x) << 5 | kVT);
                a.bind(xd);
                cmpX(y, kTag);
                cond(HS, yi);
                rrr(0xCB000000u, kT3, y, kOff);
                fmovDX(0, kT3);
                a.rawBranch(yd);
                a.bind(yi);
                a.raw(0x1E620000u | unsigned(y) << 5 | 0u);
                a.bind(yd);
                fcmp(kVT, 0);
                a.rawMem(At::LdrD, 0, kSp, 0);
                a.rawDrop(16);
                cond(EQ, yes);
                a.rawBranch(no);
            }
            a.bind(notNumbers);
            if (loose)
                looseDiffer(x, y, *bad, yes, no);
            if (!cells && !loose) {
                a.rawBranch(no);
                return;
            }
            if (loose) {
                // True and false differ, and a symbol is itself. Two strings of different lengths, or both in the table of names:
                // they differ.
                Label call;
                rrr(0xAA000000u, kT3, x, y);
                cmpXI(kT3, kTrue);
                cond(EQ, no);
                tstX(kT3, kNotCell);
                cond(NE, call);
                // (A string has its kind nowhere: `String` for one.)
                for (const auto& [t, cell] : {std::pair<int, int>{kT3, x}, {kT2, y}}) {
                    Label text, have;
                    testStringTag(a, t, cell);
                    cond(NE, text);
                    ld(At::LdrB, t, cell, kGcKind);
                    a.rawBranch(have);
                    a.bind(text);
                    a.rawImm(t, std::uint64_t(detail::CellKind::String));
                    a.bind(have);
                }
                cmpWI(kT3, int(detail::CellKind::Symbol));
                cond(EQ, no);
                cmpWI(kT2, int(detail::CellKind::Symbol));
                cond(EQ, no);
                cmpWI(kT3, int(detail::CellKind::String));
                cond(NE, call);
                cmpWI(kT2, int(detail::CellKind::String));
                cond(NE, call);
                texts(x, y, yes, no);
                a.bind(call);
            }
            // Two cells, neither an object: their contents. (Any two primitives, for `==`.)
            if (!loose) {
                rrr(0xAA000000u, kT3, x, y);
                tstX(kT3, kNotCell);
                cond(NE, no);
                ld(At::LdrB, kT3, x, kHdrKind);
                std::uint32_t f = 0;
                A64::rawLogical(0x80, false, &f);
                a.raw(0x72000000u | f | unsigned(kT3) << 5 | kZ);
                cond(NE, no);
                ld(At::LdrB, kT3, y, kHdrKind);
                a.raw(0x72000000u | f | unsigned(kT3) << 5 | kZ);
                cond(NE, no);
                // Two strings of different lengths, or both in the table of names: they differ.
                Label call, text;
                testStringTag(a, kT3, x);
                // (Of other kinds only a BigInt has equals: a symbol is itself.)
                cond(NE, text);
                ld(At::LdrB, kT3, x, kGcKind);
                cmpWI(kT3, int(detail::CellKind::BigInt));
                cond(NE, no);
                a.rawBranch(call);
                a.bind(text);
                testStringTag(a, kT3, y);
                cond(EQ, no);
                texts(x, y, yes, no);
                a.bind(call);
            }
            const graph::List<int> r = kept(live & ~(ol >= 0 ? 1ull << ol : 0));
            const std::int32_t room = save(r);
            movX(kT0, x);
            movX(kT1, y);
            movX(0, kT0);
            movX(1, kT1);
            if (loose)
                movX(2, kVm);
            cCall(loose ? reinterpret_cast<std::uint64_t>(&graphLooseEquals) : reinterpret_cast<std::uint64_t>(&graphStrictEquals));
            movX(kT3, 8);
            restore(r, room);
            if (loose) {
                cmpXI(kT3, 2);
                cond(EQ, *bad);
            }
            a.rawZero(false, false, kT3, no);
            a.rawBranch(yes);
        });
        return kAlways;
    }
    /// On to `no` for two strings of different lengths, or both in the table of names.
    void textsDiffer(int x, int y, Label& no)
    {
        using namespace graph;
        ld(At::LdrW, kT3, x, kStrLength);
        ld(At::LdrW, kT2, y, kStrLength);
        cmpW(kT3, kT2);
        cond(NE, no);
        ld(At::LdrB, kT3, x, kStrInterned);
        ld(At::LdrB, kT2, y, kStrInterned);
        rrr(0x6A000000u, kZ, kT3, kT2);
        cond(NE, no);
    }
    /// On to `yes` or `no` for two strings that are not one cell, unless a call has to say it (`x` and `y` stay for it).
    void texts(int x, int y, Label& yes, Label& no)
    {
        textsDiffer(x, y, no);
        if (!graphStubs().texts)
            return;
        movX(kT0, x);
        movX(kT1, y);
        stub(graphStubs().texts);
        a.rawZero(false, true, kT3, no);
        cmpXI(kT3, 1);
        cond(graph::EQ, yes);
    }
    /// `x == y` of two that differ in their bits, not two numbers. Undefined and null, and two
    /// objects, are done here; an object and another primitive leaves; two primitives go on.
    void looseDiffer(int x, int y, Label& bad, Label& yes, Label& no)
    {
        using namespace graph;
        std::uint32_t f = 0;
        const auto nullish = [&](int r) {
            A64::rawLogical(~std::uint64_t(8), true, &f);
            a.raw(0x92000000u | f | unsigned(r) << 5 | unsigned(kT3));
            cmpXI(kT3, kNull);
        };
        Label xNot, xPrim, prims;
        nullish(x);
        cond(NE, xNot);
        nullish(y);
        cond(EQ, yes);
        a.rawBranch(no);
        a.bind(xNot);
        nullish(y);
        cond(EQ, no);
        const auto isObject = [&](int r, Label& other) {
            tstX(r, kNotCell);
            cond(NE, other);
            ld(At::LdrB, kT3, r, kHdrKind);
            A64::rawLogical(0x80, false, &f);
            a.raw(0x72000000u | f | unsigned(kT3) << 5 | kZ);
            cond(EQ, other);
        };
        isObject(x, xPrim);
        isObject(y, bad);
        a.rawBranch(no);
        a.bind(xPrim);
        isObject(y, prims);
        a.rawBranch(bad);
        a.bind(prims);
    }
    /// (2: a BigInt against a string, which may fail and makes a BigInt: not here.)
    static SCRIPT_JIT_ABI std::uint64_t graphLooseEquals(std::uint64_t x, std::uint64_t y, VM* vm) noexcept
    {
        const JSValue l = JSValue::raw(x), r = JSValue::raw(y);
        if ((isBigInt(l) && isString(r)) || (isString(l) && isBigInt(r)))
            return 2;
        bool ok = true;
        return looseEquals(*vm, l, r, &ok) ? 1 : 0;
    }
    static SCRIPT_JIT_ABI std::uint64_t graphStrictEquals(std::uint64_t x, std::uint64_t y) noexcept { return strictEquals(JSValue::raw(x), JSValue::raw(y)) ? 1 : 0; }
    /// `x ** k` for a whole `k` from 3 to 16: the products that `power` makes, which are exact for a whole `x` while they stay
    /// below 2^53. The rest (and a NaN) is a call.
    bool smallPower(Id v)
    {
        const Node& n = nd(v);
        if (n.op != graph::NOp::CallF2 || n.imm != reinterpret_cast<std::uint64_t>(&graphPower) || nd(n.in[1]).op != graph::NOp::KF64 || A.out(v) < 32)
            return false;
        const std::uint64_t bits = nd(n.in[1]).imm;
        double y;
        std::memcpy(&y, &bits, 8);
        if (!(y >= 3 && y <= 16) || y != int(y))
            return false;
        const graph::List<int> r = kept(A.across[place_] & ~(1ull << A.out(v)));
        const int d = outF(v), x = fpr(n.in[0], d);
        const auto mul = [&](int to, int a1, int b1) { a.raw(0x1E600800u | unsigned(b1) << 16 | unsigned(a1) << 5 | unsigned(to)); };
        Label& slow = labels.emplace_back();
        Label& end = labels.emplace_back();
        fmovXD(kT2, x);
        // `d` is the product so far, `kVT` the power of `x` for the next bit.
        bool some = int(y) & 1;
        int base = x;
        if (some)
            movD(d, x);
        for (unsigned k = unsigned(y) >> 1; k; k >>= 1) {
            mul(kVT, base, base);
            base = kVT;
            if (k & 1) {
                if (some)
                    mul(d, d, kVT);
                else
                    movD(d, kVT);
                some = true;
            }
        }
        fmovXD(kT3, d);
        a.raw(0xD374F800u | unsigned(kT3) << 5 | unsigned(kT3));  // ubfx x17, x17, #52, #11
        cmpWI(kT3, 1023 + 53);
        cond(graph::HS, slow);
        a.bind(end);
        later.push_back([this, r, d, bits, &slow, &end] {
            a.bind(slow);
            const std::int32_t room = save(r);
            fmovDX(0, kT2);
            constDbl(1, bits);
            a.rawImm(kT3, reinterpret_cast<std::uint64_t>(&graphPower));
            a.rawCallC(kT3);
            movD(d, 0);
            restore(r, room);
            a.rawBranch(end);
        });
        return true;
    }
    /// A C function: arguments in x0..., the result in x8 (and x0).
    void cCall(std::uint64_t f)
    {
        a.rawImm(kT3, f);
        a.callRuntimeAt(kT3);
    }
    /// `NextChar`: what `graphNextChar` says, which is called where the character is not among `smallStrings`.
    void nextChar(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const graph::List<int> r = kept(keptFor(v));
        const int s = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1), d = outG(v);
        Label& bad = out(v);
        Label& ended = labels.emplace_back();
        Label& outside = labels.emplace_back();
        Label& have = labels.emplace_back();
        Label& slow = labels.emplace_back();
        Label& done = labels.emplace_back();
        ld(At::LdrW, kT3, s, kStrLength);
        cmpW(i, kT3);
        cond(HS, ended);
        ld(At::LdrB, kT3, s, kStrBits);
        a.rawImm(kT2, StringCell::kOutOfLine);
        rrr(0x6A000000u, kZ, kT3, kT2);
        cond(NE, outside);
        a.rawAdd(kT2, s, kStrChars);
        a.rawMemAt(At::LdrH, kT3, kT2, i);
        a.bind(have);
        cmpWI(kT3, 255);
        cond(HI, slow);
        a.rawImm(kT2, reinterpret_cast<std::uint64_t>(&B.vm_.smallStrings[0]));
        a.rawMemAt(At::LdrX, d, kT2, kT3);
        a.raw(0xF1000000u | unsigned(kUndefined) << 10 | unsigned(d) << 5 | kZ);
        cond(EQ, slow);
        a.bind(done);
        later.push_back([this, r, s, i, d, past = n.cond ? kUndefined : kHole, &bad, &ended, &outside, &have, &slow, &done] {
            Label narrow;
            a.bind(ended);
            a.rawImm(d, past);
            a.rawBranch(done);
            a.bind(outside);
            a.rawImm(kT2, StringCell::kRope);
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(NE, slow);
            a.rawImm(kT2, StringCell::kLatin1);
            rrr(0x6A000000u, kZ, kT3, kT2);
            ld(At::LdrX, kT2, s, kStrChars);
            cond(NE, narrow);
            a.rawMemAt(At::LdrH, kT3, kT2, i);
            a.rawBranch(have);
            a.bind(narrow);
            a.rawMemAt(At::LdrB, kT3, kT2, i);
            a.rawBranch(have);
            a.bind(slow);
            movX(kT0, s);
            movX(kT1, i);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            movX(2, kT1);
            cCall(reinterpret_cast<std::uint64_t>(&graphNextChar));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, bad);
            movX(d, kT3);
            a.rawBranch(done);
        });
    }
    static SCRIPT_JIT_ABI std::uint64_t graphText(VM*, std::uint64_t s) noexcept
    {
        try {
            return reinterpret_cast<std::uint64_t>(asString(JSValue::raw(s))->text().data());
        } catch (...) {
            return 0;
        }
    }
    void loadText(Id v)
    {
        using namespace graph;
        const graph::List<int> r = kept(keptFor(v));
        const int s = gpr(nd(v).in[0], kT0), d = outG(v);
        Label& bad = out(v);
        Label& outside = labels.emplace_back();
        Label& done = labels.emplace_back();
        ld(At::LdrB, kT3, s, kStrBits);
        a.rawImm(kT2, StringCell::kOutOfLine);
        rrr(0x6A000000u, kZ, kT3, kT2);
        cond(NE, outside);
        a.rawAdd(d, s, kStrChars);
        a.bind(done);
        later.push_back([this, r, s, d, &bad, &outside, &done] {
            Label call;
            a.bind(outside);
            movX(kT0, s);
            a.rawImm(kT2, StringCell::kRope | StringCell::kLatin1);
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(NE, call);
            ld(At::LdrX, d, s, kStrChars);
            a.rawBranch(done);
            a.bind(call);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            cCall(reinterpret_cast<std::uint64_t>(&graphText));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, bad);
            movX(d, kT3);
            a.rawBranch(done);
        });
    }
    void loadChar(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int s = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1), d = outG(v);
        Label& bad = out(v);
        const graph::List<int> r = kept(keptFor(v));
        Label& outside = labels.emplace_back();
        Label& have = labels.emplace_back();
        Label& done = labels.emplace_back();
        ld(At::LdrW, kT3, s, kStrLength);
        cmpW(i, kT3);
        cond(HS, bad);
        ld(At::LdrB, kT3, s, kStrBits);
        a.rawImm(kT2, StringCell::kOutOfLine);
        rrr(0x6A000000u, kZ, kT3, kT2);
        cond(NE, outside);
        a.rawAdd(kT2, s, kStrChars);
        a.rawMemAt(At::LdrH, d, kT2, i);
        a.bind(have);
        if (n.aux) {
            // `codePointAt`: a first half with a second half after it is the code point of both.
            const auto less = [this](int to, int from, unsigned k) {  // (`k` below 0x10000)
                a.raw(0x51400000u | (k >> 12) << 10 | unsigned(from) << 5 | unsigned(to));
                a.raw(0x51000000u | (k & 0xFFF) << 10 | unsigned(to) << 5 | unsigned(to));
            };
            const auto below1024 = [this](int unit) { a.raw(0x7100001Fu | 0x400u << 10 | unsigned(unit) << 5); };
            Label& first = labels.emplace_back();
            less(kT3, d, base::kFirstSurrogate);
            below1024(kT3);
            cond(LO, first);
            later.push_back([this, s, i, d, less, below1024, &first, &done] {
                Label inside, chars;
                a.bind(first);
                a.raw(0x11000400u | unsigned(i) << 5 | kT3);
                ld(At::LdrW, kT2, s, kStrLength);
                cmpW(kT3, kT2);
                cond(HS, done);
                ld(At::LdrB, kT2, s, kStrBits);
                a.rawImm(kT3, StringCell::kOutOfLine);
                rrr(0x6A000000u, kZ, kT2, kT3);
                cond(EQ, inside);
                ld(At::LdrX, kT2, s, kStrChars);
                a.rawBranch(chars);
                a.bind(inside);
                a.rawAdd(kT2, s, kStrChars);
                a.bind(chars);
                a.raw(0x11000400u | unsigned(i) << 5 | kT3);
                a.rawMemAt(At::LdrH, kT2, kT2, kT3);
                less(kT2, kT2, base::kFirstLowSurrogate);
                below1024(kT2);
                cond(HS, done);
                a.raw(0x0B000000u | unsigned(d) << 16 | 10u << 10 | unsigned(kT2) << 5 | unsigned(d));  // second + first << 10
                a.rawImm(kT3, std::uint32_t(0x10000 - (base::kFirstSurrogate << 10)));
                rrr(0x0B000000u, d, d, kT3);
                a.rawBranch(done);
            });
        }
        a.bind(done);
        later.push_back([this, r, s, i, d, pair = n.aux, &bad, &outside, &have, &done] {
            Label narrow, pieces;
            a.bind(outside);
            a.rawImm(kT2, StringCell::kRope);
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(NE, pieces);
            a.rawImm(kT2, StringCell::kLatin1);
            rrr(0x6A000000u, kZ, kT3, kT2);
            ld(At::LdrX, kT2, s, kStrChars);
            cond(NE, narrow);
            a.rawMemAt(At::LdrH, d, kT2, i);
            a.rawBranch(have);
            a.bind(narrow);
            a.rawMemAt(At::LdrB, d, kT2, i);
            a.rawBranch(have);
            // A text still in pieces is joined, once.
            a.bind(pieces);
            movX(kT0, s);
            movX(kT1, i);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            movX(2, kT1);
            a.rawImm(3, pair);
            cCall(reinterpret_cast<std::uint64_t>(&graphCharCode));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, bad);
            a.raw(0x51000400u | unsigned(kT3) << 5 | unsigned(d));  // sub d, answer, 1
            a.rawBranch(done);
        });
    }
    void hasText(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int s = gpr(n.in[0], kT0);
        const bool ends = n.aux & 1;
        const std::int32_t k = std::int32_t(n.aux >> 1);
        const std::uint64_t bytes = n.imm;
        Label& bad = out(v);
        Label& outside = labels.emplace_back();
        Label& wide = labels.emplace_back();
        Label& end = labels.emplace_back();
        const auto test = [this](int r, unsigned bit) {
            a.rawImm(kT1, bit);
            rrr(0x6A000000u, kZ, r, kT1);
        };
        // The bytes at kT2 against `want`, 8, 4, 2 and 1 at a time: the flags say whether all are the same.
        const auto compare = [this, &end](std::int32_t at, const void* want, std::int32_t left) {
            const auto* p = static_cast<const std::uint8_t*>(want);
            while (left > 0) {
                const std::int32_t size = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
                std::uint64_t x = 0;
                std::memcpy(&x, p, std::size_t(size));
                ld(size == 8 ? At::LdrX : size == 4 ? At::LdrW : size == 2 ? At::LdrH : At::LdrB, kT1, kT2, at);
                if (size == 8)
                    cmpXI(kT1, x);
                else
                    cmpWI(kT1, std::int32_t(std::uint32_t(x)));
                at += size, p += size, left -= size;
                if (left)
                    cond(NE, end);
            }
        };
        ld(At::LdrW, kT3, s, kStrLength);
        cmpWI(kT3, k);
        cond(LO, end);
        ld(At::LdrB, kT2, s, kStrBits);
        test(kT2, StringCell::kOutOfLine);
        cond(NE, outside);
        a.rawAdd(kT2, s, kStrChars);
        a.bind(wide);
        if (ends)
            rrr(0x8B000000u | 1u << 10, kT2, kT2, kT3);  // (+ length * 2)
        std::uint16_t units[8];
        for (std::int32_t u = 0; u < k; ++u)
            units[u] = std::uint16_t(bytes >> (8 * u) & 255);
        compare(ends ? -2 * k : 0, units, 2 * k);
        a.bind(end);
        a.rawCompared();
        cset(outG(v), EQ);
        later.push_back([this, s, k, ends, bytes, test, compare, &bad, &outside, &wide, &end] {
            a.bind(outside);
            test(kT2, StringCell::kRope);
            cond(NE, bad);  // (the instruction run once more joins it)
            test(kT2, StringCell::kLatin1);
            ld(At::LdrX, kT2, s, kStrChars);
            cond(EQ, wide);
            if (ends)
                rrr(0x8B000000u, kT2, kT2, kT3);
            compare(ends ? -k : 0, &bytes, k);
            a.rawBranch(end);
        });
    }
    void loadPoly(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const graph::List<graph::GetEntry>& es = G.gets[n.aux];
        const int o = gpr(n.in[0], kT0), d = outG(v);
        const bool table = n.flag & kFTable;
        Label& bad = table ? labels.emplace_back() : out(v);
        Label& end = labels.emplace_back();
        if (table && (n.flag & kFMega)) {
            // The table alone, by a name (`imm`) or a key that is one of the program's names or symbols, or is in no table.
            Label& slow = labels.emplace_back();
            const int key = n.imm ? -1 : value(n.in[1], kT1);
            if (!n.imm && !(nd(n.in[1]).type & ty::Cell))
                a.rawBranch(slow);
            else if (n.cond == kAnyValue || n.cond == kLengths)
                readTable(v, d, readFrom(n.cond == kLengths ? lengthOf(o, d, slow, end) : o, slow), key, slow, end);
            else
                readTable(v, d, o, key, slow, end);
            a.bind(end);
            askTable(v, d, o, key, slow, end);
            return;
        }
        ld(At::LdrW, kT1, o, 0);
        for (std::size_t k = 0; k < es.size(); ++k) {
            const graph::GetEntry& e = es[k];
            const bool lastOne = k + 1 == es.size();
            Label next;
            if (!lastOne || !(n.flag & graph::kFAll)) {
                a.rawImm(kT2, e.shape);
                cmpW(kT1, kT2);
                cond(NE, lastOne ? bad : next);
            }
            if (e.valid) {
                a.rawImm(kT2, reinterpret_cast<std::uint64_t>(e.valid));
                ld(At::LdrW, kT3, kT2, kValidityValid);
                a.rawZero(false, false, kT3, bad);
            }
            if (e.constant) {
                a.rawImm(d, e.constant);
            } else {
                int base = o;
                if (e.holder) {
                    a.rawImm(kT2, e.holder);
                    base = kT2;
                }
                if (e.index < e.aux) {
                    ld(At::LdrX, d, base, kObjInline + std::int32_t(8 * e.index));
                } else {
                    ld(At::LdrX, kT2, base, kObjSlots);
                    ld(At::LdrX, d, kT2, std::int32_t(8 * (e.index - e.aux)));
                }
            }
            if (!lastOne)
                a.rawBranch(end);
            a.bind(next);
        }
        a.bind(end);
        if (!table)
            return;
        later.push_back([this, v, o, d, &bad, &end, &slow = labels.emplace_back()] {
            a.bind(bad);
            readTable(v, d, o, -1, slow, end);
            a.rawBranch(end);
        });
        askTable(v, d, o, -1, labels.back(), end);
    }
    /// The `length` of `o` into `d`, and on at `end`, for an array and a string; behind it for the rest.
    int lengthOf(int o, int d, Label& slow, Label& end)
    {
        using namespace graph;
        Label rest, array;
        tstX(o, kNotCell);
        cond(NE, rest);
        ld(At::LdrB, kT3, o, kHdrCls);
        std::uint32_t f = 0;
        A64::rawLogical(0x3F, false, &f);
        a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT2);
        cmpWI(kT2, int(ObjClass::Array));
        cond(EQ, array);
        checkType(o, ty::Str, true, rest);
        ld(At::LdrW, kT3, o, kStrLength);
        a.raw(0x8B204000u | unsigned(kT3) << 16 | unsigned(kTag) << 5 | unsigned(d));  // add x, tag, w, uxtw
        a.rawBranch(end);
        a.bind(array);
        ld(At::LdrW, kT3, o, kArrayLength);
        cmpWI(kT3, 0);
        cond(LT, slow);
        a.raw(0x8B204000u | unsigned(kT3) << 16 | unsigned(kTag) << 5 | unsigned(d));
        a.rawBranch(end);
        a.bind(rest);
        return o;
    }
    /// Into x15 the object that has the properties of `x`: itself, or what a number, a string and a truth value inherit from.
    int readFrom(int x, Label& slow)
    {
        using namespace graph;
        Label cell, have;
        tstX(x, kNotCell);
        cond(EQ, cell);
        a.rawImm(kT1, seen.protos[0]);
        cmpX(x, kOff);
        cond(HS, have);
        a.rawImm(kT1, seen.protos[1]);
        cmpXI(x, kTrue);
        cond(EQ, have);
        cmpXI(x, kFalse);
        cond(NE, slow);
        a.rawBranch(have);
        a.bind(cell);
        movX(kT1, x);
        checkType(x, ty::Str, true, have);
        a.rawImm(kT1, seen.protos[2]);
        a.bind(have);
        return kT1;
    }
    /// What `o` reads by the megamorphic table under the name of `v`, or under the key in `key`: into `d`, or on to `slow`. It
    /// goes on behind for what is in a slot in place, and at `end` for the rest.
    void readTable(Id v, int d, int o, int key, Label& slow, Label& end)
    {
        using namespace graph;
#if defined(__x86_64__)
        // (The place of the result is not that of `o` or `key`.)
        const auto spare = [&](int r) { return r != o && r != key; };
        const int kT4 = d != kT3 && spare(d) ? d : spare(kT0) ? kT0 : kT1;
        if (!spare(kT4))
            why = "no register for the megamorphic table";
#else
        constexpr int kT4 = 27;  // (it has something only during a `tableCall`)
#endif
        const Node& n = nd(v);
        const auto shifted = [&](std::uint32_t op, int to, int x, int y, unsigned by) { rrr(op | by << 10, to, x, y); };
        static_assert(offsetof(VM, megaRead) < 32760, "one load finds the table");
        ld(At::LdrW, kT2, o, 0);
        if (key < 0) {
            const std::uint64_t tag = VM::megaTag(0, reinterpret_cast<const void*>(n.imm));
            a.raw(0xF2C00000u | std::uint32_t(tag >> 32 & 0xFFFF) << 5 | kT2);  // movk x16, #..., lsl #32
            a.raw(0xF2E00000u | std::uint32_t(tag >> 48) << 5 | kT2);  // movk x16, #..., lsl #48
            a.rawAdd(kT3, kT2, std::int64_t(VM::megaKeyPart(reinterpret_cast<const void*>(n.imm))));
        } else {
            if (nd(n.in[1]).type & ~ty::Cell) {
                rrr(0xEA000000u, kZ, key, kNotCell);
                cond(NE, slow);
            }
            a.raw(0xD344FC00u | unsigned(key) << 5 | kT4);  // lsr x27, key, #4
            shifted(0x8B000000u, kT3, kT2, kT4, 0);  // (`VM::megaKeyPart`)
            shifted(0x8B000000u, kT3, kT3, kT4, 6);
            shifted(0x8B400000u, kT3, kT3, kT4, 32);
            shifted(0xAA000000u, kT2, kT2, kT4, 32);
        }
        ld(At::LdrX, kT4, kVm, std::int32_t(offsetof(VM, megaRead)));
        a.raw(0xD37C0000u | (VM::kMegaBits - 1) << 10 | unsigned(kT3) << 5 | kT3);  // ubfiz x17, x17, #4, #kMegaBits
        rrr(0x8B000000u, kT3, kT4, kT3);
        if (n.cond == kReflects || n.cond == kReflectsOr) {
            // (The getter of an entry answered for the object itself, not for the receiver.)
            ld(At::LdrX, kT4, kT3, 0);
            rrr(0xEB000000u, kZ, kT4, kT2);
            cond(NE, slow);
            ld(At::LdrX, kT4, kVm, std::int32_t(offsetof(VM, megaRead)));
            rrr(0xCB000000u, kT2, kT3, kT4);
            shifted(0x8B000000u, kT4, kT4, kT2, 2);
            a.rawAdd(kT4, kT4, kMegaEntries + kMegaGetter);
            ld(At::LdrW, kT4, kT4, 0);
            a.rawZero(true, false, kT4, slow);
            ld(At::LdrX, kT3, kT3, kMegaWhere);
        } else {
            a.raw(0xA9400000u | unsigned(kT3) << 10 | unsigned(kT3) << 5 | kT4);  // ldp x27, x17, [x17]
            rrr(0xEB000000u, kZ, kT4, kT2);
            cond(NE, slow);
        }
        a.raw(0xF1000000u | unsigned(MegaPlace::kInPlace) << 10 | unsigned(kT3) << 5 | kZ);  // cmp x17, #kInPlace
        Label& other = labels.emplace_back();
        cond(HI, other);
        a.raw(0xF8606800u | unsigned(kT3) << 16 | unsigned(o) << 5 | unsigned(d));  // ldr d, [o, x17]
        later.push_back([this, d, o, &other, &end] {
            Label out;
            a.bind(other);
            a.rawCompared();
            cond(LT, out);
            ld(At::LdrX, d, kT3, 0);
            a.rawBranch(end);
            a.bind(out);
            ld(At::LdrX, kT2, o, kObjSlots);
            rrr(0xCB000000u, kT3, kT2, kT3);
            ld(At::LdrX, d, kT3, -8);
            a.rawBranch(end);
        });
    }
    /// A read the table did not answer: the runtime's, which puts it there.
    void askTable(Id v, int d, int o, int key, Label& slow, Label& end)
    {
        const graph::List<int> r = kept(keptFor(v));
        Label& leave = out(v);
        later.push_back([this, d, r, o, key, name = nd(v).imm, how = nd(v).cond, &slow, &end, &leave] {
            a.bind(slow);
            const bool named = name == 0;
            movX(kT0, o);
            if (named)
                movX(kT1, key);
            else
                a.rawImm(kT1, name);
            const bool reflects = how == graph::kReflects || how == graph::kReflectsOr;
            if (named && (reflects || how == graph::kArrays)) {
                Label other;
                tableCall(graphStubs().named, other);
                movX(d, kT3);
                a.rawBranch(end);
                a.bind(other);
            }
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            movX(2, kT1);
            if (reflects)
                movX(3, 31);
            cCall(reflects ? reinterpret_cast<std::uint64_t>(&scriptVmReflect)
                  : how == graph::kAnyValue ? reinterpret_cast<std::uint64_t>(&graphReadValue)
                  : how == graph::kArrays ? reinterpret_cast<std::uint64_t>(&graphReadKeyed)
                  : how == graph::kLengths ? reinterpret_cast<std::uint64_t>(&scriptVmJitLength)
                  : named ? reinterpret_cast<std::uint64_t>(&graphReadNamed) : reinterpret_cast<std::uint64_t>(&graphReadAny));
            cAnswer(r, room);
            if (how == graph::kReflectsOr) {
                Label some;
                a.rawZero(true, true, kT3, some);
                a.rawImm(kT3, kHole);
                a.bind(some);
            } else {
                a.rawZero(false, true, kT3, leave);
            }
            movX(d, kT3);
            a.rawBranch(end);
        });
    }
    /// A routine of `graphStubs`, which answers in x17: `no` when that is 0.
    void tableCall(void* stub, Label& no)
    {
        if (!stub) {
            a.rawBranch(no);
            return;
        }
        a.rawImm(kT3, reinterpret_cast<std::uint64_t>(stub));
        a.rawCall(kT3);
        a.rawZero(false, true, kT3, no);
    }
    /// Under what the megamorphic table keeps what a `StPoly` does.
    static std::uint64_t putKey(const Node& n)
    {
        return n.flag & graph::kFRun ? reinterpret_cast<std::uint64_t>(reinterpret_cast<const graph::PutRun*>(n.imm)->key) : n.imm;
    }
    /// A store the table did not do (the object in x14, the key in x15, the value in x16): the runtime's, which puts it there.
    void putSlow(Id v, Label& slow, Label& end)
    {
        const graph::List<int> r = kept(keptFor(v));
        const Node& n = nd(v);
        Label& leave = out(v);
        later.push_back([this, r, byKey = !n.imm, run = n.flag & graph::kFRun ? n.imm : 0, &slow, &end, &leave] {
            a.bind(slow);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            movX(2, kT1);
            movX(3, kT2);
            if (run) {
                a.rawImm(2, run);
                cCall(reinterpret_cast<std::uint64_t>(&graphPutRun));
            } else {
                cCall(byKey ? reinterpret_cast<std::uint64_t>(&scriptVmJitKeyedPut) : reinterpret_cast<std::uint64_t>(&graphPutAny));
            }
            cAnswer(r, room);
            a.rawZero(false, false, kT3, leave);
            a.rawBranch(end);
        });
    }
    static SCRIPT_JIT_ABI std::uint64_t graphPutRun(VM* vm, std::uint64_t cell, const graph::PutRun* run, std::uint64_t v) noexcept
    {
        return isObject(JSValue::raw(cell)) && megaPutRun(*vm, asObject(JSValue::raw(cell)), run->key, run->names.data(), std::uint32_t(run->names.size()), run->first, JSValue::raw(v));
    }
    /// `cell.key = v` where that is a plain store: 0 with nothing done when it is not.
    static SCRIPT_JIT_ABI std::uint64_t graphPutAny(VM* vm, std::uint64_t cell, Key key, std::uint64_t v) noexcept
    {
        return isObject(JSValue::raw(cell)) && megaPut(*vm, asObject(JSValue::raw(cell)), key, JSValue::raw(v));
    }
    void lengthAny(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int o = gpr(n.in[0], kT0), d = outG(v);
        Label& bad = out(v);
        Label& other = labels.emplace_back();
        Label& end = labels.emplace_back();
        // An array of whatever kind, else a string.
        ld(At::LdrB, kT3, o, kHdrCls);
        std::uint32_t f = 0;
        A64::rawLogical(0x3F, false, &f);
        a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT2);
        cmpWI(kT2, int(ObjClass::Array));
        cond(NE, other);
        Label& array = labels.emplace_back();
        a.bind(array);
        ld(At::LdrW, d, o, kArrayLength);
        cmpWI(d, 0);
        cond(LT, bad);
        a.bind(end);
        later.push_back([this, o, d, shapes = std::array<std::uint32_t, 2>{n.aux, std::uint32_t(n.imm)}, &bad, &other, &array, &end] {
            Label typed;
            a.bind(other);
            cmpWI(kT2, int(ObjClass::Arguments));
            cond(EQ, array);
            checkType(o, ty::Str, true, shapes[0] ? typed : bad);
            ld(At::LdrW, d, o, kStrLength);
            a.rawBranch(end);
            if (shapes[0]) {
                // A typed array of a shape with no names, whose prototype has the `length` made.
                a.bind(typed);
                Label found;
                ld(At::LdrW, kT3, o, 0);
                for (std::uint32_t s : shapes) {
                    if (!s)
                        continue;
                    a.rawImm(kT2, s);
                    cmpW(kT3, kT2);
                    cond(EQ, found);
                }
                a.rawBranch(bad);
                a.bind(found);
                ld(At::LdrW, d, o, kTypedLength);
                cmpWI(d, 0);
                cond(LT, bad);
                a.rawBranch(end);
            }
        });
    }
    /// An element of a plain array, whatever its kind; undefined where it has none.
    /// The class of `o` in x17: on at `bad` unless a typed array of `kind` with an element `i`, whose place comes in x16.
    void typedPlace(int o, int i, int kind, Label& bad)
    {
        cmpWI(kT3, int(ObjClass::TypedArray));
        cond(graph::NE, bad);
        ld(At::LdrB, kT3, o, kTypedKind);
        cmpWI(kT3, kind);
        cond(graph::NE, bad);
        ld(At::LdrW, kT3, o, kTypedLength);
        cmpW(i, kT3);
        cond(graph::HS, bad);
        ld(At::LdrX, kT2, o, kTypedData);
    }
    void elemAny(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int o = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1), d = outG(v);
        Label& bad = out(v);
        Label& none = labels.emplace_back();
        Label& end = labels.emplace_back();
        const bool step = n.cond == 1 || n.cond == 2, asks = n.cond == 3;  // (an iterator's, which has an end; `i in a`)
        Label& past = step ? labels.emplace_back() : none;
        ld(At::LdrB, kT3, o, kHdrCls);
        const std::uint32_t kinds = n.aux;
        const bool doubles = kinds & elemprof::kNumArray, others = kinds & (elemprof::kArray | elemprof::kIntArray);
        Label& typed = kinds & ~(elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray) ? labels.emplace_back() : bad;
        Label dbl;
        if (others) {
            // (Of values, of int32s: one bit apart.)
            std::uint32_t f = 0;
            A64::rawLogical(0xBF, false, &f);
            if (f)
                a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT2);
            else {
                a.rawImm(kT2, 0xBF);
                rrr(0x0A000000u, kT2, kT3, kT2);
            }
            cmpWI(kT2, int(ObjClass::Array));
            cond(NE, doubles ? dbl : typed);
            ld(At::LdrW, kT3, o, kArrayLength);
            cmpW(i, kT3);
            cond(HS, past);
            ld(At::LdrX, kT2, o, kArrayElems);
            a.rawMemAt(At::LdrX, d, kT2, i);
            a.raw(0xF1000000u | unsigned(kHole) << 10 | unsigned(d) << 5 | kZ);
            cond(EQ, none);
            if (doubles)
                a.rawBranch(end);
        }
        if (&typed != &bad) {
            const graph::List<int> r = kept(keptFor(v));
            const GraphSeen::Site* const site = seen.at(n.bc);  // (none for a read made before its loop)
            const int kind = site ? site->typed : -1;
            later.push_back([this, o, i, d, r, kind, &typed, &bad, &end] {
                a.bind(typed);
                Label other;
                if (kind >= 0) {
                    typedPlace(o, i, kind, other);
                    switch (ElemKind(kind)) {
                    case ElemKind::Int8: a.rawMemAt(At::LdrSB, d, kT2, i); break;
                    case ElemKind::Uint8: case ElemKind::Uint8Clamped: a.rawMemAt(At::LdrB, d, kT2, i); break;
                    case ElemKind::Int16: a.rawMemAt(At::LdrSH, d, kT2, i); break;
                    case ElemKind::Uint16: a.rawMemAt(At::LdrH, d, kT2, i); break;
                    case ElemKind::Int32: case ElemKind::Uint32: a.rawMemAt(At::LdrW, d, kT2, i); break;
                    case ElemKind::Float64: a.rawMemAt(At::LdrD, kVT, kT2, i); break;
                    default:
                        a.rawMemAt(At::LdrS, kVT, kT2, i);
                        a.raw(0x1E22C000u | unsigned(kVT) << 5 | unsigned(kVT));
                    }
                    Label& fraction = labels.emplace_back();
                    if (ElemKind(kind) == ElemKind::Uint32) {
                        cmpWI(d, 0);
                        cond(LT, fraction);
                    }
                    if (kind < int(ElemKind::Float32)) {
                        rrr(0xAA000000u, d, d, kTag);
                        a.rawBranch(end);
                    }
                    if (ElemKind(kind) == ElemKind::Uint32) {
                        a.bind(fraction);
                        a.raw(0x1E630000u | unsigned(d) << 5 | unsigned(kVT));  // ucvtf d, w
                    }
                    if (kind >= int(ElemKind::Float32) || ElemKind(kind) == ElemKind::Uint32) {
                        boxF64(d, kVT, kind >= int(ElemKind::Float32));
                        a.rawBranch(end);
                    }
                    a.bind(other);
                    ld(At::LdrB, kT3, o, kHdrCls);
                }
                cmpWI(kT3, int(ObjClass::TypedArray));
                cond(NE, bad);
                const std::int32_t room = save(r);
                if (o != kT0)
                    movX(kT0, o);
                a.raw(0x2A0003E0u | unsigned(i) << 16 | 1u);
                movX(0, kT0);
                cCall(reinterpret_cast<std::uint64_t>(&graphTypedRead));
                cAnswer(r, room);
                a.rawZero(false, true, kT3, bad);
                movX(d, kT3);
                a.rawBranch(end);
            });
        }
        if (doubles) {
            a.bind(dbl);
            cmpWI(kT3, int(ObjClass::NumArray));
            cond(NE, typed);
            ld(At::LdrW, kT3, o, kArrayLength);
            cmpW(i, kT3);
            cond(HS, past);
            ld(At::LdrX, kT2, o, kArrayElems);
            a.rawMemAt(At::LdrX, d, kT2, i);
            a.rawImm(kT3, JSArray::kNumHole);
            cmpX(d, kT3);
            cond(EQ, none);
            rrr(0x8B000000u, d, d, kOff);
        }
        a.bind(end);
        const std::uint32_t bc = n.bc;
        if (step)
            later.push_back([this, d, mark = n.cond == 2 ? kUndefined : kHole, &past, &end] {
                a.bind(past);
                a.rawImm(d, mark);
                a.rawBranch(end);
            });
        const graph::List<int> r = kept(keptFor(v));
        later.push_back([this, o, i, d, bc, r, asks, &none, &end, &bad] {
            a.bind(none);
            Label& below = labels.emplace_back();
            cmpWI(i, 0);
            cond(LT, asks ? bad : below);
            holes(o, bc, bad);
            a.rawImm(d, asks ? kHole : kUndefined);
            a.rawBranch(end);
            if (asks)
                return;
            // A negative index names a property.
            a.bind(below);
            const std::int32_t room = save(r);
            if (o != kT0)
                movX(kT0, o);
            a.raw(0x2A0003E0u | unsigned(i) << 16 | 2u);
            movX(1, kT0);
            movX(0, kVm);
            cCall(reinterpret_cast<std::uint64_t>(&graphReadBelow));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, bad);
            movX(d, kT3);
            a.rawBranch(end);
        });
    }

    void newObj(Id v)
    {
        const Node& n = nd(v);
        const std::uint32_t shape = std::uint32_t(n.imm), aux = n.aux & 0xFF, stored = n.aux >> 8;
        Label& slow = labels.emplace_back();
        Label& made = labels.emplace_back();
        if (!B.allocObject(shape, std::uint8_t(aux), slow)) {
            why = "no object made in place";
            return;
        }
        a.bind(made);
        a.rawImm(kT3, kUndefined);
        for (std::uint32_t k = 0; k < aux; ++k)
            if (k >= 24 || !(stored >> k & 1))
                ld(At::StrX, kT3, 8, kObjInline + std::int32_t(8 * k));
        const int d = outG(v);
        coldWays(v, slow, [this, shape, aux](Label& bad) {
            movX(0, kVm);
            a.rawImm(1, shape);
            a.rawImm(2, aux);
            cCall(reinterpret_cast<std::uint64_t>(&scriptVmSsaNewObject));
            movX(kT3, 8);
            (void)bad;
        }, made, 8);
        movX(d, 8);
    }
    /// Out of line: the frame made whole, the registers kept, `call` (its answer in x17; 0: it failed), then to `back` with
    /// the answer in `result`.
    /// Out of line, from `entry`: the frame made whole and `fn` run for the node's instruction, whose register is left as it
    /// was; to `back` with what it wrote there in `d`.
    void coldHelper(Id v, Label& entry, std::uint64_t fn, Label& back, int d)
    {
        const std::uint64_t live = A.across[place_] & ~(1ull << d);
        const std::uint32_t place = place_, bc = nd(v).bc;
        later.push_back([this, v, live, place, bc, d, fn, &entry, &back] {
            a.bind(entry);
            const std::uint32_t was = place_;
            place_ = place;
            frameOf(v, true);
            place_ = was;
            const std::int32_t slot = 8 * code.code[bc].a;
            const graph::List<int> r = kept(live);
            const std::int32_t room = save(r);
            a.reserveStack(16);
            ld(At::LdrX, kT3, kRegs, slot);
            a.rawMem(At::StrX, kT3, kSp, 0);
            movX(0, kVm);
            a.rawImm(1, bc);
            cCall(fn);
            ld(At::LdrX, kT2, kRegs, slot);
            a.rawMem(At::LdrX, kT3, kSp, 0);
            ld(At::StrX, kT3, kRegs, slot);
            a.aluI(0, RSP, 16);
            movX(kT3, 8);
            movX(kT1, kT2);
            restore(r, room);
            cmpWI(kT3, 1);
            cond(graph::NE, B.exception(bc));
            movX(d, kT1);
            a.rawBranch(back);
        });
    }
    /// A variable's box, a function's cell, an array: made here, or by the runtime.
    void newBox(Id v)
    {
        const Node& n = nd(v);
        Label& slow = labels.emplace_back();
        Label& back = labels.emplace_back();
        CellHeader h{};
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Box));
        B.allocCellHere(sizeof(Box), h, slow, false);
        const int x = value(n.in[0], kT0);
        ld(At::StrX, x, 8, kBoxValue);
        const int d = outG(v);
        movX(d, 8);
        a.bind(back);
        // (By the value: the frame may not hold the box that a `CopyBox` reads.)
        Label& call = labels.emplace_back();
        later.push_back([this, x = n.in[0], place = place_, &slow, &call] {
            a.bind(slow);
            const std::uint32_t was = std::exchange(place_, place);
            movX(1, value(x, 1));
            place_ = was;
            a.rawBranch(call);
        });
        coldWays(v, call, [this](Label&) {
            movX(0, kVm);
            cCall(reinterpret_cast<std::uint64_t>(&graphBox));
            movX(kT3, 8);
        }, back, d);
    }
    void newArr(Id v)
    {
        const Node& n = nd(v);
        const Ins& in = code.code[n.bc];
        const ObjClass cls = ObjClass(n.aux);
        const bool sized = n.in[0] != kNo, literal = in.opcode() == Op::NewArray;
        Label& slow = labels.emplace_back();
        Label& back = labels.emplace_back();
        if (sized) {
            cmpWI(gpr(n.in[0], kT0), int(JSArray::kSmall));
            cond(graph::HI, slow);
        }
        const std::uint32_t site = cls == ObjClass::Arguments || (cls == ObjClass::Array && (!literal || n.imm >= JSArray::kSmall)) ? 0 : seen.at(n.bc)->array;
        const std::uint32_t shape = literal ? 0 : std::uint32_t(n.imm >> 32);  // (of a class of arrays)
        const bool zeros = n.cond == 1;  // (as many as it has elements, else holes)
        const bool pair = n.cond == 2;   // (two places, which are filled at once)
        const std::uint64_t hole = zeros ? JSValue::int32(0).bits : cls == ObjClass::NumArray ? JSArray::kNumHole : kHole;
        B.allocArray(slow, cls, site, pair ? 2 : sized || !literal ? JSArray::kSmall : std::uint32_t(n.imm), shape);
        if (sized) {
            a.rawImm(kT3, hole);
            for (std::uint32_t k = 0; k < JSArray::kSmall; ++k)
                ld(At::StrX, kT3, 8, std::int32_t(offsetof(JSArray, small) + 8 * k));
            ld(At::StrW, gpr(n.in[0], kT0), 8, kArrayLength);
            if (zeros)
                ld(At::StrW, gpr(n.in[0], kT0), 8, kArrayPacked);
        }
        Label& long_ = labels.emplace_back();
        if (sized) {
            Label& made = labels.emplace_back();
            a.bind(made);
            later.push_back([this, x = n.in[0], place = place_, cls, site, hole, zeros, shape = shape ? shape : seen.arrayShape, &slow, &long_, &made] {
                // More elements than that, still in the cell: its size is found here.
                static_assert(JSArray::bytesFor(JSArray::kMostSmall) == 512 && sizeof(JSArray) % 16 == 0, "a size class for each two elements");
                a.bind(slow);
                const std::uint32_t was = place_;
                place_ = place;
                const int w = gpr(x, kT0);
                Label more;
                cmpWI(w, int(JSArray::kSmall));
                cond(graph::LS, long_);
                cmpWI(w, int(JSArray::kMostSmall));
                cond(graph::HI, long_);
                TraceHeap& heap = *B.vm_.ctx.traced;
                char* const rooms = reinterpret_cast<char*>(heap.room(TraceHeap::Space::Cells, 1));
                const std::ptrdiff_t apart = reinterpret_cast<char*>(heap.room(TraceHeap::Space::Cells, 17)) - rooms;
                a.rawAdd(2, w, std::int64_t(JSArray::bytesFor(0) / 8 + 1));
                a.raw(0x53017C42u);  // lsr w2, w2, #1: the size, in 16 bytes
                a.rawImm(3, reinterpret_cast<std::uint64_t>(rooms - apart));
                a.raw(0x8B020063u | std::uint32_t(__builtin_ctzll(std::uint64_t(apart))) << 10);  // add x3, x3, x2, lsl
                ld(At::LdrX, 8, 3, std::int32_t(offsetof(TraceHeap::Room, bump)));
                ld(At::LdrX, kT3, 3, std::int32_t(offsetof(TraceHeap::Room, end)));
                cmpX(8, kT3);
                cond(graph::EQ, long_);
                a.raw(0x8B021101u);  // add x1, x8, x2, lsl #4
                ld(At::StrX, 1, 3, std::int32_t(offsetof(TraceHeap::Room, bump)));
                CellHeader h{};
                h.shape = shape;
                h.cls = std::uint8_t(cls);
                h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
                std::uint64_t word;
                std::memcpy(&word, &h, sizeof word);
                a.rawImm(kT3, word);
                ld(At::StrX, kT3, 8, 0);
                a.rawImm(kT3, std::uint64_t(kLoggedGc) << 32);
                ld(At::StrX, kT3, 8, 8);
                ld(At::StrX, kZ, 8, kObjSlots);
                a.rawAdd(3, 8, std::int64_t(offsetof(JSArray, small)));
                ld(At::StrX, 3, 8, kArrayElems);
                ld(At::StrW, w, 8, kArrayLength);
                ld(At::StrW, w, 8, kArrayCapacity);
                a.rawImm(kT3, std::uint64_t(site) << 32);
                ld(At::StrX, kT3, 8, kArrayPacked);
                if (zeros)
                    ld(At::StrW, w, 8, kArrayPacked);
                a.rawImm(kT3, hole);
                a.bind(more);
                a.raw(0xA8810000u | std::uint32_t(kT3) << 10 | 3u << 5 | std::uint32_t(kT3));  // stp, 16 bytes on
                cmpX(3, 1);
                cond(graph::LO, more);
                place_ = was;
                a.rawBranch(made);
            });
        }
        const int d = outG(v);
        movX(d, 8);
        a.bind(back);
        if (literal) {
            coldHelper(v, slow, reinterpret_cast<std::uint64_t>(&helperThunk<jitNewArray>), back, d);
            return;
        }
        Label& done = labels.emplace_back();
        coldWays(v, sized ? long_ : slow, [this, x = n.in[0], bc = n.bc, shape, zeros, pair](Label&) {
            if (pair) {
                movX(0, kVm);
                cCall(reinterpret_cast<std::uint64_t>(&graphPair));
                movX(kT3, 8);
                return;
            }
            if (zeros) {
                a.raw(0x2A0003E0u | unsigned(gpr(x, kT0)) << 16 | 1u);  // mov w1, w
                movX(0, kVm);
                cCall(reinterpret_cast<std::uint64_t>(&arrayOfZeros));
                movX(kT3, 8);
                return;
            }
            if (x != kNo)
                a.raw(0x2A0003E0u | unsigned(gpr(x, kT0)) << 16 | 1u);  // mov w1, w
            else
                a.rawImm(1, 0);
            Label fine;
            a.rawImm(kT2, JSArray::kMaxDenseGap);
            cmpW(1, kT2);
            cond(graph::LS, fine);
            a.rawImm(1, ~0ull);
            a.bind(fine);
            movX(0, kVm);
            a.rawImm(2, reinterpret_cast<std::uint64_t>(B.code_));
            a.rawImm(3, bc);
            a.rawImm(4, shape);
            cCall(reinterpret_cast<std::uint64_t>(&graphNewArray));
            movX(kT3, 8);
        }, done, d);
        a.bind(done);
    }
    static SCRIPT_JIT_ABI JSArray* graphPair(VM* vm) noexcept
    {
        try {
            return smallArray(*vm, 0, 2);  // (of the size that `newArr` takes: it fills that room)
        } catch (...) {
            return nullptr;
        }
    }
    static SCRIPT_JIT_ABI JSArray* graphNewArray(VM* vm, std::uint32_t n, CodeBlock* code, std::uint32_t index, std::uint32_t shape) noexcept
    {
        JSArray* const made = n == ~0u ? nullptr : scriptVmSsaNewArray(vm, n, code, index);
        if (made && shape)
            made->h.shape = shape;
        return made;
    }
    void newClos(Id v)
    {
        const Node& n = nd(v);
        const Ins& in = code.code[n.bc];
        const GraphSeen::Site& s = *seen.at(n.bc);
        const std::uint32_t count = s.upvals;
        Label& slow = labels.emplace_back();
        Label& back = labels.emplace_back();
        // (Read from the block's list: a whole block, or its copy with its calls in place, takes its place there.)
        const auto block = [&](int r) {
            Label lastOne, more, copy;
            a.rawImm(kT3, reinterpret_cast<std::uint64_t>(&code.children[in.b]));
            ld(At::LdrX, r, kT3, 0);
            a.bind(more);
            ld(At::LdrX, kT3, r, kCbMergedCopy);
            a.rawZero(true, true, kT3, copy);
            ld(At::LdrX, kT3, r, kCbSelfInlined);
            a.rawZero(false, true, kT3, lastOne);
            a.bind(copy);
            movX(r, kT3);
            a.jmp(more);
            a.bind(lastOne);
        };
        block(3);
        ld(At::LdrB, kT3, 3, kCbMade);
        cmpWI(kT3, 2);
        cond(graph::NE, slow);
        CellHeader h{};
        h.shape = seen.functionShape;
        h.cls = std::uint8_t(ObjClass::Function);
        h.own16 = std::uint16_t(count);
        h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
        B.allocCellHere(JSFunction::bytesFor(count), h, slow, false);
        ld(At::StrX, kZ, 8, kObjSlots);
        block(3);
        ld(At::StrX, 3, 8, kFnCode);
        a.rawImm(kT3, s.fnFlags | (std::uint64_t(s.fnRoot) << 32));
        ld(At::StrX, kT3, 8, kFnFlags);
        for (std::uint32_t k = 0; k < count; ++k) {
            const int x = value(G.lists[n.ext][k], kT0);
            ld(At::StrX, x, 8, std::int32_t(sizeof(JSFunction) + 8 * k));
        }
        const int d = outG(v);
        movX(d, 8);
        a.bind(back);
        if (!n.aux) {
            coldHelper(v, slow, reinterpret_cast<std::uint64_t>(&helperThunk<jitClosure>), back, d);
            return;
        }
        // (Not where the instruction is, `Pass::closures`: the frame may not hold the boxes.)
        Label& call = labels.emplace_back();
        later.push_back([this, list = n.ext, count, place = place_, &slow, &call] {
            a.bind(slow);
            const std::uint32_t was = std::exchange(place_, place);
            a.rawImm(3, reinterpret_cast<std::uint64_t>(&B.vm_.closureBoxes[0]));
            for (std::uint32_t k = 0; k < count; ++k)
                ld(At::StrX, value(G.lists[list][k], kT0), 3, std::int32_t(8 * k));
            place_ = was;
            a.rawBranch(call);
        });
        coldWays(v, call, [this, bc = n.bc](Label&) {
            movX(0, kVm);
            a.rawImm(1, reinterpret_cast<std::uint64_t>(B.code_));
            a.rawImm(2, bc);
            a.rawImm(3, reinterpret_cast<std::uint64_t>(&B.vm_.closureBoxes[0]));
            cCall(reinterpret_cast<std::uint64_t>(&graphClosure));
            movX(kT3, 8);
        }, back, d);
    }
    /// Element `aux` of a literal being made: nobody else has the array, which has room.
    void pushLit(Id v)
    {
        const Node& n = nd(v);
        Label& again = labels.emplace_back();
        a.bind(again);
        const int o = gpr(n.in[0], kT0), x = gpr(n.in[1], kT1);
        Label& bad = out(v);
        Label& full = labels.emplace_back();
        ld(At::LdrW, 1, o, kArrayLength);
        ld(At::LdrW, kT3, o, kArrayCapacity);
        cmpW(1, kT3);
        cond(graph::HS, full);
        packed(o, 1, x, nd(n.in[1]).type);
        ld(At::LdrX, 2, o, kArrayElems);
        a.rawMemAt(At::StrX, x, 2, 1);
        a.raw(0x11000400u | 1u << 5 | kT3);  // add kT3, w1, 1
        ld(At::StrW, kT3, o, kArrayLength);
        if (!nd(n.in[1]).type || (nd(n.in[1]).type & graph::ty::Cell))
            writeBarrier(o);
        const std::uint32_t place = place_;
        later.push_back([this, v, place, &again, &full, &bad] {
            a.bind(full);
            const std::uint32_t was = place_;
            place_ = place;
            moreRoom(v, again, bad);
            place_ = was;
        });
    }
    void stLit(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int o = gpr(n.in[0], kT0), x = value(n.in[1], kT2);
        const std::uint16_t t = nd(n.in[1]).type;
        const std::uint32_t k = n.aux;
        const int store = n.imm & 1 ? o : kT1;
        const std::int32_t first = n.imm & 1 ? std::int32_t(offsetof(JSArray, small)) : 0;
        if (!(n.imm & 1))
            ld(At::LdrX, kT1, o, kArrayElems);
        if (t & ty::Num && !(n.imm & 4)) {
            // So many numbers when all before are numbers.
            Label no;
            bool asked = false;
            const auto ask = [&](int r) {
                if (asked)
                    a.raw(0xFA402000u | unsigned(kOff) << 16 | unsigned(r) << 5);  // ccmp r, off, #0 (lower), hs
                else
                    cmpX(r, kOff);
                asked = true;
            };
            if (t & ~ty::Num)
                ask(x);
            for (int i = 2; i < 4; ++i)
                if (n.in[i] != kNo)
                    ask(gpr(n.in[i], kT3));
            for (std::uint32_t m = std::uint32_t(n.imm >> 32); m; m &= m - 1) {
                ld(At::LdrX, kT3, store, first + 8 * __builtin_ctz(m));
                ask(kT3);
            }
            if (asked)
                cond(LO, no);
            if (!(n.imm & 8)) {
                ld(At::LdrW, kT3, o, kArrayPacked);
                cmpWI(kT3, int(n.imm >> 16 & 0xFF));
                cond(NE, no);
            }
            a.rawImm(kT3, k + 1);
            ld(At::StrW, kT3, o, kArrayPacked);
            a.bind(no);
        }
        ld(At::StrX, x, store, first + std::int32_t(8 * k));
        if (!t || (t & ty::Cell))
            writeBarrier(o);
        if (n.imm & 2)
            return;
        a.rawImm(kT3, k + 1);
        ld(At::StrW, kT3, o, kArrayLength);
    }
    /// Whether the prototype in the low 48 bits of `imm` is on the chain of a value; its number (`VM::instanceNumber`) is above them.
    int instOf(Id v, int o, Label& no)
    {
        using namespace graph;
        const Node& n = nd(v);
        const std::uint16_t t = nd(n.in[0]).type;
        Label& bad = out(v);
        Label yes;
        const std::uint32_t number = std::uint32_t(n.imm >> 48);
        if (t != ty::Obj)
            checkType(o, ty::Obj, t && !(t & ~ty::Cell), no);
        if (n.aux) {
            ld(At::LdrW, kT3, o, 0);
            a.rawImm(kT2, n.aux);
            cmpW(kT3, kT2);
            cond(EQ, yes);
        }
        ld(At::LdrB, kT3, o, kHdrCls);
        cmpWI(kT3, int(ObjClass::Proxy));
        cond(EQ, bad);
        cmpWI(kT3, int(ObjClass::Function));
        cond(EQ, bad);
        const auto walkUp = [this, proto = n.imm << 16 >> 16](int from, Label& none) {
            std::uint32_t f = 0;
            Label walk;
            A64::rawLogical(kShapeIndexMask, false, &f);
            movX(kT1, from);  // (it may be in `kT0`)
            a.rawImm(kT2, reinterpret_cast<std::uint64_t>(B.vm_.shapeTable()));
            a.rawImm(kT0, proto);
            a.bind(walk);
            ld(At::LdrW, kT3, kT1, 0);
            a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT3);
            a.rawMemAt(At::LdrX, kT3, kT2, kT3);
            ld(At::LdrX, kT1, kT3, kShapeProto);
            a.rawZero(false, true, kT1, none);
            cmpX(kT1, kT0);
            cond(NE, walk);
        };
        if (!number) {
            walkUp(o, no);
            a.bind(yes);
            return kAlways;
        }
        // The answer for its shape, if it is known (`VM::instances`).
        const auto place = [this, number](int shape) {
            std::uint32_t f = 0;
            A64::rawLogical((1u << VM::kInstanceBits) - 1, false, &f);
            a.rawImm(kT2, reinterpret_cast<std::uint64_t>(B.vm_.instances));
            a.raw(0x11000000u | (number * 37 & 0xFFF) << 10 | unsigned(shape) << 5 | unsigned(kT1));  // add w15, shape, #n
            a.raw(0x12000000u | f | unsigned(kT1) << 5 | unsigned(kT1));
        };
        Label& ask = labels.emplace_back();
        Label& known = labels.emplace_back();
        ld(At::LdrW, kT3, o, 0);
        place(kT3);
        a.rawMemAt(At::LdrX, kT2, kT2, kT1);
        a.raw(0xF2C00000u | number << 5 | unsigned(kT3));  // movk x17, #number, lsl #32
        rrr(0xCA000000u, kT3, kT2, kT3);
        a.rawZero(false, true, kT3, no);
        rrr(0xAB000000u, kZ, kT3, kT3);  // (the top bit alone)
        cond(NE, ask);
        a.bind(yes);
        a.bind(known);
        later.push_back([this, o, number, walkUp, place, &ask, &known, &no] {
#if defined(__x86_64__)
            constexpr int kT4 = kT3;  // (kept on the stack while the prototypes are walked)
            const auto keep = [this] { a.push(R11); };
            const auto back = [this] { a.pop(R11); };
#else
            constexpr int kT4 = 27;
            const auto keep = [] {};
            const auto back = [] {};
#endif
            Label none;
            a.bind(ask);
            ld(At::LdrW, kT4, o, 0);
            a.raw(0xF2C00000u | number << 5 | unsigned(kT4));
            keep();
            walkUp(o, none);
            back();
            place(kT4);
            a.raw(0xB2410000u | unsigned(kT4) << 5 | unsigned(kT4));  // orr x27, x27, #1 << 63
            a.rawMemAt(At::StrX, kT4, kT2, kT1);
            a.rawBranch(known);
            a.bind(none);
            back();
            place(kT4);
            a.rawMemAt(At::StrX, kT4, kT2, kT1);
            a.rawBranch(no);
        });
        return kAlways;
    }
    template <class F>
    void coldWays(Id v, Label& entry, F call, Label& back, int result)
    {
        const std::uint64_t live = keptFor(v);
        const std::uint32_t place = place_;
        Label& bad = out(v);
        later.push_back([this, v, live, place, call, result, &entry, &back, &bad] {
            a.bind(entry);
            const std::uint32_t was = place_;
            place_ = place;
            frameOf(v);
            const graph::List<int> r = kept(live & ~(1ull << result));
            const std::int32_t room = moved_ = save(r);
            call(bad);
            moved_ = 0;
            restore(r, room);
            place_ = was;
            a.rawZero(false, true, kT3, bad);
            movX(result, kT3);
            a.rawBranch(back);
        });
    }
    /// The cells of a node's state in their places in the frame: a scan looks for them there.
    /// `reads`: also what the instruction reads, whatever it is.
    void frameOf(Id v, bool reads = false)
    {
        using namespace graph;
        const Node& n = nd(v);
        G.eachState(n, [&](std::uint16_t r, Id x) {
            if (r == graph::kSlotReg)
                return;
            const Node& k = nd(x);
            const Loc l = A.at(x, 4 * place_ + 1);
            if (k.rep != Rep::Tag || !(k.type & ty::Cell) || plain(x)) {
                const Ins& in = code.code[n.bc];
                const bool read = !code.handlers.empty() || (in.opcode() == Op::Call ? r >= in.b && r <= in.b + 1u + in.c : r == in.a || r == in.b || r == in.c);
                if (!reads || !read)
                    return;
                if (k.op == NOp::KI32 || k.op == NOp::KF64) {
                    double d;
                    std::memcpy(&d, &k.imm, 8);
                    a.rawImm(kT3, k.op == NOp::KF64 ? JSValue::boxNumber(d).bits
                                  : k.type == ty::Bool ? JSValue::boolean(k.imm != 0).bits : JSValue::int32(std::int32_t(std::uint32_t(k.imm))).bits);
                    ld(At::StrX, kT3, kRegs, 8 * r);
                    return;
                }
                if (graph::inFloats(k.rep)) {
                    int d = kVT;
                    if (l >= 32)
                        d = l - 32;
                    else
                        loadLoc(kVT, l, true);
                    Label fine;
                    fmovXD(kT3, d);
                    if (k.rep == Rep::Raw) {
                        a.rawBranch(fine);
                    } else {
                        fcmp(d, d);
                        cond(VC, fine);
                    }
                    a.rawImm(kT3, kCanonicalNaN);
                    a.bind(fine);
                    rrr(0x8B000000u, kT3, kT3, kOff);
                    ld(At::StrX, kT3, kRegs, 8 * r);
                    return;
                }
                if (k.rep == Rep::I32) {
                    int g = kT3;
                    if (l >= 0)
                        g = l;
                    else
                        loadLoc(kT3, l, false);
                    if (k.type == ty::Bool) {
                        a.raw(0x2A0003E0u | unsigned(g) << 16 | unsigned(kT3));
                        a.raw(0x91001800u | unsigned(kT3) << 5 | unsigned(kT3));  // add x17, x17, 6
                    } else {
                        a.raw(0x8B204000u | unsigned(g) << 16 | unsigned(kTag) << 5 | unsigned(kT3));
                    }
                    ld(At::StrX, kT3, kRegs, 8 * r);
                    return;
                }
            }
            if (l <= kFrameLoc && kFrameLoc - l == r)
                return;
            int g = kT3;
            if (isK(k.op))
                a.rawImm(kT3, k.imm);
            else if (l >= 0)
                g = l;
            else
                loadLoc(kT3, l, false);
            ld(At::StrX, g, kRegs, 8 * r);
        });
    }
    /// The array's count of numbers from its start on, for `x` stored at `i`.
    void packed(int o, int i, int x, std::uint16_t type)
    {
        using namespace graph;
        const bool num = type && !(type & ~ty::Num), other = !(type & ty::Num);
        Label isNum, end;
        ld(At::LdrW, kT3, o, kArrayPacked);
        if (!num && !other) {
            cmpX(x, kOff);
            cond(HS, isNum);
        }
        if (!num) {
            cmpW(i, kT3);
            cond(HS, end);
            ld(At::StrW, i, o, kArrayPacked);
            if (!other)
                a.rawBranch(end);
        }
        if (!other) {
            a.bind(isNum);
            cmpW(i, kT3);
            cond(NE, end);
            a.raw(0x11000400u | unsigned(kT3) << 5 | kT3);
            ld(At::StrW, kT3, o, kArrayPacked);
        }
        a.bind(end);
    }
    /// A store into a plain array of the class checked: over an element, into a hole or behind the last one here; the
    /// rest is the runtime's.
    /// Room for one more element in the array, full, that `v` stores behind the last of: then `v` from its start (`again`), or
    /// `cold`.
    static SCRIPT_JIT_ABI std::uint64_t graphMoreRoom(VM* vm, JSArray* to) noexcept
    {
        try {
            to->reserve(*vm, to->length + 1);
            return 1;
        } catch (...) {
            return 0;  // (the long way says so)
        }
    }
    /// Holes from the last element of the plain array to `index`, where the store that comes then is one behind the last. Nothing done and 0
    /// where that is for the long way.
    static SCRIPT_JIT_ABI std::uint64_t graphMakeHoles(VM* vm, JSArray* to, std::uint32_t index) noexcept
    {
        try {
            if (index <= to->length || index - to->length > JSArray::kMaxDenseGap || to->isProto() || to->cls() != ObjClass::Array ||
                (to->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || !vm->plainHoles(to))
                return 0;
            to->reserve(*vm, index + 1);
            to->resize(*vm, index);
            return 1;
        } catch (...) {
            return 0;
        }
    }
    void moreRoom(Id v, Label& again, Label& cold, bool holes = false)
    {
        const Node& n = nd(v);
        const int inputs = n.op == graph::NOp::PutElem ? 3 : 2;  // (then the token)
        std::uint64_t live = keptFor(v);
        for (int k = 0; k < 4; ++k)
            if (n.in[k] != kNo && (k < inputs || (n.op == graph::NOp::ArrCall && n.aux == 2 && k == 3)))
                if (const Loc l = A.in(n.in[k], place_); l >= 0)  // (a constant's too)
                    live |= 1ull << l;
        const int o = gpr(n.in[0], kT0);
        const graph::List<int> r = kept(live);
        const std::int32_t room = save(r);
        if (holes)
            movX(kT2, gpr(n.in[1], kT1));
        movX(1, o);
        if (holes)
            movX(2, kT2);
        movX(0, kVm);
        cCall(holes ? reinterpret_cast<std::uint64_t>(&graphMakeHoles) : reinterpret_cast<std::uint64_t>(&graphMoreRoom));
        cAnswer(r, room);
        a.rawZero(true, true, kT3, again);
        for (int k = 0; k < inputs; ++k)
            if (nd(n.in[k]).rep != graph::Rep::F64)
                (void)gpr(n.in[k], k == 0 ? kT0 : k == 1 ? kT1 : 1);  // (what was in no register of its own, as `putElem` has it)
        a.rawBranch(cold);
    }
    /// The number `x`, a double, at place `i` of the array of int32s `o`, over an element or right after the last where there is
    /// room, when it is whole. Goes on where it is not.
    void wholeNumber(int o, int i, int x, std::uint32_t bc, bool rests, Label& bad, Label& done)
    {
        using namespace graph;
        Label no, lastOne;
        cmpX(x, kTag);
        a.rawCond(HS, no);  // (an int32, which has no room)
        rrr(0xCB000000u, kT3, x, kOff);  // sub x17, x, offset of doubles
        fmovDX(kVT, kT3);
        a.raw(0x1E780000u | unsigned(kVT) << 5 | 2u);  // fcvtzs w2, d
        a.raw(0x1E620000u | 2u << 5 | unsigned(kVT));  // scvtf d, w2
        fmovXD(kT2, kVT);
        cmpX(kT2, kT3);
        a.rawCond(NE, no);                                                 // (-0 too)
        a.raw(0x8B204000u | 2u << 16 | unsigned(kTag) << 5 | 2u);  // add x2, x23, w2, uxtw
        ld(At::LdrW, kT3, o, kArrayLength);
        cmpW(i, kT3);
        a.rawCond(HS, lastOne);
        ld(At::LdrX, 3, o, kArrayElems);
        a.raw(0x8B204C00u | unsigned(i) << 16 | 3u << 5 | 3u);  // add x3, x3, w, uxtw 3
        ld(At::LdrX, kT3, 3, 0);
        cmpXI(kT3, kHole);
        a.rawCond(EQ, no);
        ld(At::StrX, 2, 3, 0);
        a.rawBranch(done);
        a.bind(lastOne);
        a.rawCompared();
        a.rawCond(NE, no);
        ld(At::LdrW, kT3, o, kArrayCapacity);
        cmpW(i, kT3);
        a.rawCond(HS, no);
        holes(o, bc, bad, rests);
        ld(At::LdrX, 3, o, kArrayElems);
        a.rawMemAt(At::StrX, 2, 3, i);
        a.raw(0x11000400u | unsigned(i) << 5 | kT3);  // add w17, w, 1
        ld(At::StrW, kT3, o, kArrayLength);
        a.rawBranch(done);
        a.bind(no);
    }
    void putElem(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const ObjClass cls = ObjClass(n.cond);
        Label& again = labels.emplace_back();
        a.bind(again);
        const int o = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1);
        const bool flt = nd(n.in[2]).rep == Rep::F64;
        const int x = flt ? kNowhere : gpr(n.in[2], 1);
        const int d = flt && !(n.flag & kFDirty) ? fpr(n.in[2]) : kVT;  // the double
        const std::uint16_t type = nd(n.in[2]).type;
        const bool values = cls == ObjClass::Array, dbl = cls == ObjClass::NumArray;
        const bool num = type && !(type & ~ty::Num);
        Label& bad = out(v);
        Label& cold = labels.emplace_back();
        Label& hole = labels.emplace_back();
        Label& append = labels.emplace_back();
        Label& done = labels.emplace_back();
        if (n.aux & 2) {
            // The site stores into arrays of other classes too: the runtime does those.
            Label& other = labels.emplace_back();
            ld(At::LdrB, kT3, o, kHdrCls);
            cmpWI(kT3, int(cls));
            cond(NE, other);
            const GraphSeen::Site* const site = seen.at(n.bc);  // (none for a read made before its loop)
            const int kind = site ? site->typed : -1;
            later.push_back([this, type, o, i, x, kind, &other, &cold, &bad, &done] {
                a.bind(other);
                if (kind >= 0 && ElemKind(kind) != ElemKind::Uint8Clamped && kind != int(ElemKind::Float32) && (type & (kind < int(ElemKind::Float32) ? ty::Int : ty::Num))) {
                    Label no;
                    typedPlace(o, i, kind, no);
                    if (ElemKind(kind) == ElemKind::Float64) {
                        const bool number = !(type & ~ty::Num);
                        unboxNum(kVT, x, type, number ? nullptr : &no);
                        a.rawMemAt(At::StrD, kVT, kT2, i);
                    } else {
                        if (type != ty::Int) {
                            cmpX(x, kTag);
                            cond(LO, no);
                        }
                        const int size = ElemKind(kind) == ElemKind::Int8 || ElemKind(kind) == ElemKind::Uint8 ? 0 : ElemKind(kind) == ElemKind::Int16 || ElemKind(kind) == ElemKind::Uint16 ? 1 : 2;
                        a.rawMemAt(size == 0 ? At::StrB : size == 1 ? At::StrH : At::StrW, x, kT2, i);
                    }
                    a.rawBranch(done);
                    a.bind(no);
                    ld(At::LdrB, kT3, o, kHdrCls);
                }
                std::uint32_t f = 0;
                A64::rawLogical(0x3F, false, &f);
                a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT2);
                cmpWI(kT2, int(ObjClass::Array));
                cond(EQ, cold);
                if (type && !(type & ~ty::Num)) {
                    cmpWI(kT3, int(ObjClass::TypedArray));
                    cond(EQ, cold);
                }
                a.rawBranch(bad);
            });
        }
        if (values) {
            std::uint32_t f = 0;
            ld(At::LdrB, kT3, o, kHdrFlags);
            a.rawImm(kT2, cellflags::kFrozen | cellflags::kNotExtensible);
            (void)f;
            rrr(0x6A000000u, kZ, kT3, kT2);
            cond(NE, bad);
        } else if (flt) {
            if (n.flag & kFDirty) {
                Label& nan = labels.emplace_back();
                Label& back = labels.emplace_back();
                movD(kVT, fpr(n.in[2]));
                fcmp(kVT, kVT);
                cond(VS, nan);
                a.bind(back);
                later.push_back([this, &nan, &back] {
                    a.bind(nan);
                    a.rawImm(kT3, kCanonicalNaN);
                    fmovDX(kVT, kT3);
                    a.rawBranch(back);
                });
            }
        } else if (dbl) {
            if (!(type & ty::Num)) {
                a.rawBranch(cold);
            } else {
                unboxNum(kVT, x, type, num ? nullptr : &cold);
                fcmp(kVT, kVT);
                cond(VS, cold);
            }
        } else if (type != ty::Int) {
            cmpX(x, kTag);
            cond(LO, cold);
        }
        const bool rests = n.flag & kFRest, appends = n.flag & kFAppends;
        const std::uint32_t bc = n.bc;
        Label& full = labels.emplace_back();
        Label& far = labels.emplace_back();
        // (The element's place in x2, and what was there in x3.)
        const auto inside = [this, o, i, x, d, dbl, values, num, type, &hole, &done] {
            ld(At::LdrX, 2, o, kArrayElems);
            a.raw(0x8B204C00u | unsigned(i) << 16 | 2u << 5 | 2u);  // add x2, x2, w, uxtw 3
            ld(At::LdrX, 3, 2, 0);
            if (dbl) {
                a.rawImm(kT3, JSArray::kNumHole);
                cmpX(3, kT3);
            } else {
                a.raw(0xF1000000u | unsigned(kHole) << 10 | 3u << 5 | kZ);
            }
            cond(EQ, hole);
            if (!values) {
                if (dbl)
                    ld(At::StrD, d, 2, 0);
                else
                    ld(At::StrX, x, 2, 0);
            } else {
                Label& other = labels.emplace_back();
                if (num) {
                    // A number over a number: the count of them stays right.
                    cmpX(3, kOff);
                    cond(LO, other);
                    ld(At::StrX, x, 2, 0);
                } else {
                    packed(o, i, x, type);
                    ld(At::StrX, x, 2, 0);
                }
                later.push_back([this, o, i, x, num, type, &other, &done] {
                    if (num) {
                        a.bind(other);
                        packed(o, i, x, type);
                        ld(At::StrX, x, 2, 0);
                        a.rawBranch(done);
                    }
                });
            }
        };
        // Past the end by one: the length becomes the index and one.
        const auto past = [this, o, i, x, d, dbl, values, rests, type, bc, &full, &bad, &far] {
            cond(NE, far);
            ld(At::LdrW, 3, o, kArrayCapacity);
            cmpW(i, 3);
            cond(HS, full);
            holes(o, bc, bad, rests);
            if (values)
                packed(o, i, x, type);
            ld(At::LdrX, 2, o, kArrayElems);
            a.rawMemAt(dbl ? At::StrD : At::StrX, dbl ? d : x, 2, i);
            a.raw(0x11000400u | unsigned(i) << 5 | kT3);  // add w17, w, 1
            ld(At::StrW, kT3, o, kArrayLength);
        };
        Label& stored = labels.emplace_back();
        ld(At::LdrW, kT3, o, kArrayLength);
        cmpW(i, kT3);
        cond(appends ? LO : HS, append);
        appends ? past() : inside();
        a.bind(stored);
        if (values && !dbl && (!type || (type & graph::ty::Cell)))
            writeBarrier(o);
        a.bind(done);
        const std::uint64_t live = A.across[place_];
        const std::uint32_t place = place_;
        const bool stays = !n.aux;
        later.push_back([this, v, o, i, x, d, stays, rests, appends, values, dbl, flt, num, type, live, place, bc, inside, past, &again, &bad, &cold, &hole, &append, &stored, &done, &full, &far] {
            a.bind(hole);
            holes(o, bc, bad, rests);
            if (values) {
                packed(o, i, x, type);
            }
            if (dbl)
                ld(At::StrD, d, 2, 0);
            else
                ld(At::StrX, x, 2, 0);
            a.rawBranch(stored);
            a.bind(append);
            a.rawCompared();
            appends ? inside() : past();
            a.rawBranch(stored);
            const std::uint32_t was = place_;
            place_ = place;
            a.bind(full);
            moreRoom(v, again, cold);
            a.bind(far);
            moreRoom(v, again, cold, true);
            a.bind(cold);
            if (!values && !dbl && !flt && num && type != ty::Int)
                wholeNumber(o, i, x, bc, rests, bad, done);
            // The runtime's: nothing it does there runs script, with the prototypes as they are.
            cmpWI(i, 0);
            cond(LT, bad);
            if (stays) {
                // (Far past the end the array gets another class, which the code after this does not look at.)
                ld(At::LdrW, kT3, o, kArrayLength);
                a.raw(0x4B000000u | unsigned(kT3) << 16 | unsigned(i) << 5 | kT3);  // sub
                a.rawImm(kT2, JSArray::kMaxDenseGap);
                cmpW(kT3, kT2);
                cond(graph::HI, bad);
            }
            holes(o, bc, bad, rests);
            frameOf(v, true);
            place_ = was;
            const graph::List<int> r = kept(live);
            const std::int32_t room = save(r);
            movX(0, kVm);
            a.rawImm(1, bc);
            cCall(reinterpret_cast<std::uint64_t>(&helperThunk<jitPutElem>));
            movX(kT3, 8);
            restore(r, room);
            cmpWI(kT3, 1);
            cond(EQ, done);
            a.rawBranch(B.exception(bc));
        });
    }

    /// The answer of a C call (x8) in x17, the registers as they were.
    void cAnswer(const graph::List<int>& r, std::int32_t room)
    {
        movX(kT3, 8);
        restore(r, room);
    }
    /// `Join`, `Append` of two values that are no objects: of strings the routine all code shares, and the runtime for what it leaves.
    void joinTexts(Id v)
    {
        const Node& n = nd(v);
        const bool append = n.op == NOp::Append;
        const graph::List<int> r = kept(keptFor(v));
        const int d = outG(v);
        Label& leave = out(v);
        Label& slow = labels.emplace_back();
        Label& end = labels.emplace_back();
        movX(kT0, gpr(n.in[0], kT0));
        movX(kT1, gpr(n.in[1], kT1));
        for (int k = 0; k < 2; ++k) {
            // `i + ""`: the name the VM keeps for a small number, once it has been made.
            const Node& none = nd(n.in[1 - k]);
            if (none.op != graph::NOp::KTag || !isString(JSValue::raw(none.imm)) || asString(JSValue::raw(none.imm))->length)
                continue;
            Label text;
            rrr(0xCB000000u, kT2, kT0 + k, kTag);
            cmpXI(kT2, std::int32_t(VM::kSmallIndexKeys));
            cond(graph::HS, text);
            rrr(0x8B000C00u, kT2, kVm, kT2);  // add x16, x21, x16, lsl 3
            ld(At::LdrX, d, kT2, std::int32_t(offsetof(VM, smallIndexKeys)));
            a.rawZero(true, true, d, end);
            a.bind(text);
        }
        const auto text = [&](int k) {
            const std::uint16_t t = nd(n.in[k]).type;
            return t && !(t & ~graph::ty::Str);
        };
        for (int k = 0; k < 2; ++k) {
            if (text(k))
                continue;
            Label other, named;
            if (text(1 - k)) {
                // A small number beside a string: its name.
                rrr(0xCB000000u, kT2, kT0 + k, kTag);
                cmpXI(kT2, std::int32_t(VM::kSmallIndexKeys));
                cond(graph::HS, other);
                rrr(0x8B000C00u, kT2, kVm, kT2);  // add x16, x21, x16, lsl 3
                ld(At::LdrX, kT2, kT2, std::int32_t(offsetof(VM, smallIndexKeys)));
                a.rawZero(false, true, kT2, slow);
                movX(kT0 + k, kT2);
                a.rawBranch(named);
                a.bind(other);
            }
            checkType(k ? kT1 : kT0, graph::ty::Str, false, slow);
            a.bind(named);
        }
        tableCall(append ? textStubs(B.vm_).append : textStubs(B.vm_).join, slow);
        movX(d, kT3);
        a.bind(end);
        later.push_back([this, r, append, d, &leave, &slow, &end] {
            a.bind(slow);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            movX(2, kT1);
            cCall(append ? reinterpret_cast<std::uint64_t>(&graphAppend) : reinterpret_cast<std::uint64_t>(&graphJoin));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, leave);
            movX(d, kT3);
            a.rawBranch(end);
        });
    }
    /// `Append` of the character with the code in `in[1]`: into the room of a string that is the register's own, or (`aux` 2)
    /// into the buffer of a slice that is the box's own while `in[2]` is not 0 (`Pass::builders`).
    void appendUnit(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const graph::List<int> r = kept(keptFor(v));
        const int d = outG(v), s = gpr(n.in[0], kT0), c = gpr(n.in[1], kT1);
        Label& leave = out(v);
        Label& other = labels.emplace_back();
        Label& slow = labels.emplace_back();
        Label& end = labels.emplace_back();
        const bool boxed = n.aux == 2;
        if (const std::uint16_t t = nd(n.in[0]).type; !(t && !(t & ~graph::ty::Str)))
            checkType(s, graph::ty::Str, false, slow);
        std::uint32_t f = 0;
        if (boxed) {
            a.rawZero(false, false, gpr(n.in[2], kT2), other);
            ld(At::LdrB, 0, s, kStrBits);
            cmpWI(0, StringCell::kSlice);  // (as the join makes it)
            cond(NE, other);
            ld(At::LdrX, 3, s, kStrChars + 8);
            ld(At::LdrW, 0, s, kStrLength);
            ld(At::LdrB, 1, 3, kStrBits);
            A64::rawLogical(StringCell::kAppendable, false, &f);
            a.raw(0x72000000u | f | 1u << 5 | kZ);
            cond(EQ, other);
            ld(At::LdrW, 1, 3, kStrLength);
            cmpW(1, 0);
            cond(NE, other);
            ld(At::LdrX, 1, s, kStrChars);
            a.rawAdd(2, 3, kStrChars);
            cmpX(1, 2);
            cond(NE, other);
            ld(At::LdrW, 1, 3, std::int32_t(offsetof(StringCell, cellBytes)));
            std::uint32_t top = 0;
            A64::rawLogical(~StringCell::Bytes::kNoShape, false, &top);
            a.raw(0x12000000u | top | 1u << 5 | 1u);  // and w1: `StringCell::Bytes`
            a.raw(0x11000000u | unsigned(kStrChars / 2 + 1) << 10 | 0u << 5 | 2u);
            a.raw(0x6B000000u | 2u << 16 | 1u << 10 | 1u << 5 | 31u);
            cond(LO, other);
            a.raw(0x8B000400u | 3u << 5 | 1u);  // add x1, x3, x0, lsl #1
            ld(At::StrH, c, 1, kStrChars);
            a.raw(0x11000400u);
            ld(At::StrW, 0, 3, kStrLength);
        } else {
            ld(At::LdrB, 0, s, kStrBits);
            A64::rawLogical(StringCell::kSole, false, &f);
            a.raw(0x72000000u | f | 0u << 5 | kZ);
            cond(EQ, other);
            ld(At::LdrW, 0, s, std::int32_t(detail::kCellCountOffset));
            a.rawZero(true, false, 0, other);
            ld(At::LdrW, 0, s, kStrLength);
            ld(At::LdrW, 1, s, std::int32_t(offsetof(StringCell, cellBytes)));
            std::uint32_t top = 0;
            A64::rawLogical(~StringCell::Bytes::kNoShape, false, &top);
            a.raw(0x12000000u | top | 1u << 5 | 1u);  // and w1: `StringCell::Bytes`
            a.raw(0x11000000u | unsigned(kStrChars / 2 + 1) << 10 | 0u << 5 | 2u);  // add w2, w0, #: units to the end of the next one
            a.raw(0x6B000000u | 2u << 16 | 1u << 10 | 1u << 5 | 31u);              // cmp w1, w2, lsl #1
            cond(LO, other);
            a.raw(0x8B000400u | unsigned(s) << 5 | 3u);  // add x3, s, x0, lsl #1
            ld(At::StrH, c, 3, kStrChars);
            a.raw(0x11000400u);  // add w0, w0, #1
        }
        ld(At::StrW, 0, s, kStrLength);
        ld(At::StrX, kZ, s, std::int32_t(offsetof(StringCell, hash_)));
        movX(d, s);
        a.bind(end);
        later.push_back([this, r, d, s, c, boxed, &leave, &other, &slow, &end] {
            a.bind(other);
            movX(kT0, s);
            cmpWI(c, 255);
            cond(HI, slow);
            a.rawImm(kT2, reinterpret_cast<std::uint64_t>(&B.vm_.smallStrings[0]));
            a.rawMemAt(At::LdrX, 0, kT2, c);
            a.raw(0xF1000000u | unsigned(kUndefined) << 10 | 0u << 5 | kZ);
            cond(EQ, slow);
            movX(kT1, 0);
            Label& made = labels.emplace_back();
            Label& call = labels.emplace_back();
            tableCall(boxed ? textStubs(B.vm_).join : textStubs(B.vm_).append, call);
            movX(d, kT3);
            a.rawBranch(end);
            a.bind(slow);
            movX(kT0, s);
            a.raw(0x12003C00u | unsigned(c) << 5 | unsigned(kT1));  // and kT1, c, #0xffff
            {
                const std::int32_t room = save(r);
                movX(0, kVm);
                movX(1, kT0);
                movX(2, kT1);
                cCall(boxed ? reinterpret_cast<std::uint64_t>(&graphJoinUnit) : reinterpret_cast<std::uint64_t>(&graphAppendUnit));
                cAnswer(r, room);
            }
            a.rawBranch(made);
            a.bind(call);
            {
                const std::int32_t room = save(r);
                movX(0, kVm);
                movX(1, kT0);
                movX(2, kT1);
                cCall(boxed ? reinterpret_cast<std::uint64_t>(&graphJoin) : reinterpret_cast<std::uint64_t>(&graphAppend));
                cAnswer(r, room);
            }
            a.bind(made);
            a.rawZero(false, true, kT3, leave);
            movX(d, kT3);
            a.rawBranch(end);
        });
    }
    /// `StrOrder`: below, at or above zero as the first string comes before, is or comes behind the second, by their units or
    /// (`aux`) by `localeCompare`.
    void orderTexts(Id v)
    {
        const Node& n = nd(v);
        const graph::List<int> r = kept(keptFor(v));
        const int d = outG(v);
        Label& leave = out(v);
        Label& slow = labels.emplace_back();
        Label& have = labels.emplace_back();
        movX(kT0, gpr(n.in[0], kT0));
        movX(kT1, gpr(n.in[1], kT1));
        for (int k = 0; k < 2; ++k)
            if (const std::uint16_t t = nd(n.in[k]).type; !(t && !(t & ~graph::ty::Str)))
                checkType(k ? kT1 : kT0, graph::ty::Str, false, leave);
        const bool locale = n.aux;
        tableCall(locale ? textStubs(B.vm_).locale : textStubs(B.vm_).order, slow);
        a.bind(have);
        a.raw(0x51000800u | unsigned(kT3) << 5 | unsigned(d));  // sub d, x17, #2
        later.push_back([this, r, locale, &leave, &slow, &have] {
            a.bind(slow);
            const std::int32_t room = save(r);
            movX(0, kT0);
            movX(1, kT1);
            cCall(reinterpret_cast<std::uint64_t>(locale ? &graphLocaleOrder : &graphTextOrder));
            cAnswer(r, room);
            if (locale)
                a.rawZero(false, true, kT3, leave);
            a.rawBranch(have);
        });
    }
    /// `sliceTest` of `slice` and `substring` without the call: the usual `text.slice(i, i + 5) === "const"`, a word of up to eight units below 256 and
    /// a part as long that is all in the text.
    void sliceIs(Id v, const graph::CCallee& c, Label& end)
    {
        using namespace graph;
        const Node& n = nd(v);
        StringCell* const word = asString(JSValue::raw(std::uint64_t(c.args[3] - CCallee::kImm)));
        if (word->length > 8)
            return;
        const StringView is = word->text();
        const std::int32_t k = std::int32_t(is.size());
        if (nd(n.in[2]).type == ty::Undef || k == 0 || k > 8 || std::any_of(is.begin(), is.end(), [](Char u) { return u > 255; }))
            return;
        std::uint16_t units[8];
        std::uint8_t bytes[8];
        for (std::int32_t u = 0; u < k; ++u)
            units[u] = is[std::size_t(u)], bytes[u] = std::uint8_t(is[std::size_t(u)]);
        Label slow, outside, wide, same;
        const int s = gpr(n.in[0], kT0), from = value(n.in[1], kT1), to = value(n.in[2], kT2);
        const auto test = [this](unsigned bits) {  // of kT3
            a.rawImm(kT2, bits);
            rrr(0x6A000000u, kZ, kT3, kT2);
        };
        const auto compare = [&](const void* want, std::int32_t left) {
            const auto* p = static_cast<const std::uint8_t*>(want);
            for (std::int32_t at = 0; left > 0;) {
                const std::int32_t size = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
                std::uint64_t x = 0;
                std::memcpy(&x, p, std::size_t(size));
                ld(size == 8 ? At::LdrX : size == 4 ? At::LdrW : size == 2 ? At::LdrH : At::LdrB, kT1, kT2, at);
                if (size == 8)
                    cmpXI(kT1, x);
                else
                    cmpWI(kT1, std::int32_t(std::uint32_t(x)));
                at += size, p += size, left -= size;
                if (left)
                    cond(NE, same);
            }
        };
        rrr(0xCB000000u, kT3, to, from);
        cmpXI(kT3, std::uint64_t(k));
        cond(NE, slow);
        rrr(0xCA000000u, kT3, from, kTag);
        a.raw(0xD35FFC00u | unsigned(kT3) << 5 | unsigned(kT3));  // lsr x17, x17, #31: not zero, no int32 from 0 on
        a.rawZero(true, true, kT3, slow);
        ld(At::LdrW, kT2, s, kStrLength);
        a.raw(0x11000000u | unsigned(k) << 10 | unsigned(from) << 5 | unsigned(kT3));  // add w17, from, #k
        cmpW(kT3, kT2);
        cond(HI, slow);
        ld(At::LdrB, kT3, s, kStrBits);
        test(StringCell::kOutOfLine);
        cond(NE, outside);
        a.rawAdd(kT2, s, kStrChars);
        a.bind(wide);
        a.raw(0x8B204400u | unsigned(from) << 16 | unsigned(kT2) << 5 | unsigned(kT2));  // add x16, x16, from, uxtw #1
        compare(units, 2 * k);
        a.bind(same);
        a.rawCompared();
        cset(outG(v), EQ);
        a.raw(0x91001800u | unsigned(outG(v)) << 5 | unsigned(outG(v)));  // add x, x, #6: false or true
        a.rawBranch(end);
        a.bind(outside);
        test(StringCell::kRope);
        cond(NE, slow);
        test(StringCell::kLatin1);
        ld(At::LdrX, kT2, s, kStrChars);
        cond(EQ, wide);
        a.raw(0x8B204000u | unsigned(from) << 16 | unsigned(kT2) << 5 | unsigned(kT2));
        compare(bytes, k);
        a.rawBranch(same);
        a.bind(slow);
    }
    /// `graphOrder` of two int32s without the call.
    void orderInts(Id v, const graph::CCallee& c, Label& end)
    {
        using namespace graph;
        static constexpr Cc how[4] = {LT, LE, GT, GE};
        const Node& n = nd(v);
        const int x = value(n.in[0], kT0), y = value(n.in[1], kT1), d = outG(v);
        Label other;
        cmpX(x, kTag);
        cond(LO, other);
        cmpX(y, kTag);
        cond(LO, other);
        cmpW(x, y);
        cset(d, how[c.args[2] - CCallee::kImm]);
        a.raw(0x8B204000u | unsigned(d) << 16 | unsigned(kTag) << 5 | unsigned(d));  // add x, tag, w, uxtw
        a.rawBranch(end);
        a.bind(other);
    }
    /// `getTime`, or a getter in local time of a Date with the time value that `VM::dateParts` has. Goes on where it is another.
    void dateQuick(Id v, const graph::CCallee& c, Label& end)
    {
        using namespace graph;
        const bool time = c.fn == reinterpret_cast<std::uint64_t>(&scriptVmSsaDateTime);
        const std::int64_t part = c.args[1] - CCallee::kImm;
        if (!time && !(part & 1))
            return;
        const std::int32_t parts = std::int32_t(offsetof(VM, dateParts)), at = dateTimeOffset();
        const int o = gpr(nd(v).in[0], kT0), d = outG(v);
        Label slow;
        ld(At::LdrB, kT3, o, kHdrCls);
        cmpWI(kT3, int(ObjClass::Date));
        a.rawCond(NE, slow);
        ld(At::LdrB, kT3, o, kHdrFlags);
        a.raw(0x72000000u | unsigned(32 - __builtin_ctz(cellflags::kHasRare)) % 32 << 16 | unsigned(kT3) << 5 | kZ);  // tst w17, #kHasRare
        a.rawCond(NE, slow);
        if (time) {
            ld(At::LdrD, kVT, o, at);
            boxF64(d, kVT, true);
        } else {
            ld(At::LdrX, kT1, o, at);
            a.rawImm(kT2, VM::DateParts::kMix);
            rrr(0x9B007C00u, kT2, kT1, kT2);
            a.raw(0xD340FC00u | 61u << 16 | unsigned(kT2) << 5 | unsigned(kT2));  // lsr x16, x16, #61
            static_assert(sizeof(VM::DateParts) == 64, "");
            a.raw(0x8B000000u | unsigned(kT2) << 16 | 6u << 10 | unsigned(kVm) << 5 | unsigned(kT0));  // add x14, x21, x16, lsl #6
            ld(At::LdrX, kT2, kT0, parts + std::int32_t(offsetof(VM::DateParts, time)));
            cmpX(kT1, kT2);
            a.rawCond(NE, slow);
            a.rawImm(kT1, reinterpret_cast<std::uint64_t>(&ecmascript::datecalc::zoneEpoch()));
            ld(At::LdrW, kT1, kT1, 0);
            ld(At::LdrW, kT2, kT0, parts + std::int32_t(offsetof(VM::DateParts, epoch)));
            cmpW(kT1, kT2);
            a.rawCond(NE, slow);
            ld(At::LdrW, kT1, kT0, parts + std::int32_t(offsetof(VM::DateParts, uses)));
            a.raw(0x71000400u | unsigned(kT1) << 5 | kT1);  // subs w15, w15, #1
            a.rawCond(LO, slow);
            ld(At::StrW, kT1, kT0, parts + std::int32_t(offsetof(VM::DateParts, uses)));
            ld(At::LdrW, kT1, kT0, parts + std::int32_t(offsetof(VM::DateParts, at) + 4 * std::size_t(part >> 1)));
            a.raw(0x8B204000u | unsigned(kT1) << 16 | unsigned(kTag) << 5 | unsigned(d));  // add d, x23, w15, uxtw
        }
        a.rawBranch(end);
        a.bind(slow);
    }
    void callC(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const CCallee& c = G.callees[n.aux];
        const graph::List<int> r = kept(keptFor(v));
        Label& bad = out(v);
        Label end;
        if (c.regexp)
            c.site ? refusesSite(v, c, end) : refuses(v, c, end);
        if (c.fn == reinterpret_cast<std::uint64_t>(sliceTest(0)) || c.fn == reinterpret_cast<std::uint64_t>(sliceTest(1)))  // (`substr` has a count)
            sliceIs(v, c, end);
        if (c.fn == reinterpret_cast<std::uint64_t>(&graphOrder))
            orderInts(v, c, end);
        if (c.fn == reinterpret_cast<std::uint64_t>(&scriptVmSsaDateTime) || c.fn == reinterpret_cast<std::uint64_t>(&scriptVmSsaDatePart))
            dateQuick(v, c, end);
        if (putsInTable(c)) {
            // (What the table has no room for, or is no plain key, is the runtime's.)
            const std::uint64_t none = kUndefined;
            const Id x = c.args[3] == 2 ? n.in[2] : kNo;
            movX(kT0, value(n.in[0], kT0));
            movX(kT1, value(n.in[1], kT1));
            if (x == kNo)
                a.rawImm(kT2, none);
            else
                movX(kT2, value(x, kT2));
            a.rawImm(0, std::uint64_t(c.args[4] - CCallee::kImm) >> 1);
            stub(graphStubs().put);
            Label slow;
            a.rawZero(false, true, kT3, slow);
            movX(outG(v), kT0);
            a.rawBranch(end);
            a.bind(slow);
        }
        if (looksAmong(G, n)) {
            movX(kT0, value(n.in[0], kT0));
            movX(kT1, value(n.in[1], kT1));
            stub(graphStubs().among);
            Label slow;
            a.rawZero(false, true, kT3, slow);
            const int d = outG(v);
            if (c.args[4] != CCallee::kImm) {  // (`includes`)
                a.raw(0xF100041Fu | unsigned(kT3) << 5);  // cmp x17, #1
                cset(d, NE);
                a.rawAdd(d, d, 6);
            } else {
                a.raw(0x51000800u | unsigned(kT3) << 5 | unsigned(d));  // sub d, x17, #2
                rrr(0xAA000000u, d, d, kTag);
            }
            a.rawBranch(end);
            a.bind(slow);
        }
        const std::int32_t room = save(r);
#if defined(__x86_64__)
        // (C takes six in registers there, the others from the stack.)
        const std::size_t inRegs = std::min<std::size_t>(c.args.size(), 6);
        const std::int32_t above = std::int32_t((8 * (c.args.size() - inRegs) + 15) & ~std::size_t(15));
        if (above) {
            a.reserveStack(above);
            moved_ = room + above;
            for (std::size_t k = inRegs; k < c.args.size(); ++k) {
                if (c.args[k] >= CCallee::kImm)
                    a.rawImm(kT3, std::uint64_t(c.args[k] - CCallee::kImm));
                ld(At::StrX, c.args[k] >= CCallee::kImm ? kT3 : c.args[k] == CCallee::kVm ? kVm : gpr(n.in[c.args[k]], kT3), kSp, std::int32_t(8 * (k - inRegs)));
            }
            moved_ = 0;
        }
#else
        const std::size_t inRegs = c.args.size();
        constexpr std::int32_t above = 0;
#endif
        graph::List<Move> m;
        for (std::size_t k = 0; k < inRegs; ++k) {
            if (c.args[k] >= CCallee::kVm)
                continue;
            const Id x = n.in[c.args[k]];
            Loc l = isK(nd(x).op) ? kNowhere : A.in(x, place_);
            if (l < 0 && l > kFrameLoc && l != kNowhere)
                l -= (room + above) / 8;  // (the stack has moved)
            if (l != Loc(k))
                m.push_back({l, Loc(k), x});
        }
        moves(m);
        for (std::size_t k = 0; k < inRegs; ++k) {
            if (c.args[k] == CCallee::kVm)
                movX(int(k), kVm);
            else if (c.args[k] >= CCallee::kImm)
                a.rawImm(int(k), std::uint64_t(c.args[k] - CCallee::kImm));
        }
        if (c.regexp)
            movX(3, 8);
        cCall(c.fn);
        if (above)
            a.rawDrop(above);
        cAnswer(r, room);
        a.rawZero(false, true, kT3, bad);
        movX(outG(v), kT3);
        a.bind(end);
    }
    /// The function of a `Context::NumberEntry` with its arguments in C's registers, or its `call` with them in the VM's slots.
    void callN(Id v)
    {
        using namespace graph;
        using Entry = Context::NumberEntry;
        const Node& n = nd(v);
        const Entry& e = *reinterpret_cast<const Entry*>(n.imm);
        const graph::List<Id>& args = G.lists[n.ext];
        const graph::List<int> r = kept(keptFor(v));
        Label& bad = out(v);
        const auto leaveIf = [&](const int* p) {
            a.rawImm(kT2, reinterpret_cast<std::uint64_t>(p));
            ld(At::LdrW, kT2, kT2, 0);
            a.rawZero(true, false, kT2, bad);
        };
        const auto slot = [](std::uint32_t k) { return kVmNumberSlots + std::int32_t(8 * k); };
        const auto call = [&](std::uint64_t f) {
            a.rawImm(kT3, f);
            a.rawCallC(kT3);
        };
        if (e.function && e.busy)
            leaveIf(e.busy);
        for (std::uint32_t k = 0; k < e.count; ++k) {
            if (e.params[k] == Entry::Address) {
                a.raw(0x9E780000u | unsigned(fpr(args[k])) << 5 | kT2);  // fcvtzs x16, d
                a.rawImm(kT3, std::uint64_t(1) << 63);  // NaN, or past the lower end
                cmpX(kT2, kT3);
                cond(EQ, bad);
                ld(At::StrX, kT2, kVm, slot(k));
            } else if (e.function) {
                continue;
            } else if (e.params[k] == Entry::Int32) {
                ld(At::StrW, gpr(args[k], kT2), kVm, slot(k));
            } else if (e.params[k] == Entry::Float) {
                a.raw(0x1E624000u | unsigned(fpr(args[k])) << 5 | kVT);  // fcvt s31, d
                fmovXD(kT2, kVT);
                ld(At::StrW, kT2, kVm, slot(k));
            } else {
                ld(At::StrD, fpr(args[k]), kVm, slot(k));
            }
        }
        const std::int32_t room = save(r);
        const bool fp = e.result == Entry::Float || e.result == Entry::Double;
        if (e.function) {
            graph::List<Move> m;
            graph::List<std::pair<int, std::uint32_t>> addresses;
            graph::List<int> ints, floats;
            int whole = 0, doubles = 0;
            for (std::uint32_t k = 0; k < e.count; ++k) {
                if (e.params[k] == Entry::Address) {
                    addresses.push_back({whole++, k});
                    continue;
                }
                const bool isInt = e.params[k] == Entry::Int32;
                (isInt ? ints : floats).push_back(isInt ? whole : e.params[k] == Entry::Float ? doubles : -1);
                const Loc to = isInt ? whole++ : 32 + doubles++;
                Loc l = isK(nd(args[k]).op) ? kNowhere : A.in(args[k], place_);
                if (l < 0 && l > kFrameLoc && l != kNowhere)
                    l -= room / 8;  // (the stack has moved)
                if (l != to)
                    m.push_back({l, to, args[k]});
            }
            moves(m);
            for (int x : ints)
                a.raw(0x93407C00u | unsigned(x) << 5 | unsigned(x));  // sxtw: a parameter that C declares wider gets the number too
            for (int x : floats)
                if (x >= 0)
                    a.raw(0x1E624000u | unsigned(x) << 5 | unsigned(x));
            for (const auto& [x, k] : addresses)
                ld(At::LdrX, x, kVm, slot(k));
            call(reinterpret_cast<std::uint64_t>(e.function));
        } else {
            a.rawImm(0, reinterpret_cast<std::uint64_t>(e.target));
            a.rawAdd(1, kVm, kVmNumberSlots);
            call(reinterpret_cast<std::uint64_t>(e.call));
            movX(kT2, 0);
            if (fp)
                ld(At::LdrD, 0, kVm, slot(0));
            else
                ld(At::LdrW, 0, kVm, slot(0));
        }
        if (fp) {
            if (e.result == Entry::Float)
                a.raw(0x1E22C000u);  // fcvt d0, s0
            movD(outF(v), 0);
        } else if (e.result == Entry::Bool) {
            a.raw(0x72001C1Fu);  // tst w0, 0xff
            cset(outG(v), NE);
        } else if (e.result == Entry::Int32) {
            a.raw(0x2A0003E0u | unsigned(outG(v)));  // mov w, w0
        }
        restore(r, room);
        if (!e.function)
            a.rawZero(true, false, kT2, bad);
        else if (e.failed)
            leaveIf(e.failed);
    }
    /// `Program::refuses` in line, for a call of a `CCallee::regexp` with an object and a string: null or false and on to `end`
    /// when the unit at `lastIndex` (at 0, for an expression that has no use for it) can begin no match. All else goes on to
    /// the call: with x8 not zero when the RegExp is as a literal makes it, with an int32 in `lastIndex` and a `plain`
    /// program, the string has its units, and the first unit fits.
    void refuses(Id v, const graph::CCallee& c, Label& end)
    {
        using namespace graph;
        const unsigned kind = c.regexp;
        if (!c.header) {
            a.rawImm(8, 0);
            return;
        }
        const RegExpPlaces p = regexpPlaces();
        const Node& n = nd(v);
        const int o = gpr(n.in[kind == 3], kT0), s = gpr(n.in[kind != 3], kT1), x = 8;
        Label slow, call, still, inside;
        std::uint32_t f = 0;
        const auto any = [&](int r, unsigned bits) {  // (`bits`: ones side by side)
            A64::rawLogical(bits, false, &f);
            a.raw(0x72000000u | f | unsigned(r) << 5 | kZ);
        };
        if (kind != 1) {
            ld(At::LdrW, kT2, kVm, std::int32_t(offsetof(VM, regexpEpoch)));
            ld(At::LdrW, kT3, kVm, kVmGlobalEpoch);
            cmpW(kT2, kT3);
            cond(NE, slow);
        }
        ld(At::LdrX, kT2, o, 0);
        A64::rawLogical(~(std::uint64_t(0xFF) << 40), true, &f);  // (but for its flags)
        a.raw(0x92000000u | f | unsigned(kT2) << 5 | kT2);
        a.rawImm(kT3, c.header);
        cmpX(kT2, kT3);
        cond(NE, slow);
        ld(At::LdrB, kT2, s, kStrBits);
        any(kT2, StringCell::kRope);
        cond(NE, slow);
        any(kT2, StringCell::kLatin1);
        cond(NE, slow);
        ld(At::LdrX, kT2, o, p.lastIndex);
        cmpX(kT2, kTag);
        cond(LO, slow);
        ld(At::LdrX, x, o, p.text);
        ld(At::LdrB, kT3, x, p.moves);
        ld(At::LdrX, x, x, p.plain);
        a.rawZero(false, true, x, call);
        if (kind == 3) {
            a.rawZero(true, false, kT3, slow);
            a.rawImm(kT2, 0);
        } else {
            cmpWI(kT3, 0);
            a.raw(0x1A800000u | unsigned(kT2) << 16 | std::uint32_t(EQ) << 12 | unsigned(kZ) << 5 | kT2);  // csel w16, wzr, w16, eq
        }
        ld(At::LdrB, kT3, x, p.oneStart);
        a.rawZero(false, false, kT3, call);
        ld(At::LdrW, kT3, s, kStrLength);
        cmpW(kT2, kT3);
        cond(HS, slow);
        ld(At::LdrB, kT3, s, kStrBits);
        any(kT3, StringCell::kFlattened | StringCell::kSlice);
        a.rawAdd(kT3, s, kStrChars);
        cond(EQ, inside);
        ld(At::LdrX, kT3, s, kStrChars);
        a.bind(inside);
        a.rawMemAt(At::LdrH, kT3, kT3, kT2);
        cmpWI(kT3, 256);
        cond(HS, call);
        a.raw(0x8B400000u | unsigned(kT3) << 16 | 3u << 10 | unsigned(x) << 5 | unsigned(x));  // add x, x, unit >> 3
        ld(At::LdrB, x, x, p.starts);
        A64::rawLogical(7, false, &f);
        a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT3);
        rrr(0x1AC02400u, x, x, kT3);  // lsr
        any(x, 1);
        cond(NE, call);
        // (No match: a `lastIndex` that counts is 0 again.)
        if (kind != 3) {
            a.rawZero(false, false, kT2, still);
            ld(At::StrX, kTag, o, p.lastIndex);
            a.bind(still);
        }
        a.rawImm(outG(v), kind == 2 ? kFalse : kNull);
        a.rawBranch(end);
        a.bind(slow);
        a.rawImm(x, 0);
        a.bind(call);
    }
    /// `refuses` for the RegExp of a literal's site, a constant: nothing to look at but the text.
    void refusesSite(Id v, const graph::CCallee& c, Label& end)
    {
        using namespace graph;
        const unsigned kind = c.regexp;
        const Node& n = nd(v);
        const int s = gpr(n.in[kind != 3], kT1), x = 8;
        Label slow, call, inside, no;
        std::uint32_t f = 0;
        const auto any = [&](int r, unsigned bits) {  // (`bits`: ones side by side)
            A64::rawLogical(bits, false, &f);
            a.raw(0x72000000u | f | unsigned(r) << 5 | kZ);
        };
        ld(At::LdrB, kT2, s, kStrBits);
        any(kT2, StringCell::kRope);
        cond(NE, slow);
        any(kT2, StringCell::kLatin1);
        cond(NE, slow);
        a.rawImm(x, 1);
        if (c.starts) {
            ld(At::LdrW, kT3, s, kStrLength);
            a.rawZero(false, false, kT3, no);
            any(kT2, StringCell::kFlattened | StringCell::kSlice);
            a.rawAdd(kT3, s, kStrChars);
            cond(EQ, inside);
            ld(At::LdrX, kT3, s, kStrChars);
            a.bind(inside);
            ld(At::LdrH, kT3, kT3, 0);
            int only = -1, count = 0;
            for (int u = 0; u < 256; ++u)
                if (c.units[u >> 5] >> (u & 31) & 1) {
                    only = u;
                    ++count;
                }
            if (count == 1) {
                cmpWI(kT3, only);
                cond(EQ, call);
            }
            cmpWI(kT3, 256);
            cond(HS, call);
            if (count > 1) {
                a.rawImm(kT2, reinterpret_cast<std::uint64_t>(c.starts));
                a.raw(0x8B400000u | unsigned(kT3) << 16 | 3u << 10 | unsigned(kT2) << 5 | unsigned(kT2));  // add x16, x16, unit >> 3
                ld(At::LdrB, kT2, kT2, 0);
                A64::rawLogical(7, false, &f);
                a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT3);
                rrr(0x1AC02400u, kT2, kT2, kT3);  // lsr
                any(kT2, 1);
                cond(NE, call);
            }
            a.bind(no);
            a.rawImm(outG(v), kind == 2 ? kFalse : kNull);
            a.rawBranch(end);
        } else {
            a.rawBranch(call);
        }
        a.bind(slow);
        a.rawImm(x, 0);
        a.bind(call);
    }
    /// One of `graphStubs` is called.
    void stub(const void* target)
    {
        a.rawImm(kT3, reinterpret_cast<std::uint64_t>(target));
        a.rawCall(kT3);
    }
    /// `includes` and `indexOf` of an array, from its start.
    static bool looksAmong(const graph::Graph& g, const Node& n)
    {
        return g.callees[n.aux].fn == reinterpret_cast<std::uint64_t>(&scriptVmArraySearch) && g.nodes[n.in[2]].op == NOp::KTag && g.nodes[n.in[2]].imm == kUndefined;
    }
    static bool putsInTable(const graph::CCallee& c)
    {
        return kPutsInTable && c.fn == reinterpret_cast<std::uint64_t>(&scriptVmTablePut) && !((c.args[4] - graph::CCallee::kImm) & 1);
    }
    /// `TabFind`: where the entry of a key ends, 0 without one. An object and an int32 are looked for here, in a table in its cell.
    void tabFind(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const graph::List<int> r = kept(keptFor(v));
        const int o = gpr(n.in[0], kT0), key = gpr(n.in[1], kT1), d = outG(v);
        Label& leave = out(v);
        Label& shared = labels.emplace_back();
        Label& end = labels.emplace_back();
        const std::uint16_t t = nd(n.in[1]).type;
        const TableLayout l = tableLayout();
        const bool number = t == ty::Int || (n.flag & kFIntKey);
        const auto find = [this, cls = n.aux] {
            a.rawImm(kT2, cls);
            stub(graphStubs().find);
        };
        const bool here = l.ok && (number || (t & ty::Obj));
        if (here) {
            if (!number && t != ty::Obj)
                checkType(key, ty::Obj, false, shared);
            if (number && t != ty::Int) {
                cmpX(key, kTag);
                cond(LO, shared);
            }
            Label none, have;
            Label& next = labels.emplace_back();
            Label& other = labels.emplace_back();
            plainTable(o, n.aux, shared);
            tableProbe(a, number ? TabKey::Int : TabKey::Object, o, std::int32_t(JSObject::bytesFor(3)), key, l, next, none, have, number ? &other : nullptr);
            if (number)
                later.push_back([this, &next, &other, &shared] {
                    a.bind(other);
                    rrr(0xEA000000u, kZ, kT2, kTag);
                    cond(EQ, next);
                    cmpX(kT2, kTag);
                    cond(HS, next);
                    a.rawBranch(shared);  // (a double may be the same number)
                });
        } else {
            movX(kT0, o);
            movX(kT1, key);
            find();
            a.raw(0xF100041Fu | unsigned(kT3) << 5);  // cmp x17, #1
            cond(EQ, shared);
        }
        a.bind(end);
        movX(d, kT3);
        later.push_back([this, r, here, o, key, find, cls = n.aux, &leave, &shared, &end] {
            a.bind(shared);
            movX(kT0, o);
            movX(kT1, key);
            if (here) {
                find();
                a.raw(0xF100041Fu | unsigned(kT3) << 5);  // cmp x17, #1
                cond(NE, end);
            }
            const std::int32_t room = save(r);
            movX(0, kT0);
            movX(1, kT1);
            a.rawImm(2, cls);
            cCall(reinterpret_cast<std::uint64_t>(&scriptVmTableEntry));
            cAnswer(r, room);
            a.raw(0xF100041Fu | unsigned(kT3) << 5);
            cond(EQ, leave);
            a.rawBranch(end);
        });
    }
    /// On to `other` unless `o` is an object of the class `cls` (Map, Set) with its state after its 3 slots (`newTable`): nothing on
    /// the side.
    void plainTable(int o, std::uint32_t cls, Label& other)
    {
        static_assert(kHdrAux == 4 && kHdrFlags == 5 && kHdrCls == 6);
        ld(At::LdrW, kT3, o, kHdrAux);
        a.raw(0x53105C00u | unsigned(kT3) << 5 | unsigned(kT2));  // ubfx w16, w17, #16, #8
        cmpWI(kT2, cls);
        cond(graph::NE, other);
        static_assert(cellflags::kHasRare == 8);
        a.raw(0x72150000u | unsigned(kT3) << 5 | 31);  // tst w17, #0x800
        cond(graph::NE, other);
    }
    /// `TabSize`: how many entries a Map or a Set has.
    void tabSize(Id v)
    {
        const TableLayout l = tableLayout();
        const int o = gpr(nd(v).in[0], kT0), d = outG(v);
        const std::int32_t state = std::int32_t(JSObject::bytesFor(3));
        plainTable(o, nd(v).aux, out(v));
        ld(At::LdrX, kT2, o, state + l.entries);
        ld(At::LdrX, kT3, o, state + l.entries + 8);
        rrr(0xCB000000u, kT3, kT3, kT2);
        ld(At::LdrW, kT2, o, state + l.dead);
        a.raw(0xD345FC00u | unsigned(kT3) << 5 | unsigned(kT3));                      // lsr x17, x17, #5 (an entry is 32 bytes)
        a.raw(0x4B000000u | unsigned(kT2) << 16 | unsigned(kT3) << 5 | unsigned(d));  // sub w, w17, w16
    }
    /// `LdNth`: slot `in[1]` of an object, in place or not.
    void loadNth(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int o = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1), d = outG(v);
        Label& far = labels.emplace_back();
        Label& end = labels.emplace_back();
        ld(At::LdrB, kT3, o, kHdrAux);
        a.raw(0x6B000000u | unsigned(kT3) << 16 | unsigned(i) << 5 | unsigned(kT2));  // subs w16, i, w17
        cond(HS, far);
        a.raw(0x8B204C00u | unsigned(i) << 16 | unsigned(o) << 5 | unsigned(kT3));  // add x17, o, w, uxtw #3
        ld(At::LdrX, d, kT3, kObjInline);
        a.bind(end);
        later.push_back([this, o, d, &far, &end] {
            a.bind(far);
            ld(At::LdrX, kT3, o, kObjSlots);
            a.raw(0xF8605800u | unsigned(kT2) << 16 | unsigned(kT3) << 5 | unsigned(d));  // ldr d, [x17, w16, uxtw #3]
            a.rawBranch(end);
        });
    }
    /// `LdDict`: the dictionary of a plain object, or one with nothing in it.
    void dictOf(Id v)
    {
        using namespace graph;
        static const Dictionary empty;
        const int o = gpr(nd(v).in[0], kT0), d = outG(v);
        Label& none = labels.emplace_back();
        Label& end = labels.emplace_back();
        ld(At::LdrB, kT3, o, kHdrFlags);
        a.rawImm(kT2, cellflags::kHasRare);
        rrr(0x6A000000u, kZ, kT3, kT2);
        cond(EQ, none);
        ld(At::LdrX, d, o, kObjSlots);
        ld(At::LdrX, d, d, -16);
        ld(At::LdrX, d, d, std::int32_t(offsetof(Rare, dict)));
        a.rawZero(false, true, d, none);
        a.bind(end);
        later.push_back([this, d, &none, &end] {
            a.bind(none);
            a.rawImm(d, reinterpret_cast<std::uint64_t>(&empty));
            a.rawBranch(end);
        });
    }
    /// What `ints` of the dictionary in `t` says of the number in `i`, in w16, compared with 0; on to `call` when it does not reach there.
    void intPlace(int t, int i, Label& call)
    {
        using namespace graph;
        static_assert(offsetof(Dictionary, intCount) == offsetof(Dictionary, ints) + 8 && offsetof(Dictionary, ints) % 8 == 0, "");
        a.raw(0xA9400000u | unsigned(offsetof(Dictionary, ints) / 8) << 15 | unsigned(kT3) << 10 | unsigned(t) << 5 | kT2);  // ldp x16, x17, [t]
        cmpW(i, kT3);
        cond(HS, call);
        a.raw(0xB8605800u | unsigned(i) << 16 | unsigned(kT2) << 5 | kT2);  // ldr w16, [x16, w, uxtw #2]
        cmpWI(kT2, 0);
    }
    /// The address of the slot in place that w16 says, less `kObjInline`, in x17.
    void intInside(int o)
    {
        a.raw(0x2A2003E0u | unsigned(kT2) << 16 | unsigned(kT2));  // mvn w16, w16
        rrr(0x8B000C00u, kT3, o, kT2);
    }
    static constexpr int kDictReg = 27;  // (it has something only during a `tableCall`)
    void loadInt(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const graph::List<int> r = kept(keptFor(v));
        const int o = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1), d = outG(v);
        Label& leave = out(v);
        Label& other = labels.emplace_back();
        Label& call = labels.emplace_back();
        Label& end = labels.emplace_back();
        intPlace(gpr(n.in[2], kDictReg), i, call);
        cond(LE, other);
        ld(At::LdrX, d, o, kObjSlots);
        rrr(0x8B000C00u, kT3, d, kT2);  // add x17, d, x16, lsl #3
        ld(At::LdrX, d, kT3, -8);
        a.bind(end);
        later.push_back([this, r, o, i, d, bare = n.aux & 1, has = n.aux & 2, &leave, &other, &call, &end] {
            Label none;
            a.bind(other);
            a.rawCompared();
            cond(EQ, none);
            intInside(o);
            ld(At::LdrX, d, kT3, kObjInline);
            a.rawBranch(end);
            a.bind(none);
            if (bare) {
                a.rawImm(d, has ? kHole : kUndefined);
                a.rawBranch(end);
            }
            a.bind(call);
            movX(kT1, i);
            movX(kT0, o);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            movX(2, kT1);
            cCall(reinterpret_cast<std::uint64_t>(has ? &graphHasInt : &graphReadInt));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, leave);
            movX(d, kT3);
            a.rawBranch(end);
        });
    }
    void storeInt(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const graph::List<int> r = kept(keptFor(v));
        const int o = gpr(n.in[0], kT0), i = gpr(n.in[1], kT1), x = value(n.in[2], 1);
        Label& leave = out(v);
        Label& other = labels.emplace_back();
        Label& call = labels.emplace_back();
        Label& stored = labels.emplace_back();
        Label& end = labels.emplace_back();
        // (A store to a prototype may be watched.)
        ld(At::LdrB, kT3, o, kHdrFlags);
        a.rawImm(kT2, cellflags::kIsProto);
        rrr(0x6A000000u, kZ, kT3, kT2);
        cond(NE, call);
        intPlace(gpr(n.in[3], kDictReg), i, call);
        cond(LE, other);
        ld(At::LdrX, 2, o, kObjSlots);
        rrr(0x8B000C00u, kT3, 2, kT2);
        ld(At::StrX, x, kT3, -8);
        a.bind(stored);
        if (!nd(n.in[2]).type || (nd(n.in[2]).type & graph::ty::Cell))
            writeBarrier(o);
        a.bind(end);
        later.push_back([this, r, o, i, x, &leave, &other, &call, &stored, &end] {
            a.bind(other);
            a.rawCompared();
            cond(EQ, call);
            intInside(o);
            ld(At::StrX, x, kT3, kObjInline);
            a.rawBranch(stored);
            a.bind(call);
            movX(kT1, i);
            movX(kT0, o);
            movX(kT2, x);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            movX(2, kT1);
            movX(3, kT2);
            cCall(reinterpret_cast<std::uint64_t>(&graphPutInt));
            cAnswer(r, room);
            a.rawZero(false, false, kT3, leave);
            a.rawBranch(end);
        });
    }
    /// `n in o` (`loadInt` with 2 in `aux`).
    static SCRIPT_JIT_ABI std::uint64_t graphHasInt(VM* vm, std::uint64_t cell, std::int32_t n) noexcept
    {
        return n < 0 ? 0 : scriptVmJitHasIndex(vm, cell, std::uint32_t(n));
    }
    static SCRIPT_JIT_ABI std::uint64_t graphReadInt(VM* vm, std::uint64_t cell, std::int32_t n) noexcept
    {
        return scriptVmJitKeyedRead(vm, cell, JSValue::int32(n).bits);
    }
    static SCRIPT_JIT_ABI std::uint64_t graphPutInt(VM* vm, std::uint64_t cell, std::int32_t n, std::uint64_t v) noexcept
    {
        return scriptVmJitKeyedPut(vm, cell, JSValue::int32(n).bits, v);
    }
    /// `HasOwn`: by the megamorphic table, or by the runtime. With `cond`, `Reflect.has`: an element of an array here.
    void hasOwn(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const graph::List<int> r = kept(keptFor(v));
        Label& leave = out(v);
        Label& call = labels.emplace_back();
        Label& end = labels.emplace_back();
        const int d = outG(v);
        movX(kT1, gpr(n.in[1], kT1));
        movX(kT0, gpr(n.in[0], kT0));
        if (nd(n.in[1]).type & ~ty::Cell) {
            rrr(0xEA000000u, kZ, kT1, kNotCell);
            cond(NE, call);
        }
        if (n.cond == 1) {
            tableCall(graphStubs().named, call);
            a.rawImm(d, kTrue);
        } else {
            stub(n.cond ? graphStubs().has : graphStubs().own);
            a.raw(0xF100001Fu | unsigned(kT3) << 5);  // cmp x17, #0
            cond(LT, call);
            a.rawImm(kT2, JSValue::boolean(false).bits);
            rrr(0xAA000000u, d, kT2, kT3);
        }
        a.bind(end);
        static_assert(JSValue::boolean(true).bits == (JSValue::boolean(false).bits | 1), "");
        later.push_back([this, r, d, has = n.cond != 0, &leave, &call, &end] {
            a.bind(call);
            const std::int32_t room = save(r);
            movX(0, kVm);
            movX(1, kT0);
            movX(2, kT1);
            if (has)
                a.rawImm(3, 2);
            cCall(has ? reinterpret_cast<std::uint64_t>(&scriptVmReflect) : reinterpret_cast<std::uint64_t>(&scriptVmSsaHasOwn));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, leave);
            movX(d, kT3);
            a.rawBranch(end);
        });
    }
    /// `TabWalk` and `TabStep`: by the shared code, or by the runtime where numbers are missing.
    void tableStep(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const bool walk = n.op == NOp::TabWalk;
        const graph::List<int> r = kept(keptFor(v));
        Label& leave = out(v);
        Label& call = labels.emplace_back();
        Label& end = labels.emplace_back();
        const auto failed = [this, walk](Label& to) {
            a.raw(0xF100001Fu | (walk ? 0u : 1u << 10) | unsigned(kT3) << 5);  // cmp x17, #0 or #1
            cond(walk ? LT : EQ, to);
        };
        if (walk) {
            movX(kT0, gpr(n.in[0], kT0));
            stub(graphStubs().walk);
            failed(call);
        } else {
            // The entry after number w is there, at w + 1 less the number of the first: of a table whose state is in its cell.
            const TableLayout t = tableLayout();
            const int o = gpr(n.in[0], kT0), w = gpr(n.in[1], kT1);
            const std::int32_t state = std::int32_t(JSObject::bytesFor(3));
            Label& other = labels.emplace_back();
            Label& past = labels.emplace_back();
            static_assert(cellflags::kHasRare && !(cellflags::kHasRare & (cellflags::kHasRare - 1)));
            ld(At::LdrB, 0, o, kHdrFlags);
            a.raw(0x72000000u | unsigned(32 - __builtin_ctz(cellflags::kHasRare)) % 32 << 16 | 0u << 5 | kZ);  // tst w0, #kHasRare
            cond(NE, other);
            ld(At::LdrB, 0, o, kHdrAux);
            cmpWI(0, 3);
            cond(NE, other);
            ld(At::LdrX, 2, o, state + t.entries);
            ld(At::LdrX, 3, o, state + t.entries + 8);
            cmpX(2, 3);
            cond(EQ, other);
            a.raw(0x31000400u | unsigned(w) << 5 | 1u);  // adds w1, w, #1
            cond(MI, other);  // (a state is an int32)
            ld(At::LdrX, 0, 2, t.seq);
            rrr(0xEB000000u, 0, 1, 0);  // subs x0, x1, x0
            cond(LO, other);
            rrr(0x8B001400u, 2, 2, 0);  // add x2, x2, x0, lsl #5
            cmpX(2, 3);
            cond(HS, past);
            ld(At::LdrX, 0, 2, t.seq);
            cmpX(0, 1);
            cond(NE, other);
            ld(At::LdrB, 0, 2, t.live);
            a.rawZero(false, false, 0, other);
            a.rawAdd(kT3, 2, 32);
            later.push_back([this, o, w, t, failed, &call, &end, &other, &past] {
                a.bind(past);
                ld(At::LdrX, 0, 3, t.seq - 32);
                cmpX(1, 0);
                a.rawImm(kT3, 0);
                a.rawCond(HI, end);
                a.bind(other);
                movX(kT1, w);
                movX(kT0, o);
                stub(graphStubs().step);
                failed(call);
                a.rawBranch(end);
            });
        }
        a.bind(end);
        movX(outG(v), kT3);
        later.push_back([this, r, walk, failed, &leave, &call, &end] {
            a.bind(call);
            const std::int32_t room = save(r);
            movX(walk ? 1 : 0, kT0);
            movX(walk ? 0 : 1, walk ? kVm : kT1);
            cCall(walk ? reinterpret_cast<std::uint64_t>(&scriptVmTableWalk) : reinterpret_cast<std::uint64_t>(&scriptVmTableStep));
            cAnswer(r, room);
            failed(leave);
            a.rawBranch(end);
        });
    }
    /// `TabVal`: the value of the entry that ends there, undefined for 0; with bit 0 of `aux` its key, with bit 1 a hole for 0.
    void tabValue(Id v)
    {
        const bool key = nd(v).aux & 1, hole = nd(v).aux & 2;
        const int e = gpr(nd(v).in[0], kT3), d = outG(v);
        Label& none = labels.emplace_back();
        Label& end = labels.emplace_back();
        a.rawZero(false, true, e, none);
        ld(At::LdrX, d, e, (key ? tableLayout().key : tableLayout().value) - 32);
        a.bind(end);
        later.push_back([this, d, hole, &none, &end] {
            a.bind(none);
            a.rawImm(d, hole ? kHole : kUndefined);
            a.rawBranch(end);
        });
    }
    /// `remainderOf` of a dividend that has no sign: in place where the quotient is exact enough.
    void remainder(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int x = fpr(n.in[0], kMod), y = fpr(n.in[1], kMod + 1), d = outF(v);
        Label &slow = labels.emplace_back(), &end = labels.emplace_back();
#if defined(__x86_64__)
        // (Not every x86-64 has a fused operation, without which it is not exact: the function does it.)
        (void)x, (void)y;
        a.rawBranch(slow);
#else
        fmovXD(kT3, x);
        cmpXI(kT3, 0);
        cond(LT, slow);
        a.raw(0x1E60C000u | unsigned(x) << 5 | unsigned(kMod));      // fabs
        a.raw(0x1E60C000u | unsigned(y) << 5 | unsigned(kMod + 1));
        rrr(0x1E601800u, kMod + 2, kMod, kMod + 1);                  // fdiv
        a.raw(0x1E65C000u | unsigned(kMod + 2) << 5 | unsigned(kMod + 2));  // frintz
        fmovXD(kT3, kMod + 2);
        a.rawImm(kT2, 0x4340000000000000ull);  // (2^53)
        cmpX(kT3, kT2);
        cond(HS, slow);
        a.raw(0x1F408000u | unsigned(kMod + 1) << 16 | unsigned(kMod) << 10 | unsigned(kMod + 2) << 5 | kVT);  // fmsub
        fcmp0(kVT);
        cond(LT, slow);  // (or no number)
        movD(d, kVT);
#endif
        a.bind(end);
        const std::uint32_t place = place_;
        later.push_back([this, v, d, place, &slow, &end] {
            a.bind(slow);
            const std::uint32_t was = place_;
            place_ = place;
            const graph::List<int> r = kept(keptFor(v));
            const std::int32_t room = save(r);
            graph::List<Move> m;
            for (int k = 0; k < 2; ++k) {
                Loc l = A.in(nd(v).in[k], place_);
                if (l < 0 && l > kFrameLoc && l != kNowhere)
                    l -= room / 8;  // (the stack has moved)
                if (l != 32 + k)
                    m.push_back({l, 32 + k, nd(v).in[k]});
            }
            moves(m);
            place_ = was;
            cCall(reinterpret_cast<std::uint64_t>(&graphRemainder));
            movD(kVT, 0);
            restore(r, room);
            movD(d, kVT);
            a.rawBranch(end);
        });
    }
    /// The root uid of the code the value runs when it is called, 0 for what is no script function.
    void functionUid(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int f = gpr(n.in[0], kT0), d = outG(v);
        const std::uint16_t t = nd(n.in[0]).type;
        Label &none = labels.emplace_back(), &end = labels.emplace_back();
        if (t != ty::Obj)
            checkType(f, ty::Cell, t && !(t & ~ty::Cell), none);
        ld(At::LdrB, kT3, f, kHdrCls);
        cmpWI(kT3, int(ObjClass::Function));
        cond(NE, none);
        ld(At::LdrW, d, f, kFnRoot);
        a.bind(end);
        later.push_back([this, d, &none, &end] {
            a.bind(none);
            a.rawImm(d, 0);
            a.rawBranch(end);
        });
    }
    /// `Op::ProxyPart`: `aux` 0 the `get` trap, where the handler's `TrapSet` says it is, 1 the handler, 2 the target.
    void proxyPartOf(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int o = gpr(n.in[0], kT0), d = outG(v, kT1);
        const std::uint16_t t = nd(n.in[0]).type;
        Label &none = labels.emplace_back(), &end = labels.emplace_back(), &ask = labels.emplace_back();
        if (t != ty::Obj)
            checkType(o, ty::Cell, t && !(t & ~ty::Cell), none);
        ld(At::LdrB, kT3, o, kHdrCls);
        cmpWI(kT3, std::int32_t(ObjClass::Proxy));
        cond(NE, none);
        if (n.aux) {
            ld(At::LdrX, d, o, n.aux == 1 ? kProxyHandler : kProxyTarget);
        } else {
            // (`d`: who has the trap. What is no function goes no further.)
            constexpr std::int32_t slot = std::int32_t(offsetof(TrapSet, slot) + TrapSet::kGet * sizeof(TrapSet::Slot));
            Label valid, own, slots, have;
            ld(At::LdrX, kT2, o, kProxyTraps);
            a.rawZero(false, true, kT2, ask);
            ld(At::LdrX, d, o, kProxyHandler);
            ld(At::LdrW, kT3, d, 0);
            ld(At::LdrW, kT0, kT2, std::int32_t(offsetof(TrapSet, shape)));  // (the proxy is not wanted any more)
            cmpW(kT3, kT0);
            cond(NE, ask);
            ld(At::LdrB, kT3, kT2, slot + kTrapKnown);
            a.rawZero(false, false, kT3, ask);
            ld(At::LdrX, kT3, kT2, slot + kTrapValidity);
            a.rawZero(false, true, kT3, valid);
            ld(At::LdrW, kT3, kT3, kValidityValid);
            a.rawZero(false, false, kT3, ask);
            a.bind(valid);
            ld(At::LdrX, kT3, kT2, slot + kTrapHolder);
            a.rawZero(false, true, kT3, own);
            movX(d, kT3);
            a.bind(own);
            ld(At::LdrW, kT2, kT2, slot + std::int32_t(offsetof(TrapSet::Slot, index)));
            cmpWI(kT2, std::int32_t(VM::kMegaAbsent));
            cond(EQ, none);
            ld(At::LdrB, kT3, d, kHdrAux);
            cmpW(kT2, kT3);
            cond(HS, slots);
            rrr(0x8B000C00u, kT2, d, kT2);  // add x, x, x, lsl 3
            ld(At::LdrX, d, kT2, kObjInline);
            a.rawBranch(have);
            a.bind(slots);
            rrr(0x4B000000u, kT2, kT2, kT3);  // sub w, w, w
            ld(At::LdrX, d, d, kObjSlots);
            rrr(0x8B000C00u, kT2, d, kT2);
            ld(At::LdrX, d, kT2, 0);
            a.bind(have);
        }
        a.bind(end);
        const std::uint32_t place = place_;
        later.push_back([this, v, d, place, &none, &end, &ask] {
            a.bind(none);
            a.rawImm(d, kUndefined);
            a.rawBranch(end);
            if (nd(v).aux)
                return;
            a.bind(ask);
            const std::uint32_t was = place_;
            place_ = place;
            const int x = gpr(nd(v).in[0], kT0);
            const List<int> r = kept(keptFor(v));
            const std::int32_t room = save(r);
            place_ = was;
            movX(1, x);
            movX(0, kVm);
            a.rawImm(2, 0);
            cCall(reinterpret_cast<std::uint64_t>(&scriptVmSsaProxyPart));
            cAnswer(r, room);
            movX(d, kT3);
            a.rawBranch(end);
        });
    }
    /// `Op::TrapResult`: out where the target of the proxy may not let its trap answer anything for the name `imm`.
    void proxyOpen(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const int o = gpr(n.in[0], kT0);
        Label &ask = labels.emplace_back(), &end = labels.emplace_back();
        ld(At::LdrX, kT3, o, kProxyTarget);
        ld(At::LdrX, kT3, kT3, 0);
        // (A target known to limit none: `VM::openTargets`.)
        std::uint32_t f = 0;
        A64::rawLogical(std::extent_v<decltype(VM::openTargets)> - 1, false, &f);
        a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT2);
        rrr(0x8B000C00u, kT2, kVm, kT2);
        ld(At::LdrX, kT2, kT2, kVmOpenTargets);
        cmpX(kT2, kT3);
        cond(NE, ask);
        a.bind(end);
        const std::uint32_t place = place_;
        Label& bad = out(v);
        later.push_back([this, v, place, &ask, &end, &bad] {
            a.bind(ask);
            const std::uint32_t was = place_;
            place_ = place;
            const int x = gpr(nd(v).in[0], kT0);
            const List<int> r = kept(keptFor(v));
            const std::int32_t room = save(r);
            place_ = was;
            movX(1, x);
            movX(0, kVm);
            a.rawImm(2, nd(v).imm);
            cCall(reinterpret_cast<std::uint64_t>(&scriptVmSsaTrapOpen));
            cAnswer(r, room);
            a.rawZero(false, true, kT3, bad);
            a.rawBranch(end);
        });
    }
    /// `push` of one value and `pop` of an array: here, or by the runtime with the frame made whole.
    void arrCall(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const bool push = n.aux != 0, two = n.aux == 2;  // (`two`: `push(a, b)`)
        Label& again = labels.emplace_back();
        a.bind(again);
        const int o = gpr(n.in[0], kT0), x = push ? gpr(n.in[1], kT1) : 0, d = outG(v);
        const Loc ol = A.out(v);
        Label& cold = labels.emplace_back();
        Label& back = labels.emplace_back();
        const auto any = [this, o, x, d, push, bc = n.bc, &cold] {
            movX(1, o);
            if (push)
                movX(0, x);
            B.arrayPushPop(bc, push, cold);
            movX(d, 8);
        };
        if (n.flag & kFRest) {
            // A plain array with room; the others after the code.
            Label& other = two ? cold : labels.emplace_back();
            holes(o, n.bc, other, true);
            static_assert(kHdrCls == kHdrFlags + 1);
            ld(At::LdrH, kT3, o, kHdrFlags);
            a.rawImm(kT2, 0xFF00u | cellflags::kFrozen | cellflags::kNotExtensible);
            rrr(0x0A000000u, kT3, kT3, kT2);
            cmpWI(kT3, std::int32_t(ObjClass::Array) << 8);
            cond(NE, other);
            ld(At::LdrW, 1, o, kArrayLength);
            ld(At::LdrW, kT3, o, kArrayCapacity);
            if (two)
                a.raw(0x11000400u | 1u << 5 | 8u);  // add w8, w1, 1
            cmpW(two ? 8 : 1, kT3);
            cond(HS, cold);
            packed(o, 1, x, nd(n.in[1]).type);
            ld(At::LdrX, 2, o, kArrayElems);
            a.rawMemAt(At::StrX, x, 2, 1);
            if (two) {
                movX(1, 8);
                const int y = gpr(n.in[3], kT1);
                packed(o, 1, y, nd(n.in[3]).type);
                a.rawMemAt(At::StrX, y, 2, 1);
            }
            a.raw(0x11000400u | 1u << 5 | 3u);  // add w3, w1, 1
            ld(At::StrW, 3, o, kArrayLength);
            if ((!nd(n.in[1]).type || (nd(n.in[1]).type & ty::Cell)) ||
                (two && (!nd(n.in[3]).type || (nd(n.in[3]).type & ty::Cell))))
                writeBarrier(o);
            rrr(0xAA000000u, d, 3, kTag);
            if (!two)
                later.push_back([this, any, &other, &back] {
                    a.bind(other);
                    any();
                    a.rawBranch(back);
                });
        } else {
            any();
        }
        a.bind(back);
        const std::uint64_t live = A.across[place_] & ~(ol >= 0 ? 1ull << ol : 0);
        const std::uint32_t place = place_, bc = n.bc;
        later.push_back([this, v, push, live, place, bc, d, &again, &cold, &back] {
            a.bind(cold);
            const std::uint32_t was = place_;
            place_ = place;
            if (push) {
                // A plain array that is full: more room, and the same again.
                Label no;
                const int full = gpr(nd(v).in[0], kT0);
                std::uint32_t f = 0;
                ld(At::LdrB, kT3, full, kHdrCls);
                A64::rawLogical(0x3F, false, &f);
                a.raw(0x12000000u | f | unsigned(kT3) << 5 | kT3);
                cmpWI(kT3, int(ObjClass::Array));
                cond(graph::NE, no);
                ld(At::LdrW, kT3, full, kArrayLength);
                ld(At::LdrW, kT2, full, kArrayCapacity);
                cmpW(kT3, kT2);
                cond(graph::NE, no);  // (as when `two` have room for one)
                moreRoom(v, again, no);
                a.bind(no);
            }
            frameOf(v, true);
            place_ = was;
            // (The instruction's register may be the place of a value that lives on: as it was after.)
            const std::int32_t slot = 8 * code.code[bc].a;
            const graph::List<int> r = kept(live);
            const std::int32_t room = save(r);
            a.reserveStack(16);
            ld(At::LdrX, kT3, kRegs, slot);
            a.rawMem(At::StrX, kT3, kSp, 0);
            movX(0, kVm);
            a.rawImm(1, bc);
            cCall(reinterpret_cast<std::uint64_t>(&helperThunk<jitArrayPushPop>));
            ld(At::LdrX, kT2, kRegs, slot);
            a.rawMem(At::LdrX, kT3, kSp, 0);
            ld(At::StrX, kT3, kRegs, slot);
            a.aluI(0, RSP, 16);
            movX(kT3, 8);
            movX(kT1, kT2);
            restore(r, room);
            cmpWI(kT3, 1);
            cond(NE, B.exception(bc));
            movX(d, kT1);
            a.rawBranch(back);
        });
    }

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    /// GRAPH_COUNT: how often each template ran, by instruction, printed as the process ends.
    struct Counted
    {
        std::string what;
        std::uint64_t n = 0;
    };
    static std::deque<Counted>& counted()
    {
        static std::deque<Counted>& all = *[] {
            std::atexit([] {
                std::map<std::string, std::uint64_t> sum;
                for (const Counted& c : counted())
                    sum[c.what] += c.n;
                for (const auto& [what, n] : sum)
                    std::fprintf(stderr, "ran %llu %s\n", static_cast<unsigned long long>(n), what.c_str());
            });
            return new std::deque<Counted>;
        }();
        return all;
    }
    void countRun(std::uint32_t i, const char* how)
    {
        if (maps())
            marks.emplace_back(std::uint32_t(a.here()), std::string("T_") + opName(code.code[i].opcode()));
        static const bool on = std::getenv("GRAPH_COUNT") != nullptr;
        if (!on)
            return;
        const Ins& in = code.code[i];
        std::string s = std::string(how) + opName(in.opcode());
        const auto atom = [&](std::uint32_t k) {
            const JSValue v = JSValue::cell(reinterpret_cast<CellPtr>(const_cast<void*>(static_cast<const void*>(code.atoms[k]))));
            return isString(v) ? "." + toUtf8(asStringCell(v.asCell())->text()) : std::string("[symbol]");
        };
        if (in.opcode() == Op::GetProp)
            s += atom(in.c);
        if (in.opcode() == Op::PutProp || in.opcode() == Op::InitProp || in.opcode() == Op::FieldInit)
            s += in.b < code.atoms.size() ? atom(in.b) : "";
        if (in.opcode() == Op::GetElem || in.opcode() == Op::PutElem)
            s += " prof " + std::to_string(i < code.elemProf.size() ? code.elemProf[i] : 0) + " notes " + std::to_string(i < X.notes.size() ? X.notes[i] : 0);
        if (in.opcode() == Op::Call || in.opcode() == Op::New) {
            const JSValue g = B.guessBefore(i, in.b);
            if (isFunction(g)) {
                const JSValue nm = getProperty(B.vm_, g, B.vm_.atoms.name);
                s += std::string(static_cast<JSFunction*>(asObject(g))->flags & JSFunction::kNative ? " native " : " script ") + (isString(nm) ? toUtf8(asString(nm)->text()) : "?");
            } else {
                for (std::uint32_t j = i; j-- > 0;)
                    if (code.code[j].a == in.b && code.code[j].opcode() != Op::Cache) {
                        s += code.code[j].opcode() == Op::GetProp ? " " + atom(code.code[j].c) : std::string(" by ") + opName(code.code[j].opcode());
                        break;
                    }
            }
            s += " argc " + std::to_string(in.c);
        }
        counted().push_back({s + "  in " + mapName(&code) + "@" + std::to_string(i), 0});
        a.rawImm(kT3, reinterpret_cast<std::uint64_t>(&counted().back().n));
        ld(At::LdrX, kT2, kT3, 0);
        addXI(kT2, kT2, 1);
        ld(At::StrX, kT2, kT3, 0);
    }
#else
    void countRun(std::uint32_t, const char*) {}
#endif
    /// The template of instruction `i`, out of line for the VM's thread to write: it looks at caches, shapes and functions.
    /// Then what follows here, or `way`.
    void outOfLine(std::uint32_t i, Label* way = nullptr)
    {
        Label& there = labels.emplace_back();
        Label& back = labels.emplace_back();
        a.rawBranch(there);
        a.bind(back);
        last.push_back([this, i, way, &there, &back] {
            a.bind(there);
            countRun(i, "");
            Label& done = labels.emplace_back();
            B.back_ = &done;
            B.way_ = way;
            B.emit(i);
            B.back_ = B.way_ = nullptr;
            a.bind(done);
            a.rawBranch(back);
        });
    }
    void generic(Id v) { outOfLine(nd(v).bc); }
    void callJs(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const std::uint32_t i = n.bc;
        const Ins& in = code.code[i];
        if (!n.imm)
            return callAny(v);
        const auto known = std::find_if(seen.callees.begin(), seen.callees.end(), [&](const GraphSeen::Callee& k) { return k.uid == n.imm; });
        if (known == seen.callees.end()) {
            why = "a callee is gone";
            return;
        }
        const GraphSeen::Callee& c = *known;
        CodeBlock* const C = c.code;  // (only its address: the program goes on meanwhile)
        const bool made = n.cond == 1;
        const unsigned shift = n.cond == graph::kShifted, base = in.b + shift, argc = in.c - shift;
        Label& slow = labels.emplace_back();
        Label& end = labels.emplace_back();
        // Another function than the likely one (or its code made anew): called as any.
        Label& other = labels.emplace_back();
        const bool any = !made && in.opcode() == Op::Call;
        B.pollSites_.emplace_back(a.patchSite(), &outWith(v, 0, 2));
        a.nop();
        const bool counts = std::find(seen.counted.begin(), seen.counted.end(), i) != seen.counted.end();
        // The function in x8, `this` in x4, two arguments in x5 and x10.
        const Node& f = nd(n.in[0]);
        const bool sure = f.op == NOp::KTag && isFunction(JSValue::raw(f.imm)) &&
                          __atomic_load_n(&static_cast<JSFunction*>(asObject(JSValue::raw(f.imm)))->code, __ATOMIC_RELAXED) == C;
        {
            static constexpr int to[4] = {8, 4, 5, 10};
            graph::List<Move> m;
            for (int k = 0; k < 4; ++k) {
                const Loc l = isK(nd(n.in[k]).op) ? kNowhere : A.in(n.in[k], place_);
                if (l != to[k])
                    m.push_back({l, to[k], n.in[k]});
            }
            moves(m);
        }
        const bool frameKnown = f.type == ty::Obj;
        if (sure) {
            a.movImm(RCX, reinterpret_cast<std::uint64_t>(C));
            a.cmp(RCX, mem(RAX, kFnCode));
            a.jcc(CNE, any ? other : slow);
        } else {
            if (!frameKnown) {
                a.test(RAX, R15);
                a.jcc(CNE, slow);
            }
            isFunctionCell(slow);
            a.mov(RCX, mem(RAX, kFnCode));
            a.test(RCX, RCX);
            a.jcc(CE, slow);
            a.movImm(RDX, c.uid);
            a.cmp(RDX, mem(RCX, kCbUid));
            a.jcc(CNE, any ? other : slow);
        }
        if (counts) {
            // (One call in 4096 goes the long way, which may find the callee worth taking in.)
            a.mov32(RDX, mem(R12, kVmTicks));
            a.aluI32(5, RDX, 1);
            a.jcc(CBE, slow);
            a.mov32(mem(R12, kVmTicks), RDX);
        }
        a.mov(RDX, mem(RCX, made ? kCbTier1 : kCbArgsEntry));
        a.test(RDX, RDX);
        a.jcc(CE, slow);
        if (const bool regs = c.flags & CodeBlock::kRestRegs; (c.flags & CodeBlock::kNeedsArgs) || (regs && argc >= c.params)) {
            argumentsFor(c.flags, base, argc, !(c.flags & CodeBlock::kRestOnly) ? 0u : regs ? c.params - CodeBlock::kRestRoom - 1u : c.params, slow);
            const unsigned at = regs ? c.params : c.params + 1u;
            a.mov(B.R(base + 1 + at), RAX);
            if (at <= 2)
                a.mov(at == 1 ? R9 : R11, RAX);  // (its first registers are taken from these)
            a.mov(RAX, B.R(base));
            a.mov(RCX, mem(RAX, kFnCode));
            a.mov(RDX, mem(RCX, kCbArgsEntry));
        }
        a.movI8(mem(RCX, kCbAge), 0);
        a.lea(RDI, B.R(base + 1));
        a.lea(RSI, mem(R13, std::int32_t(sizeof(Frame))));
        a.mov(mem(RSI, kFrameCode), RCX);
        a.mov(mem(RSI, kFrameFn), RAX);
        if (made)
            a.mov(mem(RDI, 0), R8);  // (the object made for `new`)
        for (unsigned r = 1 + argc; r <= c.params; ++r)
            a.mov(mem(RDI, std::int32_t(8 * r)), std::int32_t(kUndefined));
        if (c.plainThis && nd(n.in[1]).type != ty::Obj) {
            Label& primitive = labels.emplace_back();
            Label& fine = labels.emplace_back();
            a.test(R8, R15);
            a.jcc(CNE, primitive);
            a.cmpI8(mem(R8, kHdrKind), kObjectKind);
            a.jcc(CNE, slow);
            a.bind(fine);
            JSObject* global = seen.global;
            later.push_back([this, base, global, &primitive, &fine, &slow] {
                // No `this`: the global object. A primitive one is the long way's.
                a.bind(primitive);
                a.mov(RAX, R8);
                a.aluI(4, RAX, -9);
                a.cmpI(RAX, std::int32_t(kNull));
                a.jcc(CNE, slow);
                a.movImm(R8, reinterpret_cast<std::uint64_t>(global));
                a.mov(B.R(base + 1), R8);
                a.jmp(fine);
            });
        }
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&code.code[i + 1]));
        a.mov(mem(R13, kFramePc), RAX);
        a.lea(RAX, mem(RSI, std::int32_t(sizeof(Frame))));
        a.mov(mem(R12, kVmFrameTop), RAX);
        a.mov(mem(RSI, kFramePc), 0);
        a.mov(mem(RSI, kFrameR), RDI);
        calledFrom((std::uint64_t(argc) << 32) | in.a, made ? 0x101 : 0x100);
        if (c.newTarget) {
            if (made) {
                a.movImm(RAX, f.imm);
                a.mov(mem(RSI, kFrameNewTarget), RAX);
            } else {
                a.mov(mem(RSI, kFrameNewTarget), std::int32_t(kUndefined));
            }
            a.mov(mem(RSI, kFrameGen), std::int32_t(kUndefined));
        }
        a.mov(RAX, R8);
        a.mov(RCX, R9);
        if (made)
            a.mov(R9, mem(RDX, kTierCtor));
        else
            a.mov(R9, RDX);
        a.mov(RDX, R11);
        a.callReg(R9);
        a.test(RAX, RAX);
        a.jcc(CE, B.exception(i));
        a.bind(end);
        if (any)
            later.push_back([this, v, argc, &other, &slow, &end] {
                Label& more = labels.emplace_back();
                Label& filled = labels.emplace_back();
                a.bind(other);
                anyScript(v, slow, more, filled, nd(v).cond != graph::kShifted);
                a.jmp(end);
                fillUp(argc, more, filled);
            });
        last.push_back([this, i, &slow, &end, dst = in.a] { longWay(i, slow, end, dst); });
        movX(outG(v), 8);
    }
    /// What `captureArgumentsFor` makes for a callee with `flags` of a call's arguments from `from` on, in x8; no room: `slow`.
    /// Uses the registers of `allocArray`.
    void argumentsFor(std::uint32_t flags, unsigned base, unsigned argc, unsigned from, Label& slow)
    {
        const bool rest = flags & CodeBlock::kRestOnly, callee = !rest && (flags & CodeBlock::kArgsCallee);
        const unsigned n = argc > from ? argc - from : 0;
        const std::uint32_t places = rest ? std::max(n, JSArray::kSmall) : std::max((n + 1) & ~1u, 2u);
        if (callee) {
            a.cmpI32(mem(R12, B.vmOffset(&B.vm_.argumentsCalleeShape)), 0);
            a.jcc(CE, slow);
        }
        B.allocArray(slow, rest ? ObjClass::Array : ObjClass::Arguments, 0, places, 0, callee ? sizeof(SlotsHeader) + 8 : 0);
        for (unsigned k = 0; k < n; ++k) {
            a.mov(RDX, B.R(base + 2 + from + k));
            a.mov(mem(RAX, std::int32_t(offsetof(JSArray, small) + 8 * k)), RDX);
        }
        if (n)
            a.mov32(mem(RAX, kArrayLength), std::int32_t(n));
        if (callee) {
            // (Its one property has a place in the cell too, as in `captureArguments`.)
            const auto header = std::int32_t(JSArray::bytesFor(places));
            a.mov(mem(RAX, header + std::int32_t(offsetof(SlotsHeader, rare))), 0);
            a.movImm(RDX, std::uint64_t(2) << 32 | 1);
            a.mov(mem(RAX, header + std::int32_t(offsetof(SlotsHeader, capacity))), RDX);
            a.mov(RDX, B.R(base));
            a.mov(mem(RAX, header + std::int32_t(sizeof(SlotsHeader))), RDX);
            a.lea(RDX, mem(RAX, header + std::int32_t(sizeof(SlotsHeader))));
            a.mov(mem(RAX, kObjSlots), RDX);
            a.mov32(RDX, mem(R12, B.vmOffset(&B.vm_.argumentsCalleeShape)));
            a.mov32(mem(RAX, 0), RDX);
        }
    }
    /// The call of a function in JavaScript that is not known: what its code asks for is looked up. One that asks for more than
    /// a frame, and a native one, go the long way.
    void callAny(Id v)
    {
        using namespace graph;
        const Node& n = nd(v);
        const std::uint32_t i = n.bc;
        const Ins& in = code.code[i];
        const unsigned argc = in.c - (n.cond == graph::kShifted);
        Label& slow = labels.emplace_back();
        Label& end = labels.emplace_back();
        Label& more = labels.emplace_back();
        Label& filled = labels.emplace_back();
        B.pollSites_.emplace_back(a.patchSite(), &outWith(v, 0, 2));
        a.nop();
        {
            static constexpr int to[4] = {8, 4, 5, 10};
            graph::List<Move> m;
            for (int k = 0; k < 4; ++k) {
                const Loc l = isK(nd(n.in[k]).op) ? kNowhere : A.in(n.in[k], place_);
                if (l != to[k])
                    m.push_back({l, to[k], n.in[k]});
            }
            moves(m);
        }
        anyScript(v, slow, more, filled);
        a.bind(end);
        later.push_back([this, argc, &more, &filled] { fillUp(argc, more, filled); });
        last.push_back([this, i, &slow, &end, dst = in.a] { longWay(i, slow, end, dst); });
        movX(outG(v), 8);
    }
    /// Two words of the new frame, in x1: where the answer goes with how many arguments there are, and how it was entered.
    void calledFrom(std::uint64_t to, std::uint32_t how)
    {
        static_assert(kFrameRetDst % 8 == 0 && kFrameEntry - 1 == kFrameRetDst + 8);
        a.rawImm(8, to);
        a.rawImm(kFillReg, how);
        a.raw(0xA9000000u | unsigned(kFrameRetDst / 8) << 15 | unsigned(kFillReg) << 10 | 1u << 5 | 8u);  // stp x8, x17, [x1, #retDst]
    }
    /// On when the cell in x8 is a function.
    void isFunctionCell(Label& no)
    {
        static_assert(kHdrKind == kHdrCls + 1);
        a.cmpI16(mem(RAX, kHdrCls), std::uint16_t(kObjectKind << 8 | unsigned(ObjClass::Function)));
        a.jcc(CNE, no);
    }
    /// The function in x8, `this` in x4, two arguments in x5 and x10: called when it is one of JavaScript that asks for a frame
    /// only, else to `slow`. `more`: to `fillUp`. `note`: the site's profile hears of it (`noteCallee`).
    void anyScript(graph::Id v, Label& slow, Label& more, Label& filled, bool note = false)
    {
        using namespace graph;
        const Node& n = nd(v);
        const std::uint32_t i = n.bc;
        const Ins& in = code.code[i];
        const unsigned shift = n.cond == graph::kShifted, base = in.b + shift, argc = in.c - shift;
        // Most ask for nothing but a frame (`CodeBlock::kBare`; a native has no code): the others are looked at behind.
        Label &all = labels.emplace_back(), &known = labels.emplace_back();
        if (nd(n.in[0]).type != ty::Obj) {
            a.test(RAX, R15);
            a.jcc(CNE, slow);
        }
        isFunctionCell(slow);
        a.mov(RCX, mem(RAX, kFnCode));
        a.test(RCX, RCX);
        a.jcc(CE, slow);
        a.mov32(RSI, mem(RCX, kCbFlags));
        a.testI(RSI, CodeBlock::kBare);
        a.jcc(CE, all);
        if (nd(n.in[1]).type != ty::Obj) {
            // (Only an object, or a function that takes `this` as it comes.)
            Label& fine = labels.emplace_back();
            a.testI(RSI, CodeBlock::kPlainThis);
            a.jcc(CE, fine);
            B.needObject(R8, slow);
            a.bind(fine);
        }
        a.bind(known);
        later.push_back([this, argc, object = nd(n.in[1]).type == ty::Obj, &slow, &all, &known] {
            a.bind(all);
            B.testScriptHere(mem(RAX, kFnFlags), RSI);
            a.jcc(CNE, slow);
            a.mov(RDX, mem(RCX, kCbArgsEntry));
            a.test(RDX, RDX);
            a.jcc(CE, slow);
            a.testI32(mem(RCX, kCbFlags), std::int32_t(CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kNeedsArgs | CodeBlock::kArgCount |
                                                       CodeBlock::kClassConstructor | CodeBlock::kProgram | (argc > CodeBlock::kRestRoom ? std::uint32_t(CodeBlock::kRestRegs) : 0u)));
            a.jcc(CNE, slow);
            a.cmpI32(mem(RCX, kCbNregs), std::int32_t(kAnyCalleeRegs));
            a.jcc(CA, slow);
            if (!object) {
                a.testI32(mem(RCX, kCbFlags), CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis);
                a.jcc(CNE, known);
                B.needObject(R8, slow);
            }
            a.jmp(known);
        });
        if (note) {
            B.noteCalled(i);
            a.mov(R8, B.R(base + 1));
            if (argc >= 1)
                a.mov(R9, B.R(base + 2));
            else
                a.movImm(R9, kUndefined);
            if (argc >= 2)
                a.mov(R11, B.R(base + 3));
            else
                a.movImm(R11, kUndefined);
        }
        if (note || std::find(seen.counted.begin(), seen.counted.end(), i) != seen.counted.end()) {
            // (As in `callJs`; and what is called in place of the likely function may be worth taking in: `noteHotCallee`.)
            a.mov32(RSI, mem(R12, kVmTicks));
            a.aluI32(5, RSI, 1);
            a.jcc(CBE, slow);
            a.mov32(mem(R12, kVmTicks), RSI);
        }
        a.mov(RDX, mem(RCX, kCbArgsEntry));
        a.movI8(mem(RCX, kCbAge), 0);
        a.lea(RDI, B.R(base + 1));
        a.movzx16(RSI, mem(RCX, kCbNparams));
        a.aluI32(7, RSI, std::int32_t(argc));
        a.jcc(CA, more);
        a.bind(filled);
        a.lea(RSI, mem(R13, std::int32_t(sizeof(Frame))));
        a.mov(mem(RSI, kFrameCode), RCX);
        a.mov(mem(RSI, kFrameFn), RAX);
        a.movImm(RAX, reinterpret_cast<std::uint64_t>(&code.code[i + 1]));
        a.mov(mem(R13, kFramePc), RAX);
        a.lea(RAX, mem(RSI, std::int32_t(sizeof(Frame))));
        a.mov(mem(R12, kVmFrameTop), RAX);
        a.mov(mem(RSI, kFramePc), 0);
        a.mov(mem(RSI, kFrameR), RDI);
        calledFrom((std::uint64_t(argc) << 32) | in.a, 0x100);
        a.mov(mem(RSI, kFrameNewTarget), std::int32_t(kUndefined));
        a.mov(mem(RSI, kFrameGen), std::int32_t(kUndefined));
        a.mov(RAX, R8);
        a.mov(RCX, R9);
        a.mov(R9, RDX);
        a.mov(RDX, R11);
        a.callReg(R9);
        a.test(RAX, RAX);
        a.jcc(CE, B.exception(i));
    }
    /// Undefined for the parameters there is no argument for: x1 of them are named, from the last one down.
    void fillUp(unsigned argc, Label& more, Label& filled)
    {
        Label loop;
        a.bind(more);
        a.rawImm(kFillReg, kUndefined);
        a.bind(loop);
        a.raw(0xF8217800u | unsigned(kFillReg));  // str x17, [x0, x1, lsl #3]
        a.raw(0x71000421u);                  // subs w1, w1, #1
        cmpWI(1, argc);
        cond(graph::HI, loop);
        a.rawBranch(filled);
    }
    /// The call `i` in the shared code of all its kinds (else its template, whose result is in `dst`).
    void longWay(std::uint32_t i, Label& slow, Label& end, unsigned dst)
    {
        a.bind(slow);
        // (Bound functions the template runs itself.)
        const bool bound = i < code.callTargetAt.size() && code.callTargetAt[i] && code.callTargets[code.callTargetAt[i] - 1].viaBound;
        if ((code.code[i].opcode() == Op::Call || code.code[i].opcode() == Op::New) && !bound && B.callSite(i, B.exception(i))) {
            a.jmp(end);
            return;
        }
        countRun(i, "slow ");
        Label& back = labels.emplace_back();
        B.back_ = &back;
        B.emit(i);
        B.back_ = nullptr;
        a.bind(back);
        a.mov(RAX, B.R(dst));
        a.jmp(end);
    }
    /// A jump the runtime decides: what it is, as `kStepJump` or `kStepFall`, in x8.
    // ---- blocks ----
    bool argsInRegs = false;
    graph::List<std::uint32_t> order_{};
    std::vector<std::uint32_t> forget_{};  ///< the blocks that `forgetDead` is at the end of
    graph::List<std::uint32_t> go_{};  ///< per block: where a jump to it goes (past blocks with nothing in them)
    Label& way(std::uint32_t s) { return at_[go_[s]]; }
    /// Where a jump to `s` goes in the end.
    bool forgets(std::uint32_t b) const { return std::find(forget_.begin(), forget_.end(), b) != forget_.end(); }
    std::uint32_t past(std::uint32_t s) const
    {
        for (std::size_t k = 0; k < G.blocks.size(); ++k) {
            const graph::GBlock& b = G.blocks[s];
            const Id lastOne = b.code.back();
            if (s == 0 || b.header || forgets(s) || nd(lastOne).op != NOp::Jump || nd(lastOne).state != kNo || !A.atStart[s].empty() || !A.atEnd[s].empty() ||
                !A.before[A.placeOf[lastOne]].empty())
                return s;
            for (Id v : b.code)
                if (v != lastOne && nd(v).op != NOp::Proof)
                    return s;
            s = b.succs[0];
        }
        return s;
    }
    void jumpTo(std::uint32_t s, std::uint32_t next)
    {
        if (go_[s] != next)
            a.rawBranch(way(s));
    }
    void branchTo(int c, const graph::GBlock& b, std::uint32_t next)
    {
        if (go_[b.succs[0]] == next) {
            cond(c ^ 1, way(b.succs[1]));
        } else {
            cond(c, way(b.succs[0]));
            jumpTo(b.succs[1], next);
        }
    }
    /// On at the way `w17` says (below `ways.size()`) of a table of jumps. Clobbers `tmp`.
    void jumpTable(const graph::List<Label*>& ways, int tmp)
    {
        Label table;
        a.rawAddress(tmp, table);
        a.raw((a.kJumpBytes == 8 ? 0x8B204C00u : 0x8B204800u) | unsigned(kT3) << 16 | unsigned(tmp) << 5 | unsigned(tmp));  // add tmp, tmp, w17, uxtw
        a.raw(0xD61F0000u | unsigned(tmp) << 5);                                                                          // br
        a.align(a.kJumpBytes);
        a.bind(table);
        for (Label* l : ways) {
            a.rawBranch(*l);
            a.align(a.kJumpBytes);
        }
    }
    void switchTo(Id v, const graph::GBlock& bl)
    {
        using namespace graph;
        const Node& n = nd(v);
        const SwitchTable& s = G.switches[n.aux];
        const std::size_t count = s.keys.size();
        Label& rest = way(bl.succs.back());
        int x = gpr(n.in[0], kT0);
        if (s.strings) {
            Label& look = labels.emplace_back();
            Label& have = labels.emplace_back();
            tstX(x, kNotCell);
            cond(NE, rest);
            movX(kT1, x);
            // (An object has something else where other cells have their kind.)
            testStringTag(a, kT3, x);
            cond(EQ, have);
            ld(At::LdrB, kT3, x, kStrInterned);
            a.rawZero(false, false, kT3, look);
            a.bind(have);
            const graph::List<int> r = kept(A.across[place_]);
            later.push_back([this, r, lengths = s.lengths, &look, &have, &rest] {
                a.bind(look);
                if (lengths) {
                    ld(At::LdrW, kT3, kT1, kStrLength);
                    cmpWI(kT3, 63);
                    cond(HI, rest);
                    a.rawImm(kT2, lengths);
                    rrr(0x9AC02400u, kT2, kT2, kT3);  // lsr
                    std::uint32_t f = 0;
                    A64::rawLogical(1, false, &f);
                    a.raw(0x72000000u | f | unsigned(kT2) << 5 | kZ);
                    cond(EQ, rest);
                }
                const std::int32_t room = save(r);
                movX(0, kT1);
                movX(1, kVm);
                cCall(reinterpret_cast<std::uint64_t>(&graphNameOf));
                movX(kT1, 8);
                restore(r, room);
                a.rawZero(true, true, kT1, have);
                a.rawBranch(rest);
            });
            x = kT1;
        }
        std::uint64_t least = s.keys[0], most = s.keys[0];
        for (std::uint64_t k : s.keys)
            least = std::min(least, k), most = std::max(most, k);
        graph::List<Label*> ways;
        if (!s.cells && std::int64_t(std::int32_t(most)) - std::int32_t(least) >= 0 && most - least < 4 * count + 8) {
            ways.assign(std::size_t(most - least + 1), &rest);
            for (std::size_t k = 0; k < count; ++k)
                ways[std::size_t(s.keys[k] - least)] = &way(bl.succs[k]);
            a.rawImm(kT2, std::uint32_t(least));
            a.raw(0x4B000000u | unsigned(kT2) << 16 | unsigned(x) << 5 | unsigned(kT3));  // sub w17, x, w16
            cmpWI(kT3, std::int32_t(ways.size()));
            cond(HS, rest);
            jumpTable(ways, kT2);
            return;
        }
        // The key as 32 bits in w16, its hash in w17.
        if (s.cells) {
            a.rawImm(kT2, least);
            rrr(0xCB000000u, kT2, x, kT2);
            a.raw(0xD360FC00u | unsigned(kT2) << 5 | unsigned(kT3));  // lsr x17, x16, 32
            a.rawZero(true, true, kT3, rest);
        } else {
            least = 0;
            a.raw(0x2A0003E0u | unsigned(x) << 16 | unsigned(kT2));
        }
        unsigned bits = 4;
        while ((1u << bits) < 2 * count)
            ++bits;
        const auto hash = [&](std::uint32_t by, std::uint64_t key) { return (std::uint32_t(key - least) * by) >> (32 - bits); };
        std::uint32_t by = 0;
        std::size_t best = ~std::size_t(0);
        std::vector<std::uint8_t> full;
        for (std::uint32_t t = 0, m = 0x9E3779B1u; t < 32; ++t, m = m * 0x915F77F5u + 0x6D2B79F4u) {
            full.assign(std::size_t(1) << bits, 0);
            std::size_t together = 0;
            for (std::uint64_t k : s.keys)
                together += full[hash(m | 1, k)]++;
            if (together < best)
                best = together, by = m | 1;
        }
        std::vector<std::vector<std::size_t>> in(std::size_t(1) << bits);
        for (std::size_t k = 0; k < count; ++k)
            in[hash(by, s.keys[k])].push_back(k);
        for (const auto& few : in)
            ways.push_back(few.empty() ? &rest : &labels.emplace_back());
        a.rawImm(kT0, by);
        a.raw(0x1B007C00u | unsigned(kT0) << 16 | unsigned(kT2) << 5 | unsigned(kT3));           // mul w17, w16, w14
        a.raw(0x53007C00u | (32 - bits) << 16 | unsigned(kT3) << 5 | unsigned(kT3));             // lsr w17
        jumpTable(ways, kT0);
        for (std::size_t h = 0; h < in.size(); ++h) {
            if (in[h].empty())
                continue;
            a.bind(*ways[h]);
            for (std::size_t k : in[h]) {
                a.rawImm(kT3, std::uint32_t(s.keys[k] - least));
                cmpW(kT2, kT3);
                cond(EQ, way(bl.succs[k]));
            }
            a.rawBranch(rest);
        }
    }
    /// The last node of block `b`, whose moves are made.
    void terminator(std::uint32_t b, Id v, std::uint32_t next)
    {
        using namespace graph;
        const Node& n = nd(v);
        const GBlock& bl = G.blocks[b];
        switch (n.op) {
        case NOp::Jump:
            if (n.state != kNo) {
                // Round again: the host may want a word. (Not behind the moves: what only the way out wants may be written over.)
                Label& leave = outWith(v, 0, 2);
                B.pollSites_.emplace_back(a.patchSite(), &leave);
                a.nop();
            }
            moves(A.atEnd[b]);
            jumpTo(bl.succs[0], next);
            return;
        case NOp::Br: {
            const int x = gpr(n.in[0], kT0);
            if (go_[bl.succs[0]] == next) {
                a.rawZero(false, false, x, way(bl.succs[1]));
            } else {
                a.rawZero(true, false, x, way(bl.succs[0]));
                jumpTo(bl.succs[1], next);
            }
            return;
        }
        case NOp::BrI: case NOp::BrT: {
            const bool wide = n.op == NOp::BrT;
            if (!wide && (n.flag & kFImm) && n.imm == 0 && (n.cond == EQ || n.cond == NE)) {
                const int x = gpr(n.in[0], kT0);
                const bool nz = n.cond == NE;
                if (go_[bl.succs[0]] == next) {
                    a.rawZero(!nz, false, x, way(bl.succs[1]));
                } else {
                    a.rawZero(nz, false, x, way(bl.succs[0]));
                    jumpTo(bl.succs[1], next);
                }
                return;
            }
            branchTo(compare(n), bl, next);
            return;
        }
        case NOp::BrF: branchTo(compare(n), bl, next); return;
        case NOp::BrBits: {
            std::uint32_t f = 0;
            const int x = gpr(n.in[0], kT0);
            if (A64::rawLogical(std::uint32_t(n.imm), false, &f)) {
                a.raw(0x72000000u | f | unsigned(x) << 5 | kZ);  // tst w, k
            } else {
                a.rawImm(kT3, std::uint32_t(n.imm));
                rrr(0x6A000000u, kZ, x, kT3);
            }
            branchTo(n.cond, bl, next);
            return;
        }
        case NOp::Switch: switchTo(v, bl); return;
        case NOp::BrNull: case NOp::BrTruth: case NOp::BrType: case NOp::BrTypeOf: case NOp::BrFn: case NOp::BrShape: case NOp::BrTest: case NOp::BrInst:
        case NOp::BrStrict: case NOp::BrLoose: {
            const int c = test(v, way(bl.succs[0]), way(bl.succs[1]));
            if (c == kAlways)
                jumpTo(bl.succs[0], next);
            else
                branchTo(c, bl, next);
            return;
        }
        case NOp::BrGen: {
            outOfLine(n.bc, &way(bl.succs[0]));
            jumpTo(bl.succs[1], next);
            return;
        }
        case NOp::Ret: {
            graph::List<Move> m;
            const Loc l = isK(nd(n.in[0]).op) ? kNowhere : A.in(n.in[0], place_);
            if (l != 8)
                m.push_back({l, 8, n.in[0]});
            if (n.in[1] != kNo) {
                const Loc t = isK(nd(n.in[1]).op) ? kNowhere : A.in(n.in[1], place_);
                if (t != 9)
                    m.push_back({t, 9, n.in[1]});
            }
            moves(m);
            if (n.in[1] != kNo) {
                // What `new` made, unless an object is returned.
                Label have, self;
                a.cmpI8(mem(R13, kFrameConstruct), 0);
                a.jcc(CE, have);
                if (nd(n.in[0]).type != ty::Obj) {
                    a.test(RAX, R15);
                    a.jcc(CNE, self);
                    a.cmpI8(mem(RAX, kHdrKind), kObjectKind);
                    a.jcc(CE, have);
                    a.bind(self);
                    a.mov(RAX, R10);
                }
                a.bind(have);
            } else if (B.ssaCtor_) {
                Label have;
                a.bind(have);
            }
            a.mov(mem(R12, kVmFrameTop), R13);
            B.ssaKeptRestore();
            a.leave(RBX, R13, 8 + B.spill_);
            a.ret();
            return;
        }
        case NOp::Leave: a.rawBranch(out(v)); return;
        case NOp::Stop: a.int3(); return;
        default: why = kOps[std::size_t(n.op)].name; return;
        }
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static std::string locName(Loc l)
    {
        if (l == graph::kNowhere)
            return "-";
        if (l <= graph::kFrameLoc)
            return "r" + std::to_string(graph::kFrameLoc - l);
        return l < 0 ? "s" + std::to_string(-1 - l) : l >= 32 ? "d" + std::to_string(l - 32) : "x" + std::to_string(l);
    }
    /// One line: where the node's code starts, and where it finds its inputs and puts its result.
    void trace(std::uint32_t b, Id v)
    {
        const Node& n = nd(v);
        std::string t = "  " + std::string(graph::kOps[std::size_t(n.op)].name);
        for (Id x : n.in)
            if (x != kNo && nd(x).rep != Rep::None)
                t += " v" + std::to_string(x) + ":" + (isK(nd(x).op) && A.in(x, place_) < 0 ? "k" : locName(A.in(x, place_)));
        if (n.rep != Rep::None)
            t += " -> " + locName(A.out(v)) + (A.spill[v] != graph::kNowhere ? "/" + locName(A.spill[v]) : "");
        for (const Move& m : A.before[place_])
            t += " [v" + std::to_string(m.value) + " " + locName(m.from) + ">" + locName(m.to) + "]";
        for (const Move& m : A.atEnd[b])
            if (G.flags(v) & graph::nf::Term)
                t += " [v" + std::to_string(m.value) + " " + locName(m.from) + ">" + locName(m.to) + "]";
        std::fprintf(stderr, "%6x B%u v%u @%u%s\n", unsigned(a.here()), b, v, n.bc, t.c_str());
    }
#endif
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    /// GRAPH_MAP=directory: which node each piece of code was written for, one file per compile (kit/ops.py).
    static inline std::vector<std::pair<std::uint32_t, std::string>> marks;
    static inline std::deque<std::string> lateMarks;
    static bool maps()
    {
        static const bool on = std::getenv("GRAPH_MAP") != nullptr;
        return on;
    }
    void mark(const char* what) const
    {
        if (maps())
            marks.emplace_back(std::uint32_t(a.here()), what);
    }
    void mark(Id v) const
    {
        if (maps())
            marks.emplace_back(std::uint32_t(a.here()), nodeName(v));
    }
    std::string nodeName(Id v) const
    {
        const Node& n = nd(v);
        return std::string(graph::kOps[std::size_t(n.op)].name) + (n.op == NOp::Generic || n.op == NOp::BrGen ? std::string(":") + opName(code.code[n.bc].opcode()) : std::string());
    }
#endif
    /// The registers that hold nothing become undefined before a loop. The graph's code keeps values in registers of the machine, and
    /// writes the frame's before a call or an exit that wants them. What other code left in the others, a collection would find each time:
    /// one old node of a list that grows keeps all that came after it. Here: at the start (`b` kNo) or at the end of the block before a loop.
    /// Left out is what this code may have written by then, and what it finds in the frame. The same for the places of its own on the
    /// machine's stack, and for what is below that: the C++ functions that allocate have holes in their frames, which they never write.
    /// Before a loop, only the first time after a collection: until the next, an old node does no harm.
    void forgetDead(std::uint32_t b)
    {
        using namespace graph;
        List<std::uint8_t> keep(code.nregs, 0), own(1 + std::size_t(B.spill_) / 8, 0), visited(G.blocks.size(), 0);
        for (unsigned r = 0; r < code.nregs; ++r)
            keep[r] = r < B.firstLocal() || (root != 0 && front.blocks[0].nameIn[r] != kNo);
        for (const Node& n : G.nodes)
            if (n.op == NOp::Param)
                keep[n.aux] = 1;
        // (Behind the values: x21, x22 and x29 as they came, and the mark of GRAPH_CHECK.)
        const std::size_t behind = 1 + std::size_t(B.keptSlot_);
        own[behind] = own[behind + 1] = B.usesKept_;
        own[behind + 2] = B.usesX29_;
        if (stackMark)
            own[std::size_t(stackMark) / 8] = 1;
        const auto stored = [&](Loc l) {
            if (l < 0 && l != kNowhere && l > kFrameLoc)
                own[std::size_t(slotAt(l)) / 8] = 1;
        };
        const auto moved = [&](const List<Move>& moves) {
            for (const Move& m : moves)
                stored(m.to);
        };
        List<std::uint32_t> todo;
        if (b != kNo)
            todo.push_back(b);
        while (!todo.empty()) {
            const std::uint32_t k = todo.back();
            todo.pop_back();
            if (std::exchange(visited[k], 1))
                continue;
            for (Id v : G.blocks[k].code) {
                const Node& n = nd(v);
                stored(A.spill[v]);
                moved(A.before[A.placeOf[v]]);
                if (n.op == NOp::StFrame)
                    keep[n.aux] = 1;
                else if (runsCode(n.op))
                    for (std::uint16_t r : G.calls[n.aux].writes)
                        keep[r] = 1;
                if (writesFrame(n.op))
                    G.eachState(n, [&](std::uint16_t r, Id) { if (r != kSlotReg) keep[r] = 1; });
            }
            moved(A.atStart[k]);
            moved(A.atEnd[k]);
            for (std::uint32_t q : G.blocks[k].preds)
                todo.push_back(q);
        }
        Label done;
        if (b != kNo) {
            a.rawImm(kT3, reinterpret_cast<std::uint64_t>(&X.forgotAt));
            ld(At::LdrW, kT2, kT3, 0);
            ld(At::LdrW, kT1, kVm, std::int32_t(offsetof(VM, collections)));
            cmpW(kT1, kT2);
            cond(EQ, done);
            ld(At::StrW, kT1, kT3, 0);
        }
        a.rawImm(kT3, kUndefined);
        const auto fill = [&](int base, const List<std::uint8_t>& kept) {
            for (std::size_t r = 0; r < kept.size(); ++r) {
                if (kept[r])
                    continue;
                if (r < 64 && r + 1 < kept.size() && !kept[r + 1]) {
                    a.raw(0xA9000000u | unsigned(r) << 15 | unsigned(kT3) << 10 | unsigned(base) << 5 | unsigned(kT3));  // stp x17, x17, [base, #8 * r]
                    ++r;
                } else {
                    ld(At::StrX, kT3, base, std::int32_t(8 * r));
                }
            }
        };
        fill(kRegs, keep);
        fill(kSp, own);
        a.rawAdd(kT3, kSp, -2048);
        Label more;
        a.bind(more);
        a.raw(0xA8817C00u | unsigned(kT3) << 5 | unsigned(kZ));  // stp xzr, xzr, [x17], #16
        cmpX(kT3, kSp);
        cond(NE, more);
        a.bind(done);
    }
    void blocks()
    {
        using namespace graph;
        const std::uint32_t nb = std::uint32_t(G.blocks.size());
        // Where `forgetDead` goes: at a way in from a loop, or before each outermost loop that none of these is before.
        if (root != 0)
            forgetDead(kNo);
        else
            for (const GBlock& bl : G.blocks)
                if (!bl.gone && bl.header && G.blocks[bl.idom].loop == kNo)
                    forget_.push_back(bl.idom);
        const auto forgot = [&](std::uint32_t b) {
            while (b != 0 && (b = G.blocks[b].idom) != kNo)
                if (forgets(b))
                    return true;
            return false;
        };
        go_.resize(nb);
        for (std::uint32_t b = 0; b < nb; ++b)
            go_[b] = G.blocks[b].gone ? b : past(b);
        for (int cold = 0; cold < 2; ++cold)
            for (std::uint32_t b = 0; b < nb; ++b)
                if (!G.blocks[b].gone && go_[b] == b && (nd(G.blocks[b].code.back()).op == NOp::Leave && b != 0) == (cold != 0))
                    order_.push_back(b);
        for (std::size_t k = 0; k < order_.size() && !why; ++k) {
            const std::uint32_t b = order_[k], next = k + 1 < order_.size() ? order_[k + 1] : kNo;
            const GBlock& bl = G.blocks[b];
            a.bind(at_[b]);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
            mark("moves");
#endif
            if (!A.atStart[b].empty())
                moves(A.atStart[b]);
            for (std::size_t j = 0; j < bl.code.size() && !why; ++j) {
                const Id v = bl.code[j];
                const Node& n = nd(v);
                place_ = A.placeOf[v];
                if (n.op == NOp::Phi) {
                    // (Its value is in place; a copy on the stack for later.)
                    const Loc l = A.out(v), s = A.spill[v];
                    if (l >= 0 && s != kNowhere && s > kFrameLoc)
                        storeLoc(s, dreg(l) ? l - 32 : l, dreg(l));
                    continue;
                }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                static const bool where = std::getenv("GRAPH_LOCS") != nullptr;
                if (where)
                    trace(b, v);
#endif
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                mark("moves");
#endif
                if (!A.before[place_].empty())
                    moves(A.before[place_]);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                mark(v);
#endif
                if ((G.flags(v) & nf::Term) && forgets(b) && !forgot(b))
                    forgetDead(b);
                if (G.flags(v) & nf::Term)
                    terminator(b, v, next);
                else
                    node(v);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                while (maps() && lateMarks.size() < later.size())
                    lateMarks.push_back("late " + nodeName(v));
#endif
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                if (stackMark && n.op != NOp::Param && !(G.flags(v) & nf::Term)) {
                    // GRAPH_CHECK: the stack is where it was and the frame's mark is whole.
                    Label fine;
                    ld(At::LdrX, kT3, kSp, stackMark);
                    a.rawImm(kT2, kStackMark);
                    cmpX(kT3, kT2);
                    cond(EQ, fine);
                    a.raw(0xD4200000u | (n.bc & 0xFFFF) << 5);
                    a.bind(fine);
                }
#endif
            }
        }
    }
    static constexpr std::uint64_t kStackMark = 0x5AFE5AFE5AFE5AFEull;
    std::int32_t stackMark = 0;  ///< GRAPH_CHECK: where in the stack it is
    void markStack()
    {
        if (!stackMark)
            return;
        a.rawImm(kT3, kStackMark);
        a.rawMem(At::StrX, kT3, kSp, stackMark);
    }
    static Tier2Code* compile(VM& vm, CodeBlock* code, const WaitingFrame& frame, const char** why);
    /// The kind of typed array among those the site `bc` has met, or -1 for none or several.
    static int typedAmong(const CodeBlock& code, std::uint32_t bc)
    {
        using namespace elemprof;
        switch (bc < code.elemProf.size() ? code.elemProf[bc] & (kFloat64 | kInt32 | kUint8 | kOtherTyped) : 0) {
        case kFloat64: return int(ElemKind::Float64);
        case kInt32: return int(ElemKind::Int32);
        case kUint8: return int(ElemKind::Uint8);
        case kOtherTyped: break;
        default: return -1;
        }
        const std::uint8_t seen = bc < code.elemKinds.size() ? code.elemKinds[bc] : 0;
        return seen && !(seen & (seen - 1)) ? __builtin_ctz(seen) : -1;
    }
    static void look(VM& vm, GraphJob& job);
    static void write(GraphJob& job);
    static Tier2Code* finish(VM& vm, GraphJobPtr job, const char** why);
};

/// Whether the graph tier compiles at all here.
bool graphTierOn() noexcept
{
    static const bool on = [] {
        const char* v = std::getenv("SCRIPT_VM_GRAPH");
        return v ? *v != '0' : true;
    }();
#if defined(__x86_64__)
    return on && Asm::fpMath();
#else
    return on && Asm::hasToInt32();
#endif
}

/// A compile of the graph tier: started by the thread of the VM, which makes the graphs; the passes over them, the choice of
/// registers and the code are a helper's (`run`), which looks at nothing else but what that thread looked up (`GraphSeen`);
/// then that thread again writes the pieces that look at the VM (`GraphEmit::finish`).
struct GraphJob
{
    struct Piece
    {
        std::uint32_t root = 0;
        graph::Arena arena;  ///< what its passes make, of all but the first
        graph::Front front;
        graph::Graph G;
        std::uint32_t need = 0;  ///< `lowerGraph`
        graph::Allocation regs;
        std::unique_ptr<GraphEmit> emit;
        Label toBase, late;  ///< where the limits are met, before and (at the entry) after the frame was made
        // Its passes, when another helper is at them:
        GraphJob* job = nullptr;
        const char* why = nullptr;
        std::atomic<bool> done{false};
        static void run(void* piece)
        {
            auto* const p = static_cast<Piece*>(piece);
            try {
                const graph::Arena::Use use(&p->arena);
                p->why = p->job->passes(*p);
            } catch (...) {
                p->why = "memory";
            }
            p->done.store(true, std::memory_order_release);
        }
    };
    CodeBlock* code;
    std::vector<std::uint8_t> notes;
    graph::Arena arena;  ///< what the front makes is in it
    graph::Facts facts;
    Vec<const void*> rests;  ///< the watched things that the graphs rest on (`VM::compileRests`)
    Baseline B;
    graph::List<std::unique_ptr<Piece>> pieces;
    // The code as far as a helper writes it (`GraphEmit::write`).
    GraphSeen seen;
    std::unique_ptr<GraphExits> table;
    std::deque<GraphEmit::Out> outs;
    graph::Later later, last;
    std::deque<Label> labels;
    Label exit;
    std::uint32_t argsAt = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> osr;
    const char* why = nullptr;
    bool begun = false;
    std::size_t since = 0;  ///< `VM::compileBegins`
    bool single = false;  ///< `CodeBlock::singleAssumed` as the graphs were made
    std::chrono::steady_clock::time_point givenAt;  ///< when a helper was given it
    std::atomic<bool> ready{false};  ///< `done` in a moment: the block's counter is being set
    std::atomic<bool> done{false};
    GraphJob* next = nullptr;  ///< in `dead`
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    /// GRAPH_TIMES: ms on the clock when the graphs were asked for, given to a helper, begun and ready there.
    double asked = now(), given = 0, start = 0, made = 0, passed = 0, joined = 0;
    static double now()
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void times(const char* what) const
    {
        static const bool on = std::getenv("GRAPH_TIMES") != nullptr;
        if (on && begun)
            std::fprintf(stderr, "job at %.2f made %.2f queued %.2f worked %.2f (%zu: %.2f %.2f) waits %.2f %s %s:%u n %zu\n", asked, given - asked, start - given, made - start, pieces.size(), passed - start, joined - passed, now() - made, what, mapName(code).c_str(),
                         code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])), code->code.size());
    }
#endif

    /// Jobs done with, of any context, which hold nothing of a heap: each is thousands of pieces to free. The helper that
    /// has the next compile frees them, or one asked to when there are several.
    static std::atomic<GraphJob*> dead;
    static std::atomic<unsigned> waiting;  ///< how many, about
    static constexpr unsigned kDead = 4;
    static void sweep(void* = nullptr) noexcept
    {
        waiting.store(0, std::memory_order_relaxed);
        for (GraphJob* j = dead.exchange(nullptr, std::memory_order_acquire); j;)
            end(std::exchange(j, j->next));
    }
    /// (Its lists go with its arena: none is given back to the arena in use.)
    static void end(GraphJob* j) noexcept
    {
        const graph::Arena::Use none(nullptr);
        delete j;
    }

    GraphJob(VM& vm, CodeBlock* c)
        : code(c), notes(c->tier1->graphNotes.begin(), c->tier1->graphNotes.end()),
          B(vm, c)
    {
    }
    const std::vector<JSValue>& held() const noexcept { return B.held_; }
    /// The graphs are made. Up to `ends`, what moves is noted, and what moved while they were made counts too (a watch gives an
    /// object a new shape: `VM::ownTree`).
    void begins(VM& vm)
    {
        rests.assign(vm.compileRests->begin(), vm.compileRests->end());
        std::sort(rests.begin(), rests.end(), std::less<const void*>());
        since = vm.compileSince;
        vm.compileBegins();
        begun = true;
    }
    /// False when something that they rest on has moved.
    bool ends(VM& vm) noexcept { return !std::exchange(begun, false) || vm.compileEnds(rests, since); }
    /// Lets go of what the graphs hold. (`vm` null: the heap is gone already.)
    void drop(VM* vm)
    {
        if (vm)
            ends(*vm);
        if (vm)
            for (ValidityCell* v : B.validities_)
                vm->releaseValidity(v);
        B.validities_.clear();
        B.held_.clear();
    }
    /// The passes over one graph; why it is refused, or null.
    const char* passes(Piece& p)
    {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        static const bool dumps = std::getenv("GRAPH_DUMP") != nullptr, check = std::getenv("GRAPH_CHECK") != nullptr;
#endif
        graph::Graph& g = p.G;
        graph::optimize(g, notes);
        if (g.why)
            return g.why;
        graph::prepare(g);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (dumps)
            std::fprintf(stderr, "-- made ready\n%s\n", g.dump().c_str());
#endif
        p.regs = graph::allocate(g, &GraphEmit::wants, GraphEmit::kFree);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (check && !p.regs.why)
            p.regs.why = graph::verify(g, p.regs, &GraphEmit::wants);
        if (check && p.regs.why) {
            std::fprintf(stderr, "graph registers: %s\n%s\n%s\n", p.regs.why, dump(*code).c_str(), g.dump().c_str());
            std::abort();
        }
#endif
        return p.regs.why;
    }
    /// The passes over each graph: those over the second and later ones by other helpers, when there are any.
    void passes()
    {
        const std::size_t n = pieces.size();
        for (std::size_t k = 1; k < n; ++k) {
            pieces[k]->job = this;
            if (!begun || !giveHelper(&Piece::run, pieces[k].get(), true))
                pieces[k]->job = nullptr;
        }
        try {
            why = passes(*pieces[0]);
        } catch (...) {
            why = "memory";
        }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        passed = now();
#endif
        for (std::size_t k = 1; k < n; ++k) {
            Piece& p = *pieces[k];
            const bool mine = !p.job || takeBack(&p);
            if (mine) {
                p.job = this;
                if (!why)
                    Piece::run(&p);
            } else {
                while (!p.done.load(std::memory_order_acquire))
                    std::this_thread::yield();
            }
            if (!why)
                why = p.why;
        }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        joined = now();
#endif
    }
    /// Has the main thread come for the code: the next entry or round of the block's baseline code finds its counter at the end
    /// (`scriptVmJitTier2`). That code counts down at the same time and may write over it, so it is looked at again.
    void callFor() noexcept
    {
        ready.store(true, std::memory_order_seq_cst);
        // (A frame of the block this one was copied from waits as well: `enterCopiedLoop`.)
        for (CodeBlock* const c : {code, code->mergedFrom})
            for (int k = 0; c && k < 4; ++k) {
                __atomic_store_n(&c->tier2Counter.bits, 1, __ATOMIC_SEQ_CST);
                std::this_thread::yield();
                if (__atomic_load_n(&c->tier2Counter.bits, __ATOMIC_RELAXED) <= 1)
                    break;
            }
    }
    /// Whether a helper is done with it.
    bool isDone() const noexcept
    {
        while (!done.load(std::memory_order_acquire)) {
            if (!ready.load(std::memory_order_acquire))
                return false;
            std::this_thread::yield();
        }
        return true;
    }
    static void run(void* job)
    {
        auto* const j = static_cast<GraphJob*>(job);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        j->start = now();
#endif
        try {
            const graph::Arena::Use use(&j->arena);
            j->passes();
            if (!j->why)
                GraphEmit::write(*j);
        } catch (...) {
            j->why = "memory";
        }
        const bool helping = j->begun;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        j->made = now();
#endif
        if (helping)
            j->callFor();
        j->done.store(true, std::memory_order_release);  // (the job may be gone from here on)
        if (helping)
            sweep();
    }
};
std::atomic<GraphJob*> GraphJob::dead{nullptr};
std::atomic<unsigned> GraphJob::waiting{0};

void EndGraphJob::operator()(GraphJob* j) const noexcept
{
    if (!helpers) {
        GraphJob::end(j);
        return;
    }
    j->next = GraphJob::dead.load(std::memory_order_relaxed);
    while (!GraphJob::dead.compare_exchange_weak(j->next, j, std::memory_order_release, std::memory_order_relaxed)) {
    }
    if (GraphJob::waiting.fetch_add(1, std::memory_order_relaxed) + 1 == GraphJob::kDead && !giveHelper(&GraphJob::sweep, &GraphJob::dead))
        GraphJob::sweep();
}

/// The compile a helper has of a block whose baseline code goes: waited for when it has begun.
void dropGraphJob(void* job, VM* vm) noexcept
{
    auto* const j = static_cast<GraphJob*>(job);
    if (!takeBack(j))
        while (!j->done.load(std::memory_order_acquire))
            std::this_thread::yield();
    j->drop(vm);
    GraphJob::end(j);
}

/// A full collection: the jobs done with go, as they hold much memory for nothing.
void sweepGraphJobs() noexcept { GraphJob::sweep(); }

/// Whether a helper is done with `job`.
bool graphJobDone(const void* job) noexcept { return static_cast<const GraphJob*>(job)->isDone(); }

/// Does `job` here when no helper has begun it for longer than it takes: their processors have other work (of other processes,
/// it may be), and the program goes on in slow code. True when it is done.
bool graphJobHere(void* job) noexcept
{
    auto* const j = static_cast<GraphJob*>(job);
    // (About a microsecond for each instruction. When a helper is at another compile, it is this one's turn soon: longer.)
    const auto waited = std::chrono::steady_clock::now() - j->givenAt, takes = decltype(waited)(std::chrono::microseconds(500 + j->code->code.size()));
    if (waited < takes || !takeBack(j, waited < 12 * takes))
        return false;
    GraphJob::run(j);
    return true;
}

/// The graph tier's code of `code`: its entry, and a way in at each loop head asked for. Null when refused (`why`);
/// `kCompileLater` while a helper is at it.
Tier2Code* GraphEmit::compile(VM& vm, CodeBlock* code, const WaitingFrame& frame, const char** why)
{
    *why = nullptr;
    if (auto* const j = static_cast<GraphJob*>(code->tier1->graphJob)) {
        if (!j->isDone())
            return kCompileLater;
        code->tier1->graphJob = nullptr;
        // (Its loops do not look at the host's flag: of no use once a handler is set, which changed only the code made by then.)
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        j->times("taken");
#endif
        if (j->ends(vm) && (!j->single || code->singleAssumed) && !*vm.interruptSet) {
            for (const void* r : j->rests)
                vm.restOn(r);
            return finish(vm, GraphJobPtr(j, {true}), why);
        }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        j->begun = true, j->times("DROPPED"), j->begun = false;
#endif
        j->drop(&vm);
        EndGraphJob{true}(j);
        if (code->tier1->graphDrops < 255)
            ++code->tier1->graphDrops;
    }
    // (Of a generator only loops: it goes on in the baseline code after each stop.)
    const bool generator = code->flags & CodeBlock::kGenerator;
    if (*vm.interruptSet || (generator && (frame.at == ~0u || !frame.at || ssa::stops(code->code[frame.at - 1].opcode())))) {
        *why = "mode";
        return nullptr;
    }
    if (code->code.size() > 12000) {
        *why = "size";
        return nullptr;
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    int& count = graphCount;
    static const int most = std::getenv("GRAPH_MAX") ? std::atoi(std::getenv("GRAPH_MAX")) : 0x7fffffff;
    static const int least = std::getenv("GRAPH_MIN") ? std::atoi(std::getenv("GRAPH_MIN")) : 0;
    if (const char* only = std::getenv("GRAPH_ONLY"); only && mapName(code) != only) {
        *why = "not the one asked for";
        return nullptr;
    }
    ++count;
    if (count > most || count < least) {
        *why = "past GRAPH_MAX";
        return nullptr;
    }
    if (std::getenv("GRAPH_MAX") || std::getenv("GRAPH_LIST"))
        std::fprintf(stderr, "graph #%d %s:%u from %d n %zu t %.3f\n", count, mapName(code).c_str(), code->lines.empty() ? 0u : unsigned(positionLine(code->lines[0])),
                     int(frame.at), code->code.size(), double(std::clock()) / CLOCKS_PER_SEC);
    if (const char* l = std::getenv("GRAPH_LIST"); l && *l == '2') {
        std::fprintf(stderr, "%s", dump(*code).c_str());
        for (std::size_t i = 0; i < code->code.size(); ++i)
            std::fprintf(stderr, "prof %zu: %x%s\n", i, i < code->prof.size() ? code->prof[i] : 0, i < code->elemProf.size() && code->elemProf[i] ? " e" : "");
    }
    const bool dumps = std::getenv("GRAPH_DUMP") != nullptr;
#endif
    // Each way in is a graph of its own of all that follows it: from the entry, from the loop that waits and from the one before.
    auto& heads = code->tier1->graphHeads;
    if (frame.at == ~0u) {
        heads.clear();
    } else {
        // (One that a single frame went in at served that frame: the next goes in at the entry.)
        std::uint32_t (&uses)[2] = code->tier1->graphUses;
        std::uint32_t at = 0;
        for (std::size_t k = heads.size(); k-- > 0;) {
            if (heads[k] == frame.at)
                at = uses[k];
            if ((heads[k] == frame.at && !frame.brief) || (heads[k] != frame.at && uses[k] < 2)) {
                heads.erase(heads.begin() + std::ptrdiff_t(k));
                uses[k] = uses[1];
            }
        }
        if (!frame.brief) {
            if (heads.size() == 2) {
                heads.erase(heads.begin());
                uses[0] = uses[1];
            }
            uses[heads.size()] = at;
            heads.push_back(frame.at);
        }
    }
    code->tier1->graphWait = 0;
    GraphJobPtr job(new GraphJob(vm, code), {vm.ctx.options.helperThreads != 0});
    Baseline& B = job->B;
    B.base_ = code->tier1;
    B.graph_ = true;
    B.ssaCtor_ = ssa::constructs(*code);
    auto fail = [&](const char* w) -> Tier2Code* {
        *why = w;
        job->drop(&vm);
        return nullptr;
    };
    std::vector<std::uint32_t> roots;
    if (!generator)
        roots.push_back(0);
    for (std::uint32_t h : code->tier1->graphHeads)
        if (h != 0)
            roots.push_back(h);
    job->facts = graph::factsOf(*code, job->notes, job->arena);
    if (job->facts.why)
        return fail(job->facts.why);
    for (std::uint32_t root : roots) {
        const graph::Arena::Use use(&job->arena);  // (for as long as no helper has the job)
        auto p = std::make_unique<GraphJob::Piece>();
        p->root = root;
        p->front = graph::buildFront(job->facts, root, job->arena);
        if (p->front.why) {
            if (generator)
                heads.erase(std::find(heads.begin(), heads.end(), root));
            return fail(p->front.why);
        }
        WaitingFrame w = frame;
        if (w.at != root)
            w.R = nullptr;
        const char* const bad = lowerGraph(B, p->front, job->notes, w, p->G, p->need);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        static const bool check = std::getenv("GRAPH_CHECK") != nullptr;
        if (dumps)
            std::fprintf(stderr, "== graph %s from %u: %s\n%s\n%s\n", mapName(code).c_str(), root, bad ? bad : "", dump(*code).c_str(), p->G.dump().c_str());
        if (const char* wrong = check && !bad ? graph::verify(p->G) : nullptr) {
            std::fprintf(stderr, "graph wrong as made: %s\n%s\n%s\n", wrong, dump(*code).c_str(), p->G.dump().c_str());
            std::abort();
        }
#endif
        if (bad)
            return fail(bad);
        job->pieces.push_back(std::move(p));
    }
    look(vm, *job);
    job->single = code->singleAssumed;
    bool later = vm.ctx.options.helperThreads && vm.tier1Threshold > 1 && code->tier1->graphDrops < 2;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool here = std::getenv("GRAPH_SYNC") || std::getenv("GRAPH_MAX") || std::getenv("GRAPH_MIN") || std::getenv("GRAPH_DUMP") || std::getenv("GRAPH_MAP") || std::getenv("GRAPH_COUNT");
    later = later && !here;
#endif
    if (later) {
        job->begins(vm);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        job->given = GraphJob::now();
#endif
        job->givenAt = std::chrono::steady_clock::now();
        if (giveHelper(&GraphJob::run, job.get())) {
            code->tier1->graphJob = job.release();
            vm.dirtyCode(code);
            return kCompileLater;
        }
        job->ends(vm);
    }
    GraphJob::run(job.get());
    return finish(vm, std::move(job), why);
}

/// What the code of a compile, its graphs made, needs of the VM.
void GraphEmit::look(VM& vm, GraphJob& job)
{
    using namespace graph;
    GraphSeen& s = job.seen;
    Baseline& B = job.B;
    CodeBlock* const code = job.code;
    s.arrayProto = vm.protos.array;
    s.protoIsArray = vm.protos.array->cls() == ObjClass::Array;
    s.arrayShape = vm.rootShapeFor(vm.protos.array, 0)->id;
    s.argumentsShape = vm.rootShapeFor(vm.protos.arguments, 0)->id;
    s.functionShape = vm.rootShapeFor(vm.protos.function, 0)->id;
    s.realmBits = vm.realmBits;
    s.global = vm.global;
    s.generatorNext = vm.origGeneratorNext.bits;
    s.protos = {toJSValue(vm.protos.number).bits, toJSValue(vm.protos.boolean).bits, toJSValue(vm.protos.string).bits};
    s.holeCell = vm.holeStoreCell();
    if (s.holeCell)
        B.hold(s.holeCell);
    for (const auto& [i, r] : code->holeRecs)
        if (r->shape && r->cell && r->cell->valid && r->cell->holes == 1) {
            B.hold(r->cell);
            s.holes.push_back({i, r->shape, r->cell});
        }
    bool names = false, texts = false, tables = false, joins = false;
    for (const auto& p : job.pieces) {
        for (const Node& n : p->G.nodes) {
            switch (n.op) {
            case NOp::TypeOf: names = true; break;
            case NOp::CharStr: texts = true; break;
            case NOp::CallC: tables = tables || GraphEmit::putsInTable(p->G.callees[n.aux]) || GraphEmit::looksAmong(p->G, n); break;
            case NOp::Join: case NOp::Append: case NOp::StrOrder: joins = true; break;
            case NOp::LdPoly: case NOp::StPoly: case NOp::TabFind: case NOp::TabWalk: case NOp::TabStep: case NOp::CkGenIter: tables = true; break;
            case NOp::LdElemAny: case NOp::PutElem: s.sites.push_back({n.bc, nullptr, 0, 0, 0, 0, typedAmong(*code, n.bc)}); break;
            case NOp::ArrCall: s.sites.push_back({n.bc, vm.holeRecAt(code, n.bc), 0, 0, 0, 0}); break;
            case NOp::NewArr: s.sites.push_back({n.bc, nullptr, vm.arraySiteOf(code, n.bc), 0, 0, 0}); break;
            case NOp::NewClos: {
                const CodeBlock* child = code->children[code->code[n.bc].b];
                s.sites.push_back({n.bc, nullptr, 0, std::uint32_t(child->upvals.size()),
                                   JSFunction::kLazyProps | (child->constructor ? JSFunction::kConstructor : 0u) | vm.realmBits, child->rootId()});
                break;
            }
            case NOp::CallJs: {
                B.needCallTables();
                if (!n.imm) {
                    if (n.cond != graph::kShifted && mayMergeLater(code, n.bc, ~std::uint64_t(0)))
                        s.counted.push_back(n.bc);
                    break;
                }
                CodeBlock* const C = vm.codeByUid(n.imm);
                if (n.cond != graph::kShifted && mayMergeLater(code, n.bc, n.imm))
                    s.counted.push_back(n.bc);
                if (!C || std::any_of(s.callees.begin(), s.callees.end(), [&](const GraphSeen::Callee& c) { return c.uid == n.imm; }))
                    break;
                s.callees.push_back({n.imm, C, C->nparams, !(C->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis)),
                                     std::any_of(C->code.begin(), C->code.end(), [](const Ins& in) {
                                         return in.opcode() == Op::NewTarget || in.opcode() == Op::SetNewTarget || in.opcode() == Op::SuperCall;
                                     }), C->flags});
                break;
            }
            default: break;
            }
        }
    }
    std::stable_sort(s.sites.begin(), s.sites.end(), [](const GraphSeen::Site& a, const GraphSeen::Site& b) { return a.bc < b.bc; });
    if (names)
        for (unsigned k = 0; k < 8; ++k)
            s.typeNames[k] = vm.typeofName(k).bits;  // (kept by the VM for its life)
    for (const auto& p : job.pieces)
        p->G.typeNames = names ? s.typeNames.data() : nullptr;
    if (texts)
        B.ssaSmallStrings();
    if (tables)
        graphStubs(), vm.siteHeap = vm.ctx.traced;  // (they are code of their own, made at the first use)
    if (joins)
        textStubs(vm);
}

/// The most nodes of graphs whose code is taken to end within a megabyte.
constexpr std::size_t kNearNodes = 10000;

/// The machine code of a compile whose graphs are ready, but for the pieces in `last` and what is behind them.
void GraphEmit::write(GraphJob& job)
{
    Baseline& B = job.B;
    B.seen_ = &job.seen;
    job.table = std::make_unique<GraphExits>();
    job.table->code = job.code;
    job.table->notes = job.notes;
    for (auto& piece : job.pieces)
        std::move(piece->G.runs.begin(), piece->G.runs.end(), std::back_inserter(job.table->runs));
    std::uint32_t slots = 0;
    std::uint64_t used = 0;
    std::size_t nodes = 0;
    B.limitNeed_ = 0;
    for (auto& p : job.pieces) {
        graph::Graph& g = p->G;
        nodes += g.nodes.size();
        g.walksAt = std::uint32_t(job.table->walks.size());
        for (const auto& along : g.walks)
            job.table->walks.emplace_back(along.begin(), along.end());
        p->emit.reset(new GraphEmit{B, B.a_, *job.code, p->front, g, *job.table, p->root, std::move(p->regs), {}, 0,
                                    nullptr, job.outs, job.later, job.last, job.seen, job.labels, job.exit, false, {}});
        p->emit->at_ = graph::List<Label>(g.blocks.size());
        slots = std::max(slots, p->emit->A.slots);
        used |= p->emit->A.used;
        B.limitNeed_ = std::max(B.limitNeed_, p->need);
    }
    A64& a = B.a_;
    // A conditional branch and a read of the pool reach a megabyte, far more than the code of so many nodes has.
    if (nodes <= kNearNodes)
        a.usePool();
    else
        a.longBranches = true;
    B.usesKept_ = (used & GraphEmit::kKept & ~(1u << 29)) != 0;
    B.usesX29_ = (used >> 29 & 1) != 0;
    B.keptSlot_ = std::int32_t(slots);
    std::int32_t stackMark = 0;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool check = std::getenv("GRAPH_CHECK") != nullptr;
    if (check)
        stackMark = std::int32_t(8 + 8 * (slots + 3));
#endif
    B.spill_ = std::int32_t((8 * (slots + 3 + (stackMark ? 1 : 0)) + 15) & ~15u);
    for (auto& p : job.pieces) {
        GraphEmit& e = *p->emit;
        e.stackMark = stackMark;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (&p == &job.pieces.front() && GraphEmit::maps()) {
            GraphEmit::marks.clear();
            GraphEmit::lateMarks.clear();
        }
        e.mark("entry");
#endif
        if (p->root == 0) {
            // The function's entry, and the one with `this` and two arguments in registers: all of them in kT0 to kT2 first.
            graph::List<unsigned> wanted;
            for (graph::Id v : e.G.blocks[0].code)
                if (e.G.nodes[v].op == graph::NOp::Param && e.G.nodes[v].aux < 3 && e.A.out(v) >= 0)
                    wanted.push_back(e.G.nodes[v].aux);
            Label common;
            if (B.limitNeed_)
                B.ssaEntryLimits(RDI, RSI, Asm::kEnterBytes + 8 + B.spill_, p->toBase);
            a.enter(RBX, R13, 8 + B.spill_);
            B.ssaKeptSave();
            e.markStack();
            a.mov(R13, RSI);
            a.mov(RBX, RDI);
            for (unsigned r : wanted)
                a.rawMem(A64::At::LdrX, GraphEmit::kT0 + int(r), GraphEmit::kRegs, std::int32_t(8 * r));
            a.rawBranch(common);
            job.argsAt = std::uint32_t(a.here());
            a.enter(RBX, R13, 8 + B.spill_);
            B.ssaKeptSave();
            e.markStack();
            a.mov(R13, RSI);
            a.mov(RBX, RDI);
            static constexpr int from[3] = {8, 3, 2};
            if (B.limitNeed_) {
                // (Which has use for those registers.)
                for (unsigned r : wanted)
                    e.movX(int(r), from[r]);
                B.ssaEntryLimits(RBX, R13, 0, p->late);
            }
            for (unsigned r : wanted)
                e.movX(GraphEmit::kT0 + int(r), B.limitNeed_ ? int(r) : from[r]);
            a.bind(common);
            e.argsInRegs = true;
        } else {
            job.osr.emplace_back(p->root, std::uint32_t(a.here()));
            a.reserveStack(B.spill_);
            B.ssaKeptSave();
            e.markStack();
            if (B.limitNeed_)
                B.ssaEntryLimits(RBX, R13, 0, p->toBase);
        }
        e.blocks();
        while (!job.later.empty() && !e.why) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
            if (GraphEmit::maps() && !GraphEmit::lateMarks.empty()) {
                e.mark(GraphEmit::lateMarks.front().c_str());
                GraphEmit::lateMarks.pop_front();
            }
#endif
            job.later.run();
        }
        if ((job.why = e.why))
            return;
    }
}

/// The rest of the code, which looks at the VM, and the code put in its place.
Tier2Code* GraphEmit::finish(VM& vm, GraphJobPtr job, const char** why)
{
    CodeBlock* const code = job->code;
    Baseline& B = job->B;
    auto fail = [&](const char* w) -> Tier2Code* {
        *why = w;
        job->drop(&vm);
        return nullptr;
    };
    if (job->why)
        return fail(job->why);
    for (const GraphSeen::Callee& c : job->seen.callees)
        if (vm.codeByUid(c.uid) != c.code)
            return fail("a callee is gone");
    const graph::Arena::Use use(&job->arena);
    B.seen_ = nullptr;
    B.guessAt_ = ~0u;  // (the program went on since)
    A64& a = B.a_;
    auto& pieces = job->pieces;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    pieces[0]->emit->mark("templates");
#endif
    while (!job->last.empty())
        job->last.run();
    // (What the pieces above put off.)
    while (!job->later.empty())
        job->later.run();
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    pieces[0]->emit->mark("exits");
#endif
    for (auto& p : pieces) {
        if (p->emit->why)
            return fail(p->emit->why);
        // Where the limits are met: the baseline code, which checks at each call.
        a.bind(p->toBase);
        if (p->root != 0) {
            B.ssaKeptRestore();
            a.aluI(0, RSP, B.spill_);
            a.movImm(RAX, reinterpret_cast<std::uint64_t>(code->tier1->addressFor(p->root)));
            a.jmp(RAX);
        } else {
            a.movImm(RAX, reinterpret_cast<std::uint64_t>(code->tier1->rx));
            a.jmp(RAX);
            if (B.limitNeed_) {
                a.bind(p->late);
                B.ssaKeptRestore();
                a.mov(RDI, RBX);
                a.mov(RSI, R13);
                a.leave(RBX, R13, 8 + B.spill_);
                a.movImm(RAX, reinterpret_cast<std::uint64_t>(code->tier1->rx));
                a.jmp(RAX);
            }
        }
    }
    // The ways out: each its number, then one routine that saves the registers for `scriptVmGraphExit`.
    for (GraphEmit::Out& o : job->outs) {
        a.bind(o.label);
        a.rawImm(GraphEmit::kT3, o.exit);
        a.rawBranch(job->exit);
    }
    if (!job->outs.empty()) {
        a.bind(job->exit);
        a.reserveStack(kGraphSave);
        for (int r = 0; r < 63; ++r)
            if (GraphEmit::kFree >> r & 1)
                a.rawMem(r >= 32 ? A64::At::StrD : A64::At::StrX, r & 31, GraphEmit::kSp, 8 * r);
        pieces[0]->emit->movX(2, GraphEmit::kT3);
        pieces[0]->emit->movX(0, GraphEmit::kVm);
        a.rawImm(1, reinterpret_cast<std::uint64_t>(job->table.get()));
        pieces[0]->emit->movX(3, GraphEmit::kSp);
        a.callAbs(reinterpret_cast<const void*>(&scriptVmGraphExit));
        a.aluI(0, RSP, kGraphSave);
        B.ssaKeptRestore();
        a.aluI(0, RSP, B.spill_);
        a.test(RDX, RDX);
        a.jcc(CE, B.tailBase_);
        a.jmp(RDX);
    }
    B.emitTails();
    a.finishPool();
    if (a.failed())
        return fail("an instruction has no form on this machine");
    CodeSpan span = allocateCode(a.buf.size());
    if (!span)
        return fail("no room");
    a.linkSites(span.rx, B.vm_.siteCode);
    commitCode(span, a.buf.data(), a.buf.size());
    auto* t = new Tier2Code;
    t->rx = span.rx;
    t->bytes = span.bytes;
    const bool generator = code->flags & CodeBlock::kGenerator;
    t->entry = generator ? code->tier1->rx : t->rx;
    t->argsEntry = generator ? nullptr : t->rx + job->argsAt;
    t->osr.assign(job->osr.begin(), job->osr.end());
    t->ctor = B.ssaCtor_;
    for (const auto& [at, bad] : B.epochSites_)
        t->epochSites.emplace_back(std::uint32_t(at), std::uint32_t(bad->pos));
    for (const auto& [at, out] : B.pollSites_)
        t->pollSites.emplace_back(std::uint32_t(at), std::uint32_t(out->pos));
    t->validities.assign(B.validities_.begin(), B.validities_.end());
    B.validities_.clear();
    t->held.assign(B.held_.begin(), B.held_.end());
    B.held_.clear();
    t->graph = job->table.release();
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    perfMapNote(t->rx, t->bytes, code, "js4");
    if (GraphEmit::maps()) {
        char name[32];
        std::snprintf(name, sizeof name, "/g-%p", static_cast<void*>(t->rx));
        if (std::FILE* f = std::fopen((std::getenv("GRAPH_MAP") + std::string(name)).c_str(), "w")) {
            std::fprintf(f, "%s %zu\n", mapName(code).c_str(), t->bytes);
            for (const auto& [at, what] : GraphEmit::marks)
                std::fprintf(f, "%u %s\n", at, what.c_str());
            std::fclose(f);
        }
    }
#endif
    return t;
}

Tier2Code* compileGraph(VM& vm, CodeBlock* code, const WaitingFrame& frame, const char** why) { return GraphEmit::compile(vm, code, frame, why); }
const std::vector<JSValue>& graphJobHeld(const void* job) noexcept { return static_cast<const GraphJob*>(job)->held(); }
void dropGraphExits(void* table) noexcept { delete static_cast<GraphExits*>(table); }

}  // namespace vm
}  // namespace internal
}  // namespace script

#endif
