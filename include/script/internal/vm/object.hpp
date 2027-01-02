// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Objects, arrays, functions and boxes of the vm core (ls-jsc.md, 4.4). An object is a 16-byte header, a pointer to its
// out-of-line properties and `aux` inline ones: `{x, y}` is 48 bytes. Property i lives in `inl[i]` when i < aux and in
// `slots[i - aux]` otherwise; which key it is, is the shape's business.
#pragma once

#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {

/// In front of an object's out-of-line slots: the rare state, and how many slots the buffer holds.
struct SlotsHeader
{
    Rare* rare;
    std::uint32_t capacity;
    /// 1: a header the functions of one kind share, with their `Rare` (a promise's resolve and reject functions, see
    /// `VM::resolverShared`): never written or freed. The first change of such a function's properties or `Rare`
    /// gives it a header and a `Rare` of its own (`JSObject::growSlots`, `rareOf`). 2: it is in the cell of its object, with
    /// its `Rare` if it has one (the array of a match, a bound function); it too gets one of its own when it does not do any more. 0 otherwise.
    std::uint32_t pad;
};
static_assert(sizeof(SlotsHeader) == 16, "slots stay 16-byte aligned behind their header");

/// The payload of an object that is more than properties: a generator's saved registers, the entries of a Map. Owned by
/// the object's `Rare`, deleted with it.
struct NativeState
{
    virtual ~NativeState() = default;
    // From the pool the other buffers of a cell come from.
    static void* operator new(std::size_t bytes) { return PoolAlloc<char>().allocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), bytes); }
    /// Of a state in its object's own cell whose size is its own: that size (a generator's).
    virtual std::size_t cellBytes() const { return 0; }
    /// The values it holds, for the walk that finds cycles at teardown.
    virtual void values(Vec<JSValue>& out) const { (void)out; }
    /// Let go of every value it holds, now; safe to call twice.
    virtual void clear(VM& vm) noexcept { (void)vm; }
    /// A weak table: `values` lists its entries as key, value pairs, and a value lives as long as its key does.
    virtual bool ephemeron() const { return false; }
    /// Drop the entries whose key `dead` calls dead, letting go of both.
    virtual void dropEntries(bool (*dead)(void* context, JSValue key), void* context) { (void)dead; (void)context; }
    /// What the host bridge made, and which of its kinds (host.cpp): asked on each call of a method of a wrapper, where
    /// a dynamic_cast costs as much as the call.
    enum HostKind : std::uint8_t { kNoHost = 0, kHostState = 1, kHostInstance = 2 };
    virtual HostKind hostKind() const noexcept { return kNoHost; }
};

/// Per-object state few objects have. Made on first need; its presence is `kHasRare`. It is storage of the object
/// (`VM::allocStorage`), and what it owns outside the traced heap (`dict`, `validity`, `protoUsers`, `ext`, a shape tree) is
/// for the object's finalizer.
struct Rare
{
    Shape* childRoot = nullptr;           ///< the root of the shape tree whose prototype this object is
    Dictionary* dict = nullptr;           ///< dictionary mode: the object's own properties
    ValidityCell* validity = nullptr;     ///< holds a count
    Vec<ValidityCell*> protoUsers;        ///< each holds a count: the cells of chains that pass through this object
    void* nativeSlot = nullptr;
    // Functions.
    FastNative native = nullptr;
    void* nativeData = nullptr;
    DirectNative direct = nullptr;        ///< the usual case of `native` for compiled code
    Key fnName = nullptr;                 ///< holds a count
    std::uint32_t fnLength = 0;
    std::uint32_t fnState = 0;            ///< a native closure's own number, apart from its `length`
    /// Optimized code takes a method found here, or past here, for a constant: a change of the object moves `globalEpoch`.
    bool watched = false;
    /// While it is watched: it is where the methods were found and has shapes no cached store knows, so that every write of
    /// a slot is seen. (Of an object on the way to them only the names matter.)
    bool ownShapes = false;
    /// An array whose `length` is not writable and that is not frozen. It has `cellflags::kFrozen`, which keeps every
    /// short way off it, and this tells the long way that its elements are as they were (`elementsFrozen`).
    bool lengthFixed = false;
    std::uint8_t watchBroken = 0;         ///< how often that has happened
    /// Of the first 64 slots, while `ownShapes`: those with data that no code took for a constant, so that a write of one is
    /// no change; and those of them that a cached store may write unseen.
    std::uint64_t fields = 0, storedFields = 0;
    // A bound function: what it calls, with what `this` and what leading arguments. Each holds a count.
    JSValue boundTarget = JSValue::undefined();
    JSValue boundThis = JSValue::undefined();
    JSArray* boundArgs = nullptr;
    // A method or a class constructor: the object `super` looks the prototype of up, and (of a constructor) what runs the
    // instance fields. Each holds a count.
    JSValue home = JSValue::undefined();
    JSValue fieldInit = JSValue::undefined();
    NativeState* ext = nullptr;           ///< owned
};

struct JSObject
{
    CellHeader h;
    JSValue* slots;  ///< out-of-line properties, behind a `SlotsHeader`; null when there are none

    static constexpr std::size_t kHeaderBytes = 24;
    static constexpr std::size_t bytesFor(std::uint8_t inlineSlots) noexcept { return kHeaderBytes + 8u * inlineSlots; }
    static constexpr std::size_t kRegExpStateBytes = 24;
    /// The native state an object keeps in its own cell, after its slots in place (a RegExp's), or null.
    [[gnu::always_inline]] NativeState* embeddedState() noexcept
    {
        if (cls() == ObjClass::Generator || cls() == ObjClass::AsyncGenerator || cls() == ObjClass::Iterator || cls() == ObjClass::Date ||
            (cls() >= ObjClass::Map && cls() <= ObjClass::WeakSet)) {
            // (A generator with too many registers for a cell, an iterator helper, a Map or Set made by its constructor
            // and a Date of a subclass have their state on the side.)
            Rare* r = rare();
            return r && r->ext ? nullptr : reinterpret_cast<NativeState*>(reinterpret_cast<char*>(this) + bytesFor(h.aux));
        }
        return cls() == ObjClass::RegExpCell ? reinterpret_cast<NativeState*>(reinterpret_cast<char*>(this) + bytesFor(h.aux))
                                          : nullptr;
    }

    JSValue* inl() noexcept { return reinterpret_cast<JSValue*>(reinterpret_cast<char*>(this) + kHeaderBytes); }
    JSValue* slotAt(std::uint32_t index) noexcept { return index < h.aux ? &inl()[index] : &slots[index - h.aux]; }
    /// The number of one of its slots (not in dictionary mode).
    std::uint32_t indexOfSlot(const JSValue* slot) noexcept
    {
        return slot >= inl() && slot < inl() + h.aux ? std::uint32_t(slot - inl()) : std::uint32_t(slot - slots) + h.aux;
    }
    // By address: the header is before the slots, outside the array the compiler takes `slots` to point into.
    SlotsHeader* slotsHeader() noexcept { return reinterpret_cast<SlotsHeader*>(reinterpret_cast<std::uintptr_t>(slots) - sizeof(SlotsHeader)); }
    std::uint32_t slotCapacity() noexcept { return slots ? slotsHeader()->capacity : 0; }
    Rare* rare() noexcept { return (h.flags & cellflags::kHasRare) ? slotsHeader()->rare : nullptr; }
    Rare& rareOf(VM& vm)
    {
        vm.needsFinalizer(this);
        return leafRareOf(vm);
    }
    /// The same for a caller that puts nothing there that needs the finalizer.
    Rare& leafRareOf(VM& vm);
    /// The class a program can tell: an array is an `Array` however its elements are stored (`JSArray`).
    ObjClass cls() const noexcept { return ObjClass(h.cls & kClassMask); }
    bool isProto() const noexcept { return (h.flags & cellflags::kIsProto) != 0; }

    Shape* shapeOf(VM& vm) const noexcept { return vm.shapeById(h.shape); }
    bool isDictionary(VM& vm) const noexcept { return shapeOf(vm)->isDictionary(); }
    JSObject* proto(VM& vm) const noexcept { return shapeOf(vm)->proto; }
    /// Move to the shape tree of `next` (null for none), replaying the properties; or, past `kMaxFastProperties`, make
    /// the object a dictionary. Invalidates every chain through the object. The caller checks for a cycle.
    void setProto(VM& vm, JSObject* next);
    /// Whether making `next` this object's prototype would make a loop.
    bool wouldCycle(VM& vm, JSObject* next) const noexcept;

    /// The number of own properties.
    std::uint32_t propertyCount(VM& vm) noexcept;
    /// The slot of an own property, or null; `attrs` receives its attributes.
    JSValue* findOwn(VM& vm, Key key, std::uint8_t* attrs = nullptr);
    /// This object, of shape `s`, gains a property: past the slots in place, `new` gives the next objects of this tree more
    /// (an add then stays a cached one).
    void wantsRoom(VM& vm, Shape* s) noexcept;
    /// Define an own data property, taking the count `value` carries: adds it, or replaces the value and attributes.
    void putOwn(VM& vm, Key key, JSValue value, std::uint8_t attrs = attr::kDefault);
    /// Remove an own property. False when it is not configurable; true when it is gone or was never there.
    bool deleteOwn(VM& vm, Key key);
    /// Change the attributes of an own property: false when there is none.
    bool setAttrs(VM& vm, Key key, std::uint8_t attrs);
    /// No property of a plain object can be configured any more, nor written with `freeze`, its private names aside: in one go, and the
    /// object keeps a shape that others have. False with nothing done for a dictionary and what is to become one.
    bool harden(VM& vm, bool freeze);
    void toDictionary(VM& vm);
    /// A dictionary that becomes a prototype: into the shape tree again, when it lost no property and has no more than
    /// `kMaxPrototypeProperties`.
    void leaveDictionary(VM& vm);
    /// A dictionary about to move, drop or change a key: a shape an inline cache holds is given up for a new one.
    void dictionaryChanging(VM& vm);
    /// Where the property named by the whole number `n` is in a dictionary that has `Dictionary::ints` up to there: null when there is
    /// none, or (`known` false) when nothing is known of it.
    JSValue* intSlot(std::uint32_t n, bool* known) noexcept
    {
        Rare* const r = rare();
        const Dictionary* const d = r ? r->dict : nullptr;
        *known = d && n < d->intCount;
        const std::uint32_t at = *known ? d->ints[n] : 0;
        return !at ? nullptr : std::int32_t(at) < 0 ? slotAt(~at) : slotAt(at - 1 + d->intInside);
    }
    /// Whether an inline cache may hold this dictionary's shape for a read of its own property: one read often enough.
    bool cacheDictionary(VM& vm) noexcept;
    /// Every own property in the order they were added.
    template <class F>
    void forEachOwn(VM& vm, F&& visit)
    {
        Shape* s = shapeOf(vm);
        if (s->isDictionary()) {
            const Vec<Entry>& entries = rare()->dict->entries;
            for (std::uint32_t i = 0; i < entries.size(); ++i)
                if (entries[i].key)
                    visit(entries[i].key, entries[i].attrs, *slotAt(i));
            return;
        }
        for (std::uint32_t i = 0; i < s->count; ++i) {
            const Entry e = s->entryAt(i);
            visit(e.key, e.attrs, *slotAt(i));
        }
    }

    /// An object with no property yet takes the shape of `from` and a count of each of its values, when both are plain
    /// objects and every property of `from` (32 at most) is an ordinary data property that can be listed. False,
    /// with nothing done, when not. The caller knows that `from` is no proxy. The names in `but` are left out.
    bool takeAllFrom(VM& vm, JSObject* from, const JSArray* but = nullptr);
    /// The same onto an object that has properties, as `{ a, ...o }` and `Object.assign` do where no setter has a say: those of `from`
    /// it has get their values, the others are added. False, with nothing done, when it takes more than that.
    bool mergeFrom(VM& vm, JSObject* from);
    /// Make sure the buffer holds `index + 1` slots.
    void reserveSlot(VM& vm, std::uint32_t index);
    /// Function objects make `length`, `name` and `prototype` the first time a property is asked about.
    void materialize(VM& vm);
    /// `key`, which is no property of its own yet, becomes one. A count of `value` is taken over.
    void addProperty(VM& vm, Key key, JSValue value, std::uint8_t attrs);
    /// The same for the number `n` of a table of them (`intSlot`), which `key` names and which it has not.
    void addInt(VM& vm, Key key, std::uint32_t n, JSValue value);
    /// Its dictionary where all its properties are named by whole numbers and `Dictionary::ints` has them, else null.
    const Dictionary* numbered(VM& vm);

private:
    void growSlots(VM& vm, std::uint32_t capacity);
    void compactDictionary(VM& vm);
};

/// Release what an object whose count reached zero holds, and its out-of-line storage. Not the cell itself.
void destroyObjectStorage(VM& vm, JSObject* object) noexcept;
static_assert(sizeof(JSObject) == JSObject::kHeaderBytes, "");

/// Copies `n` elements as they are, four at a time; whether a hole of an array of values or of int32s was among them.
[[gnu::always_inline]] inline bool copyElements(JSValue* to, const JSValue* from, std::uint32_t n) noexcept
{
    using Two = std::uint64_t __attribute__((vector_size(16), may_alias));
    Two holes{};
    std::uint32_t i = 0;
    for (; n - i >= 4; i += 4) {
        Two a, b;  // (copied: clang takes a pointer to a `Two` for 16-byte aligned)
        __builtin_memcpy(&a, from + i, sizeof a);
        __builtin_memcpy(&b, from + i + 2, sizeof b);
        __builtin_memcpy(static_cast<void*>(to + i), &a, sizeof a);
        __builtin_memcpy(static_cast<void*>(to + i + 2), &b, sizeof b);
        holes |= Two(a == JSValue::hole().bits) | Two(b == JSValue::hole().bits);
    }
    std::uint64_t any = holes[0] | holes[1];
    for (; i < n; ++i) {
        any |= from[i].isHole();
        to[i] = from[i];
    }
    return any != 0;
}

struct JSArray : JSObject
{
    /// The elements, `capacity` of them: `small` until there are more than the cell has room for. What a place holds goes
    /// by the header's class byte. `Array` (and `Arguments`): a value or a hole. `IntArray`: an int32 value or a hole, so no
    /// cell. `NumArray`: a double as it is, and `kNumHole` for a hole. A program sees no difference: a whole number
    /// read from a `NumArray` is an int32 again (`get`). An array a program makes starts with int32s, changes to
    /// doubles at the first number that is not an int32, and to values at the first store of anything else or when
    /// code that knows values only asks for them (`vals`). Values is where it stays, so compiled code that has seen
    /// an `Array` need not look again. Only code that goes by the kind reads or writes `store` itself.
    JSValue* store;
    std::uint32_t length;
    std::uint32_t capacity;
    /// Of an array of values: the elements below `packed` are numbers, with no hole and no cell among them, so a store
    /// of a number over one of them has nothing to look at or let go of, and nothing below it needs a look when the
    /// array is freed or traced. A lower bound (zero is always right, and is what the other kinds have) and never
    /// above `length`; never above zero in a frozen array, whose elements compiled code then leaves to the checks of
    /// the long way. Every writer of `store` and `length` keeps it.
    std::uint32_t packed;
    /// The place in a program that made it, when it made it with nothing in it (`VM::arraySites_`); else 0. A change of
    /// kind tells that place, which makes its arrays that way from then on (`VM::noteKindChange`).
    std::uint32_t site;
    /// The first elements of an array that has never had more than its cell was made for: as many as its maker asked for, `kSmall`
    /// when it did not say (`VM::newArray`).
    static constexpr std::uint32_t kSmall = 6;
    static constexpr std::uint32_t kMostSmall = 58;  ///< a cell of 512 bytes
    JSValue small[kSmall];
    static constexpr std::size_t bytesFor(std::uint32_t places) noexcept { return offsetof(JSArray, small) + 8u * std::size_t(places); }
    /// For how many elements the cell has room.
    std::uint32_t cellPlaces() const noexcept
    {
        const std::size_t end = slots && const_cast<JSArray*>(this)->slotsHeader()->pad == 2
                                    ? std::size_t(reinterpret_cast<const char*>(const_cast<JSArray*>(this)->slotsHeader()) -
                                                  reinterpret_cast<const char*>(this))
                                    : TraceHeap::slotBytesAt(this);
        return std::min<std::uint32_t>(std::uint32_t((end - bytesFor(0)) / 8), kMostSmall);
    }

    /// A hole among doubles: a NaN that no store leaves there (`rawOf` makes every NaN the canonical one).
    static constexpr std::uint64_t kNumHole = 0x7FF8000000000001ull;

    bool ints() const noexcept { return h.cls == std::uint8_t(ObjClass::IntArray); }
    bool nums() const noexcept { return h.cls == std::uint8_t(ObjClass::NumArray); }
    /// Whether the elements are values (an `Array` of values, or `Arguments`).
    bool boxed() const noexcept { return h.cls < std::uint8_t(ObjClass::IntArray); }
    /// No element below this holds a cell.
    std::uint32_t firstCell() const noexcept { return boxed() ? packed : length; }
    /// What a place among doubles holds for number `v`.
    static JSValue rawOf(JSValue v) noexcept
    {
        const double d = v.asNumber();
        std::uint64_t b;
        std::memcpy(&b, &d, sizeof b);
        return JSValue::raw(d != d ? kCanonicalNaN : b);
    }
    /// Element `index`, below `length`, as a value (not counted for the caller) or a hole, whatever the kind.
    JSValue get(std::uint32_t index) const noexcept
    {
        const JSValue v = store[index];
        if (!nums())
            return v;
        if (v.bits == kNumHole)
            return JSValue::hole();
        double d;
        std::memcpy(&d, &v.bits, sizeof d);
        return JSValue::boxNumber(d);
    }
    bool holeAt(std::uint32_t index) const noexcept { return store[index].bits == (nums() ? kNumHole : kHole); }
    /// The elements as values, for code that knows nothing else: the array is one of values from here on.
    JSValue* vals() noexcept
    {
        if (!boxed())
            toValues();
        return store;
    }
    void toValues() noexcept;
    /// An array of int32s becomes one of doubles.
    void toNums() noexcept;
    /// `value`, whose count this takes, over element `index` (below `length`), which is released: the array changes
    /// its kind when it has to. Not for a hole.
    void put(VM& vm, std::uint32_t index, JSValue value) noexcept;

    /// After `store[index] = v`, with `index < length`, in an array of values.
    void noteStore(std::uint32_t index, JSValue v) noexcept
    {
        if (v.isNumber())
            packed += index == packed && !(h.flags & cellflags::kFrozen);
        else {
            if (index < packed)
                packed = index;
            if (v.isCell())
                vmOf(this).writeBarrier(this);
        }
    }
    /// After elements of an array of values from `from` on were moved or replaced: what follows the numbers still
    /// known is looked at.
    /// Of a new, empty array of values with room for `n`: `values` (each counted) as its elements, in one pass.
    void fillFresh(const JSValue* values, std::uint32_t n) noexcept
    {
        JSValue* const to = store;
        std::uint32_t numbers = 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const JSValue v = values[i];
            retain(v);
            to[i] = v;
            numbers += std::uint32_t((numbers == i) & v.isNumber());
        }
        length = n;
        packed = (h.flags & cellflags::kFrozen) ? 0 : numbers;
    }
    void repack(std::uint32_t from = 0) noexcept
    {
        std::uint32_t p = packed < from ? packed : from;
        if (h.flags & cellflags::kFrozen) {
            packed = 0;
            return;
        }
        while (p < length && store[p].isNumber())
            ++p;
        packed = p;
    }

    /// Whether the elements are in a buffer. In the cell, `store` is `small`, or past it once `shift` has moved it on (`closeGap`).
    bool ownsElems() const noexcept
    {
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(store) - reinterpret_cast<std::uintptr_t>(this);
        return store && store != small && (at >= bytesFor(kMostSmall) || at >= TraceHeap::slotBytesAt(this));
    }
    /// An owned buffer has one slot more, before `store`: it holds how many places `shift` has moved `store` on from
    /// the first slot after it. They are free room that `reserve` uses again, and how the start of the buffer is found.
    std::uint32_t front() const noexcept { return std::uint32_t(store[-1].bits); }
    /// Moves the start of an owned buffer on by `by` places, or back into the room in front.
    void moveStart(std::int32_t by) noexcept
    {
        const std::uint32_t f = front();
        store += by;
        capacity -= std::uint32_t(by);
        store[-1] = JSValue::raw(f + std::uint32_t(by));
    }
    /// Bit 31 of `site` of an array (not of an `Arguments`, whose `site` holds other things): `shift` has moved
    /// `store` on at some time, so `front` may be above zero. Without it nothing is in front, and `freeStore` does not
    /// read the buffer, which is seldom in the cache when an old array dies.
    static constexpr std::uint32_t kFronted = 0x80000000u;
    /// The memory of an owned buffer.
    struct StoreBlock
    {
        void* at;
        std::size_t bytes;
    };
    StoreBlock storeBlock() const noexcept;
    /// Give back an owned buffer.
    void freeStore(VM& vm) noexcept;

    static constexpr std::uint32_t kMaxDenseGap = 1u << 24;

    /// The element, not counted for the caller; a hole or an index past the end reads as `hole`.
    JSValue at(std::uint32_t index) const noexcept { return index < length ? get(index) : JSValue::hole(); }
    /// Store at `index`, taking the count `value` carries and growing the array past the end with holes. An index so
    /// far past the end that the array would no longer be dense makes it a `SparseArray` (`sparseStore`).
    bool setAt(VM& vm, std::uint32_t index, JSValue value);
    void append(VM& vm, JSValue value);
    /// Append `n` values, counting each.
    void appendAll(VM& vm, const JSValue* values, std::uint32_t n);
    /// Append elements `start` to `start + n` of `from` (another array, of any kind), counting each. A hole stays one.
    void appendRange(VM& vm, const JSArray* from, std::uint32_t start, std::uint32_t n);
    /// Length to `newLength`: holes when longer, elements released when shorter.
    void resize(VM& vm, std::uint32_t newLength);
    /// A buffer of which a quarter or less is in use goes back to twice what it holds.
    void shrinkIfIdle(VM& vm) noexcept { shrinkIfIdle(vm, length); }
    /// The same for a buffer that held `used` elements until now (a cut): sized for those, as the next fill is likely to be
    /// as long as the last. A program that fills and clears one array keeps its buffer; one burst is given back at the
    /// first cut that follows a short fill.
    void shrinkIfIdle(VM& vm, std::uint32_t used) noexcept;
    /// Shorter, to `newLength`, and the room behind it given back when it is more than the elements left.
    void cutTo(VM& vm, std::uint32_t newLength);
    /// Remove `count` elements from `from`, closing the gap; they are released.
    void removeRange(VM& vm, std::uint32_t from, std::uint32_t count);
    /// Free room at the front of this many slots or more, over three times the elements: `shift` moves them to a smaller buffer.
    static constexpr std::uint32_t kFrontRefit = 1024;
    /// Close the gap of `count` elements at `from`, which are already let go of or kept aside.
    void closeGap(VM& vm, std::uint32_t from, std::uint32_t count) noexcept;
    /// Open a gap of `count` holes at `at`.
    void insertGap(VM& vm, std::uint32_t at, std::uint32_t count);
    /// Take the last element, with its count.
    JSValue pop(VM& vm);
    void reserve(VM& vm, std::uint32_t wanted);
};

/// An array of `n` elements, at most `JSArray::kMostSmall`, that the caller stores (`store`, and `packed` after it). One of a few
/// has room for one more.
BASE_ALWAYS_INLINE JSArray* smallArray(VM& vm, std::uint32_t n, std::uint32_t inCell)
{
    if (BASE_UNLIKELY(!vm.arrayRootShape))
        vm.arrayRootShape = vm.rootShapeFor(vm.protos.array, 0)->id;
    auto* const a = static_cast<JSArray*>(vm.allocCell(JSArray::bytesFor(inCell), Kind::Object, ObjClass::Array, 0));
    a->h.shape = vm.arrayRootShape;
    a->slots = nullptr;
    a->store = a->small;
    a->length = n;
    a->packed = 0;
    a->site = 0;
    a->capacity = inCell;
    return a;
}

BASE_ALWAYS_INLINE JSArray* smallArray(VM& vm, std::uint32_t n) { return smallArray(vm, n, n < JSArray::kSmall ? (n + 2) & ~1u : n); }

static_assert(sizeof(JSArray) == 96, "an array's cell stays in its size class");

/// The element types of typed arrays and what a DataView reads.
enum class ElemKind : std::uint8_t
{
    Int8, Uint8, Uint8Clamped, Int16, Uint16, Int32, Uint32, Float32, Float64, BigInt64, BigUint64, Float16, Count,
};
inline constexpr std::uint32_t kElemSize[] = {1, 1, 1, 2, 2, 4, 4, 4, 8, 8, 8, 2};

struct ProxyState;
/// The proxy state of a function that is a proxy, else null.
ProxyState* proxyOfRare(JSObject* o) noexcept;
inline ProxyState* proxyOf(JSObject* o) noexcept;
/// (Instruction `index` of `site` reads: its profile learns of the trap, `noteTrap`.)
JSValue proxyGet(VM& vm, JSObject* proxy, Key key, JSValue receiver, CodeBlock* site = nullptr, std::uint32_t index = 0);
/// The `get` trap a read of a proxy at `index` runs, for the merging inliner (`callProf`, as a call's callee): the one script
/// function's code it has met, or ~0 once there were several.
void noteTrap(VM& vm, CodeBlock* code, std::uint32_t index, JSValue trap);
/// The same for the trap `which` (a `TrapSet::Which`) that instruction `index` has just run on `base`, if that is a proxy.
void noteTrapOf(VM& vm, CodeBlock* code, std::uint32_t index, JSValue base, TrapSet::Which which);
bool proxySet(VM& vm, JSObject* proxy, Key key, JSValue value, JSValue receiver, bool strict);
/// The proxy of `new Proxy(target, handler)`; the exception marker where one of them is no object.
JSValue makeProxy(VM& vm, JSValue target, JSValue handler);
FastNative proxyCtorNative() noexcept;
/// What `p.key` (`which` is `TrapSet::kGet`), `p.key = value` (`kSet`: whether it was stored) or `key in p` gives once the trap
/// has answered `answer`: the exception marker where the target does not let it.
JSValue trapAnswered(VM& vm, JSObject* proxy, Key key, JSValue answer, JSValue value, TrapSet::Which which);
/// `Op::ProxyPart`: of the proxy `v` its `get` trap (`which` 0), handler (1) or target (2), borrowed; else undefined.
JSValue proxyPart(VM& vm, JSValue v, unsigned which) noexcept;
/// `Op::TrapResult`: whether the target of `proxy` lets a `get` trap answer anything for `key`, found with nothing run or made;
/// and the check in full of its answer `result`, false with the TypeError pending.
bool trapAnswersFreely(VM& vm, JSValue proxy, Key key) noexcept;
bool checkGetTrap(VM& vm, JSObject* proxy, Key key, JSValue result);
/// 1 yes, 0 no, -1 an exception is pending.
int proxyHas(VM& vm, JSObject* proxy, Key key);
int proxyDelete(VM& vm, JSObject* proxy, Key key, bool strict);
/// GetFunctionRealm of a new target whose `prototype` is no object, where it can fail: false with a TypeError pending when
/// `fn` is a revoked proxy, or a bound function or a proxy of one.
bool functionRealm(VM& vm, JSValue fn);

/// A typed array: a window on an ArrayBuffer. `data` points into the buffer, which this holds a count of; the buffer
/// does not move (the buffers of this core do not resize), so the pointer stays good.
/// A typed array made with a length has no ArrayBuffer object until something asks for it (`VM::bufferOfTyped`): until
/// then `buffer` is undefined and `data` is its own, `fixedLength` elements from the payload pool.
struct JSTypedArray : JSObject
{
    std::uint8_t* data;
    std::uint32_t length;  ///< elements
    ElemKind kind;
    JSValue buffer;        ///< the ArrayBuffer object, counted; undefined while the bytes are the typed array's own
    std::uint32_t byteOffset;
    std::uint32_t fixedLength;  ///< the length it was made with
    bool tracking;              ///< made without a length on a resizable buffer: it follows the buffer's size
    bool rested;                ///< optimized code rests on where its bytes are, and on its length (`VM::restOnBytes`)

    /// Whether the bytes are its own: no ArrayBuffer object was made for them yet.
    bool ownsBytes() const noexcept { return data && buffer.isUndefined(); }
    /// How many bytes its own store was allocated with.
    std::size_t ownBytes() const noexcept
    {
        const std::size_t n = std::size_t(fixedLength) * kElemSize[std::size_t(kind)];
        return n ? n : 1;
    }
};
static_assert(sizeof(JSTypedArray) == 64, "a typed array's cell stays in its size class");
/// Whether `o` is a typed array on an immutable ArrayBuffer (`ObjClass::FixedTypedArray`).
inline bool immutableView(const JSObject* o) noexcept { return o->h.cls == std::uint8_t(ObjClass::FixedTypedArray); }

/// What the wrapper object of a primitive (`new Number(1)`, `Object('x')`) keeps: the primitive.
/// A promise. It has no slots in place: a property of its own is rare, and goes to its slot buffer. A settled one holds its
/// result; a pending one its first reaction, where it has one (most have no more; the ones after it are in `PromiseMore`).
struct JSPromise : JSObject
{
    enum State : std::uint8_t { Pending, Fulfilled, Rejected };
    JSValue first;                ///< the result, or the promise `then` made (`Reaction::derived`); undefined before that
    JSValue onFulfilled, onRejected;  ///< of a reaction, else undefined

    // `own8`: the state in bits 0 and 1, then these; `own16` is the last pair of resolve and reject functions that ran (each
    // pair has the next number, from 1). A pair is made only after the one before it ran (the constructor's, then one for
    // each thenable it is resolved with), so a pair whose number is this or below has run: the "already resolved" record of
    // the specification, with no cell.
    static constexpr std::uint8_t kHandled = 4;
    static constexpr std::uint8_t kReaction = 8;    ///< pending, with a reaction in the cell
    static constexpr unsigned kJobShift = 4;        ///< its `Reaction::job`
    State state() const noexcept { return State(h.own8 & 3); }
    bool handled() const noexcept { return (h.own8 & kHandled) != 0; }
    JSValue result() const noexcept { return state() == Pending ? JSValue::undefined() : first; }
    void settled(State s, JSValue v) noexcept
    {
        first = v;
        onFulfilled = onRejected = JSValue::undefined();
        h.own8 = std::uint8_t((h.own8 & kHandled) | s);
        if (v.isCell())
            vmOf(this).writeBarrier(this);
    }
};
static_assert(sizeof(JSPromise) == 48, "a promise is as small as a size class");

struct PrimitiveBox : NativeState
{
    JSValue value = JSValue::undefined();
    ~PrimitiveBox() override { release(value); }
    void values(Vec<JSValue>& out) const override { out.push_back(value); }
    void clear(VM&) noexcept override
    {
        release(value);
        value = JSValue::undefined();
    }
};

/// What a proxy's object keeps: where its operations go when its handler has no trap, and the handler (null once revoked).
struct ProxyState
{
    JSValue target = JSValue::undefined();
    JSValue handler = JSValue::undefined();
    /// Where the handler has its traps, good while the handler has the shape it names. Null: not known. (Owned by the VM.)
    const TrapSet* traps = nullptr;
};
/// A proxy that is no function. It has no slots in place, and until it gets a property of its own (a private name) its
/// `Rare`, with an empty dictionary, is the one all of them share (`VM::proxyShared`).
struct JSProxy : JSObject
{
    ProxyState state;
};
static_assert(sizeof(JSProxy) == 48, "a proxy is as small as a size class");
/// What a proxy that is a function has as `Rare::ext`.
struct FunctionProxy : NativeState
{
    ProxyState state;
    void clear(VM&) noexcept override { state = ProxyState(); }
    void values(Vec<JSValue>& out) const override
    {
        out.push_back(state.target);
        out.push_back(state.handler);
    }
};
/// (Asked of every object a property is looked for in.)
inline ProxyState* proxyOf(JSObject* o) noexcept
{
    if (o->cls() == ObjClass::Proxy)
        return &static_cast<JSProxy*>(o)->state;
    if (o->cls() == ObjClass::Function && (o->h.flags & cellflags::kHasRare))
        return proxyOfRare(o);
    return nullptr;
}

/// What an ArrayBuffer's object keeps (in its `Rare::ext`).
/// The typed arrays on a buffer: the first two are kept in place, since a buffer almost always has one.
class ViewList
{
public:
    bool empty() const noexcept { return !n_; }
    JSTypedArray** begin() noexcept { return data(); }
    JSTypedArray** end() noexcept { return data() + n_; }
    void push_back(JSTypedArray* v)
    {
        if (n_ < 2) {
            inline_[n_++] = v;
        } else {
            if (n_ == 2)
                heap_.assign(inline_, inline_ + 2);
            heap_.push_back(v);
            ++n_;
        }
    }
    /// Keeps those that `lives` is true of; whether there are any.
    template <class F>
    bool keep(F lives) noexcept
    {
        JSTypedArray** const from = data();
        std::size_t kept = 0;
        for (std::size_t i = 0; i < n_; ++i)
            if (lives(from[i]))
                from[kept++] = from[i];
        if (n_ > 2) {
            if (kept <= 2) {
                std::copy(from, from + kept, inline_);
                heap_.clear();
            } else {
                heap_.resize(kept);
            }
            if (heap_.capacity() > 64 && heap_.capacity() > 4 * kept)
                heap_.shrink_to_fit();
        }
        n_ = kept;
        return kept != 0;
    }

private:
    JSTypedArray** data() noexcept { return n_ <= 2 ? inline_ : heap_.data(); }
    JSTypedArray* inline_[2] = {nullptr, nullptr};
    Vec<JSTypedArray*> heap_;
    std::size_t n_ = 0;
};

struct BufferState : NativeState
{
    std::uint8_t* data = nullptr;
    std::size_t size = 0;      ///< the byte length
    std::size_t capacity = 0;  ///< what `data` holds: the size, or the maximum of a resizable buffer
    bool resizable = false;
    bool detached = false;
    bool shared = false;       ///< a SharedArrayBuffer
    bool immutable = false;    ///< its bytes never change, and it is not resized or detached
    VM* vm = nullptr;
    /// Bytes the host owns (`Context::newArrayBuffer` with a release function): given back through `release(data, owner)`
    /// when the buffer dies or is detached, not to the payload pool.
    void (*release)(void* data, void* owner) = nullptr;
    void* owner = nullptr;
    /// The typed arrays on this buffer, to follow a resize or a detach. Those that die leave it at the next collection
    /// (`VM::viewed_`).
    ViewList views;
    ~BufferState() override;
    /// Give the bytes back, to the pool or to their host owner; the buffer has none afterwards.
    void dropBytes() noexcept;
    /// Give each view the length the current size leaves it (none when it no longer fits, or the buffer is detached).
    void refreshViews() noexcept;
};

/// A DataView's (`Rare::ext`).
struct ViewState : NativeState
{
    JSValue buffer = JSValue::undefined();
    std::uint32_t offset = 0, length = 0;
    bool tracking = false;  ///< made without a length on a resizable buffer: it follows the buffer's size
    ~ViewState() override { release(buffer); }
    void clear(VM&) noexcept override
    {
        release(buffer);
        buffer = JSValue::undefined();
        length = 0;
    }
    void values(Vec<JSValue>& out) const override { out.push_back(buffer); }
};

struct Box
{
    /// In `h.aux`: how often the variable was written (`kWrites`, as far as the runtime saw it), that optimized code takes its
    /// value for a constant (`kWatched`: the next write moves `VM::globalEpoch`), or that one did and was wrong.
    static constexpr std::uint8_t kWrites = 3, kWatched = 4, kNotConstant = 8;
    CellHeader h;
    JSValue value;
};
static_assert(sizeof(Box) == 24, "");

struct GetterSetter
{
    CellHeader h;
    JSValue getter;
    JSValue setter;
};
static_assert(sizeof(GetterSetter) == 32, "");

struct JSFunction : JSObject
{
    enum Flags : std::uint32_t
    {
        kLazyProps = 1,     ///< `length`, `name`, `prototype` not made yet
        kConstructor = 2,
        /// (The bit under the realm's: compiled code tests both at once, `JSFunction::kNative | JSFunction::kRealmMask`.)
        kNative = 1u << 23,
        /// A native that runs no script when its receiver and its arguments are no objects (it may allocate and throw).
        kTame = 4,
        kTypedCtor = 8,   ///< a typed array's constructor (its kind + 1 in its native data): `new` gives it no `this`
        kBound = 16,      ///< made by `bind`: `instanceof` asks what it is bound to
        /// A native that runs no script, throws no C++ exception, reads neither `VM::newTarget` nor `VM::nativeCallee` and
        /// answers no cell: compiled code calls it straight, without `scriptVmJitNative` around it.
        kLeaf = 32,
        /// A native constructor that checks its arguments before it reads the `prototype` of a new target that is not
        /// itself: `VM::construct` gives it no `this` then, and it makes one when it needs it (`bi::lateThis`).
        kLateThis = 64,
        /// The object with the [[IsHTMLDDA]] slot of the language's Annex B (`host::newHtmlDDA`): `undefined` to `typeof`,
        /// false as a boolean, loosely equal to null and to undefined. Only the runtime's functions know: a context that
        /// can have one makes no native code (`Context::Options::htmlDDA`).
        kHtmlDDA = 128,
        /// Of a class: a call without `new` works as one of an old constructor function (`VM::callClass`). (The bit is one of a
        /// native's, `kPairMask`.)
        kCallable = 1u << 22,
    };
    /// A promise's resolve or reject function has the number of its pair in the bits from here (`JSPromise`).
    static constexpr unsigned kPairShift = 8;
    static constexpr std::uint32_t kPairMask = 0x7FFF;
    /// The number of the function's realm is in the bits from here: the realm whose global object and built-in objects
    /// its code sees (`VM::realmBits` has the bits of the realm that runs).
    static constexpr unsigned kRealmShift = 24;
    static constexpr std::uint32_t kRealmMask = 0xFFu << kRealmShift;
    CodeBlock* code;  ///< (set by `setCode`)
    std::uint32_t flags;
    /// What function this is, whichever copy of its block it runs (`CodeBlock::rootUid`): what compiled code compares. 0 for a
    /// native function, and past 2^32 blocks.
    std::uint32_t root;

    /// The most variables a closure keeps in its cell (a cell is a small slot of the heap). A closure of more keeps them
    /// in an array of their own, and the cell has the pointer to it: no compiled code runs or takes in the code of such a
    /// function, as compiled code reads the variables in the cell.
    static constexpr std::uint32_t kInlineUpvals = std::uint32_t((mem::LocalHeap::kMaxSmall - 40) / 8);
    /// How many variables of the functions around it a closure has (`CellHeader::own16`).
    std::uint32_t nUpvals() const noexcept { return h.own16; }
    void setCode(CodeBlock* c) noexcept;
    static bool outOfLine(std::size_t upvals) noexcept { return upvals > kInlineUpvals; }
    Box** upvals() noexcept
    {
        Box** at = reinterpret_cast<Box**>(reinterpret_cast<char*>(this) + sizeof(JSFunction));
        return outOfLine(nUpvals()) ? *reinterpret_cast<Box***>(at) : at;
    }
    static std::size_t bytesFor(std::uint32_t upvals) noexcept { return sizeof(JSFunction) + 8u * (outOfLine(upvals) ? 1u : upvals); }
};
static_assert(sizeof(JSFunction) == 40, "");

inline JSObject* asObject(JSValue v) noexcept
{
    return reinterpret_cast<JSObject*>(v.asCell());
}
inline bool isObject(JSValue v) noexcept
{
    return v.isCell() && isVmCell(v.asCell()) && kindOf(v.asCell()) == Kind::Object;
}
/// Whether the elements of an array (and the properties of any object) are frozen: `kFrozen` on an array may be for
/// its `length` alone (`Rare::lengthFixed`).
inline bool elementsFrozen(const JSObject* o) noexcept
{
    if (!(o->h.flags & cellflags::kFrozen))
        return false;
    const Rare* r = const_cast<JSObject*>(o)->rare();
    return !(r && r->lengthFixed);
}
/// An object with the elements of a `JSArray`: an array, or the `arguments` of a call.
inline bool hasElems(const JSObject* o) noexcept
{
    return o->cls() == ObjClass::Array || o->cls() == ObjClass::Arguments;
}

/// The primitive a wrapper object of class `cls` stands for; anything else as it is.
inline JSValue unwrapped(JSValue v, ObjClass cls) noexcept
{
    if (isObject(v) && asObject(v)->cls() == cls)
        if (Rare* r = asObject(v)->rare(); r && r->ext)
            return static_cast<PrimitiveBox*>(r->ext)->value;
    return v;
}

inline bool hasElems(JSValue v) noexcept
{
    return isObject(v) && hasElems(asObject(v));
}

inline bool isArray(JSValue v) noexcept
{
    return isObject(v) && asObject(v)->cls() == ObjClass::Array;
}
/// IsArray of a value that is no proxy: an array, or one that became sparse (`makeSparse`).
inline bool isArrayExotic(JSValue v) noexcept
{
    return isObject(v) && (asObject(v)->cls() == ObjClass::Array || asObject(v)->cls() == ObjClass::SparseArray);
}
/// Whether `f` is a function of a realm other than the one that runs: a call of it goes through `VM::callAcross`.
inline bool otherRealm(const VM& vm, const JSFunction* f) noexcept
{
    return ((f->flags ^ vm.realmBits) & JSFunction::kRealmMask) != 0;
}

inline bool isFunction(JSValue v) noexcept
{
    return isObject(v) && asObject(v)->cls() == ObjClass::Function;
}
inline bool isHtmlDDA(JSValue v) noexcept
{
    return isFunction(v) && (static_cast<JSFunction*>(asObject(v))->flags & JSFunction::kHtmlDDA);
}
inline JSValue toJSValue(const JSObject* o) noexcept
{
    return JSValue::cell(reinterpret_cast<CellPtr>(const_cast<JSObject*>(o)));
}

// ---- property access through the prototype chain (property.cpp) ----

/// `base[key]`, as an owned value. Primitives read through their prototypes; an accessor is called through
/// `VM::callHook`. The exception sentinel, with `vm.exception` set, when a getter throws or `base` is nullish.
JSValue getProperty(VM& vm, JSValue base, Key key);
/// What a construction by `f` runs: past the constructors of classes that have none of their own and no fields, which would
/// only pass the arguments on, the first that does something.
JSFunction* constructorToRun(VM& vm, JSFunction* f);
/// A class with no constructor of its own over a built-in one (`class M extends Array {}`): the built-in its `super(...args)`
/// calls with the same arguments and `new.target`, or null.
JSFunction* builtinUnderImplicit(VM& vm, JSFunction* f);
/// `new f(...args)` of a typed array's constructor `f` with `proto` for what it makes: of a length, of a whole buffer, of a
/// buffer with an offset and a length that are whole numbers and fit, or of an array of numbers. No code runs. A hole when it
/// has to be made the long way, which also says what is wrong.
JSValue newTypedQuick(VM& vm, JSObject* proto, JSFunction* f, const JSValue* args, std::uint32_t argc);
/// The same by the megamorphic table where that knows: for a read the runtime makes often of few names.
JSValue getPropertyMega(VM& vm, JSValue base, Key key);
/// The value `key` reads on `o` by the megamorphic table, when it says (borrowed); and after a read, the table told of it.
bool megaGet(VM& vm, JSObject* o, Key key, JSValue* out) noexcept;
/// The same, and where the table does not know: by looking, when it is a plain read; one that comes again is learned.
bool megaReadPlain(VM& vm, JSObject* o, Key key, JSValue* out) noexcept;
/// How `o` becomes a primitive value, where its shape and its prototypes say it all (`TextPlan`); null otherwise.
const struct TextPlan* textPlanOf(VM& vm, JSObject* o) noexcept;
/// `o.key = v` when that writes a data property of `o`'s own or adds one, with nothing of the program's run: by the megamorphic
/// table, which learns it. False with nothing done otherwise.
bool megaPut(VM& vm, JSObject* o, Key key, JSValue v) noexcept;
/// `a[index] = value` for an element that is there, a hole or the next one; false with nothing done where something else than the array
/// has a say.
bool putElement(VM& vm, JSArray* a, std::uint32_t index, JSValue value) noexcept;
/// Whether the table's answer for `key` on `o` is that of a getter: with another receiver it may be another.
bool megaByGetter(const VM& vm, const JSObject* o, Key key) noexcept;
/// The accessor (a `GetterSetter`) that `key` is on `o`, its own or a prototype's, as far as a cache can say
/// (`VM::accessors`); null otherwise.
GetterSetter* accessorOf(VM& vm, JSObject* o, Key key) noexcept;
/// The same as far as `VM::accessors` has it.
inline GetterSetter* knownAccessor(VM& vm, JSObject* o, Key key) noexcept
{
    const AccessorEntry& e = vm.accessors[VM::megaSlot(o->h.shape, key) % std::size(vm.accessors)];
    return e.shape == o->h.shape && e.key == key && (!e.validity || e.validity->valid)
               ? reinterpret_cast<GetterSetter*>((e.holder ? e.holder : o)->slotAt(e.index)->asCell())
               : nullptr;
}
/// Calls the getter or setter `fn`, held while it runs: it may delete or replace the property that holds it.
JSValue callAccessor(VM& vm, JSValue fn, JSValue self, const JSValue* args, std::uint32_t argc);
/// Whether the accessor `pair` has a getter the table can answer for: `get x() { return this.name; }` (`name`), or one constant (`value`).
bool plainGetter(VM& vm, JSValue pair, Key* name, JSValue* value) noexcept;
/// `o` gains the `n` properties `names`, from slot `first` on, all of them in place: the megamorphic store cache keeps the step
/// under `key`. `v` is the value of the first; the caller stores the others next. False with nothing done when an add is no plain one.
bool megaPutRun(VM& vm, JSObject* o, Key key, const Key* names, std::uint32_t n, std::uint32_t first, JSValue v) noexcept;
void megaLearnRead(VM& vm, JSObject* o, Key key) noexcept;
void megaLearnAgain(VM& vm, JSObject* o, Key key) noexcept;
/// The message of a read of a property of null or undefined, naming the property as V8 does: "Cannot read properties of
/// undefined (reading 'x')". `key` is a property key or the value an element read was given.
std::string nullishReadMessage(JSValue base, JSValue key);
/// `base[key] = value` (the caller keeps its count of `value`). False when the store is refused, with `vm.exception`
/// set if `strict` or a setter threw.
bool setProperty(VM& vm, JSValue base, Key key, JSValue value, bool strict = true);
bool hasProperty(VM& vm, JSValue base, Key key);
/// A read that starts at `start` and calls getters with `receiver` as `this`: what `super.x` does.
JSValue getPropertyFrom(VM& vm, JSObject* start, JSValue receiver, Key key);
/// `start[index]` without making the index's name, when the name is in no table (so no object has it by name): true with
/// `*out` owned, and `*found` whether something on the way has it. False when the ordinary read is needed (the name
/// exists, or a proxy is on the way).
bool readAbsentIndex(VM& vm, JSObject* start, std::uint32_t index, JSValue* out, bool* found = nullptr);
bool deleteProperty(VM& vm, JSValue base, Key key, bool strict = true);
/// Define an own property of an object (`Object.defineProperty` for a data property or an accessor).
bool defineOwn(VM& vm, JSObject* object, Key key, JSValue value, std::uint8_t attrs);
/// Move the element at `index` of an array to a property of its own (by name, behind a hole), so that its attributes can change.
bool demoteIndexElement(VM& vm, JSArray* a, std::uint32_t index, Key key);
/// An arguments object has `callee` (of a function that is not sloppy: the accessor that throws) and `Symbol.iterator`
/// as its own properties. Until something asks about its own properties or changes one of the two, they are on a
/// prototype of the engine's between the object and `Object.prototype` (`protos.arguments`). This makes them the
/// object's own, and `Object.prototype` its prototype.
void ownArgumentsProps(VM& vm, JSObject* o);
/// Whether `o` is an arguments object that has those two on the engine's prototype still, and `key` is one of them.
inline bool argumentsKeyIsInherited(VM& vm, const JSObject* o, Key key) noexcept
{
    return (o->cls() == ObjClass::Arguments) && (key == vm.atoms.callee || key == vm.atoms.symIterator) &&
           vm.isIntrinsic(o->proto(vm), &Intrinsics::arguments);
}
/// The Uint32 that ArraySetLength makes of `value`: false with a RangeError (or what the conversion threw) pending.
bool arrayLengthOf(VM& vm, JSValue value, std::uint32_t* out);
/// An arguments object's `length` is an ordinary property, and an index at or past it does not move it: before either
/// is written, `a` becomes `SlowArguments`, its elements and `length` properties kept by name. False when frozen.
bool slowArguments(VM& vm, JSArray* a);
/// An array (of class `Array`) becomes a `SparseArray`: its elements and `length` are properties kept by name from here
/// on. For an index or a `length` further past the end than `JSArray::kMaxDenseGap`.
void makeSparse(VM& vm, JSArray* a);
/// The `length` of a `SparseArray`.
std::uint32_t sparseLength(VM& vm, JSObject* o);
/// Before a `SparseArray` gets a property `key` it does not have: `length` moves past an index at or above it. False,
/// with nothing done, when that `length` is read-only.
bool sparseGrows(VM& vm, JSObject* o, Key key);
/// ArraySetLength of a `SparseArray` whose `length` is writable, with the Uint32 in hand: false (a TypeError when
/// `strict`) when an element that is not configurable stops it.
bool setSparseLength(VM& vm, JSObject* o, std::uint32_t wanted, bool strict);
/// `a[index] = value` for an index too far past the end of `a` (which becomes a `SparseArray` if it is none): takes the
/// count `value` carries.
bool sparseStore(VM& vm, JSArray* a, std::uint32_t index, JSValue value);
/// Whether a write of `key` to the `Arguments` object `a` needs `slowArguments` first.
bool argumentsWriteGoesSlow(VM& vm, const JSArray* a, Key key) noexcept;
bool defineAccessor(VM& vm, JSObject* object, Key key, JSValue getter, JSValue setter, std::uint8_t attrs);
/// The canonical array index a property name spells, if it does.
bool arrayIndexOf(Key key, std::uint32_t* index) noexcept;
/// Whether a string starts with a digit, as every array index does.
inline bool startsAsIndex(Key key) noexcept
{
    const auto* const s = asStringCell(key);
    return s->length != 0 && !s->isRope() && s->text()[0] >= u'0' && s->text()[0] <= u'9';
}
/// CanonicalNumericIndexString: a property name that is what the number it spells prints as (or "-0").
bool canonicalNumericIndex(Key key, double* out) noexcept;
/// Whether `n` is an integer index of the typed array as it is now.
bool validTypedIndex(const JSTypedArray* t, double n) noexcept;

}  // namespace vm
}  // namespace internal
}  // namespace script
