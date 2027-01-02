// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The new JavaScript core's runtime: what a context owns once something runs on it. The design is in ls-jsc.md; this
// grows with each phase -- the VM stack and the code blocks land here.
#pragma once

#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>
#include <string_view>

#include "base/hash.hpp"
#include "mem/local_heap.hpp"
#include "script/internal/context.hpp"
#include "script/internal/vm/cell.hpp"
#include "script/internal/vm/census.hpp"
#include "script/internal/vm/shape.hpp"
#include "script/internal/vm/value.hpp"

namespace script {
namespace internal {
namespace ecmascript {
class FunctionTexts;
struct ProgramFunctions;
namespace regex {
struct TextPairs;
}
}
namespace vm {

struct Tier2Code;


struct JSObject;
struct JSArray;
struct JSFunction;
struct JSTypedArray;
enum class ElemKind : std::uint8_t;
struct Box;
struct GetterSetter;
struct Rare;
struct CodeBlock;
struct NativeState;
struct Frame;


/// One eight-byte cell of validity: a cache or a piece of code that depends on a prototype chain holds a count of one
/// and reads `valid` before trusting what it learned. Made by `VM::validityOf`; cleared by `VM::invalidateChain`.
struct ValidityCell
{
    alignas(8) std::uint32_t refs;
    std::uint32_t valid;
    std::uint32_t holes = 0;  ///< of a prototype chain (`VM::plainHoles`): 1 no element can be met on it, 2 perhaps one
    std::uint32_t reads = 0;  ///< the first of the entries of the megamorphic read table that hold while it is valid (`VM::megaLink`)
};

/// An element site's array shape whose prototypes have no element, other than a plain array's (`CodeBlock::holeRecs`), with
/// the validity cell that says so, of which it holds a count.
struct HoleRec
{
    static void* operator new(std::size_t bytes) { return PoolAlloc<char>().allocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), bytes); }
    std::uint32_t shape = 0;
    std::uint32_t pad = 0;
    ValidityCell* cell = nullptr;
};

/// An entry of the megamorphic read cache (`MegaTable`): objects of one shape read `key` from slot `index` of
/// themselves, or (`holder`) of a prototype while `validity` holds. Holds a count of `key` and of `validity`.
struct MegaEntry
{
    std::uint32_t getter;  ///< a getter of the prototypes answers so (a slot of the receiver, or `value`): no property of the object's own
    std::uint32_t index;
    Key key;
    JSObject* holder;
    ValidityCell* validity;
    ValidityCell* absent;  ///< a dictionary receiver's (`Dictionary::absent`): it has not gained a key since
    JSValue value;         ///< what a read finds where `index` is no slot (`VM::kMegaValue`, `kMegaAbsent`)
    std::uint64_t missed;  ///< the last read that did not find itself here (`VM::megaMiss`): one that comes again is learned.
                           ///< In a second place: how often it was found there
    std::uint16_t before[2], after[2];  ///< of the same `validity` (0) or `absent` (1): its other entries (`VM::megaLink`)
};

/// What compiled code reads of an entry: one load of both words, one comparison, and it knows where the value is.
struct MegaPlace
{
    std::uint64_t tag;    ///< `VM::megaTag`; 0: no entry, or one whose validity cell has ended
    /// Up to `kInPlace`, the offset of the slot in the object; negative, `-8 - offset` in its slots out of line; else the
    /// address of the value, in a prototype or in the entry.
    std::int64_t where;
    static constexpr std::int32_t kInPlace = 4095;
};

/// Where objects of shape `shape` have an accessor `key` (`VM::accessors`): in slot `index` of themselves, or (`holder`) of a
/// prototype while `validity` holds. Holds a count of `key` and of `validity`.
struct AccessorEntry
{
    std::uint32_t shape = 0;
    std::uint32_t index = 0;
    Key key = nullptr;
    JSObject* holder = nullptr;
    ValidityCell* validity = nullptr;
};

/// How a plain object of one shape becomes a primitive value (`VM::textPlans`): it has neither method itself, and nothing on
/// its prototypes under `Symbol.toPrimitive`.
struct TextPlan
{
    std::uint32_t shape = 0;
    bool untagged = false;              ///< nor under `Symbol.toStringTag`
    const JSValue* toString = nullptr;  ///< the prototypes' slots of the methods; null: this shape has to be looked at
    const JSValue* valueOf = nullptr;
    ValidityCell* validity = nullptr;   ///< holds a count: while it is valid, the prototypes are as they were
};

/// Where the handlers of one shape have the traps most asked for (`VM::trapSets`).
struct TrapSet
{
    enum Which : unsigned { kGet, kSet, kHas, kCount };
    struct Slot
    {
        bool known = false;
        std::uint32_t index = 0;             ///< of the slot, or `VM::kMegaAbsent` for no trap (where a `MegaEntry` has it)
        JSObject* holder = nullptr;          ///< a prototype that has it; null: the handler itself
        ValidityCell* validity = nullptr;    ///< holds a count: while it is valid, the prototypes are as they were
    };
    std::uint32_t shape = 0;
    Slot slot[kCount];
};

/// An entry of the megamorphic store cache (`VM::megaStores`): `o.key = v` on objects of shape `shape` writes slot `index`,
/// and (`next`, while `validity` holds) adds the property, after which the shape is `next`. Holds a count of `key` and of
/// `validity`.
struct MegaStore
{
    std::uint32_t shape;
    std::uint32_t index;
    Key key;
    std::uint32_t next;
    std::uint32_t missed;  ///< the shape of the last store that did not find itself here: one that comes again is learned. In a
                           ///< second place (`VM::megaSecond`): how often it was found there
    ValidityCell* validity;
};

/// A call into script from the runtime: the interpreter installs it; accessors and native callbacks go through it.
/// Returns an owned value, or the exception sentinel with `VM::exception` set.
using CallHook = JSValue (*)(struct VM&, JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc,
                             void* user);

/// A function written in C++, called without making an argument vector. Returns an owned value or the exception sentinel.
using FastNative = JSValue (*)(struct VM&, JSValue thisValue, const JSValue* args, std::uint32_t argc, void* data);
/// The usual case of a native for compiled code, which calls it with nothing around it: it runs no script and throws nothing.
/// Its answer is handed over (`VM::handOver`), or 0: not that case, and nothing has happened, so the native itself is called.
using DirectNative = std::uint64_t(SCRIPT_JIT_ABI*)(struct VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept;

/// Names the runtime itself looks up, interned once and held for the VM's life.
struct Atoms
{
    Key length = nullptr;
    Key prototype = nullptr;
    Key constructor = nullptr;
    Key name = nullptr;
    Key value = nullptr;
    Key toString_ = nullptr;
    Key valueOf_ = nullptr;
    Key done = nullptr;
    Key next = nullptr;
    Key lastIndex = nullptr;
    Key index = nullptr;
    Key input = nullptr;
    Key groups = nullptr;
    Key indices = nullptr;
    Key then = nullptr;
    Key return_ = nullptr;
    Key join = nullptr;
    Key callee = nullptr;
    Key message = nullptr;
    Key stack = nullptr;
    Key stackTraceLimit = nullptr;
    Key flags = nullptr;
    Key exec = nullptr;
    Key add = nullptr;
    Key set = nullptr;
    Key get = nullptr;
    Key enumerable = nullptr;
    Key configurable = nullptr;
    Key writable = nullptr;
    Key undefined_ = nullptr;
    Key null_ = nullptr;
    Key true_ = nullptr;
    Key false_ = nullptr;
    Key objectObject = nullptr;  ///< "[object Object]"
    // The well-known symbols; each holds a count.
    Key symIterator = nullptr;
    Key symAsyncIterator = nullptr;
    Key symToPrimitive = nullptr;
    Key symToStringTag = nullptr;
    Key symHasInstance = nullptr;
    Key symSpecies = nullptr;
    Key symMatch = nullptr;
    Key symMatchAll = nullptr;
    Key symReplace = nullptr;
    Key symSearch = nullptr;
    Key symSplit = nullptr;
    Key symIsConcatSpreadable = nullptr;
    Key symUnscopables = nullptr;
    Key symDispose = nullptr;
    Key symAsyncDispose = nullptr;
    Key symMetadata = nullptr;
    Key errorStack = nullptr;  ///< a private name: the text of the frames an error was made with (`VM::finishStack`)
};

/// The prototypes of what a primitive is read through. Null until something installs them; a property read on a
/// primitive whose prototype is null finds nothing.
struct Intrinsics
{
    JSObject* object = nullptr;
    JSObject* function = nullptr;
    JSObject* array = nullptr;
    JSObject* number = nullptr;
    JSObject* string = nullptr;
    JSObject* boolean = nullptr;
    JSObject* symbol = nullptr;
    JSObject* bigint = nullptr;
    JSObject* generator = nullptr;       ///< what a generator function's `prototype` inherits from
    JSObject* iterator = nullptr;        ///< %IteratorPrototype%
    JSObject* nativeIterator = nullptr;  ///< array, map and set iterators
    JSObject* map = nullptr;
    JSObject* set = nullptr;
    JSObject* weakMap = nullptr;
    JSObject* weakSet = nullptr;
    JSObject* regexp = nullptr;
    JSObject* date = nullptr;
    JSObject* promise = nullptr;
    JSObject* asyncGenerator = nullptr;
    JSObject* arguments = nullptr;       ///< what the `arguments` of a call inherits from
    JSObject* arrayBuffer = nullptr;
    JSObject* sharedArrayBuffer = nullptr;
    JSObject* generatorFunction = nullptr;       ///< %GeneratorFunction.prototype%: what generator functions inherit from
    JSObject* asyncFunction = nullptr;
    JSObject* asyncGeneratorFunction = nullptr;
    JSObject* iteratorHelper = nullptr;         ///< %IteratorHelperPrototype%
    JSObject* wrapForValidIterator = nullptr;   ///< %WrapForValidIteratorPrototype%
    JSObject* suppressedError = nullptr;
    JSObject* disposableStack = nullptr;
    JSObject* asyncDisposableStack = nullptr;
    JSObject* typedArrays[16] = {};  ///< by ElemKind
    JSObject* typedArray = nullptr;  ///< %TypedArray%.prototype, which has the `length` getter
    JSObject* iteratorFamilies[6] = {};  ///< by `IteratorFamily`; 0 is unused
};

/// One activation on the VM stack. `R` is its register window; register 0 is `this`, then the parameters. A function called
/// from bytecode shares its first registers with the call window of its caller.
struct Frame
{
    CodeBlock* code;
    JSFunction* fn;
    const struct Ins* pc;       ///< where to go on in this frame: set when it calls out
    JSValue* R;
    std::uint16_t retDst;       ///< the caller's register that receives the result
    std::uint32_t argc;
    bool construct;             ///< `new`: a result that is not an object is replaced by `this`
    bool entry;                 ///< entered from C++: leaving it returns from `run`
    std::uint16_t tail;         ///< the tail calls that the interpreter made in this place, one after the other
    JSValue newTarget;          ///< the constructor `new` was applied to; undefined in a call (not counted: it is a callee)
    JSValue gen = JSValue::undefined();  ///< the generator this frame runs, if it does (not counted: the resumer holds it)
};

/// Code blocks by `uid` (never 0): open addressing in one buffer of the payload pool, no allocation per entry.
class CodeTable
{
public:
    CodeBlock* find(std::uint64_t uid) const noexcept
    {
        if (slots_.empty())
            return nullptr;
        const std::size_t mask = slots_.size() - 1;
        for (std::size_t i = slotOf(uid, mask);; i = (i + 1) & mask) {
            const Entry& e = slots_[i];
            if (e.uid == uid)
                return e.code;
            if (e.uid == 0)
                return nullptr;
        }
    }
    void insert(std::uint64_t uid, CodeBlock* code)
    {
        if ((used_ + 1) * 4 > slots_.size() * 3)
            rehash(std::max<std::size_t>(16, roundUp((live_ + 1) * 2)));
        const std::size_t mask = slots_.size() - 1;
        std::size_t i = slotOf(uid, mask);
        while (slots_[i].uid != 0 && slots_[i].uid != kGone)
            i = (i + 1) & mask;
        used_ += slots_[i].uid == 0;
        slots_[i] = Entry{uid, code};
        ++live_;
    }
    void erase(std::uint64_t uid) noexcept
    {
        if (slots_.empty())
            return;
        const std::size_t mask = slots_.size() - 1;
        for (std::size_t i = slotOf(uid, mask);; i = (i + 1) & mask) {
            Entry& e = slots_[i];
            if (e.uid == uid) {
                e = Entry{kGone, nullptr};
                --live_;
                return;
            }
            if (e.uid == 0)
                return;
        }
    }
    template <class F>
    void forEach(F&& f)
    {
        forEach(0, slots_.size(), f);
    }
    /// Those in the places from `from` on, up to `to`.
    template <class F>
    void forEach(std::size_t from, std::size_t to, F&& f)
    {
        for (const std::size_t end = std::min(to, slots_.size()); from < end; ++from)
            if (Entry& e = slots_[from]; e.uid != 0 && e.uid != kGone)
                f(e.uid, e.code);
    }
    std::size_t places() const noexcept { return slots_.size(); }
    /// After many went: back to twice the room the live entries need (and the tombstones go).
    void shrinkIfIdle() noexcept
    {
        if (slots_.size() > 64 && live_ * 8 < slots_.size()) {
            try {
                rehash(std::max<std::size_t>(16, roundUp(live_ * 2 + 1)));
            } catch (...) {
            }
        }
    }
    std::size_t capacityBytes() const noexcept { return slots_.capacity() * sizeof(Entry); }

private:
    struct Entry
    {
        std::uint64_t uid = 0;  ///< 0: never used; `kGone`: erased
        CodeBlock* code = nullptr;
    };
    static constexpr std::uint64_t kGone = ~std::uint64_t(0);
    static std::size_t slotOf(std::uint64_t uid, std::size_t mask) noexcept
    {
        return std::size_t((uid * base::kGoldenRatio64) >> 32) & mask;
    }
    static std::size_t roundUp(std::size_t n) noexcept
    {
        std::size_t p = 16;
        while (p < n)
            p <<= 1;
        return p;
    }
    void rehash(std::size_t size)
    {
        Vec<Entry> fresh(size);
        const std::size_t mask = size - 1;
        for (const Entry& e : slots_)
            if (e.uid != 0 && e.uid != kGone) {
                std::size_t i = slotOf(e.uid, mask);
                while (fresh[i].uid != 0)
                    i = (i + 1) & mask;
                fresh[i] = e;
            }
        slots_.swap(fresh);
        used_ = live_;
    }
    Vec<Entry> slots_;
    std::size_t used_ = 0;  ///< entries that are not 0: live and erased
    std::size_t live_ = 0;
};

/// A queue filled at its end and emptied at its front, in one vector. The vector starts again at its first place when
/// the queue runs empty, and what is left moves down when the front has passed half of it: a queue that fills and
/// drains makes no call to an allocator once it has its size. (A deque asks for a block each few entries.)
template <class T>
struct Fifo
{
    Vec<T> items;
    std::size_t head = 0;
    bool empty() const noexcept { return head == items.size(); }
    std::size_t size() const noexcept { return items.size() - head; }
    T& front() noexcept { return items[head]; }
    const T& front() const noexcept { return items[head]; }
    void push_back(T v) { items.push_back(std::move(v)); }
    void pop_front()
    {
        if constexpr (!std::is_trivially_destructible_v<T>)
            items[head] = T();
        if (++head == items.size()) {
            items.clear();
            head = 0;
        } else if (head >= 64 && head * 2 >= items.size()) {
            items.erase(items.begin(), items.begin() + std::ptrdiff_t(head));
            head = 0;
        }
    }
    void clear() noexcept
    {
        items.clear();
        head = 0;
    }
    /// After a burst: a queue that holds under a quarter of its room goes back to twice what it holds (`floor` at least).
    void shrinkIfIdle(std::size_t floor) noexcept
    {
        if (items.capacity() <= floor || size() * 4 > items.capacity())
            return;
        try {
            Vec<T> fresh;
            fresh.reserve(std::max(floor, size() * 2));
            for (auto it = begin(); it != end(); ++it)
                fresh.push_back(std::move(*it));
            items.swap(fresh);
            head = 0;
        } catch (...) {
        }
    }
    auto begin() noexcept { return items.begin() + std::ptrdiff_t(head); }
    auto end() noexcept { return items.end(); }
    auto begin() const noexcept { return items.begin() + std::ptrdiff_t(head); }
    auto end() const noexcept { return items.end(); }
};

/// A queued promise job: what to run when the host runs jobs; each value holds a count.
struct MicroJob
{
    int kind;  ///< 0 a reaction to a fulfilled promise, 1 to a rejected one, 2 a thenable to resolve, 3 a plain call;
               ///< 4 to 9 async functions, generators and combinators; 10 a FinalizationRegistry's callbacks; 12 to 15
               ///< a `finally`
    std::uint32_t realm;  ///< the realm whose code queued it (`VM::jobRealm`): a shadow realm with a job is not let go of
    JSValue a, b, c;
};

/// The queue of the jobs: those that wait lie from `at` to `past`, in room that has twice their number or more once it had to
/// grow, so that a queue which fills and drains moves few of them. Compiled code reads `at` and `past`.
struct JobQueue
{
    MicroJob* at = nullptr;
    MicroJob* past = nullptr;

    JobQueue() = default;
    JobQueue(const JobQueue&) = delete;
    JobQueue& operator=(const JobQueue&) = delete;
    ~JobQueue() { giveBack(); }
    bool empty() const noexcept { return at == past; }
    std::size_t size() const noexcept { return std::size_t(past - at); }
    std::size_t capacity() const noexcept { return std::size_t(limit_ - room_); }
    MicroJob& front() noexcept { return *at; }
    void push_back(const MicroJob& job)
    {
        if (BASE_UNLIKELY(past == limit_))
            makeRoom(size() * 2 <= capacity() ? capacity() : capacity() * 2);
        *past++ = job;
    }
    void pop_front() noexcept
    {
        if (++at == past)
            at = past = room_;
    }
    void clear() noexcept { at = past = room_; }
    MicroJob* begin() noexcept { return at; }
    MicroJob* end() noexcept { return past; }
    /// After a burst: a queue that holds under a quarter of its room goes back to twice what it holds (`floor` at least).
    void shrinkIfIdle(std::size_t floor) noexcept
    {
        if (capacity() <= floor || size() * 4 > capacity())
            return;
        try {
            makeRoom(std::max(floor, size() * 2));
        } catch (...) {
        }
    }

private:
    MicroJob* room_ = nullptr;
    MicroJob* limit_ = nullptr;

    void giveBack() noexcept
    {
        if (room_)
            PoolAlloc<MicroJob>().deallocate(room_, capacity());
    }
    [[gnu::noinline]] void makeRoom(std::size_t wanted)
    {
        const std::size_t n = size();
        if (wanted != capacity() || !wanted) {
            wanted = std::max<std::size_t>(wanted, 64);
            MicroJob* fresh = PoolAlloc<MicroJob>().allocate(wanted);
            std::copy(at, past, fresh);
            giveBack();
            room_ = fresh;
            limit_ = fresh + wanted;
        } else {
            std::copy(at, past, room_);
        }
        at = room_;
        past = room_ + n;
    }
};

/// The byte offset in `code->source` of instruction `at`'s position (its line and column), or npos when either is not
/// known. For error messages that quote the source, read only when an error is made.
std::size_t sourceOffsetAt(const CodeBlock* code, std::size_t at);

/// What a realm has of its own: its global object, its built-in objects, and what the VM has found out about them. The
/// VM is the state of the realm that runs (`VM::realmBits`); that of each other realm waits in `VM::realms_`, and a call
/// of a function of another realm changes the two over (`VM::enterRealm`). So code that runs reads all of this from the
/// VM, with one realm or with many.
struct RealmState
{
    /// Cleared memory, for this and the `VM`. The collector does not scan them: it marks their fields one by one
    /// (`Tracer::realm`, `Tracer::fields` in collect.cpp).
    static void* operator new(std::size_t bytes);
    static void operator delete(void* p, std::size_t bytes) noexcept;
    RealmState() noexcept
    {
        for (JSValue& v : scriptCallbacks)
            v = JSValue::undefined();
        for (JSValue& v : scriptHelpers)
            v = JSValue::undefined();
        for (JSValue& v : scriptBuiltins)
            v = JSValue::undefined();
    }
    RealmState(RealmState&&) = default;
    RealmState& operator=(RealmState&&) = default;
    /// The root shapes of the families of iterators (`VM::rootShapeIdFor`).
    std::uint32_t iteratorShapes_[6] = {};
    /// The prototypes of the error classes, by `ErrorCode`, null for a code that has none: those use `Error`'s.
    JSObject* errorProtos[48] = {};
    /// The global object: `globalThis`. Owned.
    JSObject* global = nullptr;
    /// What is known of the global object's slots (`VM::kWatchable`).
    struct WatchDeleter
    {
        void operator()(std::uint8_t* p) const noexcept
        {
            if (p)
                PoolAlloc<std::uint8_t>().deallocate(p, 8192);
        }
    };
    std::unique_ptr<std::uint8_t[], WatchDeleter> globalWatch;
    Intrinsics protos;
    /// The `let`, `const` and `class` bindings of the top level of scripts. They are no properties of the global object to
    /// the program: each is a property of that object under a private symbol, which no reflection sees, so that the caches
    /// and the compiled code of a global variable serve it as they are. Before its declaration has run the property is
    /// marked an accessor, and a read or a store throws. Here: the name of each one declared, and its symbol.
    PoolMap<Key, Key> lexicalKeys;
    /// The host's own copies of global variables, for its code and the engine's (`VM::keepHostGlobals`): each a property of
    /// the global object under a private symbol, as a lexical binding is. Here: the name of each one, and its symbol.
    PoolMap<Key, Key> hostKeys;
    /// The script side of each host class (`Class<T>`): its constructor (or the object of a static class) and its prototype,
    /// each holding a count. Keyed by the class record.
    struct HostBinding
    {
        JSObject* first = nullptr;
        JSObject* second = nullptr;
        std::size_t installed = 0;  ///< how many of the class's members this realm has
    };
    PoolMap<const void*, HostBinding> hostBindings;
    /// The `prototype` of each built-in constructor made by `bi::constructor`, in the order made, which is the same in
    /// every realm: `VM::protoInRealmOf` finds by its place what an object is in another realm. Each counted.
    internal::Vec<JSObject*> ctorProtos;
    /// The original `Array.prototype[Symbol.iterator]` and `%ArrayIteratorPrototype%.next`: while they are in place an
    /// array is iterated by index. Not counted (the prototypes hold them).
    JSValue origArrayValues = JSValue::undefined();
    JSValue origTypedValues = JSValue::undefined();   ///< the same of the typed arrays
    JSValue origIteratorNext = JSValue::undefined();  ///< the `next` of array iterators, as made
    /// `String.prototype[Symbol.iterator]` as made, counted (`stringIterationIntact`).
    JSValue origStringIterator = JSValue::undefined();
    /// The `next` of generator objects as installed, which iteration may skip the result object for.
    JSValue origGeneratorNext = JSValue::undefined();
    JSValue origGeneratorReturn = JSValue::undefined();
    JSValue origIteratorSelf = JSValue::undefined();  ///< %IteratorPrototype%[Symbol.iterator] as made
    std::uint32_t generatorEpoch = ~0u;               ///< where `globalEpoch` was when both were found as made
    /// Shapes of generators found as made since then (`generatorPristine`), each with its prototype (which the shape keeps)
    /// and the shape that had.
    struct PristineGenerator
    {
        std::uint32_t shape = 0, protoShape = 0;
        JSObject* proto = nullptr;
    } pristineGenerators[256];  // (each at the low bits of its shape's id)
    /// `%AsyncGeneratorPrototype%.next` and `%AsyncIteratorPrototype%[Symbol.asyncIterator]` as made, and where
    /// `globalEpoch` was when both were found so.
    JSValue origAsyncGenNext = JSValue::undefined();
    JSValue origAsyncIteratorSelf = JSValue::undefined();
    std::uint32_t asyncGeneratorEpoch = ~0u;
    /// Where `globalEpoch` was when `Array.prototype[Symbol.iterator]` and `%ArrayIteratorPrototype%.next` were found as
    /// made (`arrayIterationIntact`), both watched.
    std::uint32_t arrayIterationEpoch = ~0u;
    std::uint32_t stringIterationEpoch = ~0u;  ///< the same for strings
    std::uint32_t typedIterationEpoch = ~0u;   ///< the same for the kinds of typed arrays in `typedIterationKinds` (a bit each)
    std::uint32_t typedIterationKinds = 0;
    std::uint32_t typedClassShape = 0;         ///< and for the typed arrays of one class that extends a kind: their shape
    /// Where `globalEpoch` was when `Object.prototype` was found with no `then`, and plain objects' shapes over it found
    /// with none of their own since (`bi::noThen`): such an object is no thenable while it stands.
    std::uint32_t noThenEpoch = ~0u;
    std::uint32_t noThenShapes[16] = {};  // (each at the low bits of its id)
    /// The `next` of each family of built-in iterators (array, string, map, set, regexp) as installed, indexed by `IteratorFamily`.
    JSValue origNativeNext[8] = {};
    /// The RegExp constructor and `RegExp.prototype.exec` as made, and the slots a plain RegExp counts on staying as they are.
    JSValue regexpCtor = JSValue::undefined();
    JSValue regexpExec = JSValue::undefined();
    /// `match`, `search`, `matchAll`, `replace`, `replaceAll` and `split` of `String.prototype` as made: what they are given
    /// a RegExp for, none of them shows it to the program while `RegExp.prototype` is as made.
    JSValue regexpTakers[6] = {JSValue::undefined(), JSValue::undefined(), JSValue::undefined(),
                               JSValue::undefined(), JSValue::undefined(), JSValue::undefined()};
    JSValue promiseCtor = JSValue::undefined();  ///< the Promise constructor as made
    JSValue arrayConstructor = JSValue::undefined();    ///< the Array constructor as made
    /// What `RegExp.$1`, `RegExp.lastMatch` and the like read: the last successful match of a RegExp made by the constructor.
    JSValue legacyInput = JSValue::undefined();  ///< `RegExp.input`, which a program can set
    JSValue legacyText = JSValue::undefined();   ///< the text that match was in
    /// A RegExp: the groups of that match are not noted yet. Whoever reads them has it match `legacyText` from `legacyAt` once
    /// more (`settleLegacy`). Undefined: `legacyBounds` has them.
    JSValue legacyRegExp = JSValue::undefined();
    std::uint32_t legacyAt = 0;
    std::int32_t legacyBounds[20] = {};
    std::uint8_t legacyGroups = 0;
    bool legacyInvalid = false;                  ///< a subclass instance matched since: the accessors throw
    JSValue typedCtors[16] = {};                 ///< the typed array constructors as made, by ElemKind
    /// The array methods that call back, written in JavaScript (builtins_array.cpp): made at the first use, undefined
    /// before. `callbackElements`: the elements the native loops of those methods have done, up to where the
    /// JavaScript loops take over.
    JSValue scriptCallbacks[44];
    JSValue scriptHelpers[28];  ///< the natives those call, each made with the first method that needs it
    /// The built-in functions written in JavaScript (builtins_script.cpp): made at the first use, undefined before.
    JSValue scriptBuiltins[16];
    /// What intl.js exports (builtins_intl.cpp): undefined before the first use of Intl, null with no ICU on the system.
    JSValue intl = JSValue::undefined();
    /// What temporal.js exports (builtins_temporal.cpp): undefined before the first use of Temporal.
    JSValue temporal = JSValue::undefined();
    struct RegExpSlot
    {
        JSObject* owner;  ///< holds a count
        Key key;          ///< holds a count
        JSValue value;    ///< holds a count
        /// Where the value is while the owner keeps the shape it had then (`kNoShape` for a dictionary): shapes other
        /// than dictionaries are never freed, so the same shape id is the same layout.
        std::uint32_t shape;
        std::uint32_t index;
    };
    static constexpr std::uint32_t kNoShape = ~std::uint32_t(0);
    internal::Vec<RegExpSlot> regexpSlots;
    /// Where `globalEpoch` was when all of them were found as they were made, and watched; nothing has changed while it stands
    /// there.
    std::uint32_t regexpEpoch = ~0u;
    std::uint32_t regexpOwnShape = kNoShape;  ///< the last shape of a RegExp found to have no own name of those (`ownNamesPlain`)
    /// The text that a RegExp was last tried on, and the pairs of units in it once `times` more were (`textLacks`).
    struct TriedText
    {
        std::uint64_t text = 0;
        std::uint32_t length = 0, collections = 0, times = 0;
        bool read = false;
        std::shared_ptr<ecmascript::regex::TextPairs> pairs;
    } tried;
    /// `[Symbol.iterator]` of Set's and Map's prototypes as made, and where `globalEpoch` was when they were found so.
    JSValue tableIterators[2] = {JSValue::undefined(), JSValue::undefined()};
    std::uint32_t tableEpoch[2] = {~0u, ~0u};
    /// While it is `globalEpoch`: the prototype in `adderProto` has the `set` or `add` a Map, a Set, a WeakMap or a WeakSet was made with.
    std::uint32_t adderEpoch[4] = {~0u, ~0u, ~0u, ~0u};
    const JSObject* adderProto[4] = {};
    std::uint32_t dateEpoch = ~0u;  ///< the same for the prototype in `dateProto`, by which a Date becomes a number as at the start (`dateNumber`)
    const JSObject* dateProto = nullptr;
    std::uint32_t collections = 1;  ///< how many there were (`GraphExits::forgotAt`)
    std::uint32_t nativeIterEpoch[6] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u};  ///< the same for the families of iterators (`bi::familyIterates`)
    std::uint32_t noCloseEpoch = ~0u;  ///< the same for what `bi::nothingCloses` asks
    std::uint32_t tableShapes[2][2] = {};  ///< the shapes of such tables, for compiled code (`bi::tableWalk`)
    /// The slot of `Array[Symbol.species]` as made, and where `globalEpoch` was when arrays were found to make plain arrays.
    JSValue arraySpecies = JSValue::undefined();
    std::uint32_t arraySpeciesEpoch = ~0u;
    std::uint32_t arraySpeciesShape = 0;  ///< the shape of an array with no names of its own, as of `arraySpeciesEpoch`
    std::uint32_t arraySpeciesNamed = 0;  ///< a shape of arrays of Array.prototype with names of their own, none `constructor`
    /// Where `globalEpoch` was when `Array.prototype` and `Object.prototype` were found with no
    /// `Symbol.isConcatSpreadable` and watched, and the shape of an array with no names of its own then.
    std::uint32_t concatSpreadEpoch = ~0u;
    std::uint32_t concatSpreadShape = 0;
    /// The slot of `%TypedArray%[Symbol.species]` as made, and where `globalEpoch` was when the typed arrays of a kind were
    /// found to make typed arrays of their kind (`typedSpeciesPristine`).
    JSValue typedSpecies = JSValue::undefined();
    std::uint32_t typedSpeciesEpoch[12] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
    /// Prototypes through which a typed array finds `length` as %TypedArray%.prototype has it (no other `length` on the
    /// way, the getter as made), and where `globalEpoch` was when they were found so: every object on the way is watched.
    /// A typed array of a shape with no names of its own and one of these prototypes reads `length` from its cell.
    JSObject* typedLengthProto[2] = {};
    std::uint32_t typedLengthEpoch = ~0u;
    /// What the species of a typed array of shape `shape` and kind `kind` was found to make with no script run
    /// (`typedSpeciesShape`): a typed array of that kind with the prototype `proto`, whose root shape is `made`. Good
    /// while `globalEpoch` is `epoch`: every object it was read from is watched, so a change of any moves the epoch, and
    /// until one does each of them is held by the one before it, from the shape on; so `proto` is alive, and its root
    /// shape with it. (A shape's id is not given to another shape before `forgetShapeIds` clears this table, so the id alone says which shape it is. A shape
    /// that is one object's own list of properties is not kept here: its id outlives a change of prototype.)
    struct SpeciesHit
    {
        std::uint32_t shape = 0, epoch = 0, made = 0;
        std::uint8_t kind = 0;
        JSObject* proto = nullptr;
    };
    static constexpr std::uint32_t kSpeciesHits = 8;
    SpeciesHit speciesHits[kSpeciesHits];
    /// `Promise.prototype.then` and the slot of `Promise[Symbol.species]` as made, and where `globalEpoch` was when the language
    /// was found to have them still (`promisePristine`).
    JSValue promiseThen = JSValue::undefined(), promiseSpecies = JSValue::undefined();
    JSValue promiseResolveFn = JSValue::undefined();  ///< `Promise.resolve` as made (Promise.all's way with no functions)
    JSValue promiseWithResolversFn = JSValue::undefined();  ///< `Promise.withResolvers` as made (`Op::JNotBuiltin` 0)
    JSValue functionApplyFn = JSValue::undefined();  ///< `Function.prototype.apply` as made (`Op::JNotBuiltin` 1)
    std::uint32_t promiseEpoch = ~0u;
    /// The root shape of a promise of `protos.promise` (three slots), which lives as long as that prototype: found once.
    Shape* promiseRoot = nullptr;
    /// The shape of a RegExp literal as made: `RegExp.prototype`'s root with `lastIndex` (which lives as long as that prototype).
    Shape* regexpLiteralShape = nullptr;
    /// Whether Array.prototype and Object.prototype have no `toJSON`, as of `jsonProtoCell` (held while it is valid), and
    /// the last shape of a plain object found to have none of its own.
    ValidityCell* jsonProtoCell = nullptr;
    bool jsonProtosClean = false;
    std::uint32_t jsonCleanShape = 0;
    /// A regular expression literal's compiled program, by the string constants of its pattern and flags (each entry holds
    /// a count of both): a literal in a loop makes a RegExp each time round with no parse of its flags and no lookup by text.
    struct RegExpLiteral
    {
        JSValue pattern = JSValue::raw(0), flags = JSValue::raw(0);
        std::shared_ptr<void> text;  ///< what its RegExps share (builtins_regexp.cpp)
        JSValue shared = JSValue::raw(0);  ///< the one RegExp of a site that `Op::SharedRegExp` reads (counted), or none
    };
    /// 512 entries: a program with many literals (a lexer, an assembler's parser) keeps them all. Out of the VM, whose
    /// other fields keep their places; allocated on first RegExp literal use.
    internal::Vec<RegExpLiteral> regexpLiterals;
    /// The entry of a literal, or the one it would take: its own place, the first free one of the seven next to that, or its
    /// own again. (Two literals of one place would each make what they share anew in every round, and what is known of a
    /// pattern goes by that: `RegExpText::id`.) All bits of the addresses count: large texts lie at multiples of their size.
    RegExpLiteral& regexpLiteral(JSValue pattern, JSValue flags)
    {
        if (BASE_UNLIKELY(regexpLiterals.empty()))
            regexpLiterals.resize(512);
        const std::size_t own = ((pattern.bits ^ (flags.bits << 9)) * base::kGoldenRatio64) >> 55;
        RegExpLiteral* free = nullptr;
        for (std::size_t k = 0; k < 8; ++k) {
            RegExpLiteral& l = regexpLiterals[(own & ~std::size_t(7)) | ((own + k) & 7)];
            if (l.pattern.bits == pattern.bits && l.flags.bits == flags.bits)
                return l;
            if (!l.pattern.bits && !free)
                free = &l;
        }
        return free ? *free : regexpLiterals[own];
    }
    std::uint32_t arrayRootShape = 0;
    std::uint32_t arrayTextEpoch = ~0u;  ///< where `globalEpoch` was when `bi::arrayTextPristine` found its methods as made
    std::uint32_t argumentsCalleeShape = 0;  ///< of one with `callee` and nothing else (a sloppy function's)
    std::uint32_t argumentsRootShape = 0;  ///< of an arguments object with no property of its own (0: not known yet)
    /// `Object.assign` onto an empty object: a source's shape none of whose names `Object.prototype` has, with the shape
    /// `Object.prototype` had then. Forgotten when either id is let go of.
    std::uint32_t assignFrom = 0, assignOver = 0;
    /// The shape a match's array starts with and the one it has with its `index`, `input` and `groups` (0: none made yet).
    std::uint32_t matchRoot = 0, matchShape = 0;
    /// The shape of `Promise.withResolvers()`'s object (`promise`, `resolve`, `reject` in three inline slots), once made.
    std::uint32_t withResolversShape = 0;
    std::uint32_t resolverShape = 0;  ///< the root shape of a promise's resolve and reject functions, once made
    /// The shape of an iterator result `{value, done}` with its two slots in place (0: none made yet).
    std::uint32_t iterResultShape = 0;
    /// The shapes of a data property's and an accessor's descriptor, their four slots in place (0: none made yet).
    std::uint32_t descriptorShapes[2] = {};
    /// Where descriptors a program writes have their fields (`enumerable`, `configurable`, `value`, `writable`, `get`, `set`), by
    /// shape: a slot, or -1 where neither the object nor `Object.prototype` has it, for as long as `descriptorAbove` is valid.
    struct DescriptorSlots
    {
        std::uint32_t shape = 0;
        std::int16_t at[6] = {};
    };
    DescriptorSlots descriptorSlots[8];
    ValidityCell* descriptorAbove = nullptr;
    /// `VM::holeValidity`: the cell of Array.prototype and Object.prototype with no element, and whether that holds.
    ValidityCell* holeCell_ = nullptr;
    ValidityCell* noProtoCell_ = nullptr;
    bool holePlain_ = false;
};

/// A field of this or of `RealmState` that holds a cell must be marked in `Tracer::fields` or `Tracer::realm`, or be a cache
/// that `Tracer::roots` or `Tracer::sweepCaches` empties (collect.cpp). Nothing else keeps what it names.
struct VM : EngineRuntime, RealmState
{
    /// The code that the baseline code of all functions shares (jit/site_stubs.cpp), set with the first of it.
    void* siteCode[122] = {};
    void* siteHeap = nullptr;  ///< `ctx.traced`, for that code
    internal::ContextImpl* siteContext = nullptr;  ///< `&ctx`
    explicit VM(ContextImpl& context);
    ~VM() override;
    VM(const VM&) = delete;
    VM& operator=(const VM&) = delete;

    ContextImpl& ctx;

    void releaseRoots() noexcept override;
    void afterCollect() noexcept override;
    /// Containers of the collector and the scheduler that a burst made large, back to twice what they hold (L7).
    void shrinkIdleBuffers() noexcept;
    void trimAfterBurst() noexcept override;
    std::uint64_t ownedBytes() const noexcept override { return ownedBytes_; }
    std::uint64_t ownedBytes_ = 0;
    std::string captureStack() const override;
    /// At most `limit` frames, innermost first. With `skipTo`, the frames above the innermost call of that function and
    /// the call itself are left out (none are shown when it is not on the stack).
    std::string captureStack(std::size_t limit, const JSFunction* skipTo) const;
    /// The same, added to `out` (whose room is kept from one error to the next).
    /// With `made`, the constructor of the error (`new.target`), the calls on top that build the error are left out: those of
    /// `made` and of the classes it extends.
    void appendStack(std::string& out, std::size_t limit, const JSFunction* skipTo, const JSFunction* made = nullptr) const;
    /// `made` or the class it extends (at any distance) that has the code `code`, or null.
    const JSFunction* constructorAmong(const JSFunction* made, const CodeBlock* code) const noexcept;
    /// `Error.stackTraceLimit` as the program set it: frames an error's stack shows (0 when it is not a number).
    std::size_t stackTraceLimit();

    // ---- cells ----
    /// A new cell with its header made and room after it, which the caller fills before anything else is made. `bytes` includes
    /// the header and is at most `TraceHeap::kMaxSmall`. It may collect first, so what the caller holds must be where the
    /// collector looks (docs/vm-core.md, "What the collector sees"). Throws `Error(OutOfMemory)` before taking anything when
    /// the context's limit would be passed.
    /// Inline, as most callers know the size: its class in the heap is then a constant.
    BASE_ALWAYS_INLINE void* allocCell(std::size_t bytes, Kind kind, ObjClass cls, std::uint8_t aux = 0)
    {
        void* memory = ctx.traced->tryAllocate(TraceHeap::Space::Cells, bytes);
        if (BASE_UNLIKELY(!memory))
            memory = allocCellSlow(bytes);
        // (The second word at once: compiled code that looks at a new object reads all of it, and would wait for bytes stored one by one.)
        const std::uint8_t second[4] = {aux, 0, std::uint8_t(cls), std::uint8_t(0x80 | std::uint8_t(kind))};
        const std::uint8_t fourth[4] = {kLoggedGc, 0, 0, 0};
        std::uint32_t words[4] = {kNoShape, 0, 0, 0};
        std::memcpy(&words[1], second, 4);
        std::memcpy(&words[3], fourth, 4);
        std::memcpy(memory, words, sizeof(CellHeader));
        SCRIPT_VM_CENSUS(OldCells);
        return memory;
    }
    /// Room for a cell when the current run has none: this is where a collection comes from.
    [[gnu::noinline]] void* allocCellSlow(std::size_t bytes);
    /// Storage of a cell that the collector marks from the cell and that needs no freeing (property slots, elements): at most
    /// `TraceHeap::kMaxSmall` bytes from the traced heap, or a buffer of the payload pool, which `freeStorage` or the end of
    /// `owner` gives back. Never collects.
    void* allocStorage(JSObject* owner, std::size_t bytes);
    /// The storage is not used any more, by a live owner.
    void freeStorage(void* p, std::size_t bytes) noexcept;
    /// Out-of-line storage: property slots, elements, tables. 16-byte aligned.
    void* allocPayload(std::size_t bytes);
    void freePayload(void* p, std::size_t bytes) noexcept;
    /// `payload_cache::regrow` for a payload of this VM, counted as `allocPayload` counts: the buffer, or null.
    void* regrowPayload(void* p, std::size_t oldBytes, std::size_t newBytes);
    /// The bytes of a payload leave the heap without being freed: someone else frees them (`Value::takeBytes`).
    void disownPayload(std::size_t bytes) noexcept;
    /// Bytes the host owns that a value holds (an external ArrayBuffer): charged to the heap as a payload is.
    void chargeExternal(std::size_t bytes);
    void unchargeExternal(std::size_t bytes) noexcept;
    /// The cell owns something that the traced heap does not free (`Rare`, a native state, a large buffer): the collector
    /// calls `finalize` when it finds the cell dead. More than once does no harm.
    void needsFinalizer(JSObject* o);
    /// A cell of the core that is not traced (a host's wrapper, an object of the typed engine) comes into the VM's world: one
    /// count stands for every place here that holds it, until a collection finds none.
    void holdForeign(detail::GCObject* cell);
    /// Find what is in use and free the rest. `paced`: brought by allocation, not asked for.
    void collect(bool paced) noexcept;
    /// Reclaim unreachable young cells in dirty blocks using the sticky mark bitmap and remembered set.
    void collectMinor() noexcept;
    /// Coalesced owner-logging write barrier for mutations of existing traced cells.
    BASE_ALWAYS_INLINE void writeBarrier(const void* owner) noexcept
    {
        if (!owner)
            return;
        auto* const cell = static_cast<detail::GCObject*>(const_cast<void*>(owner));
        if (BASE_LIKELY(isVmCell(cell))) {
            CellHeader* const h = headerOf(cell);
            if (BASE_LIKELY((__atomic_load_n(&h->gc, __ATOMIC_RELAXED) & kLoggedGc) != 0))
                return;
            __atomic_fetch_or(&h->gc, kLoggedGc, __ATOMIC_RELAXED);
        } else if (isStringCell(cell)) {
            StringCell* const s = asStringCell(cell);
            const std::uint8_t flags = __atomic_load_n(&s->gcFlags, __ATOMIC_RELAXED);
            if (BASE_LIKELY((flags & (StringCell::kInTraced | StringCell::kLogged)) != StringCell::kInTraced))
                return;
            s->setFlag(StringCell::kLogged, true);
        } else {
            return;
        }
        if (BASE_LIKELY(remBump < remEnd)) {
            *remBump++ = cell;
            return;
        }
        rememberSlow(cell);
    }
    [[gnu::noinline]] void rememberSlow(detail::GCObject* cell) noexcept;
    void resetRemembered() noexcept
    {
        remBump = remembered_.data();
        remEnd = remBump + remembered_.size();
        remOverflow = false;
    }
    void dirtyCode(CodeBlock* code) noexcept;
    void noteYoungShape(std::uint32_t id) noexcept;
    using NoCollect = ContextImpl::NoCollectScope;
    /// Back at the host with no frame left: what no frame can be in any more goes (retired optimized code).
    void atHost() noexcept
    {
        if (BASE_UNLIKELY(stackInit > stackPeak_))
            stackPeak_ = stackInit;
        // (What a call from the host uses stays filled for the next one. A collection takes what it names.)
        if (BASE_UNLIKELY(stackInit > stackTop + kStackStays))
            stackInit = stackTop + kStackStays;
        if (BASE_UNLIKELY(due()))
            dueAtHost();
    }
    /// The same between two jobs: the registers stay as they are, and the frame of the next job sits on them.
    void afterJob() noexcept
    {
        if (BASE_UNLIKELY(due()))
            atHost();
    }
    bool due() const noexcept { return !retiredCode_.empty() || stackTrimDue_ || codeDropDue_ || shapeRecycleDue_ || copyDropDue_; }
    /// What `atHost` seldom has to do.
    void dueAtHost() noexcept;
    /// Worn-out shape indexes made new (generation 0) once everything that can hold a shape id has forgotten them
    /// (`forgetShapeIds`): with no frame left, so that no compiled code is running.
    void recycleShapeIds() noexcept;
    /// Every cache, inline cache and compiled code that holds a shape id lets go of it. A new place that keeps a shape id
    /// past a call must be forgotten here.
    bool forgetShapeIds() noexcept;  ///< false, and nothing forgotten, while a frame or a compile is under way
    /// Value stack kept resident when no frame is left (`trimStack`).
    static constexpr std::size_t kStackKeepBytes = std::size_t(256) << 10;
    /// The registers past the top that stay filled at the host.
    static constexpr std::size_t kStackStays = 4096;
    /// A block whose optimized code was replaced or taken out of use: the old code is freed at the next `atHost`.
    void noteRetiredCode(CodeBlock* code) noexcept;
    /// Bytes of optimized code taken out of use and not yet freed.
    std::size_t retiredCodeBytes() const noexcept;
    bool tearingDown = false;

    // ---- shapes ----
    /// Shape ids index this table, which is reserved once so that its address never changes.
    Shape* shapeById(std::uint32_t id) const noexcept { return shapeTable_[id & kShapeIndexMask]; }
    /// The id of `rootShapeFor(proto, 0)`, kept in `cache` by a place that asks for the same prototype every time (a
    /// generator function, a family of iterators): the id is good while its shape is still that prototype's root.
    std::uint32_t rootShapeIdFor(JSObject* proto, std::uint32_t& cache)
    {
        if (const Shape* s = shapeTable_[cache & kShapeIndexMask];
            cache && s && s->id == cache && s->proto == proto && s->aux == 0 && (s->flags & (Shape::kRoot | Shape::kOwnRoot)) == Shape::kRoot)
            return cache;
        return cache = rootShapeFor(proto, 0)->id;
    }
    /// What `rootShapeFor` found last for a prototype and a count of slots: good while the shape table still has that
    /// shape under that id and the shape is still that prototype's root.
    struct RootHit
    {
        JSObject* proto = nullptr;
        Shape* shape = nullptr;
        std::uint32_t id = 0;
        std::uint8_t aux = 0;
    };
    RootHit rootHits_[32];
    static std::size_t rootHitOf(const JSObject* proto, std::uint8_t aux) noexcept
    {
        return std::uint32_t((std::uint32_t(reinterpret_cast<std::uintptr_t>(proto) >> 4) + aux) * 0x9E3779B1u) >> 27;
    }
    /// What `text.replace(re, with)` gave lately, by the two cells and the number of the pattern, which every RegExp of a
    /// literal has (`RegExpText::id`; `with` without a `$`, `re` as a literal makes it):
    /// programs clean the same texts over and over. Made by optimized code's first such call. A collection takes
    /// out what names a cell that goes: the texts a program keeps are looked through once, not once in each round. A result
    /// that was asked for again since the last collection outlives the next, if it is not large.
    struct ReplaceHit
    {
        std::uint64_t text = 0, re = 0, with = 0, result = 0;
        std::uint32_t at = 0;  ///< where the last match began to look; `kNoMatch`: there was none
        bool again = false;    ///< asked for since the last collection
        static constexpr std::uint32_t kNoMatch = ~0u;
        static constexpr std::size_t kLong = 256;  ///< texts of this many units have the second half of the table
        static constexpr std::size_t kWays = 4;    ///< the places for one hash: a program's texts are often as many as those
    };
    static constexpr std::size_t kReplaceHits = 4096;  // (the 55 of `replaceMade` is for half of them, by `kWays`)
    std::unique_ptr<ReplaceHit[]> replaceHits;
    /// What `text.split(separator)` gave for two cells that came again, for the next time (a path, a list of classes): a copy of the pieces,
    /// which no program sees. A collection takes out what was not asked for since the one before. A RegExp is named by `RegExpText::id`.
    struct SplitHit
    {
        JSValue text = JSValue::raw(0), separator = JSValue::raw(0);
        JSArray* pieces = nullptr;  ///< null: they came once
        bool again = false;
    };
    static constexpr std::size_t kSplitHits = 512, kSplitPieces = 256;
    /// The place of a text and a separator that came before (`pieces`: what it gave, or null), or null: they are noted.
    SplitHit* splitHit(JSValue text, JSValue separator)
    {
        SplitHit* hit = &splitHits[((text.bits >> 4) * 31 + (separator.bits >> 4) + separator.bits) % (kSplitHits / 2) * 2];
        if (hit->text != text || hit->separator != separator) {
            // (Two places for a pair: the older one goes.)
            if (hit[1].text != text || hit[1].separator != separator) {
                hit[1] = hit[0];
                hit[0] = {text, separator, nullptr, true};
                return nullptr;
            }
            ++hit;
        }
        hit->again = true;
        return hit;
    }
    unsigned replaceTurn = 0;  ///< which of `ReplaceHit::kWays` is taken next, when none is free
    /// What the RegExps of the patterns that the constructor was given last have in common (`RegExpText`), with a count each:
    /// a pattern given again is not read, checked or copied again. Null, or `kMadeRegExps` places.
    static constexpr std::size_t kMadeRegExps = 64;
    std::unique_ptr<void*[]> madeRegExps;
    /// The table of shapes by id; it never moves, so compiled code can name it.
    Shape* const* shapeTable() const noexcept { return shapeTable_; }
    const void* shapeTableAt() const noexcept { return &shapeTable_; }
    /// Whether `new` of `f` finds `prototype` as a data property in slot 2 (`Shape::kProtoAt2`).
    bool prototypeAt2(const JSObject* f) const noexcept;
    Shape* newShape();
    void freeShape(Shape* shape) noexcept;
    /// The shape of a dictionary no cache holds, with prototype `proto` and `aux` inline slots: one for all such objects.
    Shape* sharedDictShape(JSObject* proto, std::uint8_t aux);
    /// The root of the tree for objects with this prototype (null for none); made on first use, and it holds a count of
    /// the prototype.
    /// The root shape of objects with prototype `proto` and `aux` slots: from `rootHits_` in a few instructions (no call),
    /// else `rootShapeMiss`.
    Shape* rootShapeFor(JSObject* proto, std::uint8_t aux)
    {
        const RootHit& hit = rootHits_[rootHitOf(proto, aux)];
        if (BASE_LIKELY(proto && hit.proto == proto && hit.aux == aux && shapeTable_[hit.id & kShapeIndexMask] == hit.shape &&
            hit.shape->id == hit.id && hit.shape->proto == proto && !(hit.shape->flags & Shape::kOwnRoot)))
            return hit.shape;
        return rootShapeMiss(proto, aux);
    }
    Shape* rootShapeMiss(JSObject* proto, std::uint8_t aux);
    Shape* rootShapeSlow(JSObject* proto, std::uint8_t aux);
    std::uint32_t maxShapes = kDefaultMaxShapes;
    /// Uses of one shape index before it is worn out (the ids its generation bits have room for); tests make it small,
    /// with `shapeIndexLimit`, so that ids are recycled (`recycleShapeIds`) all the time.
    std::uint32_t shapeGenerations = 1u << (32 - kShapeIndexBits);
    /// Shape indexes that may be handed out: 0 for as many as the region has.
    std::uint32_t shapeIndexLimit = 0;
    /// Times worn-out shape indexes were made new again (`recycleShapeIds`).
    std::uint32_t shapeRecycles = 0;
    std::uint32_t cutShapes = 0;  ///< shapes made because a property went from the middle of an object (`JSObject::deleteOwn`)
    /// What a plain object of shape `from` that lost its property `key`, the one at `at`, has become.
    struct Cut
    {
        std::uint32_t from = 0, to = 0, at = 0;
        Key key = nullptr;
    };
    Cut cuts[16];
    /// What `JSObject::harden` has made of the shape `from`.
    struct Hardened
    {
        std::uint32_t from = 0, to = 0;
        bool frozen = false;
    };
    Hardened hardened[16];
    /// Where the function of code `uid` was last found as a proxy's trap (`noteTrapOf`): slot `slot`, of `inside` slots in place, of a
    /// handler of shape `shape`.
    struct TrapPlace
    {
        std::uint64_t uid = 0;
        std::uint32_t shape = 0;
        std::uint16_t slot = 0;
        std::uint8_t inside = 0;
    };
    /// Dictionary shapes inline caches were let hold: their ids are reused only after every cache forgets them, so there is a budget.
    std::uint32_t cachedDictionaries = 0;
    std::uint32_t shapesAlive() const noexcept
    {
        return shapeCount_ - std::uint32_t(freeShapeIds_.size() - freeShapeHead_) - retiredShapes_ - 1;
    }
    /// Free the shapes of the prototypes that are gone (`deadRoots_`) and of everything inherited from them. Their ids stay taken:
    /// native code and inline caches may still name one, and must never meet another shape under it.
    void retireDeadShapes() noexcept;

    // ---- objects (object.cpp) ----
    /// A plain object with `aux` inline slots, with the shapes of `root`.
    JSObject* newObject(Shape* root, std::uint8_t aux = 3);
    JSObject* newObject(JSObject* proto, std::uint8_t aux = 3);
    JSObject* newDictionaryObject(JSObject* proto, std::uint8_t aux, std::uint32_t capacity);
    /// The inline slots `Object.create(proto)` gives: what the objects of its shapes were seen to have use for.
    std::uint8_t createSlots(JSObject* proto);
    /// What `Object.create(proto)` makes: with as many slots in place as objects of that prototype were seen to want.
    JSObject* createObject(JSObject* proto);
    /// `this` for `new f`, whose prototype has the root `root`.
    JSObject* newThis(JSFunction* f, Shape* root);
    /// Give the first objects made under the prototype of the first root `base`, and all to come, the slots those had use for.
    void settleSlots(JSFunction* f, Shape* base);
    std::uint8_t slotsOfKin(JSFunction* f, Shape* base);
    JSArray* newArray(JSObject* proto, std::uint32_t length = 0, std::uint32_t capacity = 0);
    /// An array a program makes with nothing in it (`[]`, `new Array(n)`) at instruction `index` of `code` (null: not
    /// known). When `arrayKinds`: one of int32s to start with, unless arrays made at that place turned into doubles or
    /// values before (`noteKindChange`); then it is one of those from the start.
    JSArray* newFreshArray(CodeBlock* code, std::uint32_t index, std::uint32_t length = 0);
    /// The array that the `NewArray` at `index` of `code` makes, with no element yet.
    JSArray* newLiteral(CodeBlock* code, std::uint32_t index);
    /// For how many elements the cell has room of an array that the `NewArray` `in` makes, whose place has learned `met`: for those
    /// of the literal, until arrays made there have grown.
    static std::uint32_t literalPlaces(const Ins& in, std::uint16_t met) noexcept;
    /// Array `a` changed its kind (`elemprof::kArray`: to values, `kNumArray`: to doubles) by what a program stored: the
    /// place that made it (`JSArray::site`) makes its arrays that way from now on.
    void noteKindChange(const JSArray* a, std::uint8_t to) noexcept;
    /// `to` in the element profile of place `site` (`arraySiteOf`).
    void noteSite(std::uint32_t site, std::uint16_t to) noexcept;
    /// The number of instruction `index` of `code` as a place that makes arrays (`JSArray::site`) or ropes, given at first use;
    /// 0 when there are too many.
    std::uint32_t arraySiteOf(CodeBlock* code, std::uint32_t index);
    struct ArraySite
    {
        std::uint64_t uid = 0;  ///< of the code; 0: not in use
        std::uint32_t index = 0;
        std::uint16_t told = 0;   ///< how often it was told something, since `makeAgain`
        std::uint16_t again = 0;  ///< how often that made its code again
    };
    static constexpr std::size_t kMaxArraySites = 1u << 16;
    Vec<ArraySite> arraySites_ = Vec<ArraySite>(1);  ///< [0] is no place
    Vec<std::uint32_t> arraySitesFree_;
    Box* newBox(JSValue ownedValue);
    /// An ArrayBuffer of `bytes` zeros; owned, or null with a RangeError pending when it cannot be had.
    /// A zeroed buffer of `bytes`; a resizable one has room for `maxBytes`. Null with an exception pending.
    /// `clear` false: the bytes are left as they are, for a caller that writes all of them before anything can look.
    JSObject* newArrayBuffer(std::size_t bytes, std::size_t maxBytes = 0, bool resizable = false, bool clear = true);
    /// An `ArrayBuffer` that has no bytes yet, for a caller that gives it another's.
    JSObject* newEmptyArrayBuffer();
    /// An ArrayBuffer over bytes the host owns; `release(bytes, owner)` runs when it dies or is detached. No copy.
    JSObject* newExternalArrayBuffer(void* bytes, std::size_t size, void (*release)(void*, void*), void* owner);
    /// A typed array over `buffer` (an ArrayBuffer object, which it counts) from `byteOffset`, `length` elements.
    JSTypedArray* newTypedArray(JSObject* proto, ElemKind kind, JSObject* buffer, std::uint32_t byteOffset, std::uint32_t length);
    /// A typed array of `length` zeroed elements with bytes of its own and no ArrayBuffer object yet: null with a RangeError
    /// pending when the bytes cannot be had.
    JSTypedArray* newTypedArray(JSObject* proto, ElemKind kind, std::uint32_t length, bool clear = true);
    /// The same two for a caller that has the shape already (`shape` is the id of a prototype's root shape of no slots:
    /// `rootShapeFor(proto, 0)`), which saves finding it.
    JSTypedArray* newTypedArrayOfShape(std::uint32_t shape, ElemKind kind, JSObject* buffer, std::uint32_t byteOffset, std::uint32_t length);
    /// The same, for a caller that has the address of the first byte (`data`, in the buffer's bytes at `byteOffset`).
    JSTypedArray* newViewOfShape(std::uint32_t shape, ElemKind kind, JSObject* buffer, std::uint8_t* data, std::uint32_t byteOffset,
                                 std::uint32_t length);
    JSTypedArray* newTypedArrayOfShape(std::uint32_t shape, ElemKind kind, std::uint32_t length, bool clear);
    /// The ArrayBuffer of a typed array, made now around the typed array's own bytes when it had none. Not counted for the
    /// caller. Null for a typed array that the collector emptied.
    JSObject* bufferOfTyped(JSTypedArray* t);
    GetterSetter* newGetterSetter(JSValue getter, JSValue setter);
    /// A closure over `n` boxes, each of which gets a count, and a count of `code`. `length`, `name` and, for a
    /// constructor, `prototype` appear as properties on first use.
    JSFunction* newFunction(JSObject* proto, CodeBlock* code, Box* const* upvalues, std::uint32_t n);
    /// `listed` false: `codeByUid` does not find the block until `listCode` (a stub of an image, before it first runs).
    CodeBlock* newCodeBlock(Key name, std::uint32_t length, bool constructor, bool listed = true);
    void listCode(CodeBlock* code);
    /// A stub, of an image or left to compile: a `CodeHead` and no more (`CodeBlock::kSmall`), not in the list of blocks by number. It has one
    /// function at most; `fullCode` puts a whole block in its place before a second one or the first call.
    CodeBlock* newCodeStub(Key name = nullptr, bool constructor = false);
    /// The whole block for `code`: itself, or for a `kSmall` stub a new block with what the stub had, which takes the stub's
    /// place in its parent's `children` and in its one function. The stub is gone: no other pointer to it may be kept.
    CodeBlock* fullCode(CodeBlock* code);
    /// The live code block with this `uid`, or null.
    CodeBlock* codeByUid(std::uint64_t uid) const noexcept
    {
        return codeByUid_.find(uid);
    }
    void releaseCode(CodeBlock* code) noexcept;
    /// The same of a copy that no function has had and nothing else counts: it goes at once.
    void dropCopy(CodeBlock* code) noexcept;
    JSFunction* newNativeFunction(JSObject* proto, FastNative fn, void* data, Key name, std::uint32_t length);
    /// What `target.bind(...args)` makes, all of it in one cell: `args` is the `this` and the `bound` arguments after it.
    JSFunction* newBoundFunction(JSFunction* target, const JSValue* args, std::uint32_t bound, Key name, std::uint32_t length);

    // ---- validity (validity.cpp) ----
    /// The cell that says whether the chain from `proto` upwards is as it was. No count is added for the caller.
    ValidityCell* validityOf(JSObject* proto);
    /// A valid cell while a store into a hole of a plain array (the usual prototype chain, no properties of its own)
    /// cannot be intercepted: neither `Array.prototype` nor `Object.prototype` has a property named by an index. Null when
    /// one has. `Array.prototype`'s own elements do not move the cell: the caller also checks that its length is 0.
    ValidityCell* holeStoreCell();
    /// `descriptorSlots` for the shape of `o`; null when its fields have to be asked for.
    const DescriptorSlots* descriptorSlotsOf(JSObject* o);
    /// The cell of objects without a prototype, which is valid as long as the VM lives (what such an object lacks is
    /// `undefined` whatever changes elsewhere).
    ValidityCell* noProtoCell() { return noProtoCell_ ? noProtoCell_ : (noProtoCell_ = allocValidity()); }
    /// The record of element site `index` of `code` (`CodeBlock::holeRecs`), made on first need.
    HoleRec* holeRecAt(CodeBlock* code, std::uint32_t index);
    /// After `plainHoles(a)` held at element site `index` of `code`: the site's record names `a`'s shape and its cell.
    void noteHoleShape(CodeBlock* code, std::uint32_t index, JSArray* a);
    /// `holeStoreCell` and an `Array.prototype` with no elements: whether a hole store into a plain array is plain now.
    bool plainHoleStores();
    /// What `holeStoreCell` found, while it holds; false also when it has to be asked.
    bool holeCellPlain() const noexcept { return holeCell_ && holeCell_->valid && holePlain_; }
    /// Whether a hole of `a`, or an index past its end, is met by nothing: no index among its own names, no element and no
    /// proxy above it.
    bool plainHoles(JSArray* a);
    void retainValidity(ValidityCell* cell) noexcept { ++cell->refs; }
    /// The megamorphic read cache: one table for every read site, by shape and key, that compiled code probes when the
    /// shapes it was made for do not match (`megaReadSlot` places an entry). Filled by the runtime after a read it could cache.
    static constexpr unsigned kMegaBits = 12, kMegaOften = 4;
    /// Of two reads with one place in the table, the other has a second place behind it, where only the runtime looks.
    static constexpr std::uint32_t kMegaSecond = 512, kMegaPlaces = (1u << kMegaBits) + kMegaSecond;
    struct MegaTable
    {
        MegaPlace place[kMegaPlaces];
        MegaEntry entry[kMegaPlaces];
    };
    MegaTable* megaRead = nullptr;
    /// The same, made if there is none yet. Null when there is no memory for it.
    MegaTable* megaTable() noexcept
    {
        if (!megaRead)
            megaRead = static_cast<MegaTable*>(sys::tryVmMap(sizeof(MegaTable)).base);  // (pages for the entries in use only)
        return megaRead;
    }
    /// The shape, and 32 bits of the key's address above it. The address has 47 bits, the low four of them 0: the other 11 go
    /// into the place in the table, so a tag at its place belongs to one key.
    static std::uint64_t megaTag(std::uint32_t shape, const void* key) noexcept
    {
        return shape | std::uint64_t(reinterpret_cast<std::uintptr_t>(key) >> 4) << 32;
    }
    /// What the key adds to the shape for the place in the table.
    static std::uint32_t megaKeyPart(const void* key) noexcept
    {
        const std::uint64_t k = reinterpret_cast<std::uintptr_t>(key) >> 4;
        return std::uint32_t(k * 65 + (k >> 32)) & ((1u << kMegaBits) - 1);
    }
    static std::uint32_t megaReadSlot(std::uint32_t shape, const void* key) noexcept
    {
        return (shape + megaKeyPart(key)) & ((1u << kMegaBits) - 1);
    }
    /// The entry that says what `key` reads on objects of shape `shape`, or null.
    MegaEntry* megaOf(std::uint32_t shape, const void* key) const noexcept
    {
        if (!megaRead)
            return nullptr;
        const std::uint32_t i = megaReadSlot(shape, key);
        const std::uint64_t tag = megaTag(shape, key);
        if (megaRead->place[i].tag == tag)
            return &megaRead->entry[i];
        return megaRead->place[megaSecond(i)].tag == tag ? megaFoundSecond(i) : nullptr;
    }
    static std::uint32_t megaSecond(std::uint32_t i) noexcept { return (1u << kMegaBits) + i % kMegaSecond; }
    /// The entry in the second place of `i`: it changes places with the first once it was found there often.
    MegaEntry* megaFoundSecond(std::uint32_t i) const noexcept;
    /// Entry `i` is empty, and holds no count.
    void megaDrop(std::uint32_t i) noexcept;
    /// Entry `i` holds while its cells are valid: puts it into their lists, or takes it out of them.
    void megaLink(std::uint32_t i) noexcept;
    void megaUnlink(std::uint32_t i) noexcept;
    /// `cell` is valid no longer, and the entries that hold while it is are gone.
    void endValidity(ValidityCell* cell) noexcept;
    std::uint32_t orderSample = 1;  ///< which comparisons of what is no number are noted (`siteOrder`)
    /// The same for stores: what a store site that saw more shapes than its cache holds (`InlineCache::kMegaSite`) does.
    MegaStore* megaStores = nullptr;
    MegaStore* storeTable() noexcept
    {
        if (!megaStores)
            megaStores = static_cast<MegaStore*>(sys::tryVmMap(kMegaPlaces * sizeof(MegaStore)).base);
        return megaStores;
    }
    /// The entry that says what a store of `key` does on objects of shape `shape`, or null. (`next` may need its `validity`.)
    MegaStore* storeOf(std::uint32_t shape, const void* key) noexcept;
    /// Where such an entry goes.
    MegaStore& storePlace(std::uint32_t shape, const void* key) noexcept;
    /// `MegaEntry::index` of a key that no object of the shape has, nor its prototypes (`holder` is the first of them, or
    /// `Object.prototype` when there are none).
    static constexpr std::uint32_t kMegaAbsent = 0xFFFFFFFFu;
    /// The same of a getter that has one answer.
    static constexpr std::uint32_t kMegaValue = 0xFFFFFFFEu;
    static std::uint32_t megaKeyMix(const void* key) noexcept
    {
        return std::uint32_t((reinterpret_cast<std::uintptr_t>(key) >> 4) * 0x85EBCA6Bu);
    }
    static std::uint32_t megaSlot(std::uint32_t shape, const void* key) noexcept
    {
        return ((shape * 0x9E3779B1u) ^ megaKeyMix(key)) >> (32 - kMegaBits);
    }
    void megaClear() noexcept;
    /// The cell dictionary object `o` clears when it gains a key (made on first use; the dictionary holds a count).
    ValidityCell* absenceOf(JSObject* o);
    /// Dictionary `d` gains a key, or goes: what read through it a prototype's property no longer holds.
    void dictionaryGains(Dictionary& d) noexcept;
    void releaseValidity(ValidityCell* cell) noexcept;
    /// `proto` or something above it changed what it has: every cell that depended on it goes invalid. Does nothing for
    /// an object that is nobody's prototype.
    void invalidateChain(JSObject* proto);

    // ---- errors ----
    /// The value being thrown while a function returns the exception sentinel; owned.
    JSValue exception = JSValue::undefined();
    ErrorCode exceptionCode = ErrorCode::Ok;
    /// An error object of the class `code` names, with `message`; owned.
    JSValue makeError(ErrorCode code, std::string_view message);
    /// Give an error object its `stack`: its name and message, then the calls that lead here. The calls are written down now, as
    /// text; the name and the message are those that it has when `stack` is first read (`finishStack`).
    /// `made`: the constructor that builds the error, when a program calls it.
    void attachStack(JSObject* error, JSValue made = JSValue::undefined());
    /// The first read of the `stack` of `o`: makes it the plain value that it is to the program. Does nothing to any other object.
    /// False: the host's handler (`setPrepareStackHandler`) threw, and its exception is pending. Only when it `passes`.
    bool finishStack(JSObject* o, bool passes = false);
    /// Whether `o` is an error whose own `stack` nobody has read, or `*slot` is the one of such an error.
    bool stackIsLazy(JSObject* o);
    bool stackIsLazy(const JSValue* slot) const noexcept { return *slot == lazyStack && slot->isCell(); }
    JSValue lazyStack = JSValue::undefined();  ///< the accessor that stands for a `stack` till then
    bool preparingStack = false;               ///< in the host's handler for a stack
    /// Make an error and leave it pending; returns the exception sentinel, so `return vm.throwError(...)` reads well.
    JSValue throwError(ErrorCode code, std::string_view message);
    void clearException() noexcept;
    JSObject* errorProto(ErrorCode code) const noexcept;

    // ---- calls (interp.cpp) ----
    /// The call stack: registers of every live frame, in one reserved range.
    JSValue* stackBase = nullptr;
    JSValue* stackEnd = nullptr;
    std::uint64_t numberSlots[8] = {};  ///< the arguments and the result of a direct call (`Context::NumberEntry`)
    /// First register nobody uses: what a call from C++ puts its frame at.
    JSValue* stackTop = nullptr;
    /// One past the highest register a spread call's arguments have reached (they may reach past the caller's own): once
    /// a call is over, what is past the caller's registers up to here is let go of (`argsDone`), as past a frame's
    /// registers the stack holds undefined and a callee leaves its arguments' registers as they are.
    JSValue* argsHigh = nullptr;
    std::uint32_t depth = 0;
    /// The live frames, innermost last, in an array that never moves; `frameCapacity` is the call depth the context allows.
    /// Back edges and calls left before the host is asked whether to stop.
    std::uint32_t ticks = 4096;
    /// `ContextImpl::interruptSet`, for compiled code.
    const std::uint32_t* interruptSet = nullptr;
    /// Calls (and loop back edges) of a function before the baseline compiler translates it; 0 keeps everything interpreted.
    std::uint32_t tier1Threshold = 0;
    /// Entries and loop back edges of baseline code before the optimizing compiler is asked; 0 leaves it off.
    std::int32_t tier2Threshold = 0;
    /// Microseconds that the optimizing tier has taken of the program's own thread lately, and when that was last (`CompileBudget`).
    double compileDebt = 0;
    std::chrono::steady_clock::time_point compiledAt{};
    /// Whether an array a program makes empty (`[]`, `new Array(n)`) starts as one of int32s (`JSArray`).
    bool arrayKinds = true;
    /// How many levels deep a function that calls itself by name runs those calls in place, from when it turns hot
    /// (`selfInline`); 0 for not at all; only with the optimizing compiler on.
    std::uint8_t selfInlining = 0;
    /// Whether a function turning hot takes the code of the functions its calls reached into its own block (`mergeInline`).
    bool mergeInlining = false;
    bool copiesMade = false;  ///< `mergeInline` has made a copy of a block (`dropCopies`)
    /// What the optimized code of the blocks that merging made block `of` from had learned (`Tier1Code::graphNotes`), until `of` has
    /// baseline code to keep it.
    struct { std::uint64_t of = 0; LeanVec<std::uint8_t> notes; } copyNotes;
    /// Whether the graph tier takes a `typeof` that has met numbers only for "number", with one check of its operand.
    /// 2 (testing): every such place, whatever it has met, until its check fails.
    std::uint8_t typeofNumbers = 1;
    /// Whether a RegExp literal that is the argument of the original `String.prototype.match` is the one object of its
    /// site (`bi::argRegExpLiteral`).
    bool shareMatchLiterals = true;
    bool selfInliningSet = false;  ///< set by SCRIPT_VM_SELFINLINE: no deeper copy for very small functions
    /// The lowest machine stack address compiled code may reach before a call is made the slow way (0: no limit).
    std::uintptr_t jitStackFloor = 0;
    Frame* frameBase = nullptr;
    Frame* frameTop = nullptr;    ///< one past the top frame
    Frame* frameLimit = nullptr;  ///< a frame pushed at or past this is one too many (`frameBase + frameCapacity - 2`)
    std::uint32_t frameCapacity = 0;
    std::uint32_t frameCount() const noexcept { return std::uint32_t(frameTop - frameBase); }
    /// Registers below this hold a value (undefined unless a frame wrote another): the stack is filled as it is first used.
    /// Every filler has made sure of 8 registers past what it fills, so this stays 8 short of `stackEnd`, and compiled
    /// code that finds a frame (and one more) below it needs no other test of the stack's end.
    JSValue* stackInit = nullptr;
    /// The stack may be filled up to here with the memory it has (`commitStack` gives it more); compiled code that fills
    /// it itself tests this.
    JSValue* stackFillLimit = nullptr;
    void fillStack(JSValue* upTo) noexcept
    {
        // (Volatile: a frame has a few registers, and the compiler would make the loop a call of the system's fill.)
        JSValue* p = stackInit;
        if (p >= upTo)
            return;
        if (BASE_UNLIKELY(upTo > stackFillLimit))
            commitStack(upTo);
        const std::uint64_t undefined = JSValue::undefined().bits;
#if defined(__GNUC__)
        // (Four at a time, in two halves: compilers make a volatile vector of 32 bytes word by word.)
        typedef std::uint64_t Two __attribute__((vector_size(16), aligned(8), may_alias));
        for (const Two two = {undefined, undefined}; upTo - p >= 4; p += 4) {
            *reinterpret_cast<volatile Two*>(p) = two;
            *reinterpret_cast<volatile Two*>(p + 2) = two;
        }
#endif
        for (; p < upTo; ++p)
            const_cast<volatile std::uint64_t&>(p->bits) = undefined;
        stackInit = upTo;
    }
    /// `callee(this, ...args)`. An owned result, or the exception sentinel with `exception` set. Runs script or native
    /// code; may be called from native code that script called.
    JSValue call(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc);
    /// The same, short for a compiled function whose arguments its caller holds until it is back (a promise's reaction, a
    /// proxy's trap).
    JSValue callLight(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc);
    /// A callee that native code calls many times in a row (a sort's comparator, a `map` callback): what `callInternal`
    /// checks of it once, checked once. `fn` is set for a function of script; each call then takes the short way while its
    /// code is compiled and an ordinary function's, and is a `call` otherwise.
    struct RepeatedCall
    {
        JSValue callee = JSValue::undefined();
        JSValue self = JSValue::undefined();
        JSFunction* fn = nullptr;
        /// After a call in a deferred frame: the compiled code whose function was found fit, and `this` as it gets it.
        mutable const struct Tier1Code* fit = nullptr;
        mutable JSValue bound = JSValue::undefined();
    };
    RepeatedCall prepareCall(JSValue callee, JSValue thisValue);
    /// One call of what `prepareCall` set up, from the same native frame.
    JSValue callRepeated(const RepeatedCall& rc, const JSValue* args, std::uint32_t argc);
    JSValue callInternal(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc, bool construct,
                         JSValue target = JSValue::undefined());
    /// `new callee(...args)`.
    /// `new callee(...args)`; `target` is the new.target when it is not the callee (Reflect.construct).
    JSValue construct(JSValue callee, const JSValue* args, std::uint32_t argc, JSValue target = JSValue::undefined());
    /// A call without `new` of a class whose code is there: an error, but for one with `JSFunction::kCallable`. That one sets
    /// up a `this` that inherits from it, as `Base.call(this)` of an old constructor function does, and is `new` for any other.
    JSValue callClass(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc);
    /// Set while a native function runs as a constructor: the function itself; otherwise undefined. A native that
    /// constructs is handed a fresh `this` made from the function's `prototype`.
    JSValue newTarget = JSValue::undefined();
    /// Counts the changes to the global object that can move or remove a property it already has (a delete, new attributes);
    /// compiled code that reads a global from a fixed place checks it.
    std::uint32_t globalEpoch = 0;
    /// Moves it: optimized code that relies on it (`epochCodes`) is made to leave where it next would. `what`, when one
    /// watched thing changed: only code that rests on that (`Tier2Code::rests`) is.
    void epochMoved(const void* what = nullptr) noexcept;
    /// While optimized code is compiled, the watched things it rests on go here: the byte of a global's slot in a
    /// `globalWatch`, a `Box`, the `Rare` of a prototype.
    Vec<const void*>* compileRests = nullptr;
    std::size_t compileSince = 0;  ///< and what had moved when it began (`compileBegins`)
    /// What has moved since a compile that is not installed yet began. Such code is in no list of `epochMoved`: it is
    /// thrown away when it rests on one of these. Only the thread of the VM reads and writes this, so that a compile may
    /// run on another. The change of a block that got a second function is noted by the block (`functionMade`).
    struct Moved
    {
        std::uint32_t compiles = 0;  ///< compiles that have begun and are not installed; the list is empty at 0
        bool full = false;           ///< there was no memory for one of them
        Vec<const void*> what;       ///< in the order they moved; null: a change that names nothing
    };
    Moved moved;
    /// What has moved by now: `since` of `compileEnds`.
    std::size_t compileBegins() noexcept
    {
        ++moved.compiles;
        return moved.what.size();
    }
    /// The compile is over. `rests`, sorted, are what its code rests on. False when one of them has moved since it began.
    bool compileEnds(const Vec<const void*>& rests, std::size_t since) noexcept;
    void noteMoved(const void* what) noexcept;
    void restOn(const void* what)
    {
        if (compileRests)
            compileRests->push_back(what);
    }
    /// It has the length of `t` and the place of its bytes in it: until its buffer is detached or resized.
    void restOnBytes(JSTypedArray* t);
    /// The code being compiled rests on the prototypes from `first` on that are watched already.
    void restOnChain(const JSObject* first);
    /// It takes what `box` holds for a constant.
    void watchBox(Box* box);
    const void* movedBox = nullptr;  ///< the box a compiled write is about to change (`Stubs::boxMoved`)
    /// The host has set an interrupt handler: the loops of optimized code made without a look at the flag
    /// (`Tier2Code::pollSites`) leave for the baseline code, which counts down to the handler.
    void interruptArmed() noexcept;
    Vec<Tier2Code*> pollCodes;
    Vec<Tier2Code*> epochCodes;
    /// What is known of the global object's slots, a byte for each of the first `kWatchable`: how often it was written
    /// (`kWatchWrites`, as far as that was seen), that optimized code takes its value for a constant (`kWatched`: the next
    /// write moves `globalEpoch`), or that one did and was wrong (`kNotConstant`).
    static constexpr std::uint32_t kWatchable = 8192;
    static constexpr std::uint8_t kWatchWrites = 3, kWatched = 4, kNotConstant = 8;
    /// The index of one of the global object's slots.
    std::uint32_t globalSlotIndex(const JSValue* slot) const noexcept;
    /// A write of a slot of `o`, about to be done or just done, wherever the runtime does one.
    void slotWritten(const JSObject* o, const JSValue* slot) noexcept
    {
        writeBarrier(o);
        if (BASE_UNLIKELY(o == global && globalWatch))
            globalWritten(slot);
        else if (BASE_UNLIKELY(reinterpret_cast<const CellHeader*>(o)->flags & cellflags::kIsProto))
            protoWritten(o, slot);
        slotReplaced(o, slot);
    }
    void slotReplaced(const JSObject* o, const JSValue* slot) noexcept;
    /// An object of shape `s` gets another value in slot `index`, now or by a cache that is made now. Each way to give one says so
    /// before compiled code runs again, but for objects that no code can have taken for a constant (those just made, and the
    /// lists, regular expressions and others that `constantSlot` refuses).
    void slotReplaced(Shape* s, std::uint32_t index) noexcept
    {
        if (index < 64 && !(s->replaced >> index & 1)) {
            s->replaced |= std::uint64_t(1) << index;
            if (s->marks & Shape::kTaken)
                epochMoved(slotKey(s, index));
        }
    }
    /// An object leaves the shape `s` other than by gaining a property.
    void shapeLeft(Shape* s) noexcept;
    /// Whether the code being compiled may take what `o` has in slot `index` for a constant while `o` has the shape it has: the
    /// code then rests on it. `*stays`: and take the object to keep that shape.
    bool constantSlot(JSObject* o, std::uint32_t index, bool* stays) noexcept;
    /// `o` went from `s` to `t`, a shape of its own with the same slots: what rested on `o` staying at `s` rests on it staying at `t`.
    void restsFollow(const JSObject* o, const Shape* s, Shape* t);
    /// What code rests on: slot `index` of the objects of shape `s`; that no object goes on from it.
    static const void* slotKey(const Shape* s, std::uint32_t index) noexcept { return reinterpret_cast<const char*>(s) + index; }
    static const void* endKey(const Shape* s) noexcept { return reinterpret_cast<const char*>(s) + 64; }
    void protoWritten(const JSObject* o, const JSValue* slot) noexcept;
    /// The same for a captured variable's box.
    void boxWritten(Box* box) noexcept;
    /// Another function, `f`, has the code `code`.
    void functionMade(CodeBlock* code, JSFunction* f) noexcept;
    /// The box of captured variable `k` that every function of `code` has, now and later: the functions are made by one function,
    /// and the variable is one around that (what a module declares or imports, in functions made anew within its functions). Null
    /// when that is not known. The code being compiled rests on it, but for a `guess`, which holds now.
    Box* sharedBox(CodeBlock* code, std::uint32_t k, bool guess = false);
    /// Optimized code may take the method found on `holder`, through the prototypes from `first` on, for a constant: any
    /// change of those moves `globalEpoch` from now on. False when they have changed too often.
    bool watchMethod(JSObject* first, JSObject* holder);
    /// The same for the value in slot `index` of `holder`, which `watchMethod` has just taken and which is no function.
    /// False when it may be written unseen.
    bool watchField(JSObject* holder, std::uint32_t index) noexcept;
    /// Whether the slots of `o` hold what `Rare::fields` says, which is made here when `fresh`; those that no longer do leave
    /// it. False when one of these may be written unseen.
    bool noteFields(JSObject* o, bool fresh);
    /// Moves an object to shapes no inline cache has seen, so that every write of it goes through the runtime.
    bool ownTree(JSObject* o);
    void watchedChanged(Rare& r) noexcept;
    void globalWritten(const JSValue* slot) noexcept;
    /// Optimized code may take the value of the global object's slot `index` for a constant: watched from now on.
    bool watchGlobal(std::uint32_t index);
    // ---- realms ----
    /// The number of the realm that runs, in the bits a function's flags have its realm's (`JSFunction::kRealmMask`).
    std::uint32_t realmBits = 0;
    struct RealmSlot
    {
        std::unique_ptr<RealmState> state;  ///< what the realm has while another runs (made with the second realm)
        JSObject* global = nullptr;         ///< its global object while another runs (not counted: `state` holds it)
        bool gone = false;                  ///< let go of (`releaseRealm`): a call of one of its functions throws
        std::uint32_t entered = 0;          ///< how many times it is entered and not yet left
        /// A realm that `new ShadowRealm` made: let go of when no realm that lives holds it (`releaseIdleShadowRealms`).
        bool shadow = false;
        std::uint32_t stamp = 0;            ///< which realm of this number it is: a hold of an earlier one is not its own
        /// By the number of a realm: how many ShadowRealm objects and wrapped functions of that realm hold this one.
        std::vector<std::uint32_t> heldBy;
        std::uint32_t jobs = 0;             ///< of a shadow realm: the jobs in the queue that its code queued
    };
    /// While jobs run: the realm `runJobs` was called in, and the realm of the job that runs.
    std::uint32_t jobBase_ = 0, jobOrigin_ = 0;
    /// The realm a job queued now is counted for: the one that runs, or, for what a job queues with no function of
    /// its own running, the realm of that job.
    std::uint32_t jobRealm() noexcept { return realms_.empty() ? 0 : jobRealmOfMany(); }
    std::uint32_t jobRealmOfMany() noexcept;
    /// The stamp of the realm made last.
    std::uint32_t realmStamp_ = 0;
    /// A hold of a shadow realm went: `releaseIdleShadowRealms` has something to look at.
    bool shadowDropped_ = false;
    /// Lets go of each shadow realm that no realm that lives holds: a realm lives when it is no shadow realm, when it
    /// runs, when a job of its own waits, or when a ShadowRealm object or a wrapped function of a realm that lives
    /// holds it.
    void releaseIdleShadowRealms();
    /// The realms by number; empty while the first one is the only one.
    std::vector<RealmSlot> realms_;
    static constexpr std::uint32_t kMaxRealms = 256;
    void plainCall(CodeBlock* code) const noexcept;
    /// A new realm: a global object and built-in objects of its own. Its number, or 0 when none is free.
    std::uint32_t createRealm();
    /// The number of a realm that is gone and has left no function, to be used again; 0 when there is none.
    std::uint32_t freeRealmNumber();
    /// Lets go of what realm `id` has, once nothing runs in it. Its objects live on while something holds them, but a
    /// call of one of its functions throws from then on.
    void releaseRealm(std::uint32_t id);
    /// Makes realm `id` the one that runs. False, with an error pending, when the realm is gone.
    bool enterRealm(std::uint32_t id);
    /// Back to realm `id`, which was left by `enterRealm`.
    void leaveRealm(std::uint32_t id) noexcept;
    struct RealmBack
    {
        VM& vm;
        std::uint32_t to;
        ~RealmBack() { vm.leaveRealm(to); }
    };
    /// A call or a `new` of `f`, a function of another realm: that realm runs until it returns.
    /// `how`: 0 a call, 1 `callInternal` with `construct`, 2 `construct`.
    JSValue callAcross(JSFunction* f, JSValue thisValue, const JSValue* args, std::uint32_t argc, int how, JSValue target);
    /// The frame that the last `callAcross` entered (its number from `frameBase`), and the realm that called.
    std::uint32_t acrossFrame_ = ~0u, acrossFrom_ = 0;
    /// A derived constructor in frame `fr` returned what it may not, or did not call `super()`: the error is of the
    /// realm that runs after the constructor has left, the caller's when `new` came from another realm.
    void throwDerivedReturn(const Frame* fr, bool noSuper);
    /// Whether `o` is the global object of a realm, the one that runs or another.
    bool isGlobal(const JSObject* o) const noexcept { return o == global || (!realms_.empty() && otherGlobal(o) != nullptr); }
    RealmSlot* otherGlobal(const JSObject* o) const noexcept;
    /// Whether `c` is the Array constructor of a realm other than the one that runs.
    bool arrayConstructorElsewhere(JSValue c) const noexcept;
    /// Whether `o` is what `which` names of the built-in objects, in the realm that runs or in another.
    bool isIntrinsic(const JSObject* o, JSObject* Intrinsics::* which) const noexcept
    {
        return o == protos.*which || (!realms_.empty() && intrinsicElsewhere(o, which));
    }
    bool intrinsicElsewhere(const JSObject* o, JSObject* Intrinsics::* which) const noexcept;
    /// What `own`, a built-in prototype of the realm that runs, is in the realm of the function `target` (a new target
    /// with no `prototype` of its own gives an object the prototype of its realm); `own` when that is this realm.
    JSObject* protoInRealmOf(JSValue target, JSObject* own) noexcept;
    /// The part of `releaseRoots` that is a realm's.
    void releaseRealmRoots(RealmState& s) noexcept;

    /// Install the global object and the built-in functions and prototypes (builtins.cpp).
    void installBuiltins();

    CallHook callHook = nullptr;
    void* callHookData = nullptr;

    // ---- shared names and prototypes ----
    Atoms atoms;
    /// The strings `typeof` answers with, made on first use and held for the VM's life: undefined, object, boolean,
    /// number, string, symbol, bigint, function.
    JSValue typeofNames[8] = {};
    /// Set once any object has had a `Symbol.hasInstance` property: until then `instanceof` needs no look for one.
    bool hasInstanceSeen = false;
    /// Whether `o` or an object above it has a `Symbol.hasInstance` of the program's (`Function.prototype` has the
    /// engine's, which is fixed and does what `instanceof` does without one).
    bool inheritsHasInstance(JSObject* o);
    /// An object got a `Symbol.hasInstance`, or a prototype got a chain with one: what was learned and compiled for
    /// `instanceof` of the functions without one is dropped.
    void hasInstanceGained();
    /// Set when a proxy is on the chain above something that is a prototype: until then a proxy can only be the first object of
    /// a chain that matters.
    bool proxyAsProto = false;
    /// What `x instanceof F` found last for objects of one shape and functions of one shape whose `prototype` is one object,
    /// good while the validity cell of the chain above the object's prototype holds (it holds a count). Direct-mapped by the
    /// object's shape; compiled code reads it (offsets fixed by `InstanceEntry`).
    struct InstanceEntry
    {
        std::uint32_t shape = 0;   ///< of the object
        std::uint32_t fnShape = 0; ///< of the function
        JSObject* want = nullptr;  ///< the function's `prototype`
        ValidityCell* validity = nullptr;
        std::uint8_t result = 0;
        std::uint8_t pad[7] = {};
    };
    static constexpr std::uint32_t kInstanceEntries = 64;
    /// A prototype that something inherits from: when a proxy is on its chain, the instance cache is off for good.
    void noteProtoChain(JSObject* proto);
    void clearInstanceCache() noexcept
    {
        for (InstanceEntry& e : instanceCache) {
            if (e.validity)
                releaseValidity(e.validity);
            e = InstanceEntry{};
        }
    }
    JSValue typeofName(unsigned which);
    /// The property names of the first thousand non-negative integers, made when first asked for; each holds a count.
    /// `o[n]` where `o` is a plain object with no elements and a shape of the tree (an object used as a map by small
    /// numbers): the slot of its own data property named `n`. A shape's id names one layout until `forgetShapeIds` clears this table,
    /// so an entry needs no check but the id.
    struct PlainIndexRead
    {
        std::uint32_t shape = 0, slot = 0;
        std::int32_t n = -1;
    };
    static constexpr std::size_t kPlainIndexReads = 256;
    PlainIndexRead& plainIndexReadOf(std::uint32_t shape, std::int32_t n) noexcept
    {
        return plainIndexReads[(shape * 0x9e3779b1u + std::uint32_t(n) * 0x85ebca6bu) >> 24];
    }
    /// `o[n] = v` for such an object, one of `Object.prototype`'s: the slot, and the shape that it gets with it (0: it has the name).
    struct PlainIndexPut
    {
        std::uint32_t shape = 0, slot = 0, next = 0;
        std::int32_t n = -1;
    };
    PlainIndexPut& plainIndexPutOf(std::uint32_t shape, std::int32_t n) noexcept
    {
        return plainIndexPuts[(shape * 0x9e3779b1u + std::uint32_t(n) * 0x85ebca6bu) >> 26];
    }
    /// The names of the proxy traps, each interned when first asked for, by the address of its literal (`trapOf`).
    struct TrapKey
    {
        const char* name = nullptr;
        Key key = nullptr;
    };
    TrapKey trapKeys[16];
    /// From the low bits of the handler's shape on, within `kTrapProbe` places. A set is made over when a shape finds these
    /// taken: proxies point to it, and look at its shape.
    /// What `Object.prototype.toString` answered for the value of a `Symbol.toStringTag`, by the low bits of that value's cell, and for
    /// each kind of value without one (a small number, `bi::objectText`).
    struct TagText
    {
        JSValue tag = JSValue::hole(), text;
    };
    TagText tagTexts[32];
    /// The name `bind` gave a function of name `of` (null: none), by the low bits of `of`.
    struct BoundName
    {
        Key of = nullptr, name = nullptr;
    };
    BoundName boundNames[64];
    /// The first of the two places for the name `of`.
    BoundName* boundNamesAt(Key of) noexcept { return &boundNames[(reinterpret_cast<std::uintptr_t>(of) >> 4) % (std::size(boundNames) / 2) * 2]; }
    /// What `Object.keys` answers for objects of a shape (`names`, which no program sees), by the low bits of the shape's number.
    /// It is made for a shape that comes twice in a row there (`missed`).
    struct ShapeKeys
    {
        std::uint32_t shape = 0, missed = 0;
        JSArray* names = nullptr;
    };
    static constexpr std::uint32_t kTrapProbe = 8;
    /// The set for handlers of `shape`; `make`: else a free one, or one made over, which is `shape`'s from now on. Null: none.
    TrapSet* trapSetFor(std::uint32_t shape, bool make) noexcept
    {
        TrapSet* free = nullptr;
        for (std::uint32_t k = 0; k < kTrapProbe; ++k) {
            TrapSet& s = trapSets[(shape + k) % 32];
            if (s.shape == shape)
                return &s;
            free = free || s.shape ? free : &s;
        }
        if (!make)
            return nullptr;
        TrapSet& s = free ? *free : trapSets[shape % 32];
        clearTrapSet(s);
        s.shape = shape;
        return &s;
    }
    std::uint32_t textMissed = 0;  ///< the shape that had no plan the last time
    void forgetAccessors() noexcept;
    /// The native function whose text was asked for last (`functionToString`), and the text: not counted, forgotten as the accessors.
    JSObject* textFunction = nullptr;
    JSValue functionText = JSValue::undefined();
    /// The classes whose `super()` was found to do nothing (`doesNothing`), by the place of the call (`superSlot`): not counted,
    /// forgotten when a function gets another prototype or a class its fields, and at each collection.
    JSObject* emptySupers[64] = {};
    static std::uint32_t superSlot(std::uint64_t uid, std::uint32_t at) noexcept { return std::uint32_t(uid * 7 + at) % 64; }
    /// The symbol a function without a name was called by last (`{ [Symbol.iterator]() {} }`), and the name made of it.
    Key namingSymbol = nullptr, symbolsName = nullptr;
    /// Whether a plain object of a shape has a name itself, for the names that `megaRead` does not learn (`hasOwnProperty`).
    /// Forgotten at each collection, as shapes and names can go there.
    struct OwnName
    {
        Key key;
        std::uint32_t shape;
        bool own;
    };
    /// Whether objects of a shape are instances of a class, as optimized code found it: by the shape and by the number of the class's
    /// prototype (`instanceNumber`), the answer in the top bit. Forgotten when a prototype gets another prototype, and at each
    /// collection. Made with the first number.
    static constexpr unsigned kInstanceBits = 10;
    std::uint64_t* instances = nullptr;
    PoolMap<const JSObject*, std::uint32_t> instanceNumbers;  ///< a number is of one object for good; not counted
    std::uint32_t instancesMade = 0;
    /// The number of a prototype, 1 to 65535; 0 when there is none left, or no memory.
    std::uint32_t instanceNumber(const JSObject* proto);
    void forgetInstances() noexcept
    {
        if (instances)
            std::fill_n(instances, std::size_t(1) << kInstanceBits, std::uint64_t(0));
    }
    void forgetSupers() noexcept { std::fill(std::begin(emptySupers), std::end(emptySupers), nullptr); }
    void clearTrapSet(TrapSet& s) noexcept
    {
        for (TrapSet::Slot& t : s.slot)
            if (t.validity)
                releaseValidity(t.validity);
        s = TrapSet{};
    }
    /// The property names of `null`, `undefined`, `true` and `false`, by the value's bits.
    Key wordNames[kUndefined + 1] = {};
    static constexpr std::size_t kSmallIndexKeys = 1024;
    /// The same for the integers below `kIndexKeys` (an object used as a map by ids): 1024 to a chunk, each chunk made when
    /// first asked for. Bounded: at most `kIndexKeys` names stay for the life of the VM.
    static constexpr std::size_t kIndexKeys = 65536;
    Key* indexKeyChunks[kIndexKeys / kSmallIndexKeys] = {};
    /// Install a prototype into one of `protos`'s fields, counting it and letting go of the one it replaces.
    void setIntrinsic(JSObject** slot, JSObject* object) noexcept;
    /// For a code block, the `GetElem` and the `PutElem` of each member that one expression reads and then stores
    /// (`o[k] += v`): the store takes the property key that the read made of an object (`keepKeyOnce`). Kept here, not in
    /// the block, which stays small; not kept in an image.
    /// A block made of others has their pairs, each with its `id`: what one block reads another can store, after a way out.
    struct KeyPair
    {
        std::uint32_t get, put;
        std::uint32_t id;
    };
    PoolMap<const CodeBlock*, internal::Vec<KeyPair>> keyPairs;
    std::uint32_t lastKeyPair = 0;
    /// The pairs of `from`, whose instruction `k` a copy has at `moved[k]`, for that copy.
    void copyKeyPairs(const CodeBlock* from, const std::vector<std::uint32_t>& movedTo, internal::Vec<KeyPair>& to) const
    {
        const auto pairs = keyPairs.find(from);
        if (pairs != keyPairs.end())
            for (const KeyPair& p : pairs->second)
                to.push_back({movedTo[p.get], movedTo[p.put], p.id});
    }
    /// The property keys that reads of `keyPairs` made of objects, each for the store of its pair.
    struct KeyOnce
    {
        const void* frame;
        std::uint32_t id;
        JSValue from;  ///< the object that was the key (not counted: only compared)
        Key key;
    };
    internal::Vec<KeyOnce> keyOnce;
    /// The key of the lexical binding `name`, if a script has declared one; else null.
    Key lexicalKeyOf(Key name) const noexcept
    {
        if (BASE_LIKELY(lexicalKeys.empty()))
            return nullptr;
        const auto it = lexicalKeys.find(name);
        return it == lexicalKeys.end() ? nullptr : it->second;
    }
    /// The same, made when it is not there (owned by the table).
    Key lexicalKeyFor(Key name);
    /// Copies every global variable for the code of the host (`CodeBlock::kHostScope`): what a program makes of one later
    /// is not that code's business.
    void keepHostGlobals();
    /// The host's copy of the global variable `name`. A count of `value` is taken over.
    void setHostGlobal(Key name, JSValue value, std::uint8_t attrs);
    /// What the global variable `name` is: the lexical binding's property if there is one, else the name's own property of
    /// the global object. `*at` is the key the property is under (not `name` for a lexical binding).
    JSValue* globalVar(Key name, std::uint8_t* attrs = nullptr, Key* at = nullptr);
    /// What it is for the code of `reader` (`CodeBlock::kHostScope`).
    JSValue* globalVar(const CodeBlock& reader, Key name, std::uint8_t* attrs = nullptr, Key* at = nullptr);
    /// `intern` for the text of a name; the cell is the table's and the caller's (a count is added).
    Key internKey(std::string_view ascii);
    Key internKey(StringView text);
    /// A new symbol, owned. `registry` symbols are what `Symbol.for` makes.
    JSValue newSymbol(StringView description, bool hasDescription);
    /// Mapped arguments (`Op::ArgMap`): the mapping of element `index` of `a` ends, its value kept for the parameter.
    void unmapArgument(JSArray* a, std::uint32_t index) noexcept;
    /// The same for every element from `from` on.
    void unmapArguments(JSArray* a, std::uint32_t from) noexcept;
    /// The value element `index` of `a` had when its mapping ended, while the parameter has not been stored since.
    bool savedArgument(const JSArray* a, std::uint32_t index, JSValue* out) const noexcept;
    /// The parameter `index` of `a` was stored: what was kept of its mapping is let go of.
    void forgetSavedArgument(JSArray* a, std::uint32_t index) noexcept;
    /// `a` dies: what was kept for it is let go of.
    /// What `Symbol.for` made, found by description: open addressing over a power-of-two table, null for a free slot. Each
    /// holds a count; after a collection the ones nothing else holds go (`sweepSymbolRegistry`): nobody can tell.
    internal::Vec<Key> symbolRegistry;
    std::uint32_t symbolsRegistered = 0;
    /// The symbol `Symbol.for(name)` made, or null.
    Key registeredSymbol(StringView name) const noexcept;
    /// Adds `symbol` (its description is the name), taking a count.
    void registerSymbol(Key symbol);
    void sweepSymbolRegistry() noexcept;

    // ---- generators (interp.cpp) ----
    /// What a generator function's call makes: an object holding the registers of the call. Owned.
    /// Compile the body of a stub (`CodeBlock::kLazy`) if `c` is one; false, with the exception thrown, when that fails.
    /// The code of `f` ready to run (a stub compiled, or read from its image); `f->code` is another block after it when
    /// it was a `kSmall` stub. False with an exception pending.
    bool ensureCompiled(JSFunction* f);
    /// `awaited`: the caller's next instruction is an `await` of the result (`startAsync`).
    JSValue makeGenerator(JSFunction* fn, JSValue thisValue, const JSValue* args, std::uint32_t argc, bool awaited = false);
    /// `next`, `throw` and `return` (mode 0, 1, 2) of a generator: an owned iterator result, or the exception sentinel.
    JSValue resumeGenerator(JSValue generator, int mode, JSValue sent);
    /// Compile `source` as a program and run it on the global object: `eval` and `new Function`. An owned result, or the
    /// exception sentinel (a syntax error is a pending SyntaxError).
    JSValue evalSource(std::string_view source, std::string_view name);
    /// What `Function` and its kinds make: `text` is `(head anonymous(params\n) {\nbody\n})`, and `emptyBody` the same
    /// text with no body, or empty when there are no parameters. The parameters must be a parameter list alone and the
    /// body a function body alone, else a SyntaxError. The function has no binding of its name. Owned, or the exception.
    JSValue functionFromSource(std::string_view text, std::string_view emptyBody);
    /// An indirect `eval`: eval code of the global scope (its lexical declarations are its own).
    /// `compiled`: whether the source was compiled, so that what is pending is what the code threw.
    JSValue evalIndirect(std::string_view source, bool* compiled = nullptr);
    /// A direct `eval` of `source` from the function running now, which sees that function's variables.
    JSValue evalDirect(JSValue source);
    FastNative functionCallNative = nullptr;  ///< `Function.prototype.call`'s (`unwrapCall`)
    FastNative boundCallNative = nullptr;     ///< what every bound function runs
    /// Names of properties that held a fraction where optimized code had only seen whole numbers: a bit for each, by a hash
    /// (two names may share one). Code made later takes no read of such a name for a whole number.
    std::uint64_t fractionNames[64] = {};
    static std::uint32_t nameBit(const void* key) noexcept
    {
        return std::uint32_t((reinterpret_cast<std::uintptr_t>(key) >> 4) * base::kGoldenRatio64 >> 52);
    }
    bool holdsFractions(const void* key) const noexcept { return fractionNames[nameBit(key) >> 6] >> (nameBit(key) & 63) & 1; }
    FastNative functionApplyNative = nullptr;  ///< `Function.prototype.apply`'s (`CodeBlock::CallTargets::viaApply`)
    static constexpr std::uint64_t kMinCellBudget = 16384;
    std::uint64_t cellBudget_ = 8 * kMinCellBudget;  ///< collect cycles when this many cells are alive
    std::uint64_t cellsAfterFull_ = 0;           ///< cells alive after the last whole collection
    /// Values of mapped arguments whose mapping ended (a delete, a define, a freeze): rare, a few at a time.
    struct SavedArg
    {
        JSArray* args;
        std::uint32_t index;
        JSValue value;  ///< counted
    };
    internal::Vec<SavedArg> savedArgs_;
    std::uint32_t evalEnvSerial = 0;             ///< numbers the hidden variables that hold eval objects, so no two share a name
    bool overflowing = false;                    ///< raising a stack overflow right now
    std::string ambient;                         ///< TypeScript declarations the embedder added with `Context::declare`
    std::uint32_t callbackElements = 0;
    std::uint64_t mergedCompare = 0;  ///< the block (`rootUid`) of the comparison that `mergeInScript` sorts by, once there is one
    /// The frames `attachStack` described (the limit, the constructor to leave out, then the uid of the code and the place in it for each) and the text
    /// for them: an error made again in the same place takes that text, joined to its own first line.
    struct StackSeen
    {
        Vec<std::uint64_t> frames;
        JSValue text = JSValue::undefined();
    };
    static constexpr std::size_t kStacksSeen = 64;
    Vec<StackSeen> stacksSeen;  ///< by a hash of the frames: none until there is an error, then `kStacksSeen`
    bool typedLengthKnown(const JSObject* proto) const noexcept
    {
        return typedLengthEpoch == globalEpoch && proto && (proto == typedLengthProto[0] || proto == typedLengthProto[1]);
    }
    /// Whether a typed array with prototype `proto` and no names of its own finds the `length` getter as made; one that
    /// does is kept in `typedLengthProto` when the way there can be watched.
    bool typedLengthSlow(JSObject* proto);
    /// Put a typed array in the list of its buffer.
    void listView(JSObject* buffer, JSTypedArray* view);
    /// `compileLazy`: the last lines that functions compiled later were on, by source, and where each line starts. A
    /// minified source puts thousands of functions on a few lines of megabytes; each looked back to its line's start.
    struct LazyLine
    {
        std::weak_ptr<const std::string_view> source;
        std::uint32_t line = 0;
        std::size_t start = 0;
    };
    LazyLine lazyLines[8];
    /// The functions of large scripts compiled before, for the next one (made by the first large script).
    std::shared_ptr<ecmascript::FunctionTexts> functionTexts;
    /// The texts `new Function` and `eval` were given, and the program made of one that came again, for the
    /// next time: it is not parsed again, and its code stays compiled. One that nothing asked for during two full collections goes
    /// (`shrinkIdleBuffers`).
    struct KeptFunction
    {
        std::size_t hash;
        std::uint64_t sort;  ///< a function: the length of the text up to the body; `kEvalText`, and above it a place of a direct `eval`
        std::uint32_t realmBits;
        std::uint8_t idle;
        CodeBlock* code;  ///< counted; null for a text that came once
        std::string text;
    };
    static constexpr std::size_t kKeptFunctions = 128;
    static constexpr std::uint64_t kEvalText = std::uint64_t(1) << 32;  ///< (above the length of any text that is kept)
    internal::Vec<KeptFunction> keptFunctions;
    std::size_t keptNext = 0;  ///< the one to go when there is no room
    /// The program kept for such a text, or null. Its place in `keptFunctions` goes to `place` for `keepText`: past the end for a
    /// text that is not come before, `kNotKept` for one that is not kept (it is long, or has a template, whose object is one for
    /// each text that is compiled).
    static constexpr std::size_t kNotKept = ~std::size_t(0);
    CodeBlock* keptText(std::string_view text, std::uint64_t sort, std::size_t* place);
    void keepText(std::string_view text, std::uint64_t sort, std::size_t place, CodeBlock* code);
    /// Empty arrays for the code of the functions being compiled, with the memory of those before them (`Compiler::beginCode`).
    struct CodeArrays;
    std::shared_ptr<internal::Vec<CodeArrays>> spareArrays;
    std::uint32_t lazyLineNext = 0;  ///< the entry of `lazyLines` written next
    /// Image bytes that stubs read at their first call (`readImage` with `lazy`) and that the VM keeps; bytes the host
    /// keeps for as long as the VM lives are not here.
    internal::Vec<std::shared_ptr<const void>> imageBytes;
    std::shared_ptr<struct BigModuli> bigModuli;  ///< made at the first remainder that wants it (bigint_fast.cpp)
    internal::Vec<struct ImageStrings*> imageStrings;  ///< of the images read with `lazy`; freed with the VM (`releaseImageStrings`)
    /// The built-in function `Op::JNotBuiltin` names by `which`.
    JSValue builtinFor(std::uint32_t which) const noexcept
    {
        return which == 0 ? promiseWithResolversFn : which == 1 ? functionApplyFn : JSValue::undefined();
    }
    /// The slot header and `Rare` (one block each) that all resolve functions of promises share, and all reject functions
    /// (`SlotsHeader::pad` 1): such a function is one cell, its promise and its flag in its two variables. Freed with the VM.
    void* resolverShared[2] = {nullptr, nullptr};
    /// The same of proxies (`JSProxy`), with an empty dictionary.
    void* proxyShared = nullptr;
    /// The native function being called, set where each native is entered: the resolvers find their cell by it.
    JSFunction* nativeCallee = nullptr;
    /// Prototypes found to have no enumerable name, and the shape they had then (compared, not followed).
    struct ForInProto
    {
        const JSObject* object = nullptr;
        std::uint32_t shape = 0;
    };
    static constexpr std::size_t kForInProtos = 8;
    ForInProto forInProtos[kForInProtos];
    /// The names `for...in` lists for a plain object whose prototypes are plain objects, all in the shape tree: they follow
    /// from the shapes alone, so they are kept by the shape ids of the object and its prototypes (ids are not used twice).
    /// The entry holds a count of each name.
    struct ForInNames
    {
        static constexpr std::size_t kChain = 8;
        std::uint32_t shapes[kChain] = {};
        std::uint32_t depth = 0;
        bool own = false;  ///< the names are all the object's own: no prototype lists one
        internal::Vec<Key> names;
        /// An array of the names (counted), which every `for...in` over such an object reads while arrays are iterated
        /// by index (no program sees it then); undefined until one is made.
        JSValue keys = JSValue::undefined();
    };
    static constexpr std::size_t kForInNames = 128;
    /// The mark of a `for...in` whose names are not all the object's own (`forInMark`): this and the object's shape id, together a
    /// double no program sees. It moves when a prototype loses a name or its own prototype (`protoLosesNames`), and after a few
    /// times there are no such marks any more (0). `chainNames` is a cell that ends then too, for optimized code.
    static constexpr std::uint64_t kChainMark = std::uint64_t(0x4000) << 48;
    std::uint64_t chainMark = kChainMark;
    ValidityCell* chainNames_ = nullptr;
    ValidityCell* chainNames() { return chainNames_ ? chainNames_ : (chainNames_ = allocValidity()); }
    void protoLosesNames() noexcept;
    /// Short joins of two interned strings and the atom they make (`concatStrings`): a name built as `"visit" + name`
    /// each time is found here, not made and then looked up. A pair met once is noted without `joined` (and no count:
    /// a pair noted by mistake only makes a join an atom); met again, the join is made an atom, and the entry holds a
    /// count of all three. A collection empties the entries.
    struct JoinSeen
    {
        StringCell* head = nullptr;
        StringCell* tail = nullptr;
        StringCell* joined = nullptr;
    };
    static constexpr std::size_t kJoinsSeen = 1024;
    /// The last count of one character in a long text (`text.match(/\n/g)`): the beginning of a program is asked about again and
    /// again, each time a little longer. It does not keep `whole`: a collection empties it when nothing else does.
    struct UnitCount
    {
        StringCell* whole = nullptr;
        const Char* chars = nullptr;
        std::size_t length = 0, last = 0;
        std::uint32_t count = 0;
        Char unit = 0;
    };
    UnitCount unitCount;
    std::size_t jsonRoom = 0;  ///< how many characters the next JSON.stringify starts with room for
    /// Where the next call of the built-in JSON.stringify writes its text as UTF-8, a piece at a time, instead of making a
    /// string (`Value::writeJson`); taken, and cleared, as that call starts.
    struct JsonSink
    {
        void (*write)(void* context, const char* data, std::size_t size);
        void* context;
    };
    JsonSink* jsonSink = nullptr;
    /// JSON.stringify's names of a plain object's shape, read off the shape once and kept from call to call in an entry
    /// that `Shape::jsonKeys` points to: each name (counted), its slot, and its text quoted with the colon. `busy` while
    /// objects of the shape are being written, when the entry is not to be replaced.
    struct JsonShapeKeys
    {
        std::uint32_t shape = 0;
        int busy = 0;
        bool clean = false;  ///< the prototype is Object.prototype and no name is `toJSON`
        bool bytewise = false;  ///< `clean`, and no unit of a name is past 255
        internal::Vec<Key> names;
        Vec<std::uint32_t> slots;
        String quoted;  ///< the names one after the other, each in quotes with its colon; eight units of room after them
        Vec<std::uint32_t> ends;  ///< where each ends in `quoted`
        /// A name as bytes, for JSON.stringify's short way (json_fast.inc): a comma, the name in quotes, a colon.
        struct Name
        {
            std::uint8_t start[16];  ///< the first 16 of its bytes
            std::uint32_t length;
            std::int32_t at;     ///< where the value is: so many bytes from the start of the cell, or slot ~at of `slots`
            std::uint32_t from;  ///< where all of them are in `bytes`
        };
        Vec<Name> written;        ///< when `bytewise`
        Vec<std::uint8_t> bytes;  ///< with 16 bytes of room at the end

        static void* operator new(std::size_t n) { return PoolAlloc<char>().allocate(n); }
        static void operator delete(void* p, std::size_t n) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), n); }
    };
    static constexpr std::size_t kJsonShapes = 4096;  ///< the most entries: past them a new shape takes the place of another
    internal::Vec<std::unique_ptr<JsonShapeKeys>> jsonShapes;
    JsonShapeKeys jsonNoKeys[2];  ///< of every root (`{}`), which has no names: the second when it is `clean`
    std::uint32_t jsonShapeTurn = 0;  ///< whose place the next one takes, modulo `kJsonShapes`
    /// JSON.parse's steps from the shape of a plain object to the next: the name added (counted) and the shape after
    /// it, kept from call to call (shape ids are not used twice), four for a shape and the start of a name. An object like one read before
    /// is built with no lookup of a name.
    struct JsonStep
    {
        std::uint32_t from = 0, to = 0;
        std::uint32_t length = 0;  ///< of the name
        bool ascii = false;        ///< the name is
        /// Places in `jsonSteps`, good or not: the step that came after this one the last time, and the one that an object
        /// began with that was the value of the name (or an element of that value).
        std::uint16_t next = 0, child = 0;
        std::uint32_t close = 0;  ///< `from`, when `text` and `mask` are set
        Key key = nullptr;
        std::uint64_t text[2] = {}, mask[2] = {};  ///< the bytes of a short name, a quote and a colon, and which ones count
    };
    static constexpr std::size_t kJsonStepBits = 7, kJsonStepWays = 4;  ///< so many steps in each of 2^bits buckets
    static constexpr std::size_t kJsonSteps = kJsonStepWays << kJsonStepBits;
    /// A text made by JSON.parse, by what the source has at its place: one met again in the same parse (`turn`) is the same
    /// string. Not held: what is being read holds each of them, until a property is given a value a second time (then all are
    /// forgotten).
    struct JsonText
    {
        std::uint64_t first = 0, last = 0;  ///< its first and its last eight bytes in the source (both the whole of a shorter one)
        const void* at = nullptr;
        std::uint32_t length = 0, turn = 0;
        JSValue value;
    };
    static constexpr std::size_t kJsonTexts = 512;  ///< two in each of 256 buckets
    std::uint32_t jsonTurn = 0;
    /// A shape of JSON.parse's steps, and the shape of the same names whose objects have room in place for all of them.
    /// (An id of a shape that is gone is no shape's: the reader looks.)
    struct JsonFinal
    {
        std::uint32_t from = 0, to = 0;
    };
    static constexpr std::size_t kJsonFinals = 128;
    JsonFinal jsonFinals[kJsonFinals];
    std::uint32_t jsonFastSkip = 0, jsonFastWait = 0;  ///< calls of JSON.stringify that go the long way at once (`jsonStringify`)
    Key jsonToJson = nullptr;  ///< "toJSON" (counted), from the first JSON.stringify on
    /// The strings of the numbers converted last (`toStringValue`), by the bits of the number: a program that writes
    /// the same numbers again makes no new string for them. Each entry holds a count of its string, so the table is
    /// small: what it holds stays alive. (Out of the VM, as the table above.)
    struct NumberText
    {
        std::uint64_t bits = 0;
        detail::GCObject* text = nullptr;
    };
    static constexpr std::size_t kNumberTexts = 32;
    NumberText numberTexts[kNumberTexts];
    /// The property names of the numbers from `kIndexKeys` on that named something last (an object used as a map by hashes), as
    /// `numberTexts`: made at the first one.
    static constexpr std::size_t kNumberNames = 1024;
    internal::Vec<NumberText> numberNames;
    NumberText& numberNameOf(JSValue v) noexcept { return numberNames[(v.bits * base::kGoldenRatio64) >> 54]; }
    std::uint32_t smallNumberTexts = 0;  ///< texts made of numbers below `kSmallIndexKeys`
    /// The shapes `JSObject::takeAllFrom` made last in other trees: the ids of the source's shape, of the empty one and of the
    /// result. `takenIds` has a bit for each id in the table.
    struct Taken
    {
        std::uint32_t from = 0, root = 0, to = 0;
    };
    Taken taken[64];
    /// And those `JSObject::mergeFrom` found last (`merged`): the ids of the shape it began with, of the source's and of the result,
    /// and the place of each value of the source.
    struct Merged
    {
        std::uint32_t onto = 0, from = 0, to = 0;
        std::uint8_t places[12];
    };
    std::uint64_t takenIds = 0;
    void forgetTaken() noexcept
    {
        std::fill(std::begin(taken), std::end(taken), Taken{});
        std::fill(std::begin(merged), std::end(merged), Merged{});
        std::fill(std::begin(groupsShapes), std::end(groupsShapes), GroupsShape{});
        takenIds = 0;
    }
    /// The shapes of the `groups` objects of matches: the pattern's number, the shape of an object with no prototype and no property,
    /// and the one with the pattern's names (in `takenIds` as well).
    struct GroupsShape
    {
        std::uint64_t pattern = 0;
        std::uint32_t root = 0, shape = 0;
    } groupsShapes[8];
    /// The shape of a function that nothing was asked of yet, and the one that its `length` and `name` give it (1: and its `prototype`,
    /// an object of shape `root` that its `constructor` makes one of shape `holder`).
    struct FunctionShapes { std::uint32_t from = 0, to = 0, root = 0, holder = 0; } functionShapes[2];
    /// The shapes that `Object.defineProperty` gave last, by the shape before and the key (`defineNew`).
    std::uint32_t defineHits[16] = {};
    /// Set by `SetEvalScope` just before a call that may be a direct `eval`.
    const CodeBlock* evalCode = nullptr;
    std::uint32_t evalIndex = 0;
    std::uint32_t evalFrames = 0;
    /// Room for the boxes a closure with many captures gathers; the interpreter cannot hold a vector across its jumps.
    Vec<Box*> boxScratch;
    Box* closureBoxes[64] = {};  ///< for a call out of optimized code that makes a closure (they are held elsewhere)
    // ---- promises (builtins_promise.cpp) ----
    JobQueue jobs;
    /// Counts the jobs: the target of a WeakRef made or read in the job that runs is held until the job ends.
    std::uint64_t keptEpoch = 1;
    /// Promises rejected while no reaction was on them, each counted: `runJobs` reports those still unhandled to the host
    /// once the queue is empty.
    internal::Vec<JSValue> rejectedUnhandled;
    /// Queue a job; it runs in the current async context.
    void enqueueJob(int kind, JSValue a, JSValue b, JSValue c);
    /// The same, in `context` (a reaction's, kept since its `then` or `await`), and the counts of `a`, `b` and `c` taken.
    void enqueueOwned(JSValue context, int kind, JSValue a, JSValue b, JSValue c);
    /// Run queued jobs, and those they queue, until none are left; how many ran.
    std::size_t runJobs();
    /// `resumeGenerator` without the result object: `*out` is the value (owned), `*done` whether it returned.
    /// `rawResult`, when given, receives the iterator result a `yield*` passes on as it is (owned), and `*out` is then unset.
    JSValue startAsync(JSFunction* f, JSValue thisValue, const JSValue* args, std::uint32_t argc, bool awaited = false);
    /// Runs the jobs at the front of the queue that are fulfilled `await`s (their kind is 4) of functions that have a step,
    /// with no frame left; how many. Another job, or one that needs more than its function's step, stays for `runJobs`.
    std::size_t runAwaits();
    /// The same for the jobs of `then`, `queueMicrotask` and Promise.all (kinds 0, 2, 3 and 8) at the front of the queue.
    std::size_t runThens();
    bool resumeRaw(JSValue generator, int mode, JSValue sent, JSValue* out, bool* done, JSValue* rawResult = nullptr);
    /// The `next` that stands for one that cannot be called (`keptNext`): a cell that is no function. Owned.
    JSValue noNext = JSValue::undefined();
    /// Set while a `throw` is being delivered to a suspended generator.
    bool resumeThrow = false;
    /// The generator (owned) that an async function became when it came to its first `await`, for `startAsync`.
    JSValue becameGenerator = JSValue::undefined();
    /// Whether the last suspension of a generator frame was an `await` rather than a `yield`.
    bool suspendedOnAwait = false;
    /// The frame of an async function that a job resumed with no frame under it, while it runs (`awaitInPlace`).
    Frame* jobFrame = nullptr;
    /// The values of a host call with more than eight arguments (`ArgList`, host.cpp): one buffer per nesting level, kept
    /// between calls, so such a call makes no heap call once warm. Buffers above the level in use go after a collection.
    internal::Vec<std::unique_ptr<internal::Vec<JSValue>>> hostArgs;
    std::uint32_t hostArgDepth = 0;

private:
    friend struct JSObject;
    Shape** shapeTable_ = nullptr;
    std::uint32_t shapeCount_ = 1;  ///< id 0 is "no shape"
    std::uint32_t retiredShapes_ = 0;
    std::uint32_t shapeCommitted_ = 0;
    /// Ids of shapes that are gone, taken oldest first (`freeShapeHead_` is the next): an index is used again only after
    /// every other free one has been, so the ids of an index (`kShapeIndexBits` past it) wear out as late as they can.
    Vec<std::uint32_t> freeShapeIds_;
    std::size_t freeShapeHead_ = 0;
    /// The memory of shapes that are gone, for the next ones: a collection frees those of many classes at once.
    struct ShapeBlocks
    {
        static constexpr std::size_t kMost = std::size_t(1) << 17;
        internal::Vec<void*> free;
        std::size_t least = 0;  ///< the fewest there were since the last collection: as many go at the next
        void* take();
        void give(void* block) noexcept;
        void trim() noexcept;
        ~ShapeBlocks();
    } shapeBlocks_;
    /// Indexes worn out since the last `recycleShapeIds`, and whether enough of them are to recycle at the next `atHost`.
    Vec<std::uint32_t> retiredShapeIndexes_;
    bool shapeRecycleDue_ = false;
    Shape* nullRoot_ = nullptr;
    void* shapeRegionBase_ = nullptr;
    std::size_t shapeRegionBytes_ = 0;
    void destroyShape(Shape* shape) noexcept;

    GcList finalizable_;  ///< `needsFinalizer`
    std::size_t finalizableOld_ = 0;
    GcList viewed_;       ///< the ArrayBuffers with typed arrays in `BufferState::views`
    GcList foreign_;      ///< `holdForeign`
    std::size_t foreignOld_ = 0;
    internal::Vec<detail::GCObject*> remembered_;
    internal::Vec<std::uint64_t> dirtyCodeUids_;
    internal::Vec<std::uint32_t> youngShapes_;
    internal::Vec<std::pair<Shape*, Shape::FirstMade>> settling_;  ///< by first root; few at a time
    Shape::FirstMade* settlingOf(const Shape* base) noexcept;      ///< null: not being settled
    internal::Vec<Shape*> deadRoots_;         ///< of prototypes that a collection found dead: their trees go at its end
    internal::Vec<NativeState*> deadStates_;  ///< of objects found dead: deleted at the end of the collection, as a host's may call back
    void releaseDeadStates() noexcept;
    std::uint16_t markEpoch_ = 0;  ///< the number of the collection (`CodeHead::markedAt`), never 0 in one
    /// Blocks that nothing counts any more (`releaseCode`): a function may still run them, so a collection frees them.
    internal::Vec<CodeBlock*> orphanCode_;
    void freeOrphanCode(bool all) noexcept;
    std::uint16_t nextMarkEpoch() noexcept;
    /// What a collection has cut off (`cutCode`) and not freed: a program that brings its code again and again leaves tens of
    /// thousands of blocks to one collection. Each new block frees a few, the next collection what is left.
    internal::Vec<CodeBlock*> deadCode_;
    static constexpr std::size_t kDeadPerNew = 2;
    void freeDeadCode(std::size_t most) noexcept;
    void cutCode(CodeBlock* code) noexcept;
    void freeCode(CodeBlock* code) noexcept;
    friend void finalize(VM& vm, JSObject* o) noexcept;
    /// Uids of blocks with optimized code no longer in use (`noteRetiredCode`); a block that dies first is not found.
    Vec<std::uint64_t> retiredCode_;
    void releaseRetiredCode() noexcept;
    /// The retired code of blocks with no frame on the stack, while script runs (before a collection).
    void releaseRetiredCodeOffStack() noexcept;
    /// No frame is left and compiled code fills most of its limit: the compiled code of functions not entered over the
    /// last `kColdAge` full collections goes; they run in the interpreter and are compiled again when hot again.
    void dropColdCode() noexcept;
    /// Raise every compiled block's `codeAge` (a full collection), and take outdated optimized code out of use.
    void ageCode() noexcept;
    void dropCopies() noexcept;
    static constexpr std::uint8_t kColdAge = 8;
    std::uint64_t codeDropped_ = 0;  ///< bytes of baseline code `dropColdCode` freed
    /// Compiles under way: retired code is not freed meanwhile.
    std::uint32_t codeWork_ = 0;
    /// A collection saw registers in use past `kStackKeepBytes` (a deep recursion once): `atHost` gives their pages back.
    bool stackTrimDue_ = false;
    /// A full collection found the code region above three quarters of `codeCacheLimit`: `atHost` drops cold code.
    bool codeDropDue_ = false;
    bool copyDropDue_ = false;
    bool lastCollectMinor_ = false;  ///< whether the collection `afterCollect` follows was a minor one
    /// The highest `stackInit` seen at `atHost` since the last trim (a scan at the host lowers `stackInit` itself).
    JSValue* stackPeak_ = nullptr;
    void trimStack() noexcept;

public:
    detail::GCObject** remBump = nullptr;  ///< next free slot in `remembered_` (reached in one instruction by JIT write barrier)
    detail::GCObject** remEnd = nullptr;   ///< end of `remembered_`
    detail::GCObject* loggedCell = nullptr;  ///< scratch slot for `Stubs::logCell`
    bool remOverflow = false;
    bool megaDirty_ = false;
    internal::Vec<struct BaseJob*> baseJobs;  ///< blocks whose baseline code helpers write (`compileTier1`)
    struct CodeWork
    {
        VM& vm;
        ContextImpl::NoCollectScope noCollect;  ///< what is compiled is held by the compiler's own tables
        explicit CodeWork(VM& v) noexcept : vm(v), noCollect(v.ctx) { ++vm.codeWork_; }
        ~CodeWork() { --vm.codeWork_; }
        CodeWork(const CodeWork&) = delete;
        CodeWork& operator=(const CodeWork&) = delete;
    };

private:
    struct Tracer;  ///< collect.cpp
public:
    /// Figures for `Context::stats` (shape ids, the capacity of the collector's and scheduler's tables).
    struct MemoryFigures
    {
        std::uint64_t shapesAlive, shapeIdsUsed, shapeIdsRetired, shapeIdsLimit, codeRetiredBytes, codeDroppedBytes, tableBytes, valueStackBytes;
    };
    MemoryFigures memoryFigures() const noexcept;

private:
    /// The registers in use: [stackBase, liveTop()).
    JSValue* liveTop() const noexcept;
    bool runningJobs_ = false;

public:
    static constexpr std::size_t kValidityChunkBytes = std::size_t(64) << 10;

private:
    /// The registers below this have memory; the rest of the stack is only reserved (Windows counts memory that is
    /// committed against the limit of the system, also when nothing has touched it).
    JSValue* stackCommitted_ = nullptr;
    static constexpr std::size_t kStackSlack = 1024;  ///< registers with memory past what is filled
    static constexpr std::size_t kStackStepBytes = std::size_t(256) << 10;
    void commitStack(JSValue* upTo) noexcept;

public:
    /// A C++ error (no memory, an interrupt) ended the calls from `from` on: their frames go.
    void dropFrames(Frame* from) noexcept;

private:
    void* stackRegionBase_ = nullptr;
    std::size_t stackRegionBytes_ = 0;
    Vec<CodeBlock**> codeRoots_;
    CodeTable codeByUid_;
    std::uint64_t nextCodeUid_ = 1;

public:
    /// A program's code block, which the VM lets go of when it ends if the program has not.
    void addCodeRoot(CodeBlock** slot);
    void removeCodeRoot(CodeBlock** slot) noexcept;

private:
    Vec<void*> validityChunks_;
    ValidityCell* validityFree_ = nullptr;
    ValidityCell *validityNext_ = nullptr, *validityEnd_ = nullptr;  ///< of the last chunk, those not used yet
    ValidityCell* allocValidity();
    void freeValidity(ValidityCell* cell) noexcept;
    void releaseShapeId(std::uint32_t id) noexcept;

    friend struct Shape;

public:
    // ---- the async context (cold: kept after the fields the interpreter and the JIT reach) ----
    /// The host's value that follows the program through its promise jobs (`Context::setAsyncContext`), owned: a job
    /// runs with the value that was current when it was queued, or when the `then` or `await` it continues was made.
    JSValue asyncContext = JSValue::undefined();
    /// Set once a host first sets a value: until then no job carries one and none is switched (no cost). From then
    /// on `jobContexts` holds each queued job's value (owned), in the order of `jobs`.
    bool asyncContextUsed = false;
    /// The arrays whose text is being made (`bi::JoinOf`), the last first.
    const void* joining = nullptr;
    Fifo<JSValue> jobContexts;
    bool resetContextAfterJobs = false;
    void setAsyncContext(JSValue owned);

    // ---- the large tables, last: a field behind them is too far for one instruction ----
    SplitHit splitHits[kSplitHits];
    TrapPlace trapPlaces[64];
    InstanceEntry instanceCache[kInstanceEntries];
    PlainIndexRead plainIndexReads[kPlainIndexReads];
    TrapSet trapSets[32];
    ShapeKeys shapeKeys[64];
    /// The accessors `accessorOf` found last, by shape and key: forgotten at each collection, which would keep the prototypes.
    AccessorEntry accessors[256];
    /// How plain objects of the shapes met last become primitive values (`textPlanOf`), by shape: forgotten with `accessors`.
    TextPlan textPlans[32];
    OwnName ownNames[256] = {};
    PlainIndexPut plainIndexPuts[64];
    /// The parts in local time of the Date time value whose bits are `time`, once two of them were asked for one after the other, for
    /// compiled code (`GraphEmit::dateQuick`): in this `datecalc::zoneEpoch`, and `uses` times more.
    struct DateParts
    {
        std::uint64_t time = ~std::uint64_t{0}, asked = ~std::uint64_t{0};
        std::uint32_t epoch = 0, uses = 0;
        std::int32_t at[8] = {};
        std::uint64_t unused = 0;  ///< (64 bytes)
        static std::size_t indexOf(std::uint64_t time) noexcept { return std::size_t(time * kMix >> 61); }
        static constexpr std::uint64_t kMix = base::kGoldenRatio64;
    } dateParts[8];  ///< by `indexOf`
    std::shared_ptr<void> comparison;  ///< what the comparison of code `comparisonUid` does (`sortByParts`)
    std::uint64_t comparisonUid = 0;
    std::uint64_t withoutLength = 0;  ///< the shapes of two objects, one the prototype of the other, that have no `length` (`scriptVmJitLength`)
    /// By the low bits of its shape, the first eight bytes of the header (shape, class, flags) of an object that limits no answer
    /// of a `get` or `set` trap as the target of a proxy: what compiled code that called one looks at (`trapStub`).
    std::uint64_t openTargets[256] = {};
    Key smallIndexKeys[kSmallIndexKeys] = {};
    /// `makeString`'s strings of one character below 256 (and, last, the empty one), each counted; undefined until made.
    JSValue smallStrings[257];
    ForInNames forInNames[kForInNames];
    JoinSeen joinsSeen[kJoinsSeen];
    JsonStep jsonSteps[kJsonSteps];
    JsonText jsonTexts[kJsonTexts];
    Merged merged[64];
};

/// A frame register written by the runtime.
inline void setRegister(VM&, JSValue& slot, JSValue value) noexcept { slot = value; }
inline void copyRegister(VM&, JSValue& slot, JSValue value) noexcept { slot = value; }
inline void clearRegister(VM&, JSValue& slot) noexcept { slot = JSValue::undefined(); }

/// The language registration of JavaScript on this core.
const LanguageInfo& javascriptLanguage() noexcept;

/// The VM a cell of the new family belongs to.
inline VM& vmOf(const void* cell) noexcept
{
    return *static_cast<ContextImpl*>(TraceHeap::contextOf(cell))->vmPointer();
}

/// The bytes a cell of the new family occupies, as it was allocated.
std::size_t cellBytesOf(const detail::GCObject* cell) noexcept;
/// Free what a dead cell owns outside the traced heap, and forget what names it.
void finalize(VM& vm, JSObject* o) noexcept;
/// Bytes the cell and its out-of-line storage hold.
std::size_t heapSizeOf(const detail::GCObject* cell) noexcept;
extern "C" SCRIPT_JIT_ABI void scriptVmRememberGrow(VM* vm, detail::GCObject* cell) noexcept;

}  // namespace vm
}  // namespace internal
}  // namespace script
