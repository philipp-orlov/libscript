// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Helpers the built-in installers share.
#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>

#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/operators.hpp"

namespace script::internal::vm {
/// The end of the elements at the front of [lo, hi) that `in` holds for, looked for in steps that double.
template <class T, class In>
T* frontOf(T* lo, T* hi, In in)
{
    for (std::ptrdiff_t step = 1; lo < hi; step *= 2) {
        T* const at = lo + std::min<std::ptrdiff_t>(step, hi - lo) - 1;
        if (!in(*at)) {
            hi = at;
            break;
        }
        lo = at + 1;
    }
    while (lo < hi) {
        T* const half = lo + (hi - lo) / 2;
        if (in(*half))
            lo = half + 1;
        else
            hi = half;
    }
    return lo;
}
/// The start of those at the back.
template <class T, class In>
T* backOf(T* lo, T* hi, In in)
{
    for (std::ptrdiff_t step = 1; lo < hi; step *= 2) {
        T* const at = hi - std::min<std::ptrdiff_t>(step, hi - lo);
        if (!in(*at)) {
            lo = at + 1;
            break;
        }
        hi = at;
    }
    while (lo < hi) {
        T* const half = lo + (hi - lo) / 2;
        if (in(*half))
            hi = half;
        else
            lo = half + 1;
    }
    return lo;
}

/// Merges the sorted [first, mid) and [mid, last), equal elements of the first part first. `scratch` takes the shorter part.
template <class T, class Less>
void mergeRuns(T* first, T* mid, T* last, Vec<T>& scratch, Less& less)
{
    // So many from one part in a row, and how many more is searched for.
    static constexpr int kMany = 7;
    // What is in its place at the two ends stays there: nothing is left of parts that are in order as they are.
    first = frontOf(first, mid, [&](const T& x) { return !less(*mid, x); });
    if (first == mid)
        return;
    last = backOf(mid, last, [&](const T& x) { return !less(x, mid[-1]); });
    const std::size_t left = std::size_t(mid - first), right = std::size_t(last - mid);
    if (scratch.size() < std::min(left, right))
        scratch.resize(std::min(left, right));
    int many = 0;  // (from the part of the last one: `was`)
    bool was = false;
    if (left <= right) {
        std::copy(first, mid, scratch.data());
        T *a = scratch.data(), *const aEnd = a + left, *b = mid, *to = first;
        while (a < aEnd && b < last) {
            const bool second = less(*b, *a);
            *to++ = second ? *b++ : *a++;
            many = second == was ? many + 1 : 1;
            was = second;
            if (many < kMany) [[likely]]
                continue;
            many = 0;
            if (second && b < last) {
                T* const end = frontOf(b, last, [&](const T& x) { return less(x, *a); });
                to = std::copy(b, end, to);
                b = end;
            } else if (!second && a < aEnd) {
                T* const end = frontOf(a, aEnd, [&](const T& x) { return !less(*b, x); });
                to = std::copy(a, end, to);
                a = end;
            }
        }
        std::copy(a, aEnd, to);
    } else {
        std::copy(mid, last, scratch.data());
        T *a = mid, *const bFirst = scratch.data(), *b = bFirst + right, *to = last;
        while (a > first && b > bFirst) {
            const bool front = less(b[-1], a[-1]);
            *--to = front ? *--a : *--b;
            many = front == was ? many + 1 : 1;
            was = front;
            if (many < kMany) [[likely]]
                continue;
            many = 0;
            if (front && a > first) {
                T* const from = backOf(first, a, [&](const T& x) { return less(b[-1], x); });
                to = std::copy_backward(from, a, to);
                a = from;
            } else if (!front && b > bFirst) {
                T* const from = backOf(bFirst, b, [&](const T& x) { return !less(x, a[-1]); });
                to = std::copy_backward(from, b, to);
                b = from;
            }
        }
        std::copy(bFirst, b, to - (b - bFirst));
    }
}

/// A stable merge sort of the runs that are there (a descending one turned round), short ones made longer by insertion,
/// merged in the order of the "powersort" of J. Ian Munro and S. Wild: few calls of `less`, which may be the program's, and
/// about one for each element of an array in order. In memory of the payload pool (`std::stable_sort` asks the general
/// allocator). `less` may give any answers.
template <class T, class Less>
void mergeSort(T* first, T* last, Less less)
{
    static constexpr std::size_t kRun = 24;
    const std::size_t n = std::size_t(last - first);
    if (n < 2)
        return;
    struct Run
    {
        T* first;
        std::size_t size;
        int power;  ///< how deep in a balanced tree of merges the place between this run and the next is
    };
    Run runs[8 * sizeof(std::size_t) + 2];
    std::size_t count = 0;
    Vec<T> scratch;
    const auto mergeLast = [&] {
        Run &a = runs[count - 2], &b = runs[count - 1];
        mergeRuns(a.first, b.first, b.first + b.size, scratch, less);
        a.size += b.size;
        --count;
    };
    for (T* at = first; at < last;) {
        T* end = at + 1;
        if (end < last) {
            if (less(*end, *at)) {
                for (++end; end < last && less(*end, end[-1]);)
                    ++end;
                std::reverse(at, end);
            } else {
                for (++end; end < last && !less(*end, end[-1]);)
                    ++end;
            }
        }
        // Each more by a search in what is sorted.
        for (T* const to = at + std::min<std::size_t>(kRun, last - at); end < to; ++end) {
            T v = *end;
            T *low = at, *high = end;
            while (low < high) {
                T* const half = low + (high - low) / 2;
                if (less(v, *half))
                    high = half;
                else
                    low = half + 1;
            }
            std::copy_backward(low, end, end + 1);
            *low = v;
        }
        const std::size_t size = std::size_t(end - at);
        if (count) {
            // Twice the middles of the two runs, as parts of twice `n`: the first binary digit they differ in.
            int power = 0;
            std::size_t a = 2 * std::size_t(runs[count - 1].first - first) + runs[count - 1].size, b = a + runs[count - 1].size + size;
            for (;;) {
                ++power;
                if (a >= n) {
                    a -= n;
                    b -= n;
                } else if (b >= n) {
                    break;
                }
                a *= 2;
                b *= 2;
            }
            while (count > 1 && runs[count - 2].power > power)
                mergeLast();
            runs[count - 1].power = power;
        }
        runs[count++] = Run{at, size, 0};
        at = end;
    }
    while (count > 1)
        mergeLast();
}
}  // namespace script::internal::vm

namespace script {
namespace internal {
namespace vm {
namespace bi {

#define NATIVE(name) JSValue name(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc, void* data)
#define UNUSED() \
    (void)vm;    \
    (void)self;  \
    (void)args;  \
    (void)argc;  \
    (void)data

inline JSValue arg(const JSValue* args, std::uint32_t argc, std::uint32_t i) noexcept
{
    return i < argc ? args[i] : JSValue::undefined();
}

inline JSValue str(VM& vm, std::string_view text)
{
    return makeString(vm, text);
}

inline JSValue typeError(VM& vm, const std::string& message)
{
    return vm.throwError(ErrorCode::TypeError, message);
}

/// An own, non-enumerable function property.
inline JSFunction* method(VM& vm, JSObject* target, const char* name, FastNative fn, std::uint32_t length, void* data = nullptr)
{
    Key key = vm.internKey(std::string_view(name));
    JSFunction* f = vm.newNativeFunction(vm.protos.function, fn, data, key, length);
    // The property takes the creation count; the caller's pointer is good for as long as the property is.
    target->putOwn(vm, key, toJSValue(f), attr::kWritable | attr::kConfigurable);
    detail::decRef(key);
    return f;
}

/// `forEach` of a Set or a Map of `entries` entries by its loop in JavaScript, when that is worth it (`worthScript`); else the hole.
JSValue tableInScript(VM& vm, bool isMap, std::uint32_t entries, JSValue self, const JSValue* args);
/// What those loops call (`kArrayCallbacks`).
extern const FastNative kTableHelpers[2];
/// Whether the native method `r` is `forEach` of a Set (0) or of a Map (1); -1: neither.
int tableLoopKind(const Rare* r) noexcept;

/// Sorts `items` as the comparison `compare` says, without calling it, when it only compares one part of each side
/// (`a.x - b.x`) and every item has that part, numbers all or strings all. False, with nothing changed, when not.
bool sortByParts(VM& vm, Vec<JSValue>& items, JSValue compare);
/// The order of a sort without a comparison: that of the texts. False, with nothing changed, when an item is neither a
/// string nor a number.
bool sortAsTexts(VM& vm, Vec<JSValue>& items);
/// 1 for a comparison that is `(a, b) => a - b` in effect, -1 for `b - a`, else 0: on numbers it is pure arithmetic, which the
/// sort can do itself with the same results.
int numericComparator(JSValue compare);
/// Sorts words by value: many by their digits, a few bits each from the lowest on.
void sortWords(Vec<std::uint32_t>& keys);
void sortWords(Vec<std::uint64_t>& keys);

/// The answer of a `DirectNative`: owned here, and compiled code takes it without a count in a deferred frame.
inline std::uint64_t directResult(VM& vm, JSValue v) noexcept
{
    (void)vm;
    return v.bits;
}

inline void value(VM& vm, JSObject* target, const char* name, JSValue v, std::uint8_t attrs = attr::kWritable | attr::kConfigurable)
{
    Key key = vm.internKey(std::string_view(name));
    target->putOwn(vm, key, v, attrs);
    detail::decRef(key);
}

inline JSObject* newPlain(VM& vm, JSObject* proto)
{
    return vm.newObject(proto);
}

/// A constructor function with its prototype object, installed on the global object.
inline JSFunction* constructor(VM& vm, const char* name, FastNative fn, std::uint32_t length, JSObject* proto)
{
    Key key = vm.internKey(std::string_view(name));
    JSFunction* f = vm.newNativeFunction(vm.protos.function, fn, nullptr, key, length);
    f->materialize(vm);
    f->flags |= JSFunction::kConstructor;
    retain(toJSValue(proto));
    f->putOwn(vm, vm.atoms.prototype, toJSValue(proto), 0);
    retain(toJSValue(proto));
    vm.ctorProtos.push_back(proto);
    retain(toJSValue(f));
    proto->putOwn(vm, vm.atoms.constructor, toJSValue(f), attr::kWritable | attr::kConfigurable);
    vm.global->putOwn(vm, key, toJSValue(f), attr::kWritable | attr::kConfigurable);
    detail::decRef(key);
    return f;
}

/// An iterator made by native code: `step` yields the next value (owned) and says whether there was one.
struct IteratorState : NativeState
{
    int family = 0;  ///< an `IteratorFamily`, set by `newNativeIterator`
    /// What compiled code knows of its steps (`iterLayout`): nothing, or the values of an array or a table, or their pairs.
    enum How : std::uint8_t { kAny, kArrayValues, kTableValues, kTablePairs, kArrayPairs, kArrayKeys };
    How how = kAny;
    /// 1: `*out` is the next value; 0: finished; -1: an exception is pending.
    virtual int step(VM& vm, JSValue* out) = 0;
    /// As `step` for an iterator of `[key, value]` pairs (`how` says so): the two elements, owned, with no pair made.
    virtual int stepPair(VM&, JSValue*, JSValue*) { return 0; }
    /// Whether the next step runs no script and does not throw (but for the memory).
    virtual bool tame() const { return false; }
};
/// Which prototype a native iterator has: its own for each of these, `next` checking the receiver is of its kind.
enum IteratorFamily : int { kPlainIterator = 0, kArrayIterator, kStringIterator, kMapIterator, kSetIterator, kRegExpStringIterator, kIteratorFamilies };
/// The cell of an iterator object of `family`, with `bytes` of room for its state, which is to be made there. Owned.
JSObject* newIteratorCell(VM& vm, int family, std::size_t bytes);
/// An iterator object over a `T` made of `args`, in its cell. Owned.
template <class T, class... Args>
JSValue newNativeIterator(VM& vm, int family, Args&&... args)
{
    JSObject* o = newIteratorCell(vm, family, sizeof(T));
    auto* state = ::new (static_cast<void*>(o->embeddedState())) T(std::forward<Args>(args)...);
    state->family = family;
    return toJSValue(o);
}
/// The state of an iterator object (null for an iterator helper, whose state is of another kind).
inline IteratorState* iteratorStateOf(JSObject* o) noexcept
{
    return static_cast<IteratorState*>(o->embeddedState());
}
inline int iteratorFamilyOf(JSObject* o) noexcept
{
    const IteratorState* const state = iteratorStateOf(o);
    return state ? state->family : int(kPlainIterator);
}
/// One step of `o`, an iterator of the runtime of `family` along an array, a string, a Map or a Set, that runs no script: the value,
/// or the hole at the end; 0, with nothing done, for anything else.
SCRIPT_JIT_ABI std::uint64_t iteratorStepTame(VM* vm, std::uint64_t o, std::int64_t family) noexcept;
/// What the iterator `o` of a Map or a Set still gives (`Context::kindFunctions`); undefined for any other object. Owned.
JSValue tableIteratorRest(VM& vm, JSObject* o);
/// The array that `iterator` gives the values of and the index it goes on at, when it is such an iterator with the `next` it
/// was made with; else null.
JSArray* arrayWalked(VM& vm, JSValue iterator, JSValue next, std::uint32_t** index);
/// What an `IterNext` notes of a native iterator (`elemprof`): the values or the indices of an array, or any other.
std::uint8_t arrayWalkOf(const IteratorState* it) noexcept;
/// See builtins_collections.cpp.
bool tableIterate(VM& vm, JSValue src, JSValue* iterator, JSValue* next);
/// Whether the iterators of `family` have their `next` and `Symbol.iterator` as made, and whether `o` is such an iterator.
bool familyIterates(VM& vm, int family);
bool nativeIterates(VM& vm, JSObject* o);
/// The walk of a Map or a Set that iterates as made, with no iterator (`IterInit`): two registers hold the table and, as a
/// number, the sequence of the entry given last. (A walk of a Map's keys or values, which compiled code makes of
/// `for (k of m.keys())`, has a negative one: `namespace walk`.) `tableWalk` begins one: false when `src` is walked another way.
bool tableWalk(VM& vm, JSValue src, JSValue* state);
/// Whether an iterator's two registers are such a walk.
bool walksTable(JSValue src, JSValue state) noexcept;
/// One step: the key and the value of the next entry (a Set's key twice), owned; false at the end, which the caller marks by
/// an undefined state.
bool tableWalkPair(JSValue src, JSValue* state, JSValue* first, JSValue* second);
/// The same step as `next()` gives it: a Set's value, a pair of a Map's made for it. Owned; a hole at the end.
JSValue tableWalkItem(VM& vm, JSValue src, JSValue* state);
/// All that a Map, a Set or an iterator of one still gives, at the end of `to`; false, and nothing done, where a program could
/// see it being iterated.
bool appendTable(VM& vm, JSArray* to, JSValue src);
/// The same for `walk`, an array's iterator with its own `next`: false, and nothing done, where a step could run code.
bool appendArrayWalk(VM& vm, JSArray* to, IteratorState* walk);
/// The same in a new array, owned; null where it is false.
JSArray* arrayOfTable(VM& vm, JSValue src);
/// The text of an array is being made (`join`, `toString`, `toLocaleString`): inside it, the array's own text is empty (`inner`).
struct JoinOf
{
    VM& vm;
    const JSValue self;
    const JoinOf* const up;
    bool inner = false;
    JoinOf(VM& v, JSValue s) noexcept : vm(v), self(s), up(static_cast<const JoinOf*>(v.joining))
    {
        for (const JoinOf* j = up; j && !inner; j = j->up)
            inner = j->self.bits == s.bits;
        v.joining = this;
    }
    ~JoinOf() { vm.joining = up; }
    JoinOf(const JoinOf&) = delete;
};
/// Whether `v` as a string is what `Array.prototype.join` gives with no object asked: a short array of primitive values with
/// no properties of its own, while its prototypes have their `toString` and `join` as made. `arrayText`: that string.
bool arrayTextPristine(VM& vm, JSValue v);
/// Whether `fn` is `Object.prototype.valueOf`, `Object.prototype.toString`.
bool isObjectValueOf(JSValue fn) noexcept;
bool isObjectToString(JSValue fn) noexcept;
/// What `Object.prototype.toString` gives for `self`, borrowed; a hole where it asks a proxy or runs a getter.
JSValue objectText(VM& vm, JSValue self);
JSValue arrayText(VM& vm, JSValue v);
/// For the end of a walk before its last entry: the iterator it stands for, when something gave its prototypes a `return`;
/// undefined otherwise.
JSValue tableWalkIterator(VM& vm, JSValue src, JSValue state);
/// `{ value, done }`, taking the count of `value`. Owned.
JSValue iterResult(VM& vm, JSValue value, bool done);
/// Install `Symbol`, the iterator prototypes and the generator prototype; the array and string iterators.
void installSymbolAndIterators(VM& vm);
/// The next value of an iterator through its `next`: 1 with `*out` owned, 0 when it is done, -1 on an exception.
int iteratorStep(VM& vm, JSValue iterator, JSValue next, JSValue* out);
/// `iteratorStep` for the result object `res` that `next` gave (not owned): its `done` and `value`.
int iterResultStep(VM& vm, JSValue res, JSValue* out);
/// `src[Symbol.iterator]()` and its `next`, both owned; false with an exception pending when `src` is not iterable.
/// With `method` (a function the caller read from `src` already) the property is not read again.
bool getIterator(VM& vm, JSValue src, Handle* iterator, Handle* next, const JSValue* method = nullptr);
/// Run `fn(value)` over what `src` iterates (a value, owned by the caller of `fn` for the call): return true to go on,
/// false to stop. False from this with an exception pending when iterating failed or `fn` raised it (`fn` returns
/// `Stop`).
enum class Step { Continue, Stop, Fail };
/// IteratorClose of `iterator`: with `throwing` the exception already pending stays and what closing raises is dropped.
bool iteratorClose(VM& vm, JSValue iterator, bool throwing);
/// `base[i]`, owned; the exception sentinel when a getter throws.
JSValue getIndex(VM& vm, JSValue base, std::uint32_t i);
/// ToIntegerOrInfinity of `v` (NaN is 0, a fraction cut), `fallback` for undefined; `*ok` false with an exception pending.
double toIntegerOr(VM& vm, JSValue v, double fallback, bool* ok);
/// What a read of hole `i` of `a` gives (`Get` through its prototypes): undefined while nothing above `a` has an element,
/// else `getIndex`. Owned, or the exception sentinel.
inline JSValue readHole(VM& vm, JSArray* a, std::uint32_t i)
{
    return vm.plainHoles(a) ? JSValue::undefined() : getIndex(vm, toJSValue(a), i);
}
template <class F>
bool forEachIterated(VM& vm, JSValue src, F&& fn, const JSValue* method = nullptr)
{
    if (arrayIterationIntact(vm, src)) {
        Handle keep = Handle::retained(src);
        auto* a = static_cast<JSArray*>(asObject(src));
        for (std::uint32_t i = 0; i < a->length; ++i) {
            const JSValue at = a->at(i);
            Handle e = at.isHole() ? Handle::adopt(readHole(vm, a, i)) : Handle::retained(at);
            if (e.get().isException())
                return false;
            const Step s = fn(e.get());
            if (s == Step::Fail)
                return false;
            if (s == Step::Stop)
                return true;
        }
        return true;
    }
    Handle iterator, next;
    if (!getIterator(vm, src, &iterator, &next, method))
        return false;
    for (;;) {
        JSValue v;
        const int step = iteratorStep(vm, iterator.get(), next.get(), &v);
        if (step < 0)
            return false;
        if (step == 0)
            return true;
        Handle e = Handle::adopt(v);
        const Step s = fn(e.get());
        if (s == Step::Fail) {
            iteratorClose(vm, iterator.get(), true);
            return false;
        }
        if (s == Step::Stop)
            return iteratorClose(vm, iterator.get(), false);
    }
}
/// Own property keys of `o` in the order the language gives them, each an owned string or symbol value.
bool ownKeys(VM& vm, JSObject* o, bool strings, bool symbols, bool onlyEnumerable, Vec<Handle>& out);
/// The elements of an array-like, each counted by its handle; false with an exception pending.
bool listFromArrayLike(VM& vm, JSValue list, Vec<Handle>& out);
/// `Object.defineProperty` on a key: undefined, or the exception sentinel.
JSValue definePropertyFromDescriptor(VM& vm, JSObject* o, Key key, JSObject* descriptor);
/// The remaining built-ins: Object, Reflect, Array, String, Number and Math beyond the first set.
void installMore(VM& vm);
/// Map, Set, WeakMap, WeakSet.
void installCollections(VM& vm);
/// A Map or a Set as the embedding sees it: its size, or -1 when `v` is not one of that class.
double collectionSize(JSValue v, ObjClass cls);
/// The job of a FinalizationRegistry whose targets went: calls its callback with each value held for one.
void runRegistryCleanup(VM& vm, JSValue registry);
/// `map.get(key)`: 1 with `*out` owned, 0 when the key is absent.
int mapLookup(JSValue map, JSValue key, JSValue* out);
/// `map.set(key, value)` for a Map; the caller keeps its counts.
bool mapStore(JSValue map, JSValue key, JSValue value);
/// A new RegExp object (a literal's, or `new RegExp`): owned, or the exception sentinel with a SyntaxError.
JSValue newRegExp(VM& vm, StringView pattern, StringView flags);
/// A new RegExp object with the pattern and the flags of the RegExp `from`, `lastIndex` 0. Owned.
JSValue cloneRegExp(VM& vm, JSObject* from);
/// A regular expression literal: its pattern and flags are string constants of the code.
JSValue newRegExpLiteral(VM& vm, JSValue pattern, JSValue flags);
/// Lets go of `VM::madeRegExps`.
void forgetRegExps(VM& vm) noexcept;
/// A literal that is the first argument of a call (`regExpArgument`), with the call's callee and `this`: the site's one
/// object (`sharedRegExpLiteral`) for the original `String.prototype.match` of a string and a literal with neither `g`
/// nor `y`, which neither changes the object nor hands it to the program; a new object for any other call.
JSValue argRegExpLiteral(VM& vm, JSValue callee, JSValue self, JSValue pattern, JSValue flags);
/// The RegExp of a literal that is only the receiver of `test` or `exec` and has neither `g` nor `y` (`Op::SharedRegExp`):
/// one object for its site, while `RegExp.prototype` is as the runtime made it. Such a call neither changes the object
/// nor hands it to the program, so no program can tell that it is not new each time.
JSValue sharedRegExpLiteral(VM& vm, JSValue pattern, JSValue flags);
void installRegExp(VM& vm);
void installArrayCallbacks(VM& vm);
/// The direct ways into methods of strings and arrays (`Rare::direct`), after the methods are there.
void installDirect(VM& vm);
/// Where `sub` starts in `text` at or after `start` (not past the end of `text`), or `npos`.
std::size_t findUnits(StringView text, StringView sub, std::size_t start) noexcept;
/// What the typed array methods share with the constructors and the array iterators.
/// The `this` of a constructor that `VM::construct` gave none (`JSFunction::kLateThis`): a new object with the
/// `prototype` of the new target, read now, or with that of `callee`, the constructor itself (`VM::nativeCallee` as the
/// call began), when that is no object. An exception when the read throws.
inline JSValue lateThis(VM& vm, JSFunction* callee)
{
    Handle proto = Handle::adopt(getProperty(vm, vm.newTarget, vm.atoms.prototype));
    if (proto.get().isException())
        return JSValue::exception();
    if (!isObject(proto.get())) {
        if (!functionRealm(vm, vm.newTarget))
            return JSValue::exception();
        proto = Handle::adopt(getProperty(vm, toJSValue(callee), vm.atoms.prototype));
        if (proto.get().isException())
            return JSValue::exception();
        if (isObject(proto.get()))
            return toJSValue(vm.newObject(vm.protoInRealmOf(vm.newTarget, asObject(proto.get()))));
    }
    return toJSValue(vm.newObject(isObject(proto.get()) ? asObject(proto.get()) : vm.protos.object));
}

JSTypedArray* typedArrayOf(JSValue v);
bool typedArrayOutOfBounds(const JSTypedArray* t);
JSTypedArray* newTypedArrayOf(VM& vm, ElemKind kind, std::uint32_t length);
JSValue typedOfNumbers(VM& vm, ElemKind kind, JSObject* proto, JSValue a0);
JSValue makeArrayIterator(VM& vm, JSValue target, int kind);
void installTypedArrayMethods(VM& vm, JSObject* taProto, JSObject* taCtor);
/// The mutators of Array.prototype for a receiver that is not a plain array: the language's own steps, element by element.
JSValue arrayFillGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc);
JSValue arrayCopyWithinGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc);
JSValue arrayReverseGeneric(VM& vm, JSValue self);
JSValue arrayPopGeneric(VM& vm, JSValue self);
JSValue arrayShiftGeneric(VM& vm, JSValue self);
JSValue arrayUnshiftGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc);
JSValue arrayPushGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc);
JSValue arraySliceGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc);
JSValue arraySpliceGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc);
JSValue arrayConcatGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc);
/// Whether what `ArraySpeciesCreate(v, n)` makes is a plain array: `v` is an array of Array.prototype with no
/// `constructor` of its own, and Array's species is as made.
bool arraySpeciesPlainSlow(VM& vm, JSValue v);
inline bool arraySpeciesPlain(VM& vm, JSValue v)
{
    if (!isObject(v))
        return false;
    const JSObject* a = asObject(v);
    if (vm.arraySpeciesEpoch == vm.globalEpoch && (a->h.shape == vm.arraySpeciesShape || a->h.shape == vm.arraySpeciesNamed) &&
        a->cls() == ObjClass::Array)
        return true;
    return arraySpeciesPlainSlow(vm, v);
}
/// Whether `self` is an array whose holes (or indices past its end) something above it may answer: its mutators then take
/// the language's own steps, element by element.
inline bool protoElements(VM& vm, JSValue self)
{
    return hasElems(self) && !vm.plainHoles(static_cast<JSArray*>(asObject(self)));
}
JSValue arraySortGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc);
/// Sort a dense array in place with `compare` (or by default); an owned value, or the exception sentinel.
JSValue sortDenseArray(VM& vm, JSValue array, JSValue compare);
/// The end of `Array.prototype.sort`: `items`, then as many undefineds and holes, are the elements of the array `self` (the
/// comparison may have changed it); an owned value, or the exception sentinel.
/// `mergeSort` of `items` by the function `compare` in JavaScript, where optimized code runs `compare` in place: 1 when it is
/// `forEach` to `findLastIndex` (`kind` 0 to 8), `reduce` and `reduceRight` (9, 10) of a typed array by a loop in JavaScript; the
/// hole: the native one does it.
JSValue typedInScript(VM& vm, std::intptr_t kind, JSValue self, const JSValue* args, std::uint32_t argc);
/// Whether a loop over `length` elements is long enough for JavaScript, and the native loops have done enough before.
bool worthScript(VM& vm, double length);
/// `out[k] = callback(items[k], k)` for the `length` elements of an array of numbers (`from` of typed arrays).
JSValue typedFromInScript(VM& vm, JSValue out, JSValue items, JSValue callback, JSValue length);
/// What those loops call, and the methods they stand for (builtins_typedarray.cpp). `typedSizeOf`: the length of a typed array, -1 of
/// what is none or is out of bounds. `typedAlike`: a new one of `n` elements as the species of `v` makes it, or undefined when
/// that may run script.
std::int32_t typedSizeOf(JSValue v) noexcept;
JSValue typedAlike(VM& vm, JSValue v, std::uint32_t n);
NATIVE(typedIterate);
NATIVE(typedReduce);
NATIVE(scriptTypedSize);
NATIVE(scriptTypedAlike);
NATIVE(scriptTypedShorter);
NATIVE(scriptTypedSlow);
NATIVE(scriptTypedReduceSlow);
/// done, -1 when it threw, 0 when it is not worth it (`worthScript`) or another comparison has that sort (`VM::mergedCompare`).
int mergeInScript(VM& vm, Vec<JSValue>& items, JSValue compare);
JSValue sortedBack(VM& vm, JSValue self, const Vec<JSValue>& items, std::uint32_t undefinedCount, std::uint32_t holes);
/// `Array.prototype.sort`, and as it is when it is not left to JavaScript.
JSValue arraySort(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc, void* data);
JSValue arraySortLoop(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc, void* data);
/// `JSON.parse` of text in bytes (UTF-8, or Latin-1), with no string made of the text; owned, or the exception sentinel.
JSValue parseJsonBytes(VM& vm, const std::uint8_t* bytes, std::size_t size, bool utf8);
/// Whether `fn` is the engine's own `JSON.parse`.
bool isJsonParse(JSValue fn) noexcept;
/// The built-in JSON.stringify.
bool isJsonStringify(JSValue fn) noexcept;
SCRIPT_JIT_ABI double mathFround(double x);
SCRIPT_JIT_ABI double mathClz32(double x);
/// `ArraySpeciesCreate(original, length)`, owned; the exception sentinel on a failure.
JSValue arraySpeciesCreate(VM& vm, JSValue original, double length);
/// Note what a plain RegExp counts on staying as it is; once all that goes on the prototype and the constructor is there.
void recordRegExpOriginals(VM& vm);
/// `IsRegExp`: an object with a truthy `Symbol.match` or that is a RegExp. `*ok` is false with an exception pending.
bool isRegExpValue(VM& vm, JSValue v, bool* ok);
/// `SpeciesConstructor(object, fallback)`, owned; the exception sentinel on a failure.
JSValue speciesConstructor(VM& vm, JSValue object, JSValue fallback);
/// What `Function` or one of its kinds (`head`: `function`, `function*`, ...) makes of its parameters and its body, for
/// the constructor called with `self`. Another new target (`JSFunction::kLateThis`) gives its `prototype`, read after the
/// text is parsed. Owned, or the exception sentinel.
JSValue functionFromParts(VM& vm, JSValue self, const String& head, const String& params, const String& body);
/// A new array of `n` values, no numbers.
inline JSArray* arrayOfCells(VM& vm, const JSValue* from, std::uint32_t n)
{
    JSArray* const out = vm.newArray(vm.protos.array, 0, n);
    for (std::uint32_t i = 0; i < n; ++i)
        retain(out->store[i] = from[i]);
    out->length = n;
    return out;
}

/// If `pattern` is an object with a `Symbol.<which>` method, call it with (string, extra) and say so in `*handled`.
JSValue callSymbolMethod(VM& vm, JSValue pattern, Key symbol, JSValue string, const JSValue* extra, std::uint32_t extraCount,
                         bool* handled);
/// Begin an async function whose frame is in `generator` (taking its count): runs to the first `await` and gives back the
/// promise of the result. Owned.
/// The promise of an async function that has run to its first `await`, where it suspended as `generator` and awaits `out`, or
/// without one (`generator` undefined) to its result or the pending exception, `out`. Both are owned.
JSValue asyncStarted(VM& vm, JSValue generator, JSValue out);
/// The async function that `generator` and `promise` are of came to an `await` of `out` (owned), or it is `done` with `out`,
/// or threw.
void asyncStopped(VM& vm, JSValue generator, JSValue promise, JSValue out, bool done);
/// A `next` (mode 0), `throw` (1) or `return` (2) of an async generator, and the promise it gave.
struct AsyncGenRequest
{
    int mode;
    Handle value;
    Handle promise;
};
/// What an async generator does and has to do, made when a request has to wait. A `next` that is done in its call has none.
struct AsyncGenRequests
{
    Fifo<AsyncGenRequest> queue;  ///< the front one is the one it runs
    bool running = false;
    bool awaitingReturn = false;  ///< the value of a `return(value)` request is awaited: fulfilled, the generator returns it
};
/// Where the async generator `v` keeps them (null: none), or null for anything else.
std::unique_ptr<AsyncGenRequests>* asyncGenRequestsOf(JSValue v) noexcept;
/// Whether the frame of the generator `v` runs now.
bool generatorRuns(JSValue v) noexcept;
/// Whether `v` is an async generator that runs nothing and has no request.
bool asyncGenIdle(JSValue v);
/// `next(sent)` of an idle async generator whose result (owned) only an `await` sees: the iterator result itself when the
/// generator gives one before it has to wait, and a promise otherwise. The `await` of either takes one job.
JSValue asyncGenNextAwaited(VM& vm, JSValue self, JSValue sent);
/// `Op::AsyncGenNext` of the async generator `self` in the job's frame: what it did, -1 for an exception.
int asyncGenNextHere(VM& vm, JSValue self, JSValue* out);
/// The rest of it, when the step it takes gave `out` (owned), or threw (not `ok`).
int asyncGenSteppedHere(VM& vm, JSValue self, bool ok, JSValue* out, bool done);
void installPromise(VM& vm);
/// For `Context::cloneData`: a new Date with the time value of the Date `from`, and a new, empty Map or Set. Owned.
JSObject* cloneDate(VM& vm, JSObject* from);
JSObject* newMapOrSet(VM& vm, bool map);
/// The array that the Map `map` has for `key`, or a new one put there (`Map.groupBy`).
JSArray* groupInMap(VM& vm, JSValue map, JSValue key);
/// Fills the new Map or Set `to` with what `copy` makes of each key and value of `from`: false when that was a hole.
/// `copy` gives an owned value and runs no script.
bool cloneEntries(JSObject* from, JSObject* to, JSValue (*copy)(void* context, JSValue v), void* context);
/// For the host: a new pending promise (owned), and its settling (a resolution that is a thenable is followed).
JSValue hostNewPromise(VM& vm);
void hostSettlePromise(VM& vm, JSValue promise, bool reject, JSValue value);
/// For the host: `then` on a promise that leaves it as handled, or not, as it was.
void hostWatchPromise(VM& vm, JSValue promise, JSValue onFulfilled, JSValue onRejected);
/// PerformPromiseThen on `promise`, a promise of the engine's own class: the promise of %Promise% that the reactions
/// settle. Owned.
JSValue promiseThenInPlace(VM& vm, JSValue promise, JSValue onFulfilled, JSValue onRejected);
/// `self.then(a, b)`, `self.catch(a)` or `Promise.resolve(a)` (`self` is `Promise`), by the native `f`, when nothing the
/// program has changed could be seen: the promise, owned. Else a hole, with nothing done.
JSValue promiseCallQuick(VM& vm, FastNative f, JSValue self, JSValue a, JSValue b);
/// `new Promise` whose executor runs in place (`Op::PromiseNew`): a pending promise of %Promise% in `out[0]`, and its
/// resolve and reject functions in `out[1]` and `out[2]` where `mask` asks for them (bit 0, bit 1), else undefined. Owned.
void promiseNewInPlace(VM& vm, JSValue out[3], unsigned mask);
/// What the constructor's resolve function (`reject` false) or reject function of `promise` does when called with
/// `value`: nothing once one of the two has run (`Op::PromiseSettle`).
void promiseSettleFirst(VM& vm, JSValue promise, JSValue value, bool reject);
/// For compiled code that makes a promise itself (`Op::PromiseNew`): the shape of a new one.
std::uint32_t promiseCellShape(VM& vm);
/// The shape of a resolve (`which` 0) or reject function, and in `*slots` the slot header they share (made now).
std::uint32_t resolverCellImage(VM& vm, int which, void** slots);
/// The resolve or reject function of the constructor's pair of the new promise `promise`, owned.
JSValue resolverCellOf(VM& vm, JSValue promise, int which);
/// Whether a promise resolved with `v` is fulfilled with it and nothing of the program's runs: `v` is no object, or a
/// plain object with no `then` (`noThen`).
bool fulfillsAsItIs(VM& vm, JSValue v);
/// Whether an `await` of `v` is fulfilled one job later with nothing of the program's run for it: `fulfillsAsItIs`, or
/// `v` is a fulfilled promise that `promisePristine` holds for. `*result` is what the `await` gives, not owned.
bool awaitedAtOnce(VM& vm, JSValue v, JSValue* result);
/// -1 not a promise, 0 pending, 1 fulfilled, 2 rejected; `*result` is the outcome, not owned.
int promiseStateOf(JSValue promise, JSValue* result);
/// Whether a reaction was ever put on the promise (true for a value that is not one).
bool promiseHandled(JSValue promise);
/// `await`: the promise to wait on for `value`, owned.
/// The async-from-sync wrapper `for await` puts around a sync iterator: owned iterator and its `next`.
JSValue asyncFromSyncIterator(VM& vm, JSValue iterator, JSValue next);
void installDate(VM& vm);
void installTypedArrays(VM& vm);
void installProxy(VM& vm);
/// ShadowRealm and its wrapped functions (builtins_shadowrealm.cpp).
void installShadowRealm(VM& vm);
/// The URI functions, String's HTML methods and String.raw, groupBy.
void installExtras(VM& vm);
/// The built-in functions written in JavaScript (builtins_script.cpp).
void installScriptBuiltins(VM& vm);
/// A new native function that does what the built-in written in JavaScript under `name` does; the caller owns it.
JSFunction* newScriptBuiltin(VM& vm, const char* name);
/// The function of `Op::Decorator` with operand `which`, written in JavaScript; the VM keeps it.
JSValue decoratorFunction(VM& vm, std::uint32_t which);
/// Symbol.dispose's family: SuppressedError, DisposableStack, AsyncDisposableStack (builtins_dispose.cpp).
void installDisposables(VM& vm);
/// The global Iterator and the iterator helpers.
void installIteratorHelpers(VM& vm);
void installAtomics(VM& vm);
/// Settle the promises of the Atomics.waitAsync waits of `vm` that a notify woke (from any thread) or that ran out of time;
/// with none ready, wait up to `waitMs` milliseconds for the first. The milliseconds until the next wait left runs out of
/// time: infinity when none of them has a timeout, negative when no wait is left.
double settleAsyncWaits(VM& vm, double waitMs);
/// Forget the Atomics.waitAsync waits of `vm`, which is going.
void dropAsyncWaits(VM& vm) noexcept;
/// A global that costs too much to make for every context: `make` gives its value (counted, or the exception sentinel)
/// at the first read. Until then the property is an accessor inside the engine; to the program it is a writable,
/// configurable data property at all times (`ordinaryOwnProperty` makes the value when asked for the descriptor).
struct LazyGlobal
{
    const char* name;
    JSValue (*make)(VM& vm);
};
/// `g` has to outlive the VM.
void lazyGlobal(VM& vm, const LazyGlobal* g);
/// The global `Intl`, made at its first read (builtins_intl.cpp).
void installIntl(VM& vm);
/// What intl.js exports, made at the first call: null when the system has no ICU, or the exception sentinel. Not counted.
JSValue intlExports(VM& vm, bool dates = false);
/// Append the image of intl.js to `out` (`Context::builtinImage`).
bool intlImage(VM& vm, std::vector<std::uint8_t>& out);
/// Calls function `name` of intl.js: `*out` is its result (or the exception sentinel). False, with nothing done, when
/// the system has no ICU.
#if SCRIPT_INTL
bool intlCall(VM& vm, const char* name, const JSValue* args, std::uint32_t argc, JSValue* out);
/// Whether the system has ICU, which this loads.
bool intlLoaded() noexcept;
#else
inline bool intlLoaded() noexcept { return false; }
inline bool intlCall(VM&, const char*, const JSValue*, std::uint32_t, JSValue*) { return false; }
#endif
/// The global `Temporal`, made at its first read (builtins_temporal.cpp).
void installTemporal(VM& vm);
/// What temporal.js exports, made at the first call, or the exception sentinel. Not counted.
JSValue temporalExports(VM& vm);
/// Append the image of temporal.js to `out` (`Context::builtinImage`).
bool temporalImage(VM& vm, std::vector<std::uint8_t>& out);
/// Calls function `name` of temporal.js: its result, or the exception sentinel.
JSValue temporalCall(VM& vm, const char* name, const JSValue* args, std::uint32_t argc);
/// The trap `name` of a proxy's handler: a function, undefined for none, or the exception sentinel.
JSValue proxyTrap(VM& vm, ProxyState* ps, const char* name);
/// A property descriptor, with the fields it names marked.
struct PropDesc
{
    bool hasValue = false, hasWritable = false, hasGet = false, hasSet = false, hasEnumerable = false, hasConfigurable = false;
    bool writable = false, enumerable = false, configurable = false;
    Handle value, get, set;
    bool isAccessor() const { return hasGet || hasSet; }
    bool isData() const { return hasValue || hasWritable; }
};
/// ToPropertyDescriptor of an object, in the order the language reads its fields; false with an exception pending.
bool readPropertyDescriptor(VM& vm, JSObject* d, PropDesc* out);
/// ValidateAndApplyPropertyDescriptor on an object that is not a proxy. A refusal is a TypeError with `*rejected` set.
/// Undefined, or the exception sentinel.
JSValue defineOrdinary(VM& vm, JSObject* o, Key key, const PropDesc& desc, bool* rejected);

// The internal methods of an object, proxies included, with the checks the language makes of a proxy's traps. Each gives
// 1 or 0 for the answer, or -1 with an exception pending.
int objGetOwnProperty(VM& vm, JSObject* o, Key key, PropDesc* out);
int objDefineOwnProperty(VM& vm, JSObject* o, Key key, const PropDesc& desc);
int objHasProperty(VM& vm, JSObject* o, Key key);
int objSet(VM& vm, JSObject* o, Key key, JSValue value, JSValue receiver);
/// The same where that stores or adds a data property of `o` itself, with `o` or a proxy of it as the receiver whose handler
/// has no trap for it: with no code run. False: nothing has happened.
bool setThrough(VM& vm, JSObject* o, Key key, JSValue value, JSValue receiver) noexcept;
int objDelete(VM& vm, JSObject* o, Key key);
/// The prototype as an owned value, an object or null.
int objGetPrototypeOf(VM& vm, JSObject* o, Handle* out);
int objSetPrototypeOf(VM& vm, JSObject* o, JSValue proto);
/// IsArray: 1, 0, or -1 for a revoked proxy (with the TypeError pending); a proxy is an array when its target is.
int isArrayValue(VM& vm, JSValue v);
/// Why a prototype was refused, as an error message.
std::string prototypeRefusal(VM& vm, JSObject* o);
int objIsExtensible(VM& vm, JSObject* o);
int objPreventExtensions(VM& vm, JSObject* o);
/// Every own key, strings then symbols, in the order the language gives them.
bool objOwnKeys(VM& vm, JSObject* o, Vec<Handle>& out);
/// A fresh descriptor object for `d` (FromPropertyDescriptor), owned.
JSValue descriptorToObject(VM& vm, const PropDesc& d);
/// The same as `getOwnPropertyDescriptor`: a descriptor object, undefined, or the exception sentinel.
JSValue objOwnDescriptorObject(VM& vm, JSObject* o, Key key);
/// SetIntegrityLevel and TestIntegrityLevel; `frozen` for the stronger level.
int setIntegrity(VM& vm, JSObject* o, bool frozen);
int testIntegrity(VM& vm, JSObject* o, bool frozen);
/// What `Object.keys` and the like want of the keys: `strings`, `symbols`, and only the enumerable ones when asked.
bool objOwnKeysFiltered(VM& vm, JSObject* o, bool strings, bool symbols, bool onlyEnumerable, Vec<Handle>& out);
/// The own property `key` of an ordinary object as a complete descriptor, if there is one.
int ordinaryOwnProperty(VM& vm, JSObject* o, Key key, PropDesc* out);
/// A descriptor object for an own property of an ordinary object, or undefined.
JSValue ownDescriptorObject(VM& vm, JSObject* o, Key key);
/// The time value of a Date.
double dateTime(JSObject* date) noexcept;
/// Whether two Maps or two Sets have the same keys, with the same values by `same`: 1, 0, or -1 when a key is an object, a value of a
/// Set is not there and `how` is 0, or `same` says so.
int sameTables(VM& vm, JSObject* a, JSObject* b, std::uint8_t how, std::uint32_t depth, int (*same)(VM&, JSValue, JSValue, std::uint8_t, std::uint32_t));
/// A global property, taking the count of `v`.
inline void defineGlobal(VM& vm, const char* name, JSValue v)
{
    Key key = vm.internKey(std::string_view(name));
    vm.global->putOwn(vm, key, v, attr::kWritable | attr::kConfigurable);
    detail::decRef(key);
}
/// An own non-enumerable method named by a symbol.
inline JSFunction* symbolMethod(VM& vm, JSObject* target, Key symbol, const char* name, FastNative fn, std::uint32_t length,
                                void* data = nullptr)
{
    Key fnName = vm.internKey(std::string_view(name));
    JSFunction* f = vm.newNativeFunction(vm.protos.function, fn, data, fnName, length);
    detail::decRef(fnName);
    target->putOwn(vm, symbol, toJSValue(f), attr::kWritable | attr::kConfigurable);
    return f;
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
