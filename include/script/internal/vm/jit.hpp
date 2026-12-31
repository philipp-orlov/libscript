// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The baseline compiler's interface to the rest of the vm core. A function that has run hot is translated, one bytecode
// instruction at a time, into machine code that works on the same frame the interpreter uses: every register of the frame
// is in memory at every instruction boundary, so the interpreter and the compiled code can hand a frame to one another at
// any instruction (a call, a back edge, an exception handler).
//
// A compiled function is entered with its frame already pushed (`Frame::entry` set); it runs to the frame's return,
// pops the frame and returns the owned result (or the exception sentinel, with the frame popped and the exception
// pending), exactly as `run` does for an entry frame.
#pragma once

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace jit {
struct CodeSpan;
}
namespace vm {

enum class Op : std::uint16_t;
struct CodeBlock;
struct Ins;

namespace jit {
using ::script::internal::jit::CodeSpan;
}

/// The values that the code of a `Tier1Code::graphJob` will compare against: they live until it is dropped or its code is.
const std::vector<JSValue>& graphJobHeld(const void* job) noexcept;
/// The compile a helper has of the block of `code` (may be null) ends, or never begins.
void dropGraphJobOf(Tier1Code* code, VM* vm) noexcept;

/// What `compileTier1` makes. Owned by its code block.
struct Tier1Code
{
    /// What code of the graph tier found out as it left (graph.hpp, `note`): per instruction, then per register for what the
    /// code was entered with. Empty until there is something.
    LeanVec<std::uint8_t> graphNotes;
    LeanVec<std::uint32_t> graphHeads;  ///< the loop heads that code is wanted from, the last asked for last (two at most)
    std::uint32_t graphUses[2] = {};    ///< how often a frame went in at each
    std::uint32_t graphWait = 0;        ///< rounds of loops it has no way into, since it was made
    std::uint32_t waitHead = ~0u;  ///< the loop head most of those rounds were at
    void* graphJob = nullptr;           ///< a compile of the graph tier a helper is at (`GraphJob`)
    /// The copy that takes the block's place once a helper has made its optimized code (`noteHotCallee`), or null; kept as
    /// `CodeBlock::mergedCopy` is.
    CodeBlock* copyAhead = nullptr;
    std::uint8_t putOff = 0;     ///< how often its first optimized code was put off (`CompileBudget`)
    std::uint8_t copyLooks = 0;  ///< how often the block has looked for the copy's baseline code, which a helper writes
    std::uint8_t graphDrops = 0;        ///< how many of them came too late: what they had taken for constant had moved, or nothing asked for them for long
    // One per compiled function, freed when its code is: from the payload pool, as are its tables (`Vec`).
    static void* operator new(std::size_t bytes) { return PoolAlloc<char>().allocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), bytes); }
    std::uint8_t* rx = nullptr;               ///< where the code runs
    void* entry = nullptr;                    ///< the code for the first instruction
    void* ctorEntry = nullptr;                ///< the same for a frame `new` made: optimized code is not always made for those
    std::size_t bytes = 0;
    Vec<std::uint32_t> labels;        ///< per instruction index: offset from `rx` of its code, or ~0u
    Vec<ValidityCell*> validities;    ///< cells the code reads, each held with a count of its own
    void* addressFor(std::uint32_t index) const noexcept { return rx + labels[index]; }
    /// Where a frame that stopped at a `yield` or an `await` goes on, per instruction index as `labels`: after a stop, code
    /// that enters the optimized code there when `resumes` has a way in. Elsewhere, and in a function that never stops, `labels`.
    Vec<std::uint32_t> starts;
    const std::uint32_t* startAt = nullptr;   ///< `starts.data()` or `labels.data()`
    void* startFor(std::uint32_t index) const noexcept { return rx + startAt[index]; }
    Vec<std::uint32_t> resumeIndex;   ///< the instruction after each stop
    Vec<void*> resumes;               ///< for each of them, the way into the optimized code in use, or null
    /// Calls whose callee, run in place by the optimized code, kept leaving that code: the call's instruction in the low 24
    /// bits, in how many compiles that happened above them. After the second the call is made (`inlineRefused`).
    Vec<std::uint32_t> inlineLeft;
    /// Whether the callee of call `i` is no longer to be run in place.
    bool inlineRefused(std::uint32_t i) const noexcept
    {
        for (const std::uint32_t e : inlineLeft)
            if ((e & 0xFFFFFFu) == i)
                return (e >> 24) >= 2;
        return false;
    }
};

/// The native behind `Math.floor`, `Math.sqrt` and the other one-argument functions of `Math`: a function whose `data` is
/// a `double (*)(double)`, which compiled code calls directly.
/// The loop written in JavaScript that a native array method hands a call to (`forEach`, `map` and the others that
/// call back for each element, builtins_array.cpp), for a call with `argc` arguments; null when `method` is not one.
JSFunction* arrayScriptLoop(VM& vm, JSValue method, unsigned argc);
FastNative mathUnaryNative() noexcept;
/// `Number.isInteger`/`isNaN`/`isFinite`/`isSafeInteger` (data 0 to 3) and `Object.is`: compiled code answers them itself.
FastNative numberIsNative() noexcept;
FastNative objectIsNative() noexcept;
/// `Array.isArray`: compiled code answers it itself (it is no leaf: a revoked proxy throws).
FastNative arrayIsArrayNative() noexcept;
/// What the array methods written in JavaScript call, for the graph tier: a function of the VM and up to two values that runs no
/// script and gives 0 when the native has to be called; null for any other native. The first asks whether a value is an array.
struct ArrayHelper
{
    std::uint64_t (*fn)(VM*, std::uint64_t, std::uint64_t) noexcept;
    std::uint8_t args;
    bool asks, writes, makes;  ///< `makes`: a new array
    std::uint8_t zeros = 0;    ///< of zeros: 1 as many as the first value says, 2 as many as that array has elements
};
const ArrayHelper* arrayHelperOf(FastNative native) noexcept;
/// An array of `n` zeros; null when there is no room for it.
JSArray* arrayOfZeros(VM* vm, std::uint32_t n) noexcept;
/// `Object.prototype.hasOwnProperty`: compiled code asks `scriptVmSsaHasOwn` for a name on a plain object.
FastNative hasOwnPropertyNative() noexcept;
FastNative objectKeysNative() noexcept;
/// `Object`, and what `Object.getOwnPropertyNames` and `Object.getOwnPropertySymbols` (`nativeData` 1) are.
FastNative objectNative() noexcept;
FastNative ownNamesNative() noexcept;
FastNative objectCreateNative() noexcept;
/// `Object.hasOwn`: the same question with the object and the name as its arguments.
FastNative objectHasOwnNative() noexcept;
/// `Math.pow`, `Math.atan2`, `Math.hypot`: of two numbers, compiled code works them out itself (no leaves: they convert
/// what is not a number, which may run script).
FastNative mathPowNative() noexcept;
FastNative mathAtan2Native() noexcept;
FastNative mathHypotNative() noexcept;
/// `Math.atan2` of two doubles, for compiled code.
SCRIPT_JIT_ABI double mathAtan2Of(double y, double x) noexcept;
/// `Math.hypot` of two doubles, for compiled code.
SCRIPT_JIT_ABI double mathHypotOf(double x, double y) noexcept;
/// The functions of `Math` the SSA tier does itself (`Unary`: any other of one double).
enum class MathOp : std::uint8_t { None, Unary, Floor, Ceil, Trunc, Round, Sqrt, Abs, Fround, Clz32, Min, Max, Imul };
MathOp mathOp(FastNative native, const void* data) noexcept;
/// `String.prototype.charAt`, and with data 1 `charCodeAt`: compiled code reads a character itself.
FastNative stringCharNative() noexcept;
/// `String.prototype.codePointAt`: compiled code reads a character, or a pair of surrogates, itself.
FastNative stringCodePointNative() noexcept;
/// `String.prototype.localeCompare`: compiled code compares two flat strings itself.
FastNative stringCompareNative() noexcept;
/// The order `localeCompare` gives two strings, where no collator has to be asked: false when one has to.
bool localeOrder(JSValue a, JSValue b, int* order) noexcept;
/// Whether that is always the order of their units (a system without ICU).
bool localeByUnits() noexcept;
/// What a native that is `JSFunction::kTame` answers when it does not throw: 1 a string, 2 a truth value, 3 a number, 0 some primitive.
int tameAnswers(JSFunction* f) noexcept;
/// Of the two that answer a truth value, `isNaN` and `isFinite` of the global object, whether `f` is the second.
bool globalIsFinite(JSFunction* f) noexcept;
/// `String.prototype.indexOf` and its family (`startsWith` is data 3, `endsWith` 4): compiled code compares a short constant
/// itself.
FastNative stringIndexOfNative() noexcept;
/// Its answer for two strings and a position that is an int32 or undefined.
JSValue stringSearchQuick(JSValue self, JSValue needle, JSValue from, int how);
/// `indexOf` of one unit in the string `self`, from an int32 or undefined; 0 for any other `from`.
std::uint64_t findUnitFrom(std::uint64_t self, std::uint64_t unit, std::uint64_t from) noexcept;
/// `String.prototype.slice`, `substring` (data 1) and `substr` (2): compiled code compares a short range with a constant
/// itself (`s.slice(a, b) === 'k'`).
FastNative stringSliceNative() noexcept;
/// The function that compares what the one with data `how` of a string for two places would make with a text: `true` or `false`, or 0
/// when that takes the call.
using SliceTest = std::uint64_t(std::uint64_t self, std::uint64_t first, std::uint64_t second, std::uint64_t text) noexcept SCRIPT_JIT_ABI;
SliceTest* sliceTest(unsigned how) noexcept;
/// `s += self.slice(a, b)` (or `substring`, 1, or `substr`, 2) with a register that holds a string `s`: 0 where it cannot be made.
using SliceAppend = std::uint64_t(VM* vm, std::uint64_t s, std::uint64_t self, std::uint64_t a, std::uint64_t b) noexcept SCRIPT_JIT_ABI;
SliceAppend* sliceAppend(unsigned how) noexcept;
/// `parseInt`: of a string (and a radix that is a number or absent) it runs no script, so compiled code calls it straight.
FastNative parseIntNative() noexcept;
void noteApply(VM& vm, JSValue self) noexcept;  ///< `f.apply` of script function `self`, told to the profile of its call
FastNative reflectOpNative() noexcept;     ///< `Reflect.get` (native data 0), `set` (1), `has` (2) and others
FastNative reflectProtoNative() noexcept;  ///< `Reflect.getPrototypeOf` (native data 0)
/// `RegExp.prototype.test`, and its usual case without a call that may run script (`regexpTestQuick`: 1 or 0, -1 when
/// it is not that case).
FastNative regexpTestNative() noexcept;
FastNative regexpExecNative() noexcept;
/// `Array.prototype.includes` (data 0), `indexOf` (1) and `lastIndexOf` (2), and for the first two what they answer with no
/// script run: `self` an array with no hole on the way, `from` an int32 or undefined; false for the rest.
FastNative arrayIndexOfNative() noexcept;
/// `Math.random`, and the state it steps, which compiled code steps in line as it does.
FastNative mathRandomNative() noexcept;
std::uint64_t* mathRandomState() noexcept;
bool arraySearchQuick(VM& vm, JSValue self, JSValue needle, JSValue from, bool includes, JSValue* out);
/// A new literal that begins with all of the array `src`, and has room for `more` elements: 0 when `src` has to be iterated.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSpreadNew(VM* vm, std::uint64_t src, std::uint64_t more) noexcept;
/// `[...src]` (`Op::SpreadArr`) into the literal `to`: the mark of a hole when all of it was copied at once, undefined when it has to be
/// iterated; 0, and nothing done, without memory for it.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSpreadArray(VM* vm, std::uint64_t to, std::uint64_t src) noexcept;
/// The same for compiled code: 0 for the rest.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmArraySearch(VM* vm, std::uint64_t self, std::uint64_t needle, std::uint64_t from, std::uint64_t includes) noexcept;
int regexpTestQuick(VM& vm, JSValue self, JSValue str);
/// `(vm, this, first argument, second argument)`: the result of a call that runs no script, or 0: nothing was done that a
/// second try would not do.
using WholeCall = std::uint64_t (*)(VM*, std::uint64_t, std::uint64_t, std::uint64_t) noexcept;
/// The function that does the usual calls of `f` with `argc` arguments, for `RegExp.prototype.exec` and `test` and `match` and
/// `replace` of strings; null for any other native. (With one argument, the last parameter says that compiled code has looked
/// at both: see `GraphEmit::refuses`.)
WholeCall regexpCallOf(JSFunction* f, std::uint32_t argc) noexcept;
/// The entry that gives the number of matches of `re`, a RegExp with `g`, where `match` gives a list of them; else null.
WholeCall matchCountOf(JSValue re) noexcept;
/// The first eight bytes, but for its flags, of a RegExp as a literal makes it; 0 while none was made.
std::uint64_t regexpHeader(VM& vm) noexcept;
/// Where compiled code finds what `Program::refuses` reads, from such an object. `text`, `plain`: pointers, one from the other; `moves`: a byte of the text,
/// whether its `lastIndex` counts; the rest are of the program.
struct RegExpPlaces
{
    std::int32_t lastIndex, text, moves, plain, oneStart, starts;
};
RegExpPlaces regexpPlaces() noexcept;
/// The one RegExp of a literal's site (`bi::sharedRegExpLiteral`) for a constant of the code that is compiled, which then
/// rests on `RegExp.prototype` as made (`VM::compileRests`): false when there is none, or it may not be one.
bool regexpOfSite(VM& vm, JSValue pattern, JSValue flags, JSValue* out);
/// Such a RegExp with a `plain` program: the units a match begins with, where it only looks at the start of the text (as
/// `Program::starts`; null: it looks further), and whether its `lastIndex` counts. False for any other object.
struct RegExpKnown
{
    const std::uint32_t* starts;
    bool moves;
};
bool regexpKnown(JSValue re, RegExpKnown* out) noexcept;
/// The usual cases of `parseInt` (a number, a short decimal string), without a call: false for the rest.
bool parseIntQuick(JSValue v, JSValue r, JSValue* out) noexcept;
/// The constructor of `Map`, `Set`, `WeakMap` and `WeakSet` (data says which): with no argument it runs no script.
FastNative tableCtorNative() noexcept;
/// `new f()` of such a constructor `f`, owned: a Map or Set keeps its state in its own cell. `root`: the root shape of its
/// prototype, when the caller has it.
JSObject* newTableObject(VM& vm, JSFunction* f, Shape* root = nullptr);
/// `new Map(init)` and its kin where no code of the program runs (a plain array, a table of the same kind), or null.
JSObject* newTableFrom(VM& vm, JSFunction* f, JSValue init);
/// Calls `visit` with the storage of the Map, Set, WeakMap or WeakSet that `table` is the state of, for the collector.
void tableStorage(NativeState* table, void (*visit)(void* context, const void* at, std::size_t bytes), void* context) noexcept;
/// `this` for `new f(...)` of a native constructor `f` whose prototype's root shape (of three slots in place) is `root`,
/// owned: a plain object, but for `Date` one with the state in its own cell.
JSObject* newNativeThis(VM& vm, JSFunction* f, Shape* root);
/// The constructor of `Date`, and `new Date()`, `new Date(number)` or `new Date(date)` with no script run: owned, or null
/// for another argument.
FastNative dateCtorNative() noexcept;
JSObject* newDateQuick(VM& vm, JSValue from, std::uint32_t argc);
/// `new Date(y, m, ...)` of numbers, null when one is something else.
JSObject* newDateOf(VM& vm, const JSValue* args, std::uint32_t argc);
/// `Date.prototype.getTime` (and `valueOf`), and its answer for `self`: false when that is no Date.
FastNative dateGetTimeNative() noexcept;
FastNative dateGetterNative() noexcept;
bool dateTimeQuick(JSValue self, JSValue* out) noexcept;
/// Part `part` of `self` (the native data of `getHours` and its kind) into `out`; false when `self` is no Date.
bool datePartQuick(JSValue self, std::uintptr_t part, JSValue* out);
/// Where in its cell a Date with no `Rare` has its time value.
std::int32_t dateTimeOffset() noexcept;
/// `DataView.prototype.getInt8` and the others: data is the element kind, and 256 for a set.
FastNative dataViewAccessNative() noexcept;
/// `%TypedArray%.prototype.set`, which optimized code does in place between two arrays of bytes.
FastNative typedArraySetNative() noexcept;
/// Its usual case (`source` of the same kind that fits at `place`, undefined or a whole number): undefined, or 0 with nothing done.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTypedSet(std::uint64_t self, std::uint64_t source, std::uint64_t place) noexcept;
/// `Map.prototype.get` and the `has` of Map and Set (and of the weak ones: data says which class, `tableClassOf`), which
/// optimized code calls straight through `scriptVmSsaTableFind`.
FastNative tableGetNative() noexcept;
/// `then` and `catch` of promises, and `Promise.resolve`, which optimized code calls through `scriptVmSsaPromiseCall`.
FastNative promiseThenNative() noexcept;
FastNative promiseCatchNative() noexcept;
FastNative promiseResolveNative() noexcept;
FastNative tableHasNative() noexcept;
/// `set` or `add`, and `delete`, of all four, which optimized code calls through `scriptVmSsaTablePut`.
FastNative tableSetNative() noexcept;
FastNative tableDeleteNative() noexcept;
ObjClass tableClassOf(void* data) noexcept;
/// For optimized code, which calls it with the registers it keeps saved: `self.get(key)` (bit 0 of `clsAndHas`: `has`,
/// true or false) where self is a Map or Set of class `clsAndHas >> 1`; the value is borrowed from the table. Nothing is
/// made or let go of. The bits of `JSValue::exception()` when that cannot be answered so.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaTableFind(std::uint64_t self, std::uint64_t key, std::uint64_t clsAndHas);
/// Where the entry of `key` ends in the table `self`, an object: 0 for none, 1 where the native has to look (`scriptVmSsaTableFind`).
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTableEntry(std::uint64_t self, std::uint64_t key, std::uint64_t cls) noexcept;
/// The walk of the cell `self` (`bi::tableWalk`): its state as a number below 2^31, or all ones where it is not one of those.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTableWalk(VM* vm, std::uint64_t self) noexcept;
/// Where the entry ends that comes after number `state` in a Map or a Set, 0 without one, 1 when its number is no int32.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTableStep(std::uint64_t self, std::uint64_t state) noexcept;
/// The same for `self.set(key, value)` or `self.add(key)` (what it returns: self), and with bit 0 of `clsAndDelete` for
/// `self.delete(key)`. No script runs and no cell is made; a key or a table for which one would be is not answered.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaTablePut(std::uint64_t self, std::uint64_t key, std::uint64_t value,
                                                            std::uint64_t clsAndDelete);
/// The same with any key, for code that may make cells here: self, the boolean, or 0 (nothing has happened).
/// The elements of the array `list` from `from` on, as `[a, ...rest] = list` has them, in an array; 0 for what is no array, and where there
/// is a hole.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmArrayRest(VM* vm, std::uint64_t list, std::uint32_t from) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTablePut(VM* vm, std::uint64_t self, std::uint64_t key, std::uint64_t value,
                                                         std::uint64_t clsAndDelete) noexcept;
/// `Reflect.get(target, key)` (`how` 0), `Reflect.has(target, key)` (2), `Reflect.getPrototypeOf(target)` (16) and
/// `Reflect.set`: the answer, borrowed, or 0 where nothing has happened and the function itself has to be called.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmReflect(VM* vm, std::uint64_t target, std::uint64_t key, std::uint32_t how) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmReflectSet(VM* vm, std::uint64_t target, std::uint64_t key, std::uint64_t value,
                                                           std::uint64_t receiver) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmHasOwnProperty(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmObjectKeys(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmObjectToString(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaHasOwn(VM* vm, std::uint64_t self, std::uint64_t key) noexcept;
/// `o[k]` of a dictionary object and an atom or symbol key, for compiled code whose megamorphic table missed: the value's
/// bits, or 0 (not that case, or no data property: the general read runs).
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitDictRead(VM* vm, std::uint64_t objectBits, std::uint64_t keyBits) noexcept;
/// `v.length` for any value: borrowed, and 0 when that is no plain read.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitLength(VM* vm, std::uint64_t bits) noexcept;
/// What the plain object `object` has under `key`, a value of any kind but an object: borrowed, undefined for nothing, and 0 when
/// that is no plain read.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitKeyedRead(VM* vm, std::uint64_t objectBits, std::uint64_t keyBits) noexcept;
/// `object[key] = v` where that is a plain store to a plain object: 0 with nothing done when it is not.
/// `a.length = n` of an array with nothing special, which gets no longer: 0 with nothing done when it is not that.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitCutArray(VM* vm, std::uint64_t objectBits, std::uint64_t n) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitHasIndex(VM* vm, std::uint64_t objectBits, std::uint32_t n) noexcept;
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitKeyedPut(VM* vm, std::uint64_t objectBits, std::uint64_t keyBits, std::uint64_t v) noexcept;
/// The getters of `DataView.prototype`: data 0 `buffer`, 1 `byteLength`, 2 `byteOffset`.
FastNative dataViewGetterNative() noexcept;
/// The getters of `%TypedArray%.prototype`: data 0 `length`, 1 `byteLength`, 2 `byteOffset`, 3 `buffer`.
FastNative typedGetterNative() noexcept;
/// The getters of `ArrayBuffer.prototype`: data 0 `byteLength` (16 more for SharedArrayBuffer's).
FastNative arrayBufferGetterNative() noexcept;
/// The getter of `size` of `Map.prototype` and `Set.prototype`, and the class its data says.
FastNative tableSizeNative() noexcept;
ObjClass tableSizeClass(void* data) noexcept;
/// How many entries a Map or a Set has.
std::uint32_t tableSizeOf(JSObject* table) noexcept;
/// Where compiled code reads the size of a Map or Set in its state: the first and the last entry (`entries` and the
/// word after it), 32 bytes each, and how many of them are deleted. Not `ok` when the entries are not kept so.
/// Also where optimized code probes the key index (`slots`, its begin and end) and an entry's `key`, `value` and `live`.
struct TableLayout
{
    std::int32_t entries = 0, dead = 0, last = 0;  ///< `last`: the position of the entry found last
    std::int32_t slots = 0, key = 0, value = 0, live = 0, seq = 0;
    std::int32_t used = 0;  ///< in the state: the slots of the index that are not empty
    std::int32_t nextSeq = 0;  ///< in the state: the number of the next entry to come
    std::int32_t walked = 0;  ///< in the state, a byte: a walk has begun
    bool ok = false;
};
TableLayout tableLayout() noexcept;
/// The state of a native iterator, in its cell after the header: its family and how it steps, and of a Map's or a Set's the
/// table, the table's state, the sequence number and the position of the entry it gave last, and where in an entry a step
/// finds what it gives. `seq`: an entry's number.
struct IterLayout
{
    std::int32_t family, how, table, state, last, at, first, second, seq;
    std::uint8_t tableValues, tablePairs;
};
IterLayout iterLayout() noexcept;
/// The rest of an array's iterator: the array, the index of the next element, and whether it came to its end.
struct ArrayIterLayout
{
    std::int32_t target, index, finished;
    std::uint8_t arrayValues, arrayPairs, arrayKeys;
};
/// The state of a walk of a Map's keys or values: these bits over the number of the entry given last. (In a double, past the
/// limit: `bi::walkState`.)
namespace walk {
inline constexpr std::uint32_t kLimit = 1u << 30, kKeys = 1u << 31, kValues = kKeys | kLimit;
}
namespace bi {
ArrayIterLayout arrayIterLayout() noexcept;
/// `Symbol.iterator`, `keys` and `entries` of arrays, and what a call of one makes for the object `self` (0: no memory); `kind`: its
/// `nativeData`.
FastNative arrayIteratorNative() noexcept;
std::uint64_t newArrayIterator(VM* vm, std::uint64_t self, std::int64_t kind) noexcept;
/// The same, already at the index `at`.
std::uint64_t arrayIteratorAt(VM* vm, std::uint64_t self, std::int64_t kind, std::uint32_t at) noexcept;
/// Whether `next` and `Symbol.iterator` of the iterators of Maps (`map`) or Sets are as made.
bool tableItersIterate(VM& vm, bool map);
/// Whether no iterator of an array, a Map or a Set has a `return`; when that changes, `globalEpoch` does.
bool nothingCloses(VM& vm);
/// What the native `f` gives for a Map or a Set: 1 the iterator it has as `Symbol.iterator`, 2 a Map's keys, 3 a Map's values; else 0. `map`: of a Map.
int tableIteratorOf(JSFunction* f, bool* map) noexcept;
}
/// `Array.prototype.push` and `pop`: compiled code does the usual case itself.
FastNative objectCtorNative() noexcept;
FastNative arrayPushNative() noexcept;
FastNative arrayPopNative() noexcept;
/// `String.fromCharCode`: compiled code gives a one-argument call of a character below 256 its kept string.
FastNative stringFromCharCodeNative() noexcept;
/// `String.fromCodePoint`: the same.
FastNative stringFromCodePointNative() noexcept;
FastNative numberTextNative(bool of) noexcept;
/// `Number`, `Boolean`.
FastNative numberCtorNative() noexcept;
FastNative booleanCtorNative() noexcept;
/// Whether a `Math` native's data is `Math.sqrt`'s, which compiled code does with one instruction.
bool mathUnaryIsSqrt(const void* data) noexcept;

/// Optimized code of a function that changes no object it did not make and no global, and calls only itself, holds some
/// registers without a count (`regs`), and passes them to its calls of itself. Whatever could run other code there -- a
/// failed guard, a slow path -- counts first what every such frame from there up holds (`scriptVmBorrowGate`).
struct BorrowInfo
{
    std::vector<std::uint16_t> regs;
    std::uint8_t retired = 0;  ///< the code is no longer the function's entry: its calls of itself go the long way
};

/// What the optimizing compiler makes. Owned by its code block.
struct Tier2Code
{
    // One per compiled function, freed when its code is: from the payload pool, as are its tables (`Vec`).
    static void* operator new(std::size_t bytes) { return PoolAlloc<char>().allocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), bytes); }
    BorrowInfo* borrow = nullptr;                                 ///< owned
    std::uint32_t epoch = 0;                                      ///< `VM::globalEpoch` as it was made
    /// Where it relies on that: the offset of an instruction, and of the way out a jump there goes to once the epoch moves.
    Vec<std::pair<std::uint32_t, std::uint32_t>> epochSites;
    VM* listed = nullptr;                                         ///< whose `epochCodes` it is in
    Vec<const void*> rests;                                       ///< the watched things it rests on (`VM::compileRests`), sorted
    bool patched = false;  ///< its epoch checks are `epochSites`, written over once it no longer holds; else it compares `epoch`
    /// Whether something it took for constant has changed since it was made.
    bool outdated(std::uint32_t globalEpoch) const noexcept
    {
        return patched ? !epochSites.empty() && !listed : epoch != globalEpoch;
    }
    /// Where a loop of it goes round with no look at the host's interrupt flag (made while the host had no interrupt
    /// handler): the offset of an instruction, and of the way out a jump there goes to once the host sets a handler.
    Vec<std::pair<std::uint32_t, std::uint32_t>> pollSites;
    VM* pollListed = nullptr;                                     ///< whose `pollCodes` it is in
    std::uint8_t* rx = nullptr;
    std::size_t bytes = 0;
    void* entry = nullptr;                                        ///< the function's entry, as the baseline code's
    void* argsEntry = nullptr;                                    ///< `CodeBlock::argsEntry` of this code (null: `entry`)
    Vec<std::pair<std::uint32_t, std::uint32_t>> osr;     ///< (loop header, offset from `rx` of the way in)
    Vec<ValidityCell*> validities;
    internal::Vec<JSValue> held;                                    ///< values the code compares against, each counted
    Vec<std::uint8_t> siteExits;                          ///< exits so far at each instruction; 128 more: it has noted a kind this code does not know
    /// Calls whose callee it runs in place and whose guards leave before another instruction: (that one, the call).
    Vec<std::pair<std::uint32_t, std::uint32_t>> inlined;
    bool ctor = false;                                            ///< a frame `new` made may run it
    bool retired = false;                                         ///< taken out of use (`retireTier2`): made again when next asked for
    bool frameless = false;  ///< retired as the one frame of its block left it: none can be in it (none enters retired code)
    std::uint16_t leaving = 0;  ///< exits of it that run an instruction: the way out goes back through it (`scriptVmOptExit`)
    Tier2Code* older = nullptr;                                   ///< a version it replaced, kept while frames may be in it
    Vec<std::uint64_t> exitRecs;                                  ///< the SSA tier's ways out of it (`scriptVmSsaExit`)
    void* graph = nullptr;                                        ///< the graph tier's ways out of it (`GraphExits`), owned
    void* osrAddress(std::uint32_t header) const noexcept
    {
        for (const auto& e : osr)
            if (e.first == header)
                return rx + e.second;
        return nullptr;
    }
};
void releaseTier2(Tier2Code* code, VM* vm) noexcept;
/// The optimized code of `code`, which may be running, goes out of use for what the block's profile says now.
bool makeAgain(VM& vm, CodeBlock* code) noexcept;

/// Whether this build and host can run compiled code at all.
bool tier1Available() noexcept;
/// Translate `code`; sets `code->tier1` or, when the function is not suitable, `code->tier1Failed`. Not `Now`:
/// or neither, while a helper thread writes the code: asked again, it is there. `Near`: the code is not due yet, but a helper may
/// begin; `Calls`: that or due, as the block's calls say.
enum class When : std::uint8_t { Now, Due, Near, Calls };
void compileTier1(VM& vm, CodeBlock* code, When when = When::Now);
/// What helpers write of `code` (null: of any block) is not wanted any more.
void dropBaseJobs(VM& vm, CodeBlock* code) noexcept;
/// Gives the baseline code of the copy `d` to a helper; false when none takes it. Then whether the code is there, or (`d->tier1`
/// null) it will not be made; `now`: it is wanted, whoever makes it.
bool writeCopy(VM& vm, CodeBlock* d);
bool copyWritten(VM& vm, CodeBlock* d, bool now);
/// Whether a helper has `code` to write its baseline code: its instructions stay as they are.
bool helperWrites(const VM& vm, const CodeBlock* code) noexcept;
void releaseTier1(Tier1Code* code, VM* vm) noexcept;
/// A copy of `code` that runs the function's calls of itself in place one level deep, made once and kept while a function
/// holds it (null when the function is not one for it); it comes with no count of its own. See self_inline.cpp.
CodeBlock* selfInline(VM& vm, CodeBlock* code);
/// One step of the generator whose code is `code` as an ordinary function, made once; null when it is not one for it. See
/// gen_step.cpp.
CodeBlock* stepBlock(VM& vm, CodeBlock* code);
/// The block that a call of `code`, a generator's or an async function's, runs as an ordinary function (`GenPlan::start`),
/// compiled or with a helper that does it; null when it cannot be made.
CodeBlock* startBlock(VM& vm, CodeBlock* code);
/// The constant of `GenNew` and `AsyncStop`: the uid of a block and one of its first 4096 instructions.
inline JSValue startKey(std::uint64_t uid, std::uint32_t pc) noexcept { return JSValue::boxNumber(double(uid * 4096 + pc)); }
/// `GenNew` and `AsyncStop`: `window` has the `n` registers from their a, `code` and `pc` are of their constant. Owned.
JSValue generatorStarted(VM& vm, const JSValue* window, std::uint32_t n, CodeBlock* code, std::uint32_t pc);
JSValue asyncStopped(VM& vm, const JSValue* window, std::uint32_t n, CodeBlock* code, std::uint32_t pc);
/// `AsyncEnter`, where the frame below is the job's.
void jitAsyncEnter(VM* vm) noexcept;
/// The block that a generator, or an async function that waits, goes on in.
CodeBlock* generatorCode(JSObject* generator) noexcept;
/// The registers of `c` some path from the entry reads before writing, past `this` and the parameters; `reached` gets which
/// instructions a path from the entry reaches.
std::vector<bool> readBeforeWritten(const CodeBlock& c, std::vector<bool>& reached);
/// The registers above the parameters of any function that an instruction may read before one has written them: compiled
/// code of a deferred frame makes them undefined on its way in (what a frame sits on is whatever was there). `readsThis`
/// becomes true when an instruction may read register 0.
std::vector<std::uint16_t> entryUndefs(const CodeBlock& c, bool* readsThis);
/// A block of more instructions is not copied for a few of its callees' (`mergeAgain` does for a call found hot for long).
constexpr std::uint32_t kMergeLarge = 1000;
/// A copy of `code` with the code of the functions its calls have reached (by the uid each `Call` last saw) in place, each
/// behind a guard on that uid, the call the long way after it. Null when no call qualifies. The copy has the profile of
/// what it was made from, and no count of its own. See merge_inline.cpp.
/// The SSA tier's mode: 0 off (tier 2 compiles every function), 1 every instruction through the baseline templates, 2
/// with its own fast paths. `SCRIPT_VM_SSA` sets it; by default it is 2 on every target.
int ssaTierMode() noexcept;
/// Whether the graph tier compiles here: it takes a variable that all functions of a code share for a constant.
bool hasGraphTier() noexcept;
/// From a loop that turned hot (`loop`, its header): only when a call in that loop is one to take in.
CodeBlock* mergeInline(VM& vm, CodeBlock* code, std::uint32_t loop = ~0u, bool* elsewhere = nullptr);
/// The same in a block looked at already, which may be a copy: for the callees found hot since (`noteHot`), or for the calls of
/// the loop at `loop`, when it is not ~0u. `all`: for every call that has run by now.
CodeBlock* mergeAgain(VM& vm, CodeBlock* code, std::uint32_t loop, bool all = false);
void noteHot(VM& vm, CodeBlock* code, std::uint32_t index, std::uint64_t uid);
/// The block `f` (whose block is `code`, turning hot) runs from now on: `selfInline`'s copy when there is one, which `f` then
/// holds in place of `code`. The copy starts cold, in the interpreter, which learns what its instructions make.
CodeBlock* tierUpBlock(VM& vm, struct JSFunction* f, CodeBlock* code);
/// Run the top frame, which belongs to a compiled function, from the instruction at `index`. Returns what `run` would.
JSValue enterTier1(VM& vm, Tier1Code* code, std::uint32_t index);
/// The same from the start of `fr`, the top frame, after an `enterTier1` of this native frame: what the code returns, as a
/// deferred frame holds it. 0 for an exception; one of C++ is thrown.
std::uint64_t enterTier1Again(VM& vm, Frame* fr, const Tier1Code* code);

/// The interpreter, restricted to one instruction of the top frame: used by compiled code for every instruction it does
/// not translate itself. Returns the raw bits of `kStepFall` (went on to the next instruction), `kStepJump` (the frame's
/// pc is where to go) or the result of the function (a value, or the exception sentinel), the frame having been left.
inline constexpr std::uint64_t kStepFall = kHole;
inline constexpr std::uint64_t kStepJump = kUninit;
std::uint64_t stepInstruction(VM& vm, std::uint32_t index);
/// Whether `next`, where a frame goes on after a call, is an `await` of the call's result, which register `dst` gets.
bool awaitsResult(const Ins* next, std::uint32_t dst) noexcept;
/// Whether a native called with `args` was called by the top frame itself, and that frame awaits its result next.
bool resultAwaited(const VM& vm, const JSValue* args) noexcept;
/// The `yield` or `await` at `index` of the top frame, a generator's: the frame is left, and what it yields returned (owned).
/// `kStepFall` for an `await` that went on in place: the frame stays, with the value in the instruction's register.
JSValue jitSuspend(VM& vm, std::uint32_t index);
/// Where compiled code finds the fields of a generator's state, in the generator's cell after its slots: byte offsets in
/// the state, `regs` that of the kept registers, and the value of `state` for a suspended one.
struct GenLayout
{
    std::int32_t count, regs, pcIndex, resumeDst, state, delegating, raw, callee, resumeCode, room, requests;
    std::uint8_t start, suspended, running, done;
};
const GenLayout& genLayout() noexcept;
/// The state of a new generator of `code` that goes on at `pc` with `count` values kept, before its callee and those values
/// are stored: `kGenStateWords` words, for `Op::GenNew` in compiled code.
inline constexpr unsigned kGenStateWords = 7;
void generatorImage(CodeBlock* code, std::uint32_t count, std::uint32_t pc, std::uint64_t words[kGenStateWords]);
/// Whether the generators of `c` have their state in their own cells, after the header.
bool generatorInCell(const CodeBlock* c) noexcept;
std::size_t generatorCellBytes(const CodeBlock* c) noexcept;  ///< the bytes of such a cell
/// Whether frame `fr` may go on in block `d`, a copy of its own with more registers: the state of its generator, when it has
/// one, must have room for what `d` keeps at a stop.
bool generatorTakes(VM& vm, const Frame* fr, CodeBlock* d);
/// `IterNext` or `GenStep` at `index` of the top frame stepped a generator (`GenPlan::step`), which came back with `bits` (0
/// on an exception) and is not simply suspended with a value. The step's result written; 0 on an exception.
int jitGenLeave(VM& vm, std::uint32_t index, std::uint64_t bits);
/// Records in the element profile of instruction `index` (elemprof, and the typed kind) what `base` is.
void noteElemBase(CodeBlock* code, std::uint32_t index, JSValue base);
/// What the interpreter does when the call that the instruction at `index` made returned the exception sentinel: look for
/// a handler in the top frame; `kStepJump` if there is one, else the frame is left and the exception sentinel returned.
std::uint64_t stepThrow(VM& vm, std::uint32_t index);

/// One instruction's work without the interpreter's dispatch (interp.cpp): 1 when done, 0 for a pending exception, with
/// the frame's pc set after the instruction. For compiled code that has no template of its own for the instruction, or
/// whose template gave up.
int jitPutGlobal(VM& vm, std::uint32_t index);
int jitGetGlobal(VM& vm, std::uint32_t index);
int jitGetProp(VM& vm, std::uint32_t index);
int jitPutProp(VM& vm, std::uint32_t index);
int jitInitProp(VM& vm, std::uint32_t index);
int jitDefPrivMethod(VM& vm, std::uint32_t index);
int jitNewObject(VM& vm, std::uint32_t index);
int jitNewArray(VM& vm, std::uint32_t index);
/// Whether the `NewArray` at `i` starts a literal of number constants only, more than an array holds in its cell: after
/// it, for each element, a `LoadInt` or a `LoadK` of a number and the `ArrayPush` of that register. Compiled code
/// makes such an array with its elements in one call (`jitNewArrayFilled`) and has no code for the `ArrayPush`es.
bool numberLiteralAt(const CodeBlock& code, std::uint32_t i) noexcept;
/// Whether the `ArrayPush` at `i` is one of such a literal.
bool numberLiteralPush(const CodeBlock& code, std::uint32_t i) noexcept;
int jitNewArrayFilled(VM& vm, std::uint32_t index);
int jitArrayPush(VM& vm, std::uint32_t index);
int jitBinary(VM& vm, std::uint32_t index);
/// `a op b` of two BigInts into the register `slot` of a deferred frame: 1, or 0 with nothing done when it is not for here
/// (`jitArith` then). Null for an operator that has none. (bigint_fast.cpp)
using BigEntry = std::uint64_t (SCRIPT_JIT_ABI*)(VM* vm, std::uint64_t a, std::uint64_t b, JSValue* slot);
BigEntry bigEntry(Op op) noexcept;
int jitArith(VM& vm, std::uint32_t index);  ///< `Add` to `UShr`: `jitBinary`, after two BigInts
int jitBinaryImm(VM& vm, std::uint32_t index);
int jitStepOne(VM& vm, std::uint32_t index);  ///< `Inc` and `Dec`
int jitInstanceOf(VM& vm, std::uint32_t index);
/// Replace a bound function (without bound arguments) in a call's window by its target and `this`.
void jitUnwrapBound(VM& vm, JSValue* R, std::uint32_t base, std::uint32_t* argc);
/// `f.call(thisArg, ...)` with `f` a function: the call is the one of `f` a register up (`base` and `argc` move).
bool jitUnwrapCall(VM& vm, JSValue* R, std::uint32_t* base, std::uint32_t* argc) noexcept;
/// The call's arguments in an array, for `arguments` and rest parameters.
JSArray* jitCaptureArguments(VM& vm, const CodeBlock* c, const JSValue* args, std::uint32_t argc);
void learnRest(const VM& vm, CodeBlock* c, std::uint32_t argc) noexcept;
int jitIn(VM& vm, std::uint32_t index);
int jitTrapRefused(VM& vm, std::uint32_t index);  ///< throws what a store in strict code does when a `set` trap refused it
int jitToString(VM& vm, std::uint32_t index);
int jitToConcat(VM& vm, std::uint32_t index);
/// Instruction `i`, whose operand optimized code takes for no object, has met one: noted as an exit there would.
void noteObject(CodeBlock& code, std::size_t i) noexcept;
int jitAppendAll(VM& vm, std::uint32_t index);
int jitAppend(VM& vm, std::uint32_t index);
int jitStrCat(VM& vm, std::uint32_t index);
int jitToNumber(VM& vm, std::uint32_t index);
int jitUnary(VM& vm, std::uint32_t index);
int jitCopyBox(VM& vm, std::uint32_t index);
int jitPromiseNew(VM& vm, std::uint32_t index);
int jitPromiseSettle(VM& vm, std::uint32_t index);
int jitRestSlice(VM& vm, std::uint32_t index);
int jitSpreadObj(VM& vm, std::uint32_t index);
int jitSpreadArr(VM& vm, std::uint32_t index);
/// `IterRest` along an array without holes; 2: a step of the interpreter does it.
int jitIterRest(VM& vm, std::uint32_t index);
int jitInitElem(VM& vm, std::uint32_t index);
int jitToKey(VM& vm, std::uint32_t index);
int jitSetFnName(VM& vm, std::uint32_t index);
int jitKeysOf(VM& vm, std::uint32_t index);
int jitForInHas(VM& vm, std::uint32_t index);
std::uint64_t graphOwnNames(VM* vm, std::uint64_t cell) noexcept;
/// `a.push(v)` or `a.pop()` the optimized code did not finish in place: the native (checked by the caller) called.
int jitArrayPushPop(VM& vm, std::uint32_t index);
int jitGetSuperCtor(VM& vm, std::uint32_t index);
int jitFreshThisIfBound(VM& vm, std::uint32_t index);
/// `NewThis`: the object `new` of the script function `callee` makes for its `this` (an exception when reading its
/// `prototype` threw).
JSValue jitNewThisValue(VM& vm, JSValue callee);
int jitNewThis(VM& vm, std::uint32_t index);
int jitProxyPart(VM& vm, std::uint32_t index);
int jitGenOp(VM& vm, std::uint32_t index);  ///< `GenAt` to `GenFn`
int jitGenStep(VM& vm, std::uint32_t index);
int jitAsyncGenNext(VM& vm, std::uint32_t index);
int jitTrapResult(VM& vm, std::uint32_t index);
int jitCallSpread(VM& vm, std::uint32_t index);
/// Which ways `JNotPairs` has gone, in its profile.
constexpr std::uint8_t kPairsSeen = 1, kOthersSeen = 2;
/// The test of `JNotPairs` on the iterator and its `next`.
int jitIsPairs(VM* vm, JSValue iterator, JSValue next) noexcept;
/// Whether arrays iterate as made, which moves `VM::arrayIterationEpoch` on.
int jitArraysIterate(VM* vm) noexcept;
int jitIterPair(VM& vm, std::uint32_t index);
/// Whether the walk of the Map or Set `src` has to be closed when it ends early (`bi::tableWalkIterator`).
int jitWalkCloses(VM* vm, JSValue src) noexcept;
int jitAsyncEnd(VM& vm, std::uint32_t index);
int jitStartStopped(VM& vm, std::uint32_t index);
/// The test of `JNotAwaited` on what is awaited, where no job is between (`awaitedTest`).
int jitAwaited(VM* vm, JSValue v) noexcept;
/// Where in the cell of a promise its outcome is.
/// A spread call's arguments, from the array in its window's first register, over the window from there (`CallSpread`):
/// their count, or -1 with nothing done when the window would not fit or the callee is not a function.
/// A call is over and the caller's registers end at `end`: what a spread call's arguments left past them is let go of
/// (`VM::argsHigh`).
void jitDropArgsPast(VM& vm, JSValue* end) noexcept;
inline void argsDone(VM& vm, JSValue* end) noexcept
{
    if (vm.argsHigh > end) [[unlikely]]
        jitDropArgsPast(vm, end);
}
std::int64_t jitSpreadArgs(VM& vm, std::uint32_t index);
int jitIterInit(VM& vm, std::uint32_t index);
int jitDelegateCall(VM& vm, std::uint32_t index);
int jitDelegateDone(VM& vm, std::uint32_t index);
int jitGetIteratorObj(VM& vm, std::uint32_t index);
int jitIterBegin(VM& vm, std::uint32_t index);
int jitNewRegExp(VM& vm, std::uint32_t index);
int jitRestList(VM& vm, std::uint32_t index);
int jitSharedRegExp(VM& vm, std::uint32_t index);
int jitEnvHas(VM& vm, std::uint32_t index);
int jitArgMap(VM& vm, std::uint32_t index);
int jitArgLoad(VM& vm, std::uint32_t index);
int jitArgStore(VM& vm, std::uint32_t index);
int jitDefPrivate(VM& vm, std::uint32_t index);
int jitIterNext(VM& vm, std::uint32_t index);
int jitIterClose(VM& vm, std::uint32_t index);
int jitGetElem(VM& vm, std::uint32_t index);
int jitGetSuperProp(VM& vm, std::uint32_t index);
int jitPutElem(VM& vm, std::uint32_t index);
int jitDelete(VM& vm, std::uint32_t index);  ///< `delete o.name` and `delete o[k]`
int jitClosure(VM& vm, std::uint32_t index);
int jitNewClass(VM& vm, std::uint32_t index);
int jitDefMember(VM& vm, std::uint32_t index);  ///< `DefMethod`, `DefGetter`, `DefSetter`
int jitNewBox(VM& vm, std::uint32_t index);

}  // namespace vm
}  // namespace internal
}  // namespace script
