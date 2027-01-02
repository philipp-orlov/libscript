// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What every engine allocates: the cell header and the two cell shapes both engines share -- strings and boxes.
//
// Every cell is one allocation with this header in front. Lifetime is
// reference counted, which reclaims the common acyclic case the moment the
// last handle goes away; cycles are found by `ContextImpl::collectCycles`,
// which asks the allocator for the cells it has: no cell carries a list of them.
#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

#include "base/hash.hpp"
#include "script/internal/common.hpp"

namespace script {

namespace detail {

struct GCObject;
/// A collector's worklist: how many cells it holds follows the heap, so the buffer stays out of the process heap.
using GcList = internal::Vec<GCObject*>;

/// What a cell is. The first group is shared, the second belongs to the typed
/// engine, the third to the dynamic one; a cell's group decides which engine
/// the public API asks about it.
enum class CellKind : std::uint8_t
{
    String,
    Box,  ///< a local a closure captured, a `ref` parameter points at, or a boxed `let`

    Instance,    ///< a C# class or boxed struct: header plus field slots
    Array,       ///< a C# array
    Delegate,
    List,        ///< System.Collections.Generic.List<T>
    Dictionary,
    Builder,     ///< System.Text.StringBuilder
    Native,      ///< a C++ object exposed through `Class<T>`, readable by both engines

    BigInt,      ///< a JavaScript bigint
    Symbol,      ///< a JavaScript symbol
};

constexpr bool isTypedCell(CellKind k) noexcept
{
    return k >= CellKind::Instance && k <= CellKind::Builder;
}

// Microsoft's C++ ABI starts a derived class's members after the base's tail padding, not in it. Packing the header to
// 2 leaves it none, so the cells have the layout they have under the Itanium ABI (see the asserts on the offsets).
#if defined(_MSC_VER)
#pragma pack(push, 2)
#endif
/// Header shared by every heap cell.
struct GCObject
{
    std::uint32_t rc = 1;
    std::int32_t gcRef = 0;  ///< cycle collector scratch
    /// Pool slot size in bytes; 0 when the cell came from the general
    /// allocator. Cells with trailing storage can exceed the pool's largest
    /// size class, which is why this is not a 16-bit field.
    std::uint32_t cellBytes = 0;
    std::uint32_t gcBytes = 0;  ///< what this cell was last charged to the heap
    union
    {
        internal::ContextImpl* rt = nullptr;
        GCObject* pendingNext;  ///< past `unlink`, on the list of cells waiting to be destroyed
    };
    // Last and small on purpose: a derived class's first members move into the padding after these, which takes 8 bytes
    // off a string, an instance and an array -- a good part of a small object.
    std::uint8_t gcColor : 1;
    /// Holders do not count references to this: something keeps it for as long as the context lasts.
    std::uint8_t pinned : 1;
    /// Made since the last collection: what a minor collection looks at.
    std::uint8_t young : 1;
    /// In the traced heap (`ContextImpl::traced`): its count says how many holders there are that the collector does not see,
    /// and nothing happens when it reaches zero.
    std::uint8_t traced : 1;
    /// In `ContextImpl::held`, or, of a cell that is not traced, in the vm core's list of such cells (`VM::holdForeign`).
    std::uint8_t listed : 1;
    /// Last, so that the first thing a derived class keeps here comes right after it: native code reads both at once.
    /// Each derived cell sets it in its constructor.
    CellKind kind;

    /// From here on it stays. The count this adds is never given back, so it does not matter what was counted before.
    void pin() noexcept
    {
        if (!pinned) {
            pinned = 1;
            ++rc;
        }
    }

    GCObject() : gcColor(0), pinned(0), young(1), traced(0), listed(0) {}
    GCObject(const GCObject&) = delete;
    GCObject& operator=(const GCObject&) = delete;
    virtual ~GCObject();

    /// Append every cell this one references.
    virtual void children(GcList& out) const { (void)out; }
    /// Drop every outgoing reference. Used to break a proven-dead cycle so
    /// reference counting can finish the job.
    virtual void clearReferences() {}
    virtual std::size_t heapSize() const { return sizeof(GCObject); }
    /// Whether a context with a vm core takes cells of this kind from its traced heap.
    static constexpr bool kTraced = false;
    static constexpr bool kLeaf = false;  ///< and whether such a cell refers to nothing

    /// Tell the heap that this cell's variable-length storage grew. Cells are
    /// charged at allocation, so a container that keeps growing afterwards has
    /// to say so or it would never move the collector.
    void chargeGrowth(std::size_t bytes) noexcept;
    /// Refuse, with `Error(OutOfMemory)`, a growth of `bytes` that would take the heap past its limit. Say it before
    /// the container grows; `chargeGrowth` settles the account afterwards.
    void reserveGrowth(std::size_t bytes);
    /// The same for a vector about to hold `wanted` elements, a no-op while its capacity already covers them.
    template <class Vec>
    void reserveFor(const Vec& v, std::size_t wanted)
    {
        if (wanted > v.capacity())
            reserveGrowth((wanted - v.capacity()) * sizeof(typename Vec::value_type));
    }
    /// Charge whatever `v` reallocated since its capacity was `before`.
    template <class Vec>
    void chargeIfGrown(const Vec& v, std::size_t before) noexcept
    {
        if (v.capacity() > before)
            chargeGrowth((v.capacity() - before) * sizeof(typename Vec::value_type));
    }
};
#if defined(_MSC_VER)
#pragma pack(pop)
#endif

}  // namespace detail

namespace internal {

using detail::CellKind;
using detail::GCObject;
using detail::GcList;

// A string is a cell with a header of its own (`StringCell`), not a `GCObject`: byte 7, which says it is one, is the top
// byte of the table of virtual functions of a `GCObject` (zero) and has the top bit in a cell of the vm core.
inline bool isStringCell(const GCObject* c) noexcept
{
    return (__atomic_load_n(reinterpret_cast<const std::uint8_t*>(c) + 7, __ATOMIC_RELAXED) & 0x40) != 0;
}
inline StringCell* asStringCell(GCObject* c) noexcept { return reinterpret_cast<StringCell*>(c); }
inline const StringCell* asStringCell(const GCObject* c) noexcept { return reinterpret_cast<const StringCell*>(c); }
/// What a cell that is not one of the vm core's is.
inline CellKind cellKind(const GCObject* c) noexcept { return isStringCell(c) ? CellKind::String : c->kind; }

// --------------------------------------------------------- shared cells ---

/// A string: immutable, its characters in the cell itself, so a string is one
/// allocation.
///
/// A long concatenation makes a rope instead: a cell that holds a count of each
/// of its two halves where the characters would be, so `a + b` copies nothing.
/// The first look at its characters copies them once into a buffer of its own
/// and lets the halves go, which makes building a string piece by piece linear.
/// Strings hold no objects, so the counts alone free a rope.
/// The characters of a string that are the host's (`Context::newExternalString`), and how they go back to it.
struct ExternalText
{
    void (*release)(void* data, void* owner);
    void* data;
    void* owner;
    std::size_t charged;  ///< the bytes at `data`, counted in the heap while the record lives
};

struct StringCell
{
    enum Bits : std::uint8_t
    {
        kInSource = 1,   ///< a name some compiled program spells out; there are only as many of those as the source has
        kRope = 2,       ///< its parts (two halves, or more in a traced heap) follow the cell, not yet joined
        kFlattened = 4,  ///< a rope whose characters are in a buffer of its own
        kSlice = 8,      ///< part of another string, whose characters it points into and which it holds a count of
        /// A buffer that only slices show (a string appended to piece by piece): its `length` is how much of its room is
        /// written, and grows with each piece. A slice that ends there is extended by writing past its end.
        /// Of a rope: `wasCut`.
        kAppendable = 16,
        /// One register of a deferred frame holds it, and nothing else: `Op::Append` may write past its end. Every copy of
        /// that register clears this first (`Op::Unshare`).
        kSole = 32,
        /// The characters are bytes in a buffer of its own, each a unit below 256: half the memory of a large text that is
        /// only passed along (base64, hex, a file's ASCII text). The first look at its UTF-16 units widens them into a
        /// buffer of units once (`kFlattened` from then on) and lets the bytes go.
        kLatin1 = 64,
        /// The characters are after the cell and stay as they are: units below 256, none of which JSON.stringify writes as an
        /// escape. It says so the first time.
        kPlainJson = 128,
        kOutOfLine = kRope | kFlattened | kSlice | kLatin1,  ///< the characters are not after the cell: what native code tests
    };
    /// `gcFlags`: `kTag` always, and what `GCObject` keeps in its bits.
    enum : std::uint8_t { kInTraced = 1, kListed = 2, kMarked = 4, kLogged = 8, kTag = 0x40 };
    /// The bytes of its slot or allocation, stored with the top bit set, so that the first word of a string is no shape's
    /// id: compiled code guards on the first word of a cell before it knows that it is an object.
    struct Bytes
    {
        static constexpr std::uint32_t kNoShape = 0x80000000u;
        std::uint32_t word = kNoShape;
        operator std::uint32_t() const noexcept { return word & ~kNoShape; }
        Bytes& operator=(std::uint32_t bytes) noexcept
        {
            word = bytes | kNoShape;
            return *this;
        }
    } cellBytes;                    ///< 0
    std::uint8_t bits = 0;          ///< 4: `Bits`
    bool interned = false;          ///< 5: also present in the context's string table
    std::uint8_t cls_ = 0;          ///< 6: always 0, a plain class, and what `CellKind::String` is: compiled code compares it
    std::uint8_t gcFlags = kTag;    ///< 7
    std::uint32_t rc = 1;           ///< 8: where `script::Value` counts
    std::uint32_t length;           ///< 12
    std::size_t hash_ = 0;          ///< 16: 0 until someone asks

    static constexpr bool kTraced = true;  ///< (of the kind: taken from the traced heap where there is one)
    static constexpr bool kLeaf = false;
    bool traced() const noexcept { return (__atomic_load_n(&gcFlags, __ATOMIC_RELAXED) & kInTraced) != 0; }  ///< (of this cell: it is in the traced heap)
    bool listed() const noexcept { return (__atomic_load_n(&gcFlags, __ATOMIC_RELAXED) & kListed) != 0; }
    bool marked() const noexcept { return (__atomic_load_n(&gcFlags, __ATOMIC_RELAXED) & kMarked) != 0; }
    void setFlag(std::uint8_t flag, bool on = true) noexcept
    {
        if (on)
            __atomic_fetch_or(&gcFlags, flag, __ATOMIC_RELAXED);
        else
            __atomic_fetch_and(&gcFlags, std::uint8_t(~flag), __ATOMIC_RELAXED);
    }
    StringCell(const StringCell&) = delete;
    StringCell& operator=(const StringCell&) = delete;

    explicit StringCell(StringView a, StringView b = StringView()) : length(std::uint32_t(a.size() + b.size()))
    {
        auto* chars = reinterpret_cast<Char*>(this + 1);
        if (!a.empty())
            std::memcpy(chars, a.data(), a.size() * sizeof(Char));
        if (!b.empty())
            std::memcpy(chars + a.size(), b.data(), b.size() * sizeof(Char));
    }
    /// A rope of two strings, each of which it holds a count of: the caller's work, in a context without a traced heap.
    StringCell(StringCell* head, StringCell* tail) : bits(kRope), length(head->length + tail->length)
    {
        halves()[0] = head;
        halves()[1] = tail;
    }
    /// A rope of `count` strings (`length` units in all) in a traced heap. `site`: the place in a program that made it, which
    /// hears of the first look at its characters (`vm::VM::noteSite`).
    StringCell(StringCell* const* parts, std::uint32_t count, std::uint32_t units, std::uint32_t site) : bits(kRope), length(units)
    {
        for (std::uint32_t i = 0; i < count; ++i)
            halves()[i] = parts[i];
        std::memcpy(static_cast<void*>(halves() + count), &site, sizeof site);
    }
    static constexpr std::size_t ropeBytes(std::uint32_t count) noexcept { return count * sizeof(void*) + sizeof(std::uint32_t); }
    /// How many parts a rope has.
    std::uint32_t parts() const noexcept { return std::uint32_t((cellBytes - sizeof(*this)) / sizeof(void*)); }
    /// `count` characters of `whole`, a string that is not a slice, from `chars` within it. The count of `whole` is the
    /// caller's work, as a rope's.
    StringCell(StringCell* whole, const Char* chars, std::uint32_t count) : bits(kSlice), length(count)
    {
        buffer() = const_cast<Char*>(chars);
        halves()[1] = whole;
    }
    /// `count` characters as bytes in `bytes`, a buffer of the payload pool that the string owns from now on.
    struct Latin1
    {};
    StringCell(Latin1, std::uint8_t* bytes, std::uint32_t count) : bits(kLatin1), length(count)
    {
        halves()[1] = nullptr;
        buffer() = reinterpret_cast<Char*>(bytes);
    }
    /// `count` bytes of `whole`, a string kept as bytes, from `bytes` within them. The count of `whole` is the caller's
    /// work, and so is `whole->markAppendable()`: it says that its bytes are read past its own widening.
    StringCell(Latin1, StringCell* whole, const std::uint8_t* bytes, std::uint32_t count) : bits(kLatin1 | kSlice), length(count)
    {
        buffer() = reinterpret_cast<Char*>(const_cast<std::uint8_t*>(bytes));
        halves()[1] = whole;
    }
    ~StringCell();

    /// The characters as bytes while the string is kept so (`kLatin1`), null for any other string.
    const std::uint8_t* latin1() const noexcept
    {
        return bits & kLatin1 ? *reinterpret_cast<const std::uint8_t* const*>(this + 1) : nullptr;
    }
    StringView text() const noexcept
    {
        if (BASE_LIKELY(!(bits & kOutOfLine)))
            return StringView(reinterpret_cast<const Char*>(this + 1), length);
        // A joined rope or a slice: its units are in a buffer already, read here rather than in a call.
        if (!(bits & (kRope | kLatin1)))
            return StringView(*reinterpret_cast<const Char* const*>(this + 1), length);
        return const_cast<StringCell*>(this)->outOfLine();
    }
    std::size_t hash() noexcept
    {
        if (!hash_)
            hash_ = bits & kLatin1 ? hashLatin1(latin1(), length) : hashString(text());
        return hash_;
    }
    std::size_t heapSize() const noexcept
    {
        if (bits & (kRope | kSlice))
            return cellBytes;
        if (readsHost())
            return cellBytes;  // (counted as `ExternalText::charged`)
        if (bits & kFlattened)
            return cellBytes + length * sizeof(Char) + (parkedBytes() ? length : 0);
        if (bits & kLatin1)
            return cellBytes + length;
        return std::max<std::size_t>(cellBytes, sizeof(*this) + length * sizeof(Char));
    }
    /// How many characters fit in the cell as allocated: more than `length` for one made to be appended to.
    std::size_t capacity() const noexcept
    {
        if (bits & kOutOfLine)
            return length;
        return cellBytes > sizeof(*this) ? (cellBytes - sizeof(*this)) / sizeof(Char) : length;
    }
    /// The characters in order, a run at a time, with nothing joined or widened for it: `piece` gets each run as units,
    /// or as bytes (units below 256) with `units` null, and returns false to stop. False when it stopped.
    bool eachPiece(bool (*piece)(void* context, const Char* units, const std::uint8_t* bytes, std::size_t count), void* context) const;
    bool isRope() const noexcept { return bits & kRope; }
    StringCell*& part(std::uint32_t i) noexcept { return halves()[i]; }
    /// Of a rope: whether a string of its parts was cut out of it (`vm::cutRope`).
    bool wasCut() const noexcept { return bits & kAppendable; }
    void markCut() noexcept { bits |= kAppendable; }
    Char* mutableChars() noexcept { return reinterpret_cast<Char*>(this + 1); }
    /// What the collector follows: calls `visit` with the strings this one is made of, and `text` with a buffer of its own.
    template <class F, class G>
    void trace(F&& visit, G&& text) noexcept
    {
        if (bits & kRope) {
            for (std::uint32_t i = 0, n = parts(); i < n; ++i)
                visit(halves()[i]);
        } else if (bits & kSlice) {
            visit(halves()[1]);
        } else if (bits & (kFlattened | kLatin1)) {
            if (!readsHost())  // (the host's memory is not the heap's to mark)
                text(static_cast<void*>(buffer()), textBytes());
            if (std::uint8_t* const parked = parkedBytes())
                text(static_cast<void*>(parked), std::size_t(length));
        }
    }
    /// The bytes of a buffer of its own, and 0 for a string without one.
    std::size_t textBytes() const noexcept
    {
        if ((bits & kSlice) || readsHost())
            return 0;
        return bits & kFlattened ? std::size_t(length) * sizeof(Char) : bits & kLatin1 ? length : 0;
    }
    /// The bytes of a string that was widened while slices of it may read them (`kAppendable`): they stay until it dies.
    std::uint8_t* parkedBytes() const noexcept
    {
        if ((bits & (kFlattened | kAppendable)) != (kFlattened | kAppendable) || external())
            return nullptr;
        return *reinterpret_cast<std::uint8_t* const*>(reinterpret_cast<StringCell* const*>(this + 1) + 1);
    }
    /// The same, which its context frees: the cell no longer names them.
    std::uint8_t* takeParked() noexcept
    {
        std::uint8_t* const bytes = parkedBytes();
        if (bytes)
            halves()[1] = nullptr;
        return bytes;
    }
    /// The record of a string over the host's memory, and of one widened from it while slices may read that memory.
    ExternalText* external() const noexcept
    {
        if ((bits & (kRope | kSlice)) || !(bits & (kLatin1 | kFlattened)))
            return nullptr;
        const auto tagged = reinterpret_cast<std::uintptr_t>(reinterpret_cast<StringCell* const*>(this + 1)[1]);
        return tagged & 1 ? reinterpret_cast<ExternalText*>(tagged - 1) : nullptr;
    }
    /// Whether the characters of this string are the host's.
    bool readsHost() const noexcept
    {
        const ExternalText* const of = external();
        return of && *reinterpret_cast<void* const*>(this + 1) == of->data;
    }
    /// Of a new string over no bytes: it reads `record`'s from now on, `count` units, bytes each when `narrow`.
    void setExternal(ExternalText* record, std::uint32_t count, bool narrow) noexcept
    {
        bits = narrow ? kLatin1 : kFlattened;
        length = count;
        buffer() = static_cast<Char*>(record->data);
        halves()[1] = reinterpret_cast<StringCell*>(reinterpret_cast<std::uintptr_t>(record) | 1);
    }
    /// Gives the host its memory back, if this has any of it.
    void releaseExternal(ContextImpl& context) noexcept;
    /// The string a slice is part of; any other string is its own.
    StringCell* whole() noexcept { return bits & kSlice ? halves()[1] : this; }
    static constexpr std::size_t kRopeBytes = 2 * sizeof(void*);
    static constexpr std::size_t kFlatText = 256;  ///< pieces of less text than this are joined at once (`vm::concatAll`)
    bool inSource() const noexcept { return bits & kInSource; }
    void markInSource() noexcept { bits |= kInSource; }
    /// A rope's halves are let go at teardown, before any cell is destroyed.
    void clearReferences() noexcept;
    /// The buffer of a flattened rope, which its context frees: the cell no longer names it.
    Char* takeBuffer() noexcept
    {
        Char* chars = bits & kFlattened ? buffer() : nullptr;
        bits &= std::uint8_t(~kFlattened);
        return chars;
    }
    /// The same for the bytes of a string kept as bytes.
    std::uint8_t* takeLatin1() noexcept
    {
        if ((bits & (kLatin1 | kSlice)) != kLatin1)
            return nullptr;
        auto* bytes = reinterpret_cast<std::uint8_t*>(buffer());
        bits &= std::uint8_t(~kLatin1);
        return bytes;
    }

private:
    StringCell** halves() noexcept { return reinterpret_cast<StringCell**>(this + 1); }
    Char*& buffer() noexcept { return *reinterpret_cast<Char**>(this + 1); }
    void* allocateText(std::size_t bytes);
    /// The characters of a rope, joined on the first call.
    StringView outOfLine() noexcept;
};
static_assert(alignof(StringCell) >= alignof(Char));
static_assert(sizeof(StringCell) == 24, "every string pays for its header");
static_assert(offsetof(StringCell, gcFlags) == 7 && offsetof(StringCell, cls_) == 6, "read through a `GCObject*`");
static_assert(offsetof(StringCell, rc) == detail::kCellCountOffset, "value.hpp counts at this offset");

/// In front of a string too large for the slots of a heap (`mem::LocalHeap::kMaxSmall`): what its slot would have said.
struct alignas(16) LargeStringHead
{
    ContextImpl* rt;
    std::int32_t largeIndex;  ///< its place in `ContextImpl::largeCells`
    std::uint32_t pad;
};
static_assert(sizeof(LargeStringHead) == 16);
inline LargeStringHead* largeHead(StringCell* s) noexcept { return reinterpret_cast<LargeStringHead*>(s) - 1; }

// The bits that every cell has, through a `GCObject*` that may name a string.
inline bool cellMarked(const GCObject* c) noexcept { return isStringCell(c) ? asStringCell(c)->marked() : c->gcColor != 0; }
inline void setCellMarked(GCObject* c, bool on) noexcept
{
    if (isStringCell(c))
        asStringCell(c)->setFlag(StringCell::kMarked, on);
    else
        c->gcColor = on;
}
inline bool cellListed(const GCObject* c) noexcept { return isStringCell(c) ? asStringCell(c)->listed() : c->listed != 0; }
inline void setCellListed(GCObject* c, bool on) noexcept
{
    if (isStringCell(c))
        asStringCell(c)->setFlag(StringCell::kListed, on);
    else
        c->listed = on;
}

/// The interned strings: open addressing over a flat table of cell pointers,
/// looked up by content without building a key, and with no node per entry.
class StringTable
{
public:
    StringCell* find(StringView text, std::size_t hash) const noexcept;
    /// `cell` is not in the table, and its hash is computed.
    void insert(StringCell* cell);
    void erase(StringCell* cell) noexcept;
    std::size_t size() const noexcept { return count_; }
    /// Remove every cell for which `dead` holds, and hand it to `release`. A few are taken out one by one; for many the
    /// table is made again, sized down to what is left.
    template <class Dead, class Release>
    void sweep(Dead dead, Release release)
    {
        Vec<StringCell*> gone;
        for (const std::uintptr_t slot : slots_)
            if (slot && dead(cellOf(slot)))
                gone.push_back(cellOf(slot));
        remove(gone, dead, release);
    }
    /// The same where the dead ones are known: `gone` holds each of them.
    template <class Dead, class Release>
    void remove(const Vec<StringCell*>& gone, Dead dead, Release release)
    {
        if (gone.size() > count_ / 4) {
            for (StringCell* cell : gone)
                bigIndexNames_ -= bigIndexName(cell);
            rebuild(count_ - gone.size(), dead);
        } else {
            for (StringCell* cell : gone)
                erase(cell);
        }
        for (StringCell* cell : gone)
            release(cell);
    }
    void clear() noexcept
    {
        Vec<std::uintptr_t>().swap(slots_);
        count_ = 0;
        bigIndexNames_ = 0;
    }
    /// How many names in the table could be an index of five or more digits. None (the common case): an index that large
    /// is no object's property by name, which a read of one can know without a lookup.
    std::size_t bigIndexNames() const noexcept { return bigIndexNames_; }

private:
    // A slot holds the cell's address with the top 16 bits of its hash above it (addresses fit 48 bits), so that a probe
    // that meets another name is told so without reading that name's cell: a miss costs the table's line, not a cell's.
    static constexpr int kTagShift = 48;
    static constexpr std::uintptr_t kAddress = (std::uintptr_t(1) << kTagShift) - 1;
    static std::uintptr_t tagOf(std::size_t hash) noexcept { return std::uintptr_t(std::uint64_t(hash) >> kTagShift) << kTagShift; }
    static StringCell* cellOf(std::uintptr_t slot) noexcept { return reinterpret_cast<StringCell*>(slot & kAddress); }
    static std::uintptr_t slotFor(StringCell* cell) noexcept { return reinterpret_cast<std::uintptr_t>(cell) | tagOf(cell->hash_); }
    /// All digits, five or more of them, the first not 0: perhaps an index of 10000 or more (counted generously).
    static bool bigIndexName(const StringCell* cell) noexcept;
    /// A table with room for `liveCells`, of the cells for which `dead` does not hold.
    template <class Dead>
    void rebuild(std::size_t liveCells, Dead dead);
    Vec<std::uintptr_t> slots_;
    std::size_t count_ = 0;
    std::size_t bigIndexNames_ = 0;
};

/// A variable that outlived its frame: a local a lambda or closure captured,
/// or the target of a `ref`/`out` parameter. One indirection, one cell, no
/// scope chain.
struct Box : GCObject
{
    Value value;

    Box() { kind = CellKind::Box; }
    void children(GcList& out) const override;
    void clearReferences() override { value = Value(); }
    std::size_t heapSize() const override { return sizeof(*this); }
};

/// Set on a cell that wraps a C++ instance registered through `Class<T>`.
struct NativeSlot
{
    const void* typeKey = nullptr;
    void* data = nullptr;
    void* owner = nullptr;
    Context::Finalizer finalizer = nullptr;

    ~NativeSlot()
    {
        if (finalizer)
            finalizer(owner ? owner : data);
    }
};

/// A C++ instance handed to script by the host, or made by a C# `new` of a
/// bound class. Both engines read it: the typed engine through the class it
/// was bound to, the vm core through that class's prototype. A
/// wrapper made by a JavaScript `new` is an ordinary JavaScript object
/// carrying the same `NativeSlot`, because a constructor's `this` has to be
/// one.
struct NativeCell : GCObject
{
    /// The typed engine's `TypeInfo` for the bound class, filled in when
    /// that engine first looks; null until then.
    const void* typedType = nullptr;
    NativeSlot slot;

    NativeCell() { kind = CellKind::Native; }
    std::size_t heapSize() const override { return sizeof(*this); }
};

using base::hashPointer;
using base::tableSizeFor;

}  // namespace internal
}  // namespace script
