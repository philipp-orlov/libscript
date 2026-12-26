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
struct Frame;


/// One eight-byte cell of validity: a cache or a piece of code that depends on a prototype chain holds a count of one
/// and reads `valid` before trusting what it learned. Made by `VM::validityOf`; cleared by `VM::invalidateChain`.
struct ValidityCell
{
    alignas(8) std::uint32_t refs;
    std::uint32_t valid;
    std::uint32_t holes = 0;  ///< of a prototype chain (`VM::plainHoles`): 1 no element can be met on it, 2 perhaps one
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

/// An entry of the megamorphic read cache (`VM::megaRead`): objects of shape `shape` read `key` from slot `index` of
/// themselves, or (`holder`) of a prototype while `validity` holds. Holds a count of `key` and of `validity`.
struct MegaEntry
{
    std::uint32_t shape;
    std::uint32_t index;
    Key key;
    JSObject* holder;
    ValidityCell* validity;
    ValidityCell* absent;  ///< a dictionary receiver's (`Dictionary::absent`): it has not gained a key since
    std::uint64_t spare[3];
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

/// A call into script from the runtime: the interpreter installs it; accessors and native callbacks go through it.
/// Returns an owned value, or the exception sentinel with `VM::exception` set.
using CallHook = JSValue (*)(struct VM&, JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc,
                             void* user);

/// A function written in C++, called without making an argument vector. Returns an owned value or the exception sentinel.
using FastNative = JSValue (*)(struct VM&, JSValue thisValue, const JSValue* args, std::uint32_t argc, void* data);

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
    Key errorStack = nullptr;  ///< a private name: the stack trace an error was made with (`Error.prototype.stack` reads it)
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
    static constexpr std::uint8_t kArgsBorrowed = 1, kOwned = 2;
    CodeBlock* code;
    JSFunction* fn;
    const struct Ins* pc;       ///< where to go on in this frame: set when it calls out
    JSValue* R;
    std::uint16_t retDst;       ///< the caller's register that receives the result
    /// Optimized code of a function that changes nothing it did not make (see `BorrowInfo`): `kArgsBorrowed`, its caller
    /// passed arguments it holds without a count; `kOwned`, those it held so have been counted since.
    std::uint8_t borrow;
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
        for (Entry& e : slots_)
            if (e.uid != 0 && e.uid != kGone)
                f(e.uid, e.code);
    }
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
        if (past == limit_) [[unlikely]]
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
    RealmState() noexcept
    {
        for (JSValue& v : scriptCallbacks)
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
    std::unique_ptr<std::uint8_t[]> globalWatch;
    Intrinsics protos;
    /// The `let`, `const` and `class` bindings of the top level of scripts. They are no properties of the global object to
    /// the program: each is a property of that object under a private symbol, which no reflection sees, so that the caches
    /// and the compiled code of a global variable serve it as they are. Before its declaration has run the property is
    /// marked an accessor, and a read or a store throws. Here: the name of each one declared, and its symbol.
    std::unordered_map<Key, Key> lexicalKeys;
    /// The script side of each host class (`Class<T>`): its constructor (or the object of a static class) and its prototype,
    /// each holding a count. Keyed by the class record.
    struct HostBinding
    {
        JSObject* first = nullptr;
        JSObject* second = nullptr;
        std::size_t installed = 0;  ///< how many of the class's members this realm has
    };
    std::unordered_map<const void*, HostBinding> hostBindings;
    /// The `prototype` of each built-in constructor made by `bi::constructor`, in the order made, which is the same in
    /// every realm: `VM::protoInRealmOf` finds by its place what an object is in another realm. Each counted.
    Vec<JSObject*> ctorProtos;
    /// The original `Array.prototype[Symbol.iterator]` and `%ArrayIteratorPrototype%.next`: while they are in place an
    /// array is iterated by index. Not counted (the prototypes hold them).
    JSValue origArrayValues = JSValue::undefined();
    JSValue origIteratorNext = JSValue::undefined();  ///< the `next` of array iterators, as made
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
    } pristineGenerators[32];  // (each at the low bits of its shape's id)
    /// `%AsyncGeneratorPrototype%.next` and `%AsyncIteratorPrototype%[Symbol.asyncIterator]` as made, and where
    /// `globalEpoch` was when both were found so.
    JSValue origAsyncGenNext = JSValue::undefined();
    JSValue origAsyncIteratorSelf = JSValue::undefined();
    std::uint32_t asyncGeneratorEpoch = ~0u;
    /// Where `globalEpoch` was when `Array.prototype[Symbol.iterator]` and `%ArrayIteratorPrototype%.next` were found as
    /// made (`arrayIterationIntact`), both watched.
    std::uint32_t arrayIterationEpoch = ~0u;
    /// Where `globalEpoch` was when `Object.prototype` was found with no `then`, and plain objects' shapes over it found
    /// with none of their own since (`bi::noThen`): such an object is no thenable while it stands.
    std::uint32_t noThenEpoch = ~0u;
    std::uint32_t noThenShapes[16] = {};  // (each at the low bits of its id)
    /// The `next` of each family of built-in iterators (array, string, map, set, regexp) as installed, indexed by `IteratorFamily`.
    JSValue origNativeNext[8] = {};
    /// The RegExp constructor and `RegExp.prototype.exec` as made, and the slots a plain RegExp counts on staying as they are.
    JSValue regexpCtor = JSValue::undefined();
    JSValue regexpExec = JSValue::undefined();
    JSValue promiseCtor = JSValue::undefined();  ///< the Promise constructor as made
    JSValue arrayConstructor = JSValue::undefined();    ///< the Array constructor as made
    /// What `RegExp.$1`, `RegExp.lastMatch` and the like read: the last successful match of a RegExp made by the constructor.
    JSValue legacyInput = JSValue::undefined();  ///< counted
    std::int32_t legacyBounds[20] = {};
    std::uint8_t legacyGroups = 0;
    bool legacyInvalid = false;                  ///< a subclass instance matched since: the accessors throw
    JSValue typedCtors[16] = {};                 ///< the typed array constructors as made, by ElemKind
    /// The array methods that call back, written in JavaScript (builtins_array.cpp): made at the first use, undefined
    /// before. `callbackElements`: the elements the native loops of those methods have done, up to where the
    /// JavaScript loops take over.
    JSValue scriptCallbacks[12];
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
    std::vector<RegExpSlot> regexpSlots;
    /// Where `globalEpoch` was when all of them were found as they were made, and watched; nothing has changed while it stands
    /// there.
    std::uint32_t regexpEpoch = ~0u;
    /// `[Symbol.iterator]` of Set's and Map's prototypes as made, and where `globalEpoch` was when they were found so.
    JSValue tableIterators[2] = {JSValue::undefined(), JSValue::undefined()};
    std::uint32_t tableEpoch[2] = {~0u, ~0u};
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
    /// other fields keep their places.
    std::vector<RegExpLiteral> regexpLiterals = std::vector<RegExpLiteral>(512);
    std::uint32_t arrayRootShape = 0;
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
    /// `VM::holeValidity`: the cell of Array.prototype and Object.prototype with no element, and whether that holds.
    ValidityCell* holeCell_ = nullptr;
    ValidityCell* noProtoCell_ = nullptr;
    bool holePlain_ = false;
};

struct VM : EngineRuntime, RealmState
{
    explicit VM(ContextImpl& context);
    ~VM() override;
    VM(const VM&) = delete;
    VM& operator=(const VM&) = delete;

    ContextImpl& ctx;

    void releaseRoots() noexcept override;
    void afterCollect() noexcept override;
    /// Containers of the collector and the scheduler that a burst made large, back to twice what they hold (L7).
    void shrinkIdleBuffers() noexcept;
    void collectCycles(bool minor) noexcept override;
    void rootsBegin() noexcept override;
    bool freeHeldBack() noexcept override;
    void trimAfterBurst() noexcept override;
    void rootsEnd() noexcept override;
    std::uint64_t ownedBytes() const noexcept override { return ownedBytes_; }
    std::uint64_t ownedBytes_ = 0;
    std::string captureStack() const override;
    /// At most `limit` frames, innermost first. With `skipTo`, the frames above the innermost call of that function and
    /// the call itself are left out (none are shown when it is not on the stack).
    std::string captureStack(std::size_t limit, const JSFunction* skipTo) const;
    /// The same, added to `out` (whose room is kept from one error to the next).
    void appendStack(std::string& out, std::size_t limit, const JSFunction* skipTo) const;
    /// `Error.stackTraceLimit` as the program set it: frames an error's stack shows (0 when it is not a number).
    std::size_t stackTraceLimit();

    // ---- cells ----
    /// The cells of the new family; separate from the context's heap, which holds the old family and the strings. Every
    /// cell is at most `kMaxSmall` bytes, so `ownerOf` finds this VM from any cell.
    mem::LocalHeap heap;

    /// A zeroed header and room after it; `rc` is 1. `bytes` includes the header and is at most `kMaxSmall`. Throws
    /// `Error(OutOfMemory)` before taking anything when the context's limit would be passed.
    /// Inline, as most callers know the size: its class in the heap is then a constant.
    BASE_ALWAYS_INLINE void* allocCell(std::size_t bytes, Kind kind, ObjClass cls, std::uint8_t aux = 0)
    {
        // Nothing is due (each test of `allocCellSlow` would do nothing) and the heap's current block has a slot: the cell
        // and its counters only. (A zero-count table that is full has set the cell budget to 0, `noteZct`.)
        if (mem::LocalHeap::kCanPopInline && bytes - 1 < mem::LocalHeap::kMaxSmall && liveCells < cellBudget_ &&
            ctx.heapBytes < ctx.nextGcBytes && ctx.liveObjects + ctx.liveStrings < ctx.nextGcCells && !ctx.heldBackDue &&
            !ctx.options.memoryLimit && deferredFree_.empty() && !(young && youngTop_ == youngEnd_)) [[likely]] {
            auto* const block = *heap.currentBlockOf(bytes);
            void* memory = block->free;
            if (memory)
                block->free = block->free->next;
            else if (block->bump != block->end) {
                memory = block->bump;
                block->bump += block->slotBytes;
            }
            if (memory) [[likely]] {
                ++block->live;
                auto* h = static_cast<CellHeader*>(memory);
                *h = CellHeader{kNoShape, std::uint8_t(cls), cellflags::kYoung, aux, std::uint8_t(0x80 | std::uint8_t(kind)), 1, 0};
                ctx.heapBytes += bytes;
                ownedBytes_ += bytes;
                ctx.totalAllocated += bytes;
                ++ctx.liveObjects;
                ++liveCells;
                SCRIPT_VM_CENSUS(OldCells);
                return memory;
            }
        }
        return allocCellSlow(bytes, kind, cls, aux);
    }
    /// The same when a scan, a collection or a limit may be due, or the heap needs another block.
    [[gnu::noinline]] void* allocCellSlow(std::size_t bytes, Kind kind, ObjClass cls, std::uint8_t aux);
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
    /// Called by `detail::destroyUnreferenced` when a count reached zero.
    void destroy(CellPtr cell) noexcept;
    /// `Options::Memory::Deferred`: frames hold their values without counts. A count that reaches zero puts the cell in
    /// the zero-count table, and `scanZct` frees what in it no frame holds.
    bool deferred = false;
    /// Free every cell of the zero-count table that no frame holds.
    void scanZct() noexcept;
    /// The same when no frame is left: the registers are nobody's, and are filled again as they are used again.
    void scanAtHost() noexcept
    {
        // (First of all: with no frame left a free is done at once, and what is above the top may name what it frees.)
        if (stackInit > stackTop)
            stackInit = stackTop;
        if (shadowLen_)
            dropShadow();
        if (!zctCount() && youngTop_ == youngBase_)
            return;
        if (runningJobs_ && zctCount() < zctLimit_) {  // (the table at the end of the jobs)
            // Between jobs: the young cells only, so that what no frame holds is freed at once again.
            if (youngTop_ != youngBase_)
                collectYoungAtHost();
            return;
        }
        scanZct();
    }
    /// Back at the host with no frame left: what no frame can be in any more goes (`scanAtHost`, retired optimized code).
    void atHost() noexcept
    {
        if (stackInit > stackPeak_) [[unlikely]]
            stackPeak_ = stackInit;
        if (deferred)
            scanAtHost();
        if (!retiredCode_.empty() || stackTrimDue_ || codeDropDue_ || shapeRecycleDue_ || copyDropDue_) [[unlikely]]
            dueAtHost();
    }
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
    /// A block whose optimized code was replaced or taken out of use: the old code is freed at the next `atHost`.
    void noteRetiredCode(CodeBlock* code) noexcept;
    /// Bytes of optimized code taken out of use and not yet freed.
    std::size_t retiredCodeBytes() const noexcept;
    /// The `gc` word of a cell in the zero-count table. A collection never runs with cells in the table.
    static constexpr std::uint32_t kInZct = 1;
    /// What a deferred frame does with a count that reached zero: the cell into the table (the interpreter's way, in line).
    [[gnu::always_inline]] void zeroCount(detail::GCObject* cell) noexcept
    {
        if (isVmCell(cell)) [[likely]] {
            CellHeader* h = headerOf(cell);
            if (h->gc == 0 && zctTop_ < zctEnd_) [[likely]] {
                *zctTop_++ = cell;
                h->gc = kInZct;
                return;
            }
            if (youngHeader(h))  // a young cell waits for the scan, in its list
                return;
        } else if (!cell->pinned && !cell->inZct && cell->gcBytes < kLargeCell && zctOld_.hasRoom() &&
                   zctCount() < zctLimit_) {
            zctOld_.pushInRoom(cell);  // within its capacity: nothing to allocate
            cell->inZct = 1;
            return;
        }
        // On its way into a register, whose frame may not be there yet: into the table in any case, not freed.
        parking_ = true;
        detail::destroyUnreferenced(cell);
        parking_ = false;
    }
    /// Whether a new old-family cell may start in the zero-count table, held by a deferred frame only (`holdOld`).
    bool canHoldOld() const noexcept { return deferred && !immediate_ && zctOld_.hasRoom() && zctCount() < zctLimit_; }
    void holdOld(detail::GCObject* cell) noexcept { zctOld_.pushInRoom(cell); }
    /// `release` of a value a deferred frame let go of.
    [[gnu::always_inline]] void releaseDeferred(JSValue v) noexcept
    {
        if (v.isCell() && --detail::cellCount(v.asCell()) == 0)
            zeroCount(v.asCell());
    }
    /// An old-family cell (a string, symbol or bigint) whose count reached zero: true when it waits in the table.
    bool deferOld(detail::GCObject* cell) noexcept;
    /// How many cells of the new family are alive.
    std::uint64_t liveCells = 0;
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
    /// The table of shapes by id; it never moves, so compiled code can name it.
    Shape* const* shapeTable() const noexcept { return shapeTable_; }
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
        const RootHit& hit = rootHits_[((reinterpret_cast<std::uintptr_t>(proto) >> 4) * 31 + aux) & 31];
        if (proto && hit.proto == proto && hit.aux == aux && shapeTable_[hit.id & kShapeIndexMask] == hit.shape &&
            hit.shape->id == hit.id && hit.shape->proto == proto && !(hit.shape->flags & Shape::kOwnRoot)) [[likely]]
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
    /// Dictionary shapes inline caches were let hold: their ids are reused only after every cache forgets them, so there is a budget.
    std::uint32_t cachedDictionaries = 0;
    std::uint32_t shapesAlive() const noexcept
    {
        return shapeCount_ - std::uint32_t(freeShapeIds_.size() - freeShapeHead_) - retiredShapes_ - 1;
    }
    /// Free the shapes of a prototype that is gone and of everything inherited from it. Their ids stay taken: native code and
    /// inline caches may still name one, and must never meet another shape under it.
    void retireShapeTree(Shape* root) noexcept;

    // ---- objects (object.cpp) ----
    /// A plain object with `aux` inline slots, with the shapes of `root`.
    JSObject* newObject(Shape* root, std::uint8_t aux = 3);
    JSObject* newObject(JSObject* proto, std::uint8_t aux = 3);
    JSArray* newArray(JSObject* proto, std::uint32_t length = 0, std::uint32_t capacity = 0);
    /// An array a program makes with nothing in it (`[]`, `new Array(n)`) at instruction `index` of `code` (null: not
    /// known). When `arrayKinds`: one of int32s to start with, unless arrays made at that place turned into doubles or
    /// values before (`noteKindChange`); then it is one of those from the start.
    JSArray* newFreshArray(CodeBlock* code, std::uint32_t index, std::uint32_t length = 0);
    /// Array `a` changed its kind (`elemprof::kArray`: to values, `kNumArray`: to doubles) by what a program stored: the
    /// place that made it (`JSArray::site`) makes its arrays that way from now on.
    void noteKindChange(const JSArray* a, std::uint8_t to) noexcept;
    /// The number of instruction `index` of `code` as a place that makes arrays (`JSArray::site`), given at first use;
    /// 0 when there are too many.
    std::uint32_t arraySiteOf(CodeBlock* code, std::uint32_t index);
    struct ArraySite
    {
        std::uint64_t uid = 0;  ///< of the code; 0: not in use
        std::uint32_t index = 0;
    };
    static constexpr std::size_t kMaxArraySites = 1u << 16;
    Vec<ArraySite> arraySites_ = Vec<ArraySite>(1);  ///< [0] is no place
    Vec<std::uint32_t> arraySitesFree_;
    Box* newBox(JSValue ownedValue);
    /// An ArrayBuffer of `bytes` zeros; owned, or null with a RangeError pending when it cannot be had.
    /// A zeroed buffer of `bytes`; a resizable one has room for `maxBytes`. Null with an exception pending.
    JSObject* newArrayBuffer(std::size_t bytes, std::size_t maxBytes = 0, bool resizable = false);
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
    /// A stub of an image: a `CodeHead` and no more (`CodeBlock::kSmall`), not in the list of blocks by number. It has one
    /// function at most; `fullCode` puts a whole block in its place before a second one or the first call.
    CodeBlock* newCodeStub();
    /// The whole block for `code`: itself, or for a `kSmall` stub a new block with what the stub had, which takes the stub's
    /// place in its parent's `children` and in its one function. The stub is gone: no other pointer to it may be kept.
    CodeBlock* fullCode(CodeBlock* code);
    /// The live code block with this `uid`, or null.
    CodeBlock* codeByUid(std::uint64_t uid) const noexcept
    {
        return codeByUid_.find(uid);
    }
    void releaseCode(CodeBlock* code) noexcept;
    JSFunction* newNativeFunction(JSObject* proto, FastNative fn, void* data, Key name, std::uint32_t length);

    // ---- validity (validity.cpp) ----
    /// The cell that says whether the chain from `proto` upwards is as it was. No count is added for the caller.
    ValidityCell* validityOf(JSObject* proto);
    /// A valid cell while a store into a hole of a plain array (the usual prototype chain, no properties of its own)
    /// cannot be intercepted: neither `Array.prototype` nor `Object.prototype` has a property named by an index. Null when
    /// one has. `Array.prototype`'s own elements do not move the cell: the caller also checks that its length is 0.
    ValidityCell* holeStoreCell();
    /// The cell of objects without a prototype, which is valid as long as the VM lives (what such an object lacks is
    /// `undefined` whatever changes elsewhere).
    ValidityCell* noProtoCell() { return noProtoCell_ ? noProtoCell_ : (noProtoCell_ = allocValidity()); }
    /// The record of element site `index` of `code` (`CodeBlock::holeRecs`), made on first need.
    HoleRec* holeRecAt(CodeBlock* code, std::uint32_t index);
    /// After `plainHoles(a)` held at element site `index` of `code`: the site's record names `a`'s shape and its cell.
    void noteHoleShape(CodeBlock* code, std::uint32_t index, JSArray* a);
    /// `holeStoreCell` and an `Array.prototype` with no elements: whether a hole store into a plain array is plain now.
    bool plainHoleStores();
    /// Whether a hole of `a`, or an index past its end, is met by nothing: no index among its own names, no element and no
    /// proxy above it.
    bool plainHoles(JSArray* a);
    void retainValidity(ValidityCell* cell) noexcept { ++cell->refs; }
    /// The megamorphic read cache: one table for every read site, by shape and key, that compiled code probes when the
    /// shapes it was made for do not match (`megaSlot` places an entry). Filled by the runtime after a read it could cache.
    static constexpr unsigned kMegaBits = 11;
    MegaEntry* megaRead = nullptr;
    /// The same, made if there is none yet. Null when there is no memory for it.
    MegaEntry* megaTable() noexcept
    {
        if (!megaRead)
            megaRead = static_cast<MegaEntry*>(std::calloc(std::size_t(1) << kMegaBits, sizeof(MegaEntry)));
        return megaRead;
    }
    /// `MegaEntry::index` of a key that no object of the shape has, nor its prototypes (`holder` is the first of them, or
    /// `Object.prototype` when there are none).
    static constexpr std::uint32_t kMegaAbsent = 0xFFFFFFFFu;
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
    /// Give an error object its `stack`: its name and message, then the calls that lead here.
    void attachStack(JSObject* error);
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
    /// Whether an array a program makes empty (`[]`, `new Array(n)`) starts as one of int32s (`JSArray`).
    bool arrayKinds = true;
    /// How many levels deep a function that calls itself by name runs those calls in place, from when it turns hot
    /// (`selfInline`); 0 for not at all; only with the optimizing compiler on.
    std::uint8_t selfInlining = 0;
    /// Whether a function turning hot takes the code of the functions its calls reached into its own block (`mergeInline`).
    bool mergeInlining = false;
    bool copiesMade = false;  ///< `mergeInline` has made a copy of a block (`dropCopies`)
    /// Whether the SSA tier takes a `typeof` that has met numbers only for "number", with one check of its operand.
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
        if (upTo > stackFillLimit) [[unlikely]]
            commitStack(upTo);
        const std::uint64_t undefined = JSValue::undefined().bits;
#if defined(__GNUC__)
        // (Four at a time: the registers of a frame that a job makes are filled anew for each job, `scanAtHost`.)
        typedef std::uint64_t Four __attribute__((vector_size(32), aligned(8), may_alias));
        for (const Four four = {undefined, undefined, undefined, undefined}; upTo - p >= 4; p += 4)
            *reinterpret_cast<volatile Four*>(p) = four;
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
    };
    RepeatedCall prepareCall(JSValue callee, JSValue thisValue);
    /// One call of what `prepareCall` set up, from the same native frame.
    JSValue callRepeated(const RepeatedCall& rc, const JSValue* args, std::uint32_t argc);
    JSValue callInternal(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc, bool construct,
                         JSValue target = JSValue::undefined());
    /// `new callee(...args)`.
    /// `new callee(...args)`; `target` is the new.target when it is not the callee (Reflect.construct).
    JSValue construct(JSValue callee, const JSValue* args, std::uint32_t argc, JSValue target = JSValue::undefined());
    /// Set while a native function runs as a constructor: the function itself; otherwise undefined. A native that
    /// constructs is handed a fresh `this` made from the function's `prototype`.
    JSValue newTarget = JSValue::undefined();
    /// Counts the changes to the global object that can move or remove a property it already has (a delete, new attributes);
    /// compiled code that reads a global from a fixed place checks it.
    std::uint32_t globalEpoch = 0;
    /// Moves it: optimized code that relies on it (`epochCodes`) is made to leave where it next would.
    void epochMoved() noexcept;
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
        if (o == global && globalWatch) [[unlikely]]
            globalWritten(slot);
        else if (reinterpret_cast<const CellHeader*>(o)->flags & cellflags::kIsProto) [[unlikely]]
            protoWritten(o, slot);
    }
    void protoWritten(const JSObject* o, const JSValue* slot) noexcept;
    /// The same for a captured variable's box.
    void boxWritten(Box* box) noexcept;
    /// Another function, `f`, has the code `code`.
    void functionMade(CodeBlock* code, JSFunction* f) noexcept;
    /// Optimized code may take the method found on `holder`, through the prototypes from `first` on, for a constant: any
    /// change of those moves `globalEpoch` from now on. False when they have changed too often.
    bool watchMethod(JSObject* first, JSObject* holder);
    /// Moves an object to shapes no inline cache has seen, so that every write of it goes through the runtime.
    bool ownTree(JSObject* o);
    void watchedChanged(Rare& r) noexcept;
    void globalWritten(const JSValue* slot) noexcept;
    /// Optimized code may take the value of the global object's slot `index` for a constant: watched from now on.
    bool watchGlobal(std::uint32_t index) noexcept;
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
    InstanceEntry instanceCache[kInstanceEntries];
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
    PlainIndexRead plainIndexReads[kPlainIndexReads];
    /// The names of the proxy traps, each interned when first asked for, by the address of its literal (`trapOf`).
    struct TrapKey
    {
        const char* name = nullptr;
        Key key = nullptr;
    };
    TrapKey trapKeys[16];
    /// By the low bits of the handler's shape. A set is made over when a shape with the same bits needs it: proxies point to
    /// it, and look at its shape.
    TrapSet trapSets[32];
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
    Key smallIndexKeys[kSmallIndexKeys] = {};
    /// The same for the integers below `kIndexKeys` (an object used as a map by ids): 1024 to a chunk, each chunk made when
    /// first asked for. Bounded: at most `kIndexKeys` names stay for the life of the VM.
    static constexpr std::size_t kIndexKeys = 65536;
    Key* indexKeyChunks[kIndexKeys / kSmallIndexKeys] = {};
    /// Install a prototype into one of `protos`'s fields, counting it and letting go of the one it replaces.
    void setIntrinsic(JSObject** slot, JSObject* object) noexcept;
    /// For a code block, the `GetElem` and the `PutElem` of each member that one expression reads and then stores
    /// (`o[k] += v`): the store takes the property key that the read made of an object (`keepKeyOnce`). Kept here, not in
    /// the block, which stays small; not kept in an image.
    std::unordered_map<const CodeBlock*, std::vector<std::pair<std::uint32_t, std::uint32_t>>> keyPairs;
    /// The property keys that reads of `keyPairs` made of objects, each for the store of its pair.
    struct KeyOnce
    {
        const void* frame;
        std::uint32_t get;
        JSValue from;  ///< the object that was the key (not counted: only compared)
        Key key;
    };
    std::vector<KeyOnce> keyOnce;
    /// The key of the lexical binding `name`, if a script has declared one; else null.
    Key lexicalKeyOf(Key name) const noexcept
    {
        if (lexicalKeys.empty()) [[likely]]
            return nullptr;
        const auto it = lexicalKeys.find(name);
        return it == lexicalKeys.end() ? nullptr : it->second;
    }
    /// The same, made when it is not there (owned by the table).
    Key lexicalKeyFor(Key name);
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
    /// `a` dies: what was kept for it is let go of (`deferred`: through the zero-count table).
    void dropSavedArguments(JSArray* a, bool deferred) noexcept;
    /// What `Symbol.for` made, found by description: open addressing over a power-of-two table, null for a free slot. Each
    /// holds a count; after a collection the ones nothing else holds go (`sweepSymbolRegistry`): nobody can tell.
    Vec<Key> symbolRegistry;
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
    std::vector<SavedArg> savedArgs_;
    std::uint32_t evalEnvSerial = 0;             ///< numbers the hidden variables that hold eval objects, so no two share a name
    bool overflowing = false;                    ///< raising a stack overflow right now
    std::string ambient;                         ///< TypeScript declarations the embedder added with `Context::declare`
    /// `makeString`'s strings of one character below 256 (and, last, the empty one), each counted; undefined until made.
    JSValue smallStrings[257];
    std::uint32_t callbackElements = 0;
    /// The frames `attachStack` described last (the limit, then the uid of the code and the place in it for each) and
    /// the text for them: an error made again in the same place takes that text, joined to its own first line.
    Vec<std::uint64_t> stackSeen;
    JSValue stackSeenText = JSValue::undefined();
    /// Short strings a match cut out of a text twice running (`bi::partOf`), each where a hash of its units puts it,
    /// so that the same text cut again is the same cell: no cell made, and one text held once. `recentTags` has the
    /// hash of the last part that came to each place, kept or not: a part is kept when it comes a second time, so
    /// parts that are all different (ids) cost a compare and make no traffic here. Each kept string holds a count; let
    /// go of with the roots.
    static constexpr std::size_t kRecentParts = 1024;
    JSValue recentParts[kRecentParts];
    std::uint32_t recentTags[kRecentParts] = {};
    bool typedLengthKnown(const JSObject* proto) const noexcept
    {
        return typedLengthEpoch == globalEpoch && proto && (proto == typedLengthProto[0] || proto == typedLengthProto[1]);
    }
    /// Whether a typed array with prototype `proto` and no names of its own finds the `length` getter as made; one that
    /// does is kept in `typedLengthProto` when the way there can be watched.
    bool typedLengthSlow(JSObject* proto);
    /// The typed arrays made on a buffer most lately, not yet in their buffers' lists (`BufferState::views`): a ring,
    /// where a place is null once its view died. A view that dies before the ring comes round to its place leaves by
    /// clearing the place, and its buffer's list never knew of it; one still alive then goes to its buffer's list
    /// (`settleView`). (Cells die some time after their last use, when the table of uncounted cells is scanned: the ring
    /// is long enough for the views made in between.) A buffer that is resized or detached looks here as well as in
    /// its list (`BufferState::refreshViews`).
    static constexpr std::uint32_t kFreshViews = 1024;
    JSTypedArray* freshViews[kFreshViews] = {};
    std::uint32_t freshViewNext = 0;  ///< the place the next view takes
    std::uint32_t freshViewLive = 0;  ///< how many places hold a view
    void settleView(std::uint32_t place);
    /// `compileLazy`: the last lines that functions compiled later were on, by source, and where each line starts. A
    /// minified source puts thousands of functions on a few lines of megabytes; each looked back to its line's start.
    struct LazyLine
    {
        std::weak_ptr<const std::string_view> source;
        std::uint32_t line = 0;
        std::size_t start = 0;
    };
    LazyLine lazyLines[8];
    std::uint32_t lazyLineNext = 0;  ///< the entry of `lazyLines` written next
    /// Image bytes that stubs read at their first call (`readImage` with `lazy`) and that the VM keeps; bytes the host
    /// keeps for as long as the VM lives are not here.
    std::vector<std::shared_ptr<const void>> imageBytes;
    std::vector<struct ImageStrings*> imageStrings;  ///< of the images read with `lazy`; freed with the VM (`releaseImageStrings`)
    /// The built-in function `Op::JNotBuiltin` names by `which`.
    JSValue builtinFor(std::uint32_t which) const noexcept { return which == 0 ? promiseWithResolversFn : JSValue::undefined(); }
    /// The slot header and `Rare` (one block each) that all resolve functions of promises share, and all reject functions
    /// (`SlotsHeader::pad` 1): such a function is one cell, its promise and its flag in its two variables. Freed with the VM.
    void* resolverShared[2] = {nullptr, nullptr};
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
        static constexpr std::size_t kChain = 4;
        std::uint32_t shapes[kChain] = {};
        std::uint32_t depth = 0;
        bool own = false;  ///< the names are all the object's own: no prototype lists one
        Vec<Key> names;
        /// An array of the names (counted), which every `for...in` over such an object reads while arrays are iterated
        /// by index (no program sees it then); undefined until one is made.
        JSValue keys = JSValue::undefined();
    };
    static constexpr std::size_t kForInNames = 16;
    ForInNames forInNames[kForInNames];
    /// Short joins of two interned strings and the atom they make (`concatStrings`): a name built as `"visit" + name`
    /// each time is found here, not made and then looked up. A pair met once is noted without `joined` (and no count:
    /// a pair noted by mistake only makes a join an atom); met again, the join is made an atom, and the entry holds a
    /// count of all three.
    struct JoinSeen
    {
        StringCell* head = nullptr;
        StringCell* tail = nullptr;
        StringCell* joined = nullptr;
    };
    static constexpr std::size_t kJoinsSeen = 256;
    JoinSeen joinsSeen[kJoinsSeen];
    std::size_t jsonRoom = 0;  ///< how many characters the next JSON.stringify starts with room for
    /// Where the next call of the built-in JSON.stringify writes its text as UTF-8, a piece at a time, instead of making a
    /// string (`Value::writeJson`); taken, and cleared, as that call starts.
    struct JsonSink
    {
        void (*write)(void* context, const char* data, std::size_t size);
        void* context;
    };
    JsonSink* jsonSink = nullptr;
    /// JSON.stringify's names of a plain object's shape, read off the shape once and kept from call to call (shape ids are
    /// not used twice): each name (counted), its slot, and its text quoted with the colon. `busy` while objects of the
    /// shape are being written, when the entry is not to be replaced.
    struct JsonShapeKeys
    {
        std::uint32_t shape = 0;
        int busy = 0;
        bool clean = false;  ///< the prototype is Object.prototype and no name is `toJSON`
        Vec<Key> names;
        Vec<std::uint32_t> slots;
        String quoted;  ///< the names one after the other, each in quotes with its colon; eight units of room after them
        Vec<std::uint32_t> ends;  ///< where each ends in `quoted`
    };
    static constexpr std::size_t kJsonShapes = 64;  ///< two for a shape
    JsonShapeKeys jsonShapes[kJsonShapes];
    std::uint32_t jsonShapeTurn = 0;  ///< which of two taken entries the next shape replaces
    /// JSON.parse's steps from the shape of a plain object to the next: the name added (counted), its slot and the shape
    /// after it, kept from call to call (shape ids are not used twice), two for a shape. An object like one read before
    /// is built with no lookup of a name.
    struct JsonStep
    {
        std::uint32_t from = 0, to = 0;
        std::uint16_t slot = 0, length = 0;  ///< of the name
        Key key = nullptr;
    };
    static constexpr std::size_t kJsonStepBits = 7;  ///< two steps in each of 2^bits buckets
    static constexpr std::size_t kJsonSteps = std::size_t{2} << kJsonStepBits;
    /// The first of the two steps of shape `id`: ids a multiple of the table apart (a document's shapes, made at different
    /// times) still land apart.
    static std::size_t jsonStepAt(std::uint32_t id) noexcept { return std::size_t(id * 0x9E3779B1u >> (32 - kJsonStepBits)) * 2; }
    JsonStep jsonSteps[kJsonSteps];
    std::uint8_t jsonObjectSlots = 3;  ///< inline slots for JSON.parse's next object: as many as the last one had properties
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
    std::vector<NumberText> numberTexts = std::vector<NumberText>(kNumberTexts);
    std::uint32_t smallNumberTexts = 0;  ///< texts made of numbers below `kSmallIndexKeys`
    /// The last shape `JSObject::takeAllFrom` made in another tree: the ids of the source's shape, of the empty one and
    /// of the result. Looked at again before it is used.
    std::uint32_t takenFrom = 0, takenRoot = 0, takenTo = 0;
    /// Set by `SetEvalScope` just before a call that may be a direct `eval`.
    const CodeBlock* evalCode = nullptr;
    std::uint32_t evalIndex = 0;
    std::uint32_t evalFrames = 0;
    /// Room for the boxes a closure with many captures gathers; the interpreter cannot hold a vector across its jumps.
    Vec<Box*> boxScratch;
    // ---- promises (builtins_promise.cpp) ----
    JobQueue jobs;
    /// Counts the jobs: the target of a WeakRef made or read in the job that runs is held until the job ends.
    std::uint64_t keptEpoch = 1;
    /// Which value a way into a loop of the optimized code did not take: its register plus one, written by that code
    /// right before `scriptVmOptLoopEntryFail` reads it (0: none).
    std::uint64_t entryBlame = 0;
    /// Promises rejected while no reaction was on them, each counted: `runJobs` reports those still unhandled to the host
    /// once the queue is empty.
    Vec<JSValue> rejectedUnhandled;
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
    /// The same for the jobs of `then` (kinds 0 and 2) at the front of the queue.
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
    std::vector<std::unique_ptr<Vec<JSValue>>> hostArgs;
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
    /// Indexes worn out since the last `recycleShapeIds`, and whether enough of them are to recycle at the next `atHost`.
    Vec<std::uint32_t> retiredShapeIndexes_;
    bool shapeRecycleDue_ = false;
    Shape* nullRoot_ = nullptr;
    void* shapeRegionBase_ = nullptr;
    std::size_t shapeRegionBytes_ = 0;
    void destroyShape(Shape* shape) noexcept;

    Vec<CellPtr> pending_;
    /// Uids of blocks with optimized code no longer in use (`noteRetiredCode`); a block that dies first is not found.
    Vec<std::uint64_t> retiredCode_;
    void releaseRetiredCode() noexcept;
    /// The retired code of blocks with no frame on the stack, while script runs (after a collection).
    void releaseRetiredCodeOffStack() noexcept;
    /// No frame is left and compiled code fills most of its limit: the compiled code of functions not entered over the
    /// last `kColdAge` full collections goes; they run in the interpreter and are compiled again when hot again.
    void dropColdCode() noexcept;
    /// Raise every compiled block's `codeAge` (a full collection).
    void ageCode() noexcept;
    void dropCopies(bool all) noexcept;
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
    struct CodeWork
    {
        VM& vm;
        explicit CodeWork(VM& v) noexcept : vm(v) { ++vm.codeWork_; }
        ~CodeWork() { --vm.codeWork_; }
        CodeWork(const CodeWork&) = delete;
        CodeWork& operator=(const CodeWork&) = delete;
    };

private:
    bool destroying_ = false;
    /// `Options::freeBudget`: cells whose count reached zero, left for later. While there are any, the cell budget is 0,
    /// so every allocation (compiled code's too) goes through `allocCell`, which frees some of them first.
    Vec<CellPtr> deferredFree_;
    std::uint64_t savedCellBudget_ = 0;
    void freeDeferred(std::size_t max) noexcept;
    struct Collector;  ///< collect.cpp
public:
    /// The zero-count table (`deferred`): cells of this family in [zctBase_, zctTop_), each marked by `gc == kInZct`.
    /// Compiled code adds a cell it makes while `zctTop_` is below `zctEnd_`, the table's limit; past that, an
    /// allocation goes through `allocCell`, which scans. Room past the limit up to `zctCap_` is for the runtime.
    CellPtr* zctBase_ = nullptr;
    CellPtr* zctTop_ = nullptr;
    CellPtr* zctEnd_ = nullptr;

    /// Young cells (`deferred` only; docs/vm-core.md, "Young cells"). A young cell has `kYoungGc` set in its `gc` word,
    /// its allocation site above bit 8, and is in the list [youngBase_, youngTop_). It holds no count of what it refers to;
    /// its own count is what old cells and the runtime hold. A scan marks the young cells that frames and counts reach,
    /// makes them old, and frees the others without looking at what they hold. Compiled code adds a cell it makes while
    /// `youngTop_` is below `youngEnd_` and its site makes young cells.
    bool young = false;  ///< on with `deferred`
    static constexpr std::uint32_t kYoungGc = 2, kYoungMarked = 4, kTrial = 8, kTrialAll = 16, kSiteShift = 8;
    static constexpr std::size_t kYoungCells = 16384;  ///< the list's room: a scan when it is full
    CellPtr* youngBase_ = nullptr;
    CellPtr* youngTop_ = nullptr;
    CellPtr* youngEnd_ = nullptr;
    /// Where young cells are made: compiled code's allocations, one site each. A site whose cells nearly all live past the
    /// scan after them makes old ones from then on (`old`): making a cell old costs more than counting as it is filled.
    struct AllocSite
    {
        std::uint32_t made = 0, kept = 0;
        std::uint8_t old = 0;
    };
    static constexpr std::uint32_t kSiteWindow = 4096;  ///< cells of a site looked at before it is judged
    /// The site of instruction `index` of `code`, made on first use (0, which is no site, when there is no room).
    std::uint32_t allocSiteFor(CodeBlock* code, std::uint32_t index);
    AllocSite& allocSite(std::uint32_t id) noexcept { return siteChunks_[id >> 10][id & 1023]; }
    /// A young cell into the list, made at `site`; false when it must be old (the list is full, or the site makes old ones).
    /// The element stores young arrays took since the last scan, in bytes: past `kYoungStoreBytes` the list reads as full
    /// (`youngEnd_` at its top until the scan), so that what dead young arrays hold does not wait for 16,384 cells.
    /// Half of what the thread's store cache keeps (`payload_cache::kBudget`): the stores a scan frees then fit in it
    /// and the next arrays take them from there, where more would go back to the pool and be fetched from it again.
    static constexpr std::size_t kYoungStoreBytes = std::size_t(256) << 10;
    std::size_t youngStoreBytes_ = 0;
    /// A young array took a store of `bytes`.
    void noteYoungStore(CellPtr array, std::size_t bytes) noexcept;
    bool addYoung(CellPtr cell, std::uint32_t site) noexcept
    {
        if (youngTop_ == youngEnd_ || !site || allocSite(site).old)
            return false;
        *youngTop_++ = cell;
        headerOf(cell)->gc = kYoungGc | (site << kSiteShift);
        headerOf(cell)->rc = 0;
        uncountYoung(cell);
        return true;
    }
    /// A young cell is counted (`heapBytes`, `liveObjects` and the others) when it lives on, not when it is made: these
    /// take back what `allocCell` counted, and count it then. (Young cells are plain objects with no slot buffer.)
    void uncountYoung(CellPtr cell) noexcept;
    void countOld(std::size_t bytes, std::size_t cells) noexcept
    {
        ctx.heapBytes += bytes;
        ownedBytes_ += bytes;
        ctx.liveObjects += cells;
        liveCells += cells;
    }
    /// The young cells, which are not counted yet: how many, and their bytes.
    void youngLive(std::size_t& cells, std::size_t& bytes) const noexcept;
    /// Figures for `Context::stats` (shape ids, the capacity of the collector's and scheduler's tables).
    struct MemoryFigures
    {
        std::uint64_t shapesAlive, shapeIdsUsed, shapeIdsRetired, shapeIdsLimit, codeRetiredBytes, codeDroppedBytes, tableBytes, valueStackBytes;
    };
    MemoryFigures memoryFigures() const noexcept;
    /// Whether the cell with header `h` is young. Only while the list holds any.
    bool youngHeader(const CellHeader* h) const noexcept { return youngTop_ != youngBase_ && (h->gc & kYoungGc); }
    /// Whether a new plain object may be young now.
    bool youngAllowed() const noexcept { return young && !immediate_ && !destroying_ && youngTop_ != youngEnd_; }
    /// A young cell made old now: it takes a count of each cell it refers to. What wants to treat it as any other cell
    /// (the runtime's general paths, a class change, a prototype) calls this first.
    void makeOld(CellPtr cell) noexcept;
    void makeOldIfYoung(JSObject* o) noexcept
    {
        if (youngHeader(headerOf(reinterpret_cast<CellPtr>(o)))) [[unlikely]]
            makeOld(reinterpret_cast<CellPtr>(o));
    }

private:
    Vec<CellPtr> youngWork_;
    Vec<AllocSite*> siteChunks_;
    std::uint32_t siteCount_ = 1;  ///< 0 is no site
    /// The sites of code that is gone, for the next code: a host that compiles new programs for ever keeps as many site
    /// records as its live code has allocation instructions. (A young cell may still name such a site: the scan then
    /// counts it for the site's next owner, which only moves a statistic.)
    Vec<std::uint32_t> freeSites_;
    /// Mark, make old and free the young cells, as said above. `registers`: the frames' cells are not counted now, and are
    /// looked at as well.
    void collectYoung(bool registers) noexcept;
    void collectYoungAtHost() noexcept;
    /// Every young cell made old (the context's end).
    void allYoungOld() noexcept;
    /// The registers a scan counts: [stackBase, liveTop()).
    JSValue* liveTop() const noexcept;
    CellPtr* zctCap_ = nullptr;
    /// A stack of cells whose push within its room is a store and a bump (a vector's `push_back` is a call there): the
    /// old-family part of the zero-count table.
    class CellStack
    {
    public:
        CellStack() noexcept = default;
        CellStack(const CellStack&) = delete;
        CellStack& operator=(const CellStack&) = delete;
        ~CellStack() { release(); }
        std::size_t size() const noexcept { return std::size_t(top_ - base_); }
        std::size_t capacity() const noexcept { return std::size_t(end_ - base_); }
        bool hasRoom() const noexcept { return top_ < end_; }
        void pushInRoom(detail::GCObject* c) noexcept { *top_++ = c; }
        /// Grows when full (std::bad_alloc when that fails).
        void push(detail::GCObject* c)
        {
            if (top_ == end_) [[unlikely]]
                regrow(std::max<std::size_t>(64, 2 * capacity()));
            *top_++ = c;
        }
        detail::GCObject** begin() const noexcept { return base_; }
        detail::GCObject** end() const noexcept { return top_; }
        detail::GCObject*& operator[](std::size_t i) noexcept { return base_[i]; }
        void clear() noexcept { top_ = base_; }
        /// Fewer slots when few are used (at least `floor`), as `shrinkIfIdle`.
        void shrinkIfIdle(std::size_t floor) noexcept
        {
            if (capacity() <= floor || size() * 4 > capacity())
                return;
            try {
                regrow(std::max(floor, size() * 2));
            } catch (...) {
            }
        }

    private:
        void regrow(std::size_t cap)
        {
            detail::GCObject** fresh = PoolAlloc<detail::GCObject*>().allocate(cap);
            const std::size_t n = size();
            if (n)
                std::memcpy(fresh, base_, n * sizeof(detail::GCObject*));
            release();
            base_ = fresh;
            top_ = fresh + n;
            end_ = fresh + cap;
        }
        void release() noexcept
        {
            if (base_)
                PoolAlloc<detail::GCObject*>().deallocate(base_, capacity());
            base_ = top_ = end_ = nullptr;
        }
        detail::GCObject** base_ = nullptr;
        detail::GCObject** top_ = nullptr;
        detail::GCObject** end_ = nullptr;
    };
    /// Old-family cells of the table, which may be in it more than once.
    CellStack zctOld_;
    std::size_t zctLimit_ = 0;
    std::size_t zctCount() const noexcept { return std::size_t(zctTop_ - zctBase_) + zctOld_.size(); }
    /// Into the table, marked; out of memory, left to a collection (a cell with no count).
    void zctPush(CellPtr cell) noexcept;
    /// The limit after a scan: what stayed, weighed against what a scan costs.
    void setZctLimit() noexcept;
    /// Above 0, a count that reaches zero frees at once: a scan or a collection runs, with the frames' cells counted.
    std::uint32_t immediate_ = 0;
    /// One count more (`delta` 1) or fewer (-1) for every cell a frame's register holds.
    void countRoots(int delta) noexcept;
    /// The registers as a scan last counted them: each cell there holds a count of it from then until the next scan, which
    /// counts only the registers that changed (a deep stack that stays costs a compare a register, not a miss a cell).
    /// [shadow_, shadow_ + shadowLen_) mirrors [stackBase, ...).
    JSValue* shadow_ = nullptr;
    std::size_t shadowLen_ = 0, shadowCap_ = 0, shadowCells_ = 0;
    /// Count the registers through the shadow; false, with the shadow empty, when it could not grow (count them with
    /// `countRoots` then).
    bool syncShadow() noexcept;
    /// The shadow lets go of its counts (no frame is left, or the context ends).
    void dropShadow() noexcept;
    /// A count of a frame's cell fewer: at zero, back into the table.
    void uncountRoot(detail::GCObject* c) noexcept;
    /// Cells a scan counted outside the shadow, for the scan only.
    Vec<detail::GCObject*> transient_;
    void dropTransient() noexcept;
    void noteZct() noexcept;
    void noteLarge(std::size_t bytes) noexcept;
    static constexpr std::size_t kLargeCell = std::size_t(32) << 10, kLargeScan = std::size_t(2) << 20;
    std::size_t largeSinceScan_ = 0;  ///< bytes of those noted since the last scan
    void auditCounts() noexcept;
    void freeZct() noexcept;
    bool rootsCounted_ = false;
    bool rootsTransient_ = false;  ///< the collection counted the registers with `countRoots`
    bool parking_ = false;
    bool runningJobs_ = false;
    std::size_t scanned_ = 0;  ///< registers the last scan went over
    void restoreCellBudget() noexcept;
    static constexpr std::size_t kZctMin = 256;
    std::size_t zctMin_ = kZctMin;

public:
    static constexpr std::size_t kValidityChunkBytes = std::size_t(64) << 10;

private:
    /// The registers below this have memory; the rest of the stack is only reserved (Windows counts memory that is
    /// committed against the limit of the system, also when nothing has touched it).
    JSValue* stackCommitted_ = nullptr;
    static constexpr std::size_t kStackSlack = 1024;  ///< registers with memory past what is filled
    static constexpr std::size_t kStackStepBytes = std::size_t(256) << 10;
    void commitStack(JSValue* upTo) noexcept;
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
    ValidityCell* allocValidity();
    void freeValidity(ValidityCell* cell) noexcept;
    void releaseShapeId(std::uint32_t id) noexcept;

    void destroyNow(CellPtr cell) noexcept;
    /// What a run of frees let go of, summed and counted once at its end.
    struct Freed
    {
        std::size_t bytes = 0, cells = 0;
    };
    /// Frees `cell` and what it alone held.
    void destroyFrom(CellPtr cell, Freed& total) noexcept;
    void countFreed(const Freed& f) noexcept;
    friend struct Shape;

public:
    // ---- the async context (cold: kept after the fields the interpreter and the JIT reach) ----
    /// The host's value that follows the program through its promise jobs (`Context::setAsyncContext`), owned: a job
    /// runs with the value that was current when it was queued, or when the `then` or `await` it continues was made.
    JSValue asyncContext = JSValue::undefined();
    /// Set once a host first sets a value: until then no job carries one and none is switched (no cost). From then
    /// on `jobContexts` holds each queued job's value (owned), in the order of `jobs`.
    bool asyncContextUsed = false;
    Fifo<JSValue> jobContexts;
    bool resetContextAfterJobs = false;
    void setAsyncContext(JSValue owned);

    /// A scan's cells that nothing counts, whose own counts are taken back until something alive holds them (`collectYoung`).
    Vec<CellPtr> trial_, trialWork_;
    static constexpr std::uint32_t kTrialWait = 64;
    std::uint32_t trialWait_ = 0;
    bool trialDue_ = false;
};

// A frame register written by the runtime in either mode (`VM::deferred`: frames hold values without counts).
/// = `value`, whose count the caller has taken.
inline void setRegister(VM& vm, JSValue& slot, JSValue value) noexcept
{
    if (vm.deferred) {
        slot = value;
        vm.releaseDeferred(value);
        return;
    }
    const JSValue old = slot;
    slot = value;
    release(old);
}
/// = `value`, which the caller holds.
inline void copyRegister(VM& vm, JSValue& slot, JSValue value) noexcept
{
    if (!vm.deferred)
        retain(value);
    const JSValue old = slot;
    slot = value;
    if (!vm.deferred)
        release(old);
}
/// Undefined, what it held let go of.
inline void clearRegister(VM& vm, JSValue& slot) noexcept
{
    const JSValue old = slot;
    slot = JSValue::undefined();
    if (!vm.deferred)
        release(old);
}

/// The language registration of JavaScript on this core.
const LanguageInfo& javascriptLanguage() noexcept;

/// The VM a cell of the new family belongs to.
inline VM& vmOf(const void* cell) noexcept
{
    return *static_cast<VM*>(mem::LocalHeap::ownerOf(cell));
}

/// The bytes a cell of the new family occupies, as it was allocated.
std::size_t cellBytesOf(const detail::GCObject* cell) noexcept;
/// Every cell the cell holds a count of, appended to `out`.
/// With `tracing`, what a weak table holds is left out: the collector follows it by its keys.
void children(const detail::GCObject* cell, detail::GcList& out, bool tracing = false);
/// Let go of everything a cell holds a count of, leaving it holding nothing. Frees nothing.
void clearReferences(VM& vm, CellPtr cell) noexcept;
/// Bytes the cell and its out-of-line storage hold.
std::size_t heapSizeOf(const detail::GCObject* cell) noexcept;

}  // namespace vm
}  // namespace internal
}  // namespace script
