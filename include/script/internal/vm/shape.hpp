// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Shapes: what objects with the same properties added in the same order share. A shape names the last property added,
// its parent, and the prototype, so one compare of an object's shape id validates the
// object and its prototype together. An object has no prototype field.
#pragma once

#include <cstdint>
#include <memory>

#include "base/hash.hpp"
#include "script/internal/common.hpp"
#include "script/internal/vm/cell.hpp"

namespace script {
namespace internal {
namespace vm {

struct VM;
struct JSObject;
struct Shape;

/// A property name: an interned string or a symbol, compared by address.
using Key = detail::GCObject*;

namespace attr {
inline constexpr std::uint8_t kWritable = 1;
inline constexpr std::uint8_t kEnumerable = 2;
inline constexpr std::uint8_t kConfigurable = 4;
/// The slot holds a pointer to a `GetterSetter` cell.
inline constexpr std::uint8_t kAccessor = 8;
inline constexpr std::uint8_t kDefault = kWritable | kEnumerable | kConfigurable;
}  // namespace attr

inline constexpr std::uint32_t kNoShape = 0;
inline constexpr std::uint32_t kDefaultMaxShapes = 1u << 20;
/// Shape ids a context can hand out over its life: ids of shapes that died with their prototype are not used again (a cache
/// may still name one), so a program that makes short-lived prototypes in a loop spends them. Only the table's address
/// space is reserved up front; its pages are committed as the ids are used.
inline constexpr std::uint32_t kShapeIdSpace = 1u << 23;
/// A shape id is the table index in its low 23 bits and, above them, how many times that index has been used before: a cache
/// or compiled code that names the id of a dead shape never matches the shape that takes its place in the table.
inline constexpr std::uint32_t kShapeIndexBits = 23;
inline constexpr std::uint32_t kShapeIndexMask = kShapeIdSpace - 1;
/// Properties an object may have before it becomes a dictionary instead of growing its shape tree.
inline constexpr std::uint32_t kMaxFastProperties = 512;
/// The same for a prototype: what the sites of a program read and call through is a tree, however many methods a class has.
inline constexpr std::uint32_t kMaxPrototypeProperties = 4096;
/// A plain object of this many properties that gains one more whole number for a name becomes a dictionary (`Dictionary::ints`).
inline constexpr std::uint32_t kTableNames = 16;
/// Properties an object may have when it changes prototype and keeps a shape of the new tree (they are replayed there).
inline constexpr std::uint32_t kMaxReplayedProperties = 64;
/// Shapes with this many properties or fewer find one by walking the parent chain.
inline constexpr std::uint32_t kScanLimit = 8;
/// Transitions out of one shape for names made at run time (not spelled in a program's source) before the objects
/// that would add another become dictionaries; and `kScanLimit` of them once a program has `kManyShapes`.
inline constexpr std::uint32_t kMaxRuntimeTransitions = 128;
inline constexpr std::uint32_t kManyShapes = 1u << 16;
/// And for names a program's source spells: as many as a program has, but a host that evaluates source after source,
/// each with names of its own, would otherwise keep a shape for every one of them for as long as the VM lives.
inline constexpr std::uint32_t kMaxSourceTransitions = 4096;

/// An open-addressed table of 32-bit entries, where 0 is empty and anything else is an index plus one into an array the
/// owner keeps. Storage only: the owner hashes and compares.
class IndexTable
{
public:
    // (A shape's index of its transitions: from the payload pool.)
    static void* operator new(std::size_t bytes) { return PoolAlloc<char>().allocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), bytes); }
    bool empty() const noexcept { return slots_.empty(); }
    void clear() noexcept
    {
        slots_.clear();
        slots_.shrink_to_fit();
        used_ = 0;
    }
    /// Make room for `entries` without a rebuild; the owner re-inserts everything.
    void reset(std::size_t entries)
    {
        slots_.assign(base::tableSizeFor(entries * 2, 8), 0);
        used_ = 0;
    }
    std::size_t capacity() const noexcept { return slots_.size(); }
    std::size_t size() const noexcept { return used_; }
    template <class Match>
    std::uint32_t find(std::size_t hash, Match&& match) const noexcept
    {
        if (slots_.empty())
            return 0;
        const std::size_t mask = slots_.size() - 1;
        for (std::size_t i = hash & mask;; i = (i + 1) & mask) {
            const std::uint32_t s = slots_[i];
            if (!s)
                return 0;
            if (match(s - 1))
                return s;
        }
    }
    /// Insert `index`; false when the table is too full and the owner must rebuild it larger.
    bool insert(std::size_t hash, std::uint32_t index) noexcept
    {
        if ((used_ + 1) * 2 > slots_.size())
            return false;
        const std::size_t mask = slots_.size() - 1;
        std::size_t i = hash & mask;
        while (slots_[i])
            i = (i + 1) & mask;
        slots_[i] = index + 1;
        ++used_;
        return true;
    }

private:
    Vec<std::uint32_t> slots_;
    std::size_t used_ = 0;
};

inline std::uint64_t keyBit(Key key) noexcept
{
    return std::uint64_t(1) << (base::hashPointer(key) & 63);
}

struct Transition
{
    Key key;
    std::uint8_t attrs;
    Shape* next;
};

/// The transitions of a shape, in the order they were made. Most shapes have one at most, which is the shape itself that comes next: it
/// knows its key.
class Transitions
{
public:
    Transitions() noexcept = default;
    Transitions(const Transitions&) = delete;
    Transitions& operator=(const Transitions&) = delete;
    ~Transitions()
    {
        if (one_ && !(one_ & kOne)) {
            many()->~Many();
            PoolAlloc<Many>().deallocate(many(), 1);
        }
    }
    std::size_t size() const noexcept { return one_ & kOne ? 1 : one_ ? many()->list.size() : 0; }
    bool empty() const noexcept { return !one_; }
    Transition operator[](std::size_t i) const noexcept;
    /// The shape of transition `i`, which is not looked at.
    Shape* next(std::size_t i) const noexcept { return one_ & kOne ? reinterpret_cast<Shape*>(one_ - kOne) : many()->list[i].next; }
    void push_back(const Transition& t);
    /// The index of the transitions by name, kept past `kScanLimit` of them (few shapes have that many): null with one or none.
    std::unique_ptr<IndexTable>* index() const noexcept { return one_ && !(one_ & kOne) ? &many()->index : nullptr; }

private:
    static constexpr std::uintptr_t kOne = 1;
    struct Many
    {
        LeanVec<Transition> list;
        std::unique_ptr<IndexTable> index;
    };
    Many* many() const noexcept { return reinterpret_cast<Many*>(one_); }
    std::uintptr_t one_ = 0;  ///< with `kOne` that shape, else a `Many*` or 0
};

struct Entry
{
    Key key;
    std::uint8_t attrs;
};

/// An object's own properties once it has left the shape tree: in insertion order, deleted ones left as holes so slot
/// indexes stay put, found through a hash table.
struct Dictionary
{
    Vec<Entry> entries;  ///< index = slot index; a null key is a hole
    IndexTable table;    ///< empty up to `kScanLimit` entries
    std::uint64_t keyBits = 0;  ///< the `keyBit` of every key it has, and maybe of some it had
    std::uint32_t live = 0;
    /// Cleared when it gains a key: the megamorphic table's entries that read a prototype's property through it hold it.
    struct ValidityCell* absent = nullptr;
    std::uint16_t misses = 0;  ///< reads an inline cache could not take: a dictionary read often is worth caching
    std::uint8_t changes = 0;  ///< times a cached shape had to be given up (a key moved or went)

    /// Where the properties are whose names are whole numbers, for an object used as a table of them (`JSObject::intSlot`): for each
    /// n below `intCount`, `ints[n]` is 0 when there is no property n, k + 1 when it is in slot k of those out of line, and ~k when
    /// it is in slot k in place. All properties so named are data that can be written and deleted: with another one there is no
    /// `ints`.
    std::uint32_t* ints = nullptr;
    std::uint32_t intCount = 0;
    std::uint32_t intKeys = 0;    ///< with `ints`: all properties so named, past `intCount` too
    std::uint32_t intFar = 0;     ///< with `ints`: how many of those are past `intCount`
    std::uint32_t intTried = 0;   ///< `live` when `ints` was last asked for
    std::uint8_t intAsks = 0;
    std::uint8_t intInside = 0;   ///< with `ints`: the object's slots in place
    Dictionary() = default;
    Dictionary(const Dictionary&) = delete;
    Dictionary& operator=(const Dictionary&) = delete;
    ~Dictionary() { dropInts(); }
    /// Make `ints` as the entries are now. There is none after it when most of the numbers are far apart, or there is no memory.
    void indexInts() noexcept;
    void dropInts() noexcept;
    /// Whether `ints` has every property there is: the names in their order are then the numbers in theirs, and all are plain data.
    bool allInts() const noexcept { return ints && !intFar && intKeys == live; }
    /// `f` with the slot of each, in that order.
    template <class F>
    void eachInt(F&& f) const
    {
        for (std::uint32_t n = 0; n < intCount; ++n)
            if (const auto at = std::int32_t(ints[n]))
                f(at < 0 ? std::uint32_t(~at) : std::uint32_t(at) - 1 + intInside);
    }

    mutable std::uint32_t last = 0;  ///< the slot index found last

    /// The slot index of `key`, or -1. The entry found last and the one after it are looked at first: names are mostly read
    /// in the order they were added (`for (k in o) o[k]`), and the index is all over memory.
    std::int32_t find(Key key) const noexcept
    {
        for (std::uint32_t i = last; i < last + 2 && i < entries.size(); ++i)
            if (entries[i].key == key) {
                last = i;
                return std::int32_t(i);
            }
        if (!(keyBits & keyBit(key)))
            return -1;
        if (table.empty()) {
            for (std::uint32_t i = 0; i < entries.size(); ++i)
                if (entries[i].key == key) {
                    last = i;
                    return std::int32_t(i);
                }
            return -1;
        }
        const std::uint32_t slot = table.find(base::hashPointer(key), [&](std::uint32_t i) { return entries[i].key == key; });
        if (!slot)
            return -1;
        last = slot - 1;
        return std::int32_t(last);
    }
    /// Append; the caller has checked `key` is absent.
    std::uint32_t add(Key key, std::uint8_t attrs);
    /// The same with `ints`, where `key` is the name of the number `n`: a plain property.
    std::uint32_t addInt(Key key, std::uint32_t n);
    void erase(std::uint32_t index) noexcept;
    void rebuild();

private:
    std::uint32_t append(Key key, std::uint8_t attrs);
    void gainInt(std::uint32_t n, std::uint32_t index) noexcept;
    void intAt(std::uint32_t n, std::uint32_t index) noexcept { ints[n] = index < intInside ? ~index : index - intInside + 1; }
    std::uint32_t intsMost() const noexcept { return 8 * intKeys + 64; }  ///< of the length of `ints`
};

struct Shape
{
    enum Flags : std::uint8_t
    {
        kDictionary = 1,  ///< a dictionary's: inline caches never cache it unless `kCachedDict` (private to one object then)
        kHasTable = 2,    ///< `table` and `lookup` are built
        kRoot = 4,
        /// Property 2 is `prototype`, a data property: `new` of a function of this shape reads it there. Shapes grown from
        /// one keep it (a property is never taken away from the middle of a shape).
        kProtoAt2 = 8,
        /// A dictionary an inline cache may hold: its own keys keep their slots for as long as it has this id (a key that
        /// goes, moves or changes its attributes gives the object a new one), and the id is never given out again.
        kCachedDict = 16,
        kIndexNames = 64,  ///< one of its names is an array index
        kOwnRoot = 32,  ///< the root of one object's own tree (`VM::ownTree`): no other object gets it
        /// The dictionary shape of every object of one root that is a dictionary no cache holds (`VM::sharedDictShape`):
        /// such an object needs no id of its own, so becoming a dictionary spends none. Freed with its root.
        kSharedDict = 128,
    };

    std::uint32_t id = 0;
    std::uint32_t count = 0;  ///< properties
    JSObject* proto = nullptr;  ///< counted by the root only
    union
    {
        Shape* parent = nullptr;  ///< not of a root: the shape before `key` (of the tree of `Function.prototype` for one that `moved` made)
        Shape* base;              ///< a root's (`kRoot`): the first root made for `proto`
    };
    Shape* root = nullptr;
    union
    {
        Key key = nullptr;  ///< not of a root: the last property added
        Shape* nextAux;     ///< a root's: the next one of `proto` with another `aux`
    };
    std::uint8_t attrs = 0;
    std::uint8_t flags = 0;
    std::uint8_t runtimeTransitions = 0;
    /// A root's: the inline slots `new` gives an object of its tree, once one has grown past those it was made with
    /// (0 before).
    std::uint8_t slotHint = 0;
    /// The inline slots every object of the shape has: a shape says where each of its properties is. Objects with one
    /// prototype and different numbers of inline slots are in different trees.
    std::uint8_t aux = 0;
    bool hintTried = false;  ///< a first root's: `newSlotsOf` has looked at the text
    /// A first root's: how many slots objects `new` makes need has been seen (`VM::settleSlots`). Before, the first of them get
    /// the most there are, in a tree of their own (`VM::settling_`), and `slotHint` is `kUnsettled`.
    /// 0 before; then one more for each object that had no room left in place, until `slotHint` grows (`JSObject::wantsRoom`).
    union
    {
        std::uint8_t settled = 0;
        std::uint8_t intAsks;  ///< of a shape with `kIndexNames`: reads and stores by whole numbers that went the long way (`askInts`)
    };
    static constexpr std::uint8_t kUnsettled = 1;
    struct FirstMade
    {
        static constexpr unsigned kMost = 16;
        Shape* root = nullptr;      ///< their tree
        JSObject* made[kMost] = {}; ///< (null: gone)
        unsigned n = 0;
    };
    enum Marks : std::uint8_t
    {
        /// One of its properties limits what a proxy's `get` or `set` trap may answer: not configurable, and an accessor or not
        /// writable.
        kPinned = 1,
        /// `for...in` over an object of it, with nothing to list above it, meets its properties in their order, all of them, and
        /// none is an accessor: the name at i is that of slot i.
        kListed = 2,
        /// Whether all of its properties are ordinary data properties with strings for names, once somebody asked (`cloneData`).
        kOrdinary = 4, kNotOrdinary = 8,
        kSymbolNames = 16,  ///< one of its names is a symbol
        /// Optimized code took what a slot of an object of it holds for a constant, or took the object to keep it (`VM::constantSlot`).
        kTaken = 32,
        /// An object left it, or a shape after it, other than by gaining a property: it may come back with other values.
        kLeft = 64,
    };
    std::uint8_t marks = 0;
    union
    {
        /// A first root's: the ids of the roots for 3 inline slots and for `slotHint` (0: none yet), where `new` finds them.
        std::uint32_t auxIds[2] = {};
        /// Of any with properties, of the first 64 slots: those in which an object of this shape got another value, or gets one
        /// by a cached store (`VM::slotReplaced`).
        std::uint64_t replaced;
    };
    /// Of a first root: where the id of its root for `n` inline slots goes, or null.
    std::uint32_t* auxId(std::uint8_t n) noexcept { return n == 3 ? &auxIds[0] : n == slotHint && n > kUnsettled ? &auxIds[1] : nullptr; }
    void hintSlots(std::uint8_t n) noexcept
    {
        slotHint = n;
        auxIds[1] = 0;
    }
    std::uint64_t keyBits = 0;  ///< a bit per key hash: a clear bit means absent
    /// One entry per property, in order, and their index by key: made on the first lookup of a shape past `kScanLimit`. A
    /// shape that adds one property to a shape whose table ends at that shape takes the same table and appends its entry,
    /// so an object that grows by many properties builds one table, not one per shape (the n-squared time and memory of
    /// a namespace object of thousands of names). A shape reads only the entries below its `count`.
    struct Table
    {
        Vec<Entry> entries;
        IndexTable lookup;
    };
    /// What few shapes have: those with a table (`kHasTable`).
    struct More
    {
        std::shared_ptr<Table> table;
        void* jsonKeys = nullptr;
    };
    union
    {
        Shape* dictShape = nullptr;  ///< a root's: its `kSharedDict` shape, once one of its objects became a dictionary
        void* jsonKeys_;             ///< of any other with no `kHasTable` (`jsonKeys`)
        More* more_;                 ///< with `kHasTable`
    };
    Transitions transitions;

    Shape() = default;
    Shape(const Shape&) = delete;
    Shape& operator=(const Shape&) = delete;
    ~Shape()
    {
        if (flags & kHasTable) {
            more_->~More();
            PoolAlloc<More>().deallocate(more_, 1);
        }
    }
    /// What JSON.stringify keeps of the shape (an entry of `VM::jsonShapes`), or null; null for a root.
    void* jsonKeys() const noexcept { return flags & kRoot ? nullptr : flags & kHasTable ? more_->jsonKeys : jsonKeys_; }
    /// Not for a root.
    void setJsonKeys(void* keys) noexcept { (flags & kHasTable ? more_->jsonKeys : jsonKeys_) = keys; }

    bool isDictionary() const noexcept { return (flags & kDictionary) != 0; }
    /// The property index of `key`, or -1; `attrs` receives its attributes. Not for dictionaries (see `Dictionary`).
    std::int32_t indexOf(Key key, std::uint8_t* attrs = nullptr);
    /// The key and attributes of property `index`.
    Entry entryAt(std::uint32_t index);
    /// The shape that has this one's properties plus `key`; null when the tree may not grow any more (too many shapes
    /// or too many run-time names), and the object has to become a dictionary.
    Shape* after(VM& vm, Key key, std::uint8_t attrs);
    /// The shape with the last property's attributes changed.
    Shape* withLastAttrs(VM& vm, std::uint8_t newAttrs);
    /// The shape with the first `n` properties of this one. Null as for `after`.
    Shape* first(VM& vm, std::uint32_t n);
    /// The shape with the properties of `s`, for a prototype just met, of which this is the root: one shape in place of one for each
    /// property, with what is before the last property of `s` before its own (`parent` is then of another tree, and `first` finds
    /// the one of this). Null where that is not to be, and `after` has to make them.
    Shape* moved(VM& vm, const Shape* s);
    /// The shape `after` has made before for `key` with `attrs`, or null. One exists only when this shape lacks `key`.
    Shape* findTransition(Key key, std::uint8_t attrs) const noexcept;

private:
    void buildTable();
    std::shared_ptr<Table> makeTable();
};
static_assert(sizeof(void*) != 8 || sizeof(Shape) == 80, "a shape stays small: programs have them by the hundred thousand");

inline Transition Transitions::operator[](std::size_t i) const noexcept
{
    if (!(one_ & kOne))
        return many()->list[i];
    Shape* const s = next(0);
    return Transition{s->key, s->attrs, s};
}

inline void Transitions::push_back(const Transition& t)
{
    if (!one_) {
        one_ = reinterpret_cast<std::uintptr_t>(t.next) | kOne;
        return;
    }
    if (one_ & kOne) {
        LeanVec<Transition> both;
        both.reserve(2);
        both.push_back((*this)[0]);
        both.push_back(t);
        one_ = reinterpret_cast<std::uintptr_t>(::new (static_cast<void*>(PoolAlloc<Many>().allocate(1))) Many{std::move(both), nullptr});
        return;
    }
    many()->list.push_back(t);
}

}  // namespace vm
}  // namespace internal
}  // namespace script
