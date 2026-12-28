// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Map, Set, WeakMap and WeakSet, WeakRef and FinalizationRegistry. The weak ones count their keys and targets like any
// reference, and say so to the collector (`NativeState::ephemeron`): a key or a target that only they hold goes at the
// next collection, with its entry.
#include <algorithm>
#include <cmath>
#include <functional>
#include <cstring>
#include <unordered_map>

#include "base/hash.hpp"

#include "script/internal/ecmascript/object.hpp"
#include "script/internal/vm/jit.hpp"
#include "builtins_util.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

static bool tablePristine(VM& vm, JSObject* o);

namespace {

struct KeyBox
{
    JSValue v;
};
struct KeyHash
{
    std::size_t operator()(const KeyBox& k) const noexcept
    {
        const JSValue v = k.v;
        if (v.isNumber()) {
            double d = v.asNumber();
            if (d == 0)
                d = 0;  // -0 and +0 are one key
            if (d != d)
                return 0x9e3779b9u;
            // A whole number (the usual key) is mixed as an integer; the rest by their bits.
            std::uint64_t bits;
            if (d > -9.0e18 && d < 9.0e18 && d == double(std::int64_t(d)))
                bits = std::uint64_t(std::int64_t(d));
            else
                std::memcpy(&bits, &d, sizeof bits);
            bits *= base::kGoldenRatio64;
            return std::size_t(bits ^ (bits >> 32));
        }
        if (isString(v))
            return const_cast<StringCell*>(asString(v))->hash();  // kept by the string
        if (isBigInt(v)) {
            const auto* big = static_cast<const ecmascript::BigIntCell*>(v.asCell());
            std::size_t h = big->negative ? 0x51ed27u : 0x2545f491u;
            for (ecmascript::BigIntCell::Limb digit : big->digits())
                h = h * base::kFnv64Prime + digit;
            return h;
        }
        return std::hash<std::uint64_t>()(v.bits);
    }
};
struct KeyEq
{
    bool operator()(const KeyBox& a, const KeyBox& b) const noexcept { return a.v.bits == b.v.bits || sameValueZero(a.v, b.v); }
};

struct Entry_
{
    JSValue key = JSValue::undefined();
    JSValue value = JSValue::undefined();
    std::uint64_t seq = 0;
    bool live = false;
};

/// Two keys of other bits that may still be one key: strings of one text, numbers of one value. Two strings are told
/// apart without a call when their lengths differ, or when both are atoms (one text, one atom).
inline bool sameKeySlow(JSValue a, JSValue key, const StringCell* text) noexcept
{
    if (text) {
        if (!isString(a))
            return false;
        const StringCell* x = asString(a);
        if (x->length != text->length || (x->interned && text->interned))
            return false;
        return stringsEqual(a, key);
    }
    return sameValueZero(a, key);
}

/// The key a table keeps: a short string as its atom (the one property names use), so that a lookup with an atom, the usual
/// key (a name from `Object.keys`, a literal), is told apart from every other atom by its bits, without reading the text.
inline JSValue storedKey(VM& vm, JSValue key)
{
    if (isString(key)) {
        StringCell* s = const_cast<StringCell*>(asString(key));
        if (!s->interned && s->length <= ContextImpl::kInternedLength)
            return JSValue::cell(vm.ctx.atomize(s));
    }
    return key;
}

/// A vector of a table: storage of its object (`VM::allocStorage`), so a small table that dies costs the collector nothing.
/// Its first two words are its begin and its end (`tableLayout`). Up to `N` are in the table's first block, once it has one
/// (`TableState::takeFirst`).
template <class T, std::size_t N>
class TableVec
{
public:
    std::size_t size() const noexcept { return std::size_t(end_ - begin_); }
    std::size_t capacity() const noexcept { return room_; }
    bool empty() const noexcept { return begin_ == end_; }
    T* begin() noexcept { return begin_; }
    T* end() noexcept { return end_; }
    const T* begin() const noexcept { return begin_; }
    const T* end() const noexcept { return end_; }
    T& operator[](std::size_t i) noexcept { return begin_[i]; }
    const T& operator[](std::size_t i) const noexcept { return begin_[i]; }
    const T& front() const noexcept { return *begin_; }
    const T& back() const noexcept { return end_[-1]; }

    /// The place of one more, for the caller to fill.
    T& push(JSObject* owner)
    {
        if (size() == room_)
            move(owner, room_ ? room_ * 2 : 2);
        return *end_++;
    }
    /// Room for `n` or more; `n` places and no more when it is less than there is.
    void move(JSObject* owner, std::size_t n)
    {
        VM& vm = vmOf(owner);
        auto* fresh = own && n <= N ? own : static_cast<T*>(vm.allocStorage(owner, n * sizeof(T)));
        if (fresh == begin_)
            return;
        const std::size_t used = size();
        if (used)
            std::memcpy(static_cast<void*>(fresh), begin_, used * sizeof(T));
        if (begin_ && begin_ != own)
            vm.freeStorage(begin_, room_ * sizeof(T));
        begin_ = fresh;
        end_ = fresh + used;
        room_ = fresh == own ? N : n;
    }
    /// `n` places of its part of the first block, which hold what they held.
    void begin(std::size_t n) noexcept
    {
        begin_ = own;
        end_ = own + n;
        room_ = N;
    }
    /// What `from` holds, into an empty one.
    void copy(JSObject* owner, const TableVec& from)
    {
        move(owner, from.size());
        std::memcpy(static_cast<void*>(begin_), from.begin_, from.size() * sizeof(T));
        end_ = begin_ + from.size();
    }
    /// The first `n`, no more than there are.
    void cut(std::size_t n) noexcept { end_ = begin_ + n; }
    /// `n` zeros.
    void zeros(JSObject* owner, std::size_t n)
    {
        cut(0);
        if (n > room_ || (room_ > 64 && room_ > n * 4))  // (it had been grown by a burst: back to its size)
            move(owner, n);
        std::memset(static_cast<void*>(begin_), 0, n * sizeof(T));
        end_ = begin_ + n;
    }
    /// Of an object that is dead or about to be: what the traced heap does not free goes back.
    void drop(VM& vm) noexcept
    {
        if (room_ * sizeof(T) > TraceHeap::kMaxSmall)
            vm.freeStorage(begin_, room_ * sizeof(T));
        begin_ = end_ = nullptr;
        room_ = 0;
    }
    template <class M>
    void storage(M&& mark) const
    {
        if (begin_ && begin_ != own)
            mark(begin_, room_ * sizeof(T));
    }

private:
    T* begin_ = nullptr;
    T* end_ = nullptr;
    std::size_t room_ = 0;

public:
    T* own = nullptr;  ///< the part for this vector in the first block
};

/// Where the entries of a table are, by key: open addressing over the entries' positions (0 empty, else position + 1). An entry
/// that was deleted stays in its slot until the table is rebuilt, so a probe goes past it.
struct KeyIndex
{
    /// Keys often are in arithmetic progression: objects made one after another, numbers counted by a step. One multiply keeps
    /// them so, and whole runs of slots collide; a second, of a folded product, does not.
    static std::size_t spread(JSValue key) noexcept
    {
        if (isString(key))
            return const_cast<StringCell*>(asString(key))->hash();  // (mixed well, and kept by the string)
        std::uint64_t h;
        if (key.isNumber() && !key.isInt32()) {
            h = KeyHash()(KeyBox{key});  // (the first multiply is in it: a double may be the same number as an int32)
        } else {
            h = (key.isInt32() ? std::uint64_t(std::int64_t(key.asInt32())) : KeyHash()(KeyBox{key})) * base::kGoldenRatio64;
            h ^= h >> 32;
        }
        return std::size_t(h * base::kGoldenRatio64 >> 32);
    }
    TableVec<std::uint32_t, 8> slots;
    std::size_t used = 0;  ///< slots that are not empty

    /// `hash` is `spread(key)`.
    template <class Entries>
    int find(const Entries& entries, JSValue key, std::size_t hash) const noexcept
    {
        if (slots.empty())
            return -1;
        const std::size_t mask = slots.size() - 1;
        if (isString(key) && asString(key)->interned) {
            // An atom, the usual string key: another atom is another key, by its bits.
            const auto* text = asString(key);
            for (std::size_t at = hash & mask;; at = (at + 1) & mask) {
                const std::uint32_t s = slots[at];
                if (!s)
                    return -1;
                const auto& e = entries[s - 1];
                if (e.key.bits == key.bits ? e.live : e.live && isString(e.key) && sameKeySlow(e.key, key, text))
                    return int(s - 1);
            }
        }
        // An object, a symbol, a boolean, null or undefined is the same key only as the same value: no call to compare.
        const bool same = !(key.isNumber() || isString(key) || isBigInt(key));
        const bool small = key.isInt32();  // two small integers with other bits are other numbers
        const StringCell* text = isString(key) ? asString(key) : nullptr;
        for (std::size_t at = hash & mask;; at = (at + 1) & mask) {
            const std::uint32_t s = slots[at];
            if (!s)
                return -1;
            const auto& e = entries[s - 1];
            if (e.live && (e.key.bits == key.bits || (!same && !(small && e.key.isInt32()) && sameKeySlow(e.key, key, text))))
                return int(s - 1);
        }
    }
    /// The entry at `position` has just been added, with a key of this `hash`.
    template <class Entries>
    void add(JSObject* owner, const Entries& entries, std::uint32_t position, std::size_t hash)
    {
        if ((used + 1) * (used < 8 || used >= 64 ? 2 : 4) > slots.size())
            rebuild(owner, entries);
        else
            place(hash, position);
    }
    /// The one entry of a table has a key of this `hash`.
    void first(std::size_t hash) noexcept
    {
        slots.begin(8);
        std::memset(static_cast<void*>(slots.begin()), 0, 8 * sizeof(std::uint32_t));
        slots[hash & 7] = 1;
        used = 1;
    }
    /// Forget the entry at `position`, whose key has this `hash`: false when a probe for another key may go past its slot.
    bool forget(std::size_t hash, std::uint32_t position) noexcept
    {
        const std::size_t mask = slots.size() - 1;
        std::size_t at = hash & mask;
        while (slots[at] != position + 1)
            at = (at + 1) & mask;
        if (slots[(at + 1) & mask])
            return false;
        slots[at] = 0;
        --used;
        return true;
    }
    /// `more`: how many entries are about to be added.
    template <class Entries>
    void rebuild(JSObject* owner, const Entries& entries, std::size_t more = 0)
    {
        std::size_t live = more;
        for (const auto& e : entries)
            live += e.live;
        // (A small table that lives is asked for the same few keys all the time: two of them in one place are worth the room.)
        const std::size_t room = live < 8 || live >= 64 ? 4 : 8;
        std::size_t cap = 8;
        while (cap < (live + 1) * room)
            cap *= 2;
        slots.zeros(owner, cap);
        used = 0;
        for (std::uint32_t i = 0; i < entries.size(); ++i)
            if (entries[i].live)
                place(spread(entries[i].key), i);
    }

private:
    void place(std::size_t hash, std::uint32_t position) noexcept
    {
        const std::size_t mask = slots.size() - 1;
        std::size_t at = hash & mask;
        while (slots[at])
            at = (at + 1) & mask;
        slots[at] = position + 1;
        ++used;
    }
};

struct TableState : NativeState
{
    JSObject* const owner;
    static constexpr std::size_t kFirst = 4;  ///< as many as an index of 8 slots takes (`KeyIndex::add`)
    TableVec<Entry_, kFirst> entries;
    KeyIndex index;
    std::uint64_t nextSeq = 1;
    std::uint32_t dead = 0;
    std::uint32_t last = 0;  ///< the position of the entry found last
    std::uint32_t front = 0;  ///< no entry before this one is live
    bool isMap;
    bool weak;
    mutable bool walked = false;  ///< a walk has begun, so a number is not given twice

    TableState(JSObject* o, bool map, bool w) : owner(o), isMap(map), weak(w) {}
    std::size_t cellBytes() const override { return sizeof *this; }  // (in its object's cell: `newTable`)
    // Made and dropped by the payload pool, so a table that comes and goes makes no call to the general allocator.
    static void* operator new(std::size_t n) { return PoolAlloc<char>().allocate(n); }
    static void operator delete(void* p, std::size_t n) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), n); }
    ~TableState() override
    {
        // (One cleared before has nothing left: its owner may be gone, and the memory where it was.)
        if (entries.capacity() || index.slots.capacity())
            clear(vmOf(owner));
    }
    void clear(VM& vm) noexcept override
    {
        entries.drop(vm);
        index.slots.drop(vm);
        dead = last = front = 0;
    }
    void values(Vec<JSValue>& out) const override
    {
        for (const Entry_& e : entries)
            if (e.live) {
                out.push_back(e.key);
                out.push_back(e.value);
            }
    }
    bool ephemeron() const override { return weak; }
    void dropEntries(bool (*isDead)(void*, JSValue), void* context) override
    {
        for (Entry_& e : entries) {
            if (!e.live || !isDead(context, e.key))
                continue;
            const JSValue k = e.key, v = e.value;
            e.live = false;
            e.key = e.value = JSValue::undefined();
            ++dead;
            release(k);
            release(v);
        }
    }
    std::size_t size() const noexcept { return entries.size() - dead; }

    /// Where `key` is, or -1. Most keys are looked up twice (`has`, then `get`; `get`, then `set`), or in the order they
    /// came in (each frame of a program goes through the same objects): the entry found last and the one after it are
    /// looked at before the index, whose slots are all over memory.
    int position(JSValue key)
    {
        const int at = nearLast(key);
        return at >= 0 ? at : position(key, KeyIndex::spread(key));
    }
    int position(JSValue key, std::size_t hash)
    {
        const int at = index.find(entries, key, hash);
        if (at >= 0)
            last = std::uint32_t(at);
        return at;
    }
    int nearLast(JSValue key) noexcept
    {
        for (std::size_t at = last; at < std::size_t(last) + 2 && at < entries.size(); ++at)
            if (entries[at].key.bits == key.bits && entries[at].live) {
                last = std::uint32_t(at);
                return int(at);
            }
        return -1;
    }
    Entry_* find(JSValue key)
    {
        const int at = position(key);
        return at < 0 ? nullptr : &entries[std::size_t(at)];
    }
    /// One block with room for the first entries and their index, for as long as the table lives: most tables stay that small. One
    /// that stays empty, as many do, has none.
    static constexpr std::size_t kFirstBytes = kFirst * sizeof(Entry_) + 8 * sizeof(std::uint32_t);
    void takeFirst()
    {
        if (!entries.own)
            entries.own = static_cast<Entry_*>(vmOf(owner).allocStorage(owner, kFirstBytes));
        index.slots.own = reinterpret_cast<std::uint32_t*>(entries.own + kFirst);
    }
    /// Take counts of its own on both.
    void set(JSValue key, JSValue value)
    {
        if (key.isDouble() && key.asDouble() == 0)
            key = JSValue::int32(0);
        if (!entries.begin()) {
            // The first of a new table: nothing to look for, and the block is as `KeyIndex::rebuild` would leave it.
            takeFirst();
            entries.begin(1);
            entries[0] = Entry_{key, value, nextSeq++, true};
            index.first(KeyIndex::spread(key));
            retain(key);
            retain(value);
            return;
        }
        const int near = nearLast(key);
        const std::size_t hash = near < 0 ? KeyIndex::spread(key) : 0;
        if (const int at = near < 0 ? position(key, hash) : near; at >= 0) {
            Entry_* const e = &entries[std::size_t(at)];
            if (e->value.bits == value.bits)
                return;
            retain(value);
            release(e->value);
            e->value = value;
            return;
        }
        // What the collector dropped from a weak table (`dropEntries`) leaves its entry behind, as `remove` does: gone here,
        // as there, once it is most of the table, or a table that only ever sees new keys grows for good.
        if (dead > 32 && dead > entries.size() / 2)
            compact();
        retain(key);
        retain(value);
        add(key, value);
        index.add(owner, entries, std::uint32_t(entries.size() - 1), hash);
    }
    /// Room for `n` entries in an empty table.
    void reserve(std::size_t n)
    {
        if (n > kFirst) {
            entries.move(owner, n);
            index.rebuild(owner, entries, n);
        }
    }
    /// An entry at the end, which the index does not have yet. (Field by field: GCC makes a whole one on the stack and reads it
    /// back in other sizes than it was written in, which costs 12 cycles.)
    void add(JSValue key, JSValue value)
    {
        Entry_& e = entries.push(owner);
        e.key = key;
        e.value = value;
        e.seq = nextSeq++;
        e.live = true;
    }
    /// The entries of `from` into an empty table. With none missing, each has the place it has there, and so the index is the same.
    void copy(const TableState& from)
    {
        const std::size_t n = from.size();
        if (n <= kFirst) {
            for (const Entry_& e : from.entries)
                if (e.live)
                    set(e.key, e.value);
            return;
        }
        if (from.dead) {
            entries.move(owner, n);
            for (const Entry_& e : from.entries)
                if (e.live) {
                    retain(e.key);
                    retain(e.value);
                    add(e.key, e.value);
                }
            index.rebuild(owner, entries);
            return;
        }
        entries.copy(owner, from.entries);
        nextSeq = from.nextSeq;
        for (std::size_t i = vmOf(owner).ctx.traced ? n : 0; i < n; ++i) {
            retain(entries[i].key);
            retain(entries[i].value);
        }
        index.slots.copy(owner, from.index.slots);
        index.used = from.index.used;
    }
    bool remove(JSValue key)
    {
        const int at = position(key);
        if (at < 0)
            return false;
        Entry_& e = entries[std::size_t(at)];
        const JSValue k = e.key, v = e.value;
        e.live = false;
        e.key = e.value = JSValue::undefined();
        // (The one added last leaves nothing behind, as where a search tries a value and takes it back.)
        if (!walked && e.seq + 1 == nextSeq && index.forget(KeyIndex::spread(k), std::uint32_t(at))) {
            entries.cut(std::size_t(at));
            --nextSeq;
        } else {
            ++dead;
        }
        release(k);
        release(v);
        if (dead > 32 && dead > entries.size() / 2)
            compact();
        while (front < entries.size() && !entries[front].live)  // (each once: a table used as a queue is not looked through from its start)
            ++front;
        return true;
    }
    void removeAll()
    {
        for (Entry_& e : entries)
            if (e.live) {
                release(e.key);
                release(e.value);
                e.live = false;
                e.key = e.value = JSValue::undefined();
                ++dead;
            }
        compact();
    }
    // Sequence numbers stay in order, which is all an iterator in the middle of the table relies on.
    void compact()
    {
        std::size_t to = 0;
        for (std::size_t i = 0; i < entries.size(); ++i)
            if (entries[i].live)
                entries[to++] = entries[i];
        entries.cut(to);
        // A table that held many more once (a burst) gives the room back: a quarter or less in use.
        if (entries.capacity() > 16 && to * 4 <= entries.capacity())
            entries.move(owner, std::max(to, kFirst));
        dead = last = front = 0;
        index.rebuild(owner, entries);
    }
    /// The first live entry after sequence `after`. `hint`: where the entry of `seq` was last (an iterator's), kept up.
    const Entry_* after(std::uint64_t seq, std::uint32_t* hint = nullptr) const
    {
        walked = true;
        auto it = hint && *hint < entries.size() && entries[*hint].seq == seq
                      ? entries.begin() + std::ptrdiff_t(*hint) + 1
                      : std::upper_bound(entries.begin(), entries.end(), seq,
                                         [](std::uint64_t s, const Entry_& e) { return s < e.seq; });
        if (it < entries.begin() + front)
            it = entries.begin() + front;
        while (it != entries.end() && !it->live)
            ++it;
        if (hint && it != entries.end())
            *hint = std::uint32_t(it - entries.begin());
        return it == entries.end() ? nullptr : &*it;
    }
};

/// The state of a Map or Set object (its class checked by the caller): in its cell (`newTable`), or on the side for an
/// instance of a subclass.
[[gnu::always_inline]] inline TableState* tableOf(JSObject* o) noexcept
{
    Rare* r = o->rare();
    return static_cast<TableState*>(r && r->ext ? r->ext : o->embeddedState());
}

struct TableIter : IteratorState
{
    JSValue table;
    /// The table's state, which stays where it is for the table's life: good while `table` is (not undefined).
    TableState* state;
    std::uint64_t last = 0;
    std::uint32_t at = ~0u;  ///< where the entry of `last` is (`TableState::after`)
    int kind;  // 0 keys, 1 values, 2 entries
    std::uint32_t first, second;  ///< where in an entry a step finds its value, or a pair's two

    TableIter(JSValue t, int k) : table(t), state(tableOf(asObject(t))), kind(k)
    {
        retain(table);
        how = kind == 2 ? kTablePairs : kTableValues;
        second = std::uint32_t(state->isMap ? offsetof(Entry_, value) : offsetof(Entry_, key));
        first = kind == 1 ? second : std::uint32_t(offsetof(Entry_, key));
        state->walked = true;
    }
    ~TableIter() override { release(table); }
    std::size_t cellBytes() const override { return sizeof *this; }
    void values(Vec<JSValue>& out) const override { out.push_back(table); }
    void clear(VM&) noexcept override
    {
        release(table);
        table = JSValue::undefined();
    }
    bool tame() const override { return true; }
    int step(VM& vm, JSValue* out) override
    {
        if (!isObject(table))
            return 0;
        TableState* t = state;
        const Entry_* e = t->after(last, &at);
        if (!e) {
            release(table);
            table = JSValue::undefined();
            return 0;
        }
        last = e->seq;
        if (kind == 0) {
            retain(e->key);
            *out = e->key;
        } else if (kind == 1) {
            const JSValue v = t->isMap ? e->value : e->key;
            retain(v);
            *out = v;
        } else {
            JSArray* pair = vm.newArray(vm.protos.array, 0, 2);
            Handle keep = Handle::adopt(toJSValue(pair));
            retain(e->key);
            pair->append(vm, e->key);
            const JSValue v = t->isMap ? e->value : e->key;
            retain(v);
            pair->append(vm, v);
            *out = keep.take();
        }
        return 1;
    }
    int stepPair(VM&, JSValue* first, JSValue* second) override
    {
        if (!isObject(table))
            return 0;
        TableState* t = state;
        const Entry_* e = t->after(last, &at);
        if (!e) {
            release(table);
            table = JSValue::undefined();
            return 0;
        }
        last = e->seq;
        const JSValue v = t->isMap ? e->value : e->key;
        retain(e->key);
        retain(v);
        *first = e->key;
        *second = v;
        return 1;
    }
};

}  // namespace

namespace {

[[gnu::noinline, gnu::cold]] TableState* notATable(VM& vm, ObjClass cls)
{
    typeError(vm, std::string("not a ") + (cls == ObjClass::Map ? "Map" : cls == ObjClass::Set ? "Set" : cls == ObjClass::WeakMap ? "WeakMap" : "WeakSet"));
    return nullptr;
}

/// The state of `self` if it is of class `cls` (one compare and a load or two, in line), else a TypeError.
[[gnu::always_inline]] inline TableState* thisTable(VM& vm, JSValue self, ObjClass cls, const char* method)
{
    (void)method;
    if (isObject(self) && asObject(self)->cls() == cls) [[likely]]
        if (TableState* t = tableOf(asObject(self)))
            return t;
    return notATable(vm, cls);
}

// What `data` says: the class in the low bits.
struct Kind
{
    ObjClass cls;
    bool isMap;
    bool weak;
    const char* name;
};
constexpr Kind kKinds[] = {{ObjClass::Map, true, false, "Map"},
                           {ObjClass::Set, false, false, "Set"},
                           {ObjClass::WeakMap, true, true, "WeakMap"},
                           {ObjClass::WeakSet, false, true, "WeakSet"}};

const Kind& kindOf(void* data) { return kKinds[reinterpret_cast<std::intptr_t>(data)]; }

bool validKey(VM& vm, const Kind& k, JSValue key)
{
    // An object, or a symbol that `Symbol.for` did not make.
    if (!k.weak || isObject(key) || (isSymbol(key) && !static_cast<ecmascript::SymbolCell*>(key.asCell())->registered))
        return true;
    typeError(vm, k.isMap ? "invalid value used as a WeakMap key" : "invalid value used in a WeakSet");
    return false;
}

NATIVE(tableSet);

/// The entries of the new table `o` from a plain array, a Map or a Set that iterates as made, where the `set` or `add` it has is
/// the one it was made with: no code of the program runs. False with nothing done for anything else.
static bool fillPlain(VM& vm, JSObject* o, const Kind& k, JSValue init)
{
    if (!isObject(init))
        return false;
    const std::size_t kind = std::size_t(&k - kKinds);
    JSObject* const proto = o->proto(vm);
    if (vm.adderEpoch[kind] != vm.globalEpoch || vm.adderProto[kind] != proto) {
        std::uint8_t attrs = 0;
        const JSValue* const slot = proto ? proto->findOwn(vm, k.isMap ? vm.atoms.set : vm.atoms.add, &attrs) : nullptr;
        if (!slot || (attrs & attr::kAccessor) || !isFunction(*slot) || !(static_cast<JSFunction*>(asObject(*slot))->flags & JSFunction::kNative))
            return false;
        const Rare* const r = asObject(*slot)->rare();
        if (!r || r->native != tableSet || &kindOf(r->nativeData) != &k || !vm.watchMethod(proto, proto))
            return false;
        vm.adderEpoch[kind] = vm.globalEpoch;
        vm.adderProto[kind] = proto;
    }
    TableState& t = *tableOf(o);
    if (!arrayIterationIntact(vm, init)) {
        // (Of the other kind only a Set of pairs could be meant: seldom.)
        if (asObject(init)->cls() != k.cls || !tablePristine(vm, asObject(init)))
            return false;
        t.copy(*tableOf(asObject(init)));
        return true;
    }
    const auto* const a = static_cast<const JSArray*>(asObject(init));
    const std::uint32_t n = a->length;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JSValue item = a->get(i);
        if (item.isHole() || (!k.isMap && k.weak && !isObject(item)))
            return false;
        if (k.isMap) {
            const auto* const pair = isArray(item) ? static_cast<const JSArray*>(asObject(item)) : nullptr;
            if (!pair || pair->length < 2 || pair->holeAt(0) || pair->holeAt(1) || (k.weak && !isObject(pair->get(0))))
                return false;
        }
    }
    t.reserve(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        const JSValue item = a->get(i);
        const auto* const pair = k.isMap ? static_cast<const JSArray*>(asObject(item)) : nullptr;
        t.set(storedKey(vm, pair ? pair->get(0) : item), pair ? pair->get(1) : JSValue::undefined());
    }
    return true;
}

NATIVE(tableCtor)
{
    UNUSED();
    const Kind& k = kindOf(data);
    if (vm.newTarget.isUndefined() || !isObject(self))
        return typeError(vm, std::string("Constructor ") + k.name + " requires 'new'");
    JSObject* o = asObject(self);
    TableState* t;
    if (o->cls() == k.cls) {
        t = tableOf(o);  // (`newNativeThis`)
    } else {
        t = new TableState(o, k.isMap, k.weak);
        o->rareOf(vm).ext = t;
        o->h.cls = std::uint8_t(k.cls);  // (after the state is there: the class says where to find it)
    }
    const JSValue init = arg(args, argc, 0);
    if (!init.isNullish() && !fillPlain(vm, o, k, init)) {
        // The entries go in through the `set` or `add` the new object has, which a subclass may have replaced.
        Handle adder = Handle::adopt(getProperty(vm, self, k.isMap ? vm.atoms.set : vm.atoms.add));
        if (adder.get().isException())
            return JSValue::exception();
        if (!isFunction(adder.get()))
            return typeError(vm, std::string("'") + (k.isMap ? "set" : "add") + "' returned for property of the new " + k.name + " is not a function");
        auto* fn = static_cast<JSFunction*>(asObject(adder.get()));
        const bool pristine = (fn->flags & JSFunction::kNative) && fn->rare() && fn->rare()->native == tableSet &&
                              fn->rare()->nativeData == data;
        const bool ok = forEachIterated(vm, init, [&](JSValue item) {
            if (k.isMap && !isObject(item)) {
                typeError(vm, "Iterator value " + describe(vm, item) + " is not an entry object");
                return Step::Fail;
            }
            if (!k.isMap) {
                if (pristine) {
                    if (!validKey(vm, k, item))
                        return Step::Fail;
                    t->set(item, JSValue::undefined());
                    return Step::Continue;
                }
                JSValue r = vm.call(adder.get(), self, &item, 1);
                if (r.isException())
                    return Step::Fail;
                release(r);
                return Step::Continue;
            }
            JSValue key = getIndex(vm, item, 0);
            if (key.isException())
                return Step::Fail;
            Handle kk = Handle::adopt(key);
            JSValue value = getIndex(vm, item, 1);
            if (value.isException())
                return Step::Fail;
            Handle vv = Handle::adopt(value);
            if (pristine) {
                if (!validKey(vm, k, key))
                    return Step::Fail;
                t->set(storedKey(vm, key), value);
                return Step::Continue;
            }
            JSValue pair[2] = {key, value};
            JSValue r = vm.call(adder.get(), self, pair, 2);
            if (r.isException())
                return Step::Fail;
            release(r);
            return Step::Continue;
        });
        if (!ok)
            return JSValue::exception();
    }
    retain(self);
    return self;
}

NATIVE(tableGet)
{
    UNUSED();
    const Kind& k = kindOf(data);
    TableState* t = thisTable(vm, self, k.cls, "get");
    if (!t)
        return JSValue::exception();
    Entry_* e = t->find(arg(args, argc, 0));
    if (!e)
        return JSValue::undefined();
    retain(e->value);
    return e->value;
}

NATIVE(tableSet)
{
    UNUSED();
    const Kind& k = kindOf(data);
    TableState* t = thisTable(vm, self, k.cls, k.isMap ? "set" : "add");
    if (!t)
        return JSValue::exception();
    const JSValue key = arg(args, argc, 0);
    if (!validKey(vm, k, key))
        return JSValue::exception();
    t->set(storedKey(vm, key), k.isMap ? arg(args, argc, 1) : JSValue::undefined());
    retain(self);
    return self;
}

/// getOrInsert and getOrInsertComputed (data bit 2) of Map and WeakMap.
NATIVE(tableGetOrInsert)
{
    UNUSED();
    const std::intptr_t bits = reinterpret_cast<std::intptr_t>(data);
    const bool computed = (bits & 4) != 0;
    const Kind& k = kKinds[bits & 3];
    TableState* t = thisTable(vm, self, k.cls, "getOrInsert");
    if (!t)
        return JSValue::exception();
    const JSValue second = arg(args, argc, 1);
    if (computed && !isFunction(second))
        return typeError(vm, describe(vm, second) + " is not a function");
    if (!validKey(vm, k, arg(args, argc, 0)))
        return JSValue::exception();
    JSValue key = storedKey(vm, arg(args, argc, 0));
    if (key.isDouble() && key.asDouble() == 0)
        key = JSValue::int32(0);  // the key as the table keeps it: what the callback gets
    if (Entry_* e = t->find(key)) {
        retain(e->value);
        return e->value;
    }
    if (!computed) {
        t->set(key, second);
        retain(second);
        return second;
    }
    Handle keepSelf = Handle::retained(self);
    const JSValue made = vm.call(second, JSValue::undefined(), &key, 1);
    if (made.isException())
        return made;
    t->set(key, made);  // the callback may have put the key in: its value is replaced then
    return made;
}

NATIVE(tableHas)
{
    UNUSED();
    TableState* t = thisTable(vm, self, kindOf(data).cls, "has");
    if (!t)
        return JSValue::exception();
    return JSValue::boolean(t->find(arg(args, argc, 0)) != nullptr);
}

NATIVE(tableDelete)
{
    UNUSED();
    TableState* t = thisTable(vm, self, kindOf(data).cls, "delete");
    if (!t)
        return JSValue::exception();
    return JSValue::boolean(t->remove(arg(args, argc, 0)));
}

NATIVE(tableClear)
{
    UNUSED();
    TableState* t = thisTable(vm, self, kindOf(data).cls, "clear");
    if (!t)
        return JSValue::exception();
    t->removeAll();
    return JSValue::undefined();
}

NATIVE(tableSize)
{
    UNUSED();
    TableState* t = thisTable(vm, self, kindOf(data).cls, "size");
    if (!t)
        return JSValue::exception();
    return JSValue::boxNumber(double(t->size()));
}

/// `forEach` of a Map or a Set by calls.
JSValue forEachByCalls(VM& vm, bool isMap, JSValue self, JSValue callback, JSValue thisArg)
{
    TableState* t = thisTable(vm, self, isMap ? ObjClass::Map : ObjClass::Set, "forEach");
    if (!t)
        return JSValue::exception();
    if (!isFunction(callback))
        return typeError(vm, describe(vm, callback) + " is not a function");
    Handle keep = Handle::retained(self);
    std::uint64_t last = 0;
    std::uint32_t at = ~0u;
    const VM::RepeatedCall call = vm.prepareCall(callback, thisArg);
    while (const Entry_* e = t->after(last, &at)) {
        last = e->seq;
        Handle key = Handle::retained(e->key);
        Handle value = Handle::retained(isMap ? e->value : e->key);
        JSValue callArgs[3] = {value.get(), key.get(), self};
        JSValue r = vm.callRepeated(call, callArgs, 3);
        if (r.isException())
            return r;
        release(r);
    }
    return JSValue::undefined();
}

/// Whether the loop in JavaScript for `forEach` of a Map or a Set walks `v`: one that iterates as made, with nothing to close.
bool walksEach(VM& vm, bool isMap, JSValue v)
{
    JSValue state;
    return isObject(v) && asObject(v)->cls() == (isMap ? ObjClass::Map : ObjClass::Set) && tableWalk(vm, v, &state) && nothingCloses(vm);
}

NATIVE(tableForEach)
{
    UNUSED();
    const bool isMap = kindOf(data).isMap;
    if (isFunction(arg(args, argc, 0)) && arg(args, argc, 1).isUndefined() && walksEach(vm, isMap, self))
        if (const JSValue r = tableInScript(vm, isMap, tableSizeOf(asObject(self)), self, args); !r.isHole())
            return r;
    return forEachByCalls(vm, isMap, self, arg(args, argc, 0), arg(args, argc, 1));
}

// What those loops call, with whether the method is a Map's first.
NATIVE(scriptWalks)
{
    UNUSED();
    return JSValue::boolean(walksEach(vm, args[0] == JSValue::boolean(true), args[1]));
}
NATIVE(scriptEachSlow)
{
    UNUSED();
    return forEachByCalls(vm, args[0] == JSValue::boolean(true), args[1], args[2], args[3]);
}

NATIVE(tableIterator)
{
    UNUSED();
    const std::intptr_t packed = reinterpret_cast<std::intptr_t>(data);
    const Kind& k = kKinds[packed & 3];
    if (!thisTable(vm, self, k.cls, "iterator"))
        return JSValue::exception();
    return newNativeIterator<TableIter>(vm, k.cls == ObjClass::Map ? kMapIterator : kSetIterator, self, int(packed >> 2));
}

// ---- union, intersection and the other operations of two sets ----

/// The other set of an operation, which may be any object with `size`, `has` and `keys` (GetSetRecord).
struct SetRecord
{
    JSValue object;
    double size = 0;
    Handle has, keys;
    Handle iterator, next;  ///< of `keys()`, once `openKeys` ran

    JSValue named(VM& vm, const char* name) const
    {
        Key key = vm.internKey(std::string_view(name));
        const JSValue v = getProperty(vm, object, key);
        detail::decRef(key);
        return v;
    }
    bool read(VM& vm, JSValue other)
    {
        if (!isObject(other))
            return typeError(vm, "The other set of a Set operation must be an object"), false;
        object = other;
        Handle rawSize = Handle::adopt(named(vm, "size"));
        if (rawSize.get().isException() || !toNumber(vm, rawSize.get(), &size))
            return false;
        if (size != size)
            return typeError(vm, "The 'size' of the other set must be a number"), false;
        size = std::trunc(size);
        if (size < 0)
            return vm.throwError(ErrorCode::RangeError, "The 'size' of the other set must not be negative"), false;
        has = Handle::adopt(named(vm, "has"));
        if (has.get().isException())
            return false;
        if (!isFunction(has.get()))
            return typeError(vm, "The 'has' of the other set must be a function"), false;
        keys = Handle::adopt(named(vm, "keys"));
        if (keys.get().isException())
            return false;
        if (!isFunction(keys.get()))
            return typeError(vm, "The 'keys' of the other set must be a function"), false;
        return true;
    }
    /// `has(key)`: 1, 0, or -1 with an exception.
    int contains(VM& vm, JSValue key) const
    {
        const JSValue r = vm.call(has.get(), object, &key, 1);
        if (r.isException())
            return -1;
        const bool yes = toBoolean(r);
        release(r);
        return yes;
    }
    bool openKeys(VM& vm)
    {
        iterator = Handle::adopt(vm.call(keys.get(), object, nullptr, 0));
        if (iterator.get().isException())
            return false;
        if (!isObject(iterator.get()))
            return typeError(vm, "The 'keys' of the other set must return an object"), false;
        next = Handle::adopt(getProperty(vm, iterator.get(), vm.atoms.next));
        return !next.get().isException();
    }
    /// The next key, owned, with -0 made 0: 1, 0 at the end, -1 with an exception.
    int nextKey(VM& vm, JSValue* out) const
    {
        const int step = iteratorStep(vm, iterator.get(), next.get(), out);
        if (step == 1 && out->isDouble() && out->asDouble() == 0)
            *out = JSValue::int32(0);
        return step;
    }
};

enum SetOperation : std::intptr_t { kUnion, kIntersection, kDifference, kSymmetricDifference, kIsSubsetOf, kIsSupersetOf, kIsDisjointFrom };

NATIVE(setOperation)
{
    const auto op = reinterpret_cast<std::intptr_t>(data);
    TableState* t = thisTable(vm, self, ObjClass::Set, "");
    if (!t)
        return JSValue::exception();
    SetRecord other;
    if (!other.read(vm, arg(args, argc, 0)))
        return JSValue::exception();
    Handle keepSelf = Handle::retained(self);
    const bool makesSet = op <= kSymmetricDifference;
    Handle result;
    TableState* r = nullptr;
    if (makesSet) {
        JSObject* o = newMapOrSet(vm, false);
        result = Handle::adopt(toJSValue(o));
        r = tableOf(o);
    }
    const auto copyOwn = [&] {
        for (const Entry_& e : t->entries)
            if (e.live)
                r->set(e.key, JSValue::undefined());
    };
    // Each element of `from` (this set, or for the difference the copy of it) as it is when its turn comes (`has` of the
    // other set may change this one): `each` gets what the other set says of it, and returns false to stop. False from
    // this with an exception pending.
    const auto eachOwn = [&](TableState* from, auto&& each) {
        std::uint64_t last = 0;
        std::uint32_t at = ~0u;
        while (const Entry_* e = from->after(last, &at)) {
            last = e->seq;
            Handle key = Handle::retained(e->key);
            const int inOther = other.contains(vm, key.get());
            if (inOther < 0)
                return false;
            if (!each(key.get(), inOther != 0))
                break;
        }
        return true;
    };
    // Each key of the other set; `each` returns false to stop, and the iterator is then closed.
    const auto eachKey = [&](auto&& each) {
        for (;;) {
            JSValue v;
            const int step = other.nextKey(vm, &v);
            if (step <= 0)
                return step == 0;
            Handle key = Handle::adopt(v);
            if (!each(key.get()))
                return iteratorClose(vm, other.iterator.get(), false);
        }
    };
    const bool smaller = double(t->size()) <= other.size;
    bool answer = true, ok = true;
    switch (op) {
    case kUnion:
        if (!other.openKeys(vm))
            return JSValue::exception();
        copyOwn();
        ok = eachKey([&](JSValue key) { return r->set(storedKey(vm, key), JSValue::undefined()), true; });
        break;
    case kIntersection:
        if (smaller) {
            ok = eachOwn(t, [&](JSValue key, bool inOther) {
                if (inOther)
                    r->set(key, JSValue::undefined());
                return true;
            });
        } else {
            ok = other.openKeys(vm) && eachKey([&](JSValue key) {
                if (t->find(key))
                    r->set(storedKey(vm, key), JSValue::undefined());
                return true;
            });
        }
        break;
    case kDifference:
        copyOwn();
        if (smaller) {
            ok = eachOwn(r, [&](JSValue key, bool inOther) {
                if (inOther)
                    r->remove(key);
                return true;
            });
        } else {
            ok = other.openKeys(vm) && eachKey([&](JSValue key) { return r->remove(key), true; });
        }
        break;
    case kSymmetricDifference:
        if (!other.openKeys(vm))
            return JSValue::exception();
        copyOwn();
        ok = eachKey([&](JSValue key) {
            const bool inResult = r->find(key) != nullptr;
            if (t->find(key)) {
                if (inResult)
                    r->remove(key);
            } else if (!inResult) {
                r->set(storedKey(vm, key), JSValue::undefined());
            }
            return true;
        });
        break;
    case kIsSubsetOf:
        if (double(t->size()) > other.size)
            return JSValue::boolean(false);
        ok = eachOwn(t, [&](JSValue, bool inOther) { return answer = inOther; });
        break;
    case kIsSupersetOf:
        if (double(t->size()) < other.size)
            return JSValue::boolean(false);
        ok = other.openKeys(vm) && eachKey([&](JSValue key) { return answer = t->find(key) != nullptr; });
        break;
    default:  // kIsDisjointFrom
        if (smaller)
            ok = eachOwn(t, [&](JSValue, bool inOther) { return answer = !inOther; });
        else
            ok = other.openKeys(vm) && eachKey([&](JSValue key) { return answer = t->find(key) == nullptr; });
        break;
    }
    if (!ok)
        return JSValue::exception();
    return makesSet ? result.take() : JSValue::boolean(answer);
}

}  // namespace

/// Whether `o` is a Map or Set as made, whose prototype gives the iterator it was made with.
static bool tablePristine(VM& vm, JSObject* o)
{
    const bool map = o->cls() == ObjClass::Map;
    if (!map && o->cls() != ObjClass::Set)
        return false;
    JSObject* proto = map ? vm.protos.map : vm.protos.set;
    const int family = map ? kMapIterator : kSetIterator;
    JSObject* ip = vm.protos.iteratorFamilies[family];
    if (!proto || !ip || !tableOf(o) || o->isDictionary(vm) || o->proto(vm) != proto)
        return false;
    // (Properties of its own change nothing, but for a `Symbol.iterator`.)
    if (Shape* const s = o->shapeOf(vm); s->count != 0 && s->indexOf(vm.atoms.symIterator) >= 0)
        return false;
    std::uint32_t& epoch = vm.tableEpoch[map];
    if (epoch != vm.globalEpoch) {
        std::uint8_t attrs = 0;
        const JSValue* slot = proto->findOwn(vm, vm.atoms.symIterator, &attrs);
        if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.tableIterators[map].bits)
            return false;
        slot = ip->findOwn(vm, vm.atoms.next, &attrs);
        if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.origNativeNext[family].bits)
            return false;
        if (vm.watchMethod(proto, proto) && vm.watchMethod(ip, ip)) {
            epoch = vm.globalEpoch;
            vm.tableShapes[map][0] = vm.tableShapes[map][1] = 0;
        }
    }
    return true;
}

/// Its iterator and that one's `next`, owned, with nothing looked up or called.
bool tableIterate(VM& vm, JSValue src, JSValue* iterator, JSValue* next)
{
    JSObject* o = asObject(src);
    if (!tablePristine(vm, o))
        return false;
    const bool map = o->cls() == ObjClass::Map;
    const int family = map ? kMapIterator : kSetIterator;
    *iterator = newNativeIterator<TableIter>(vm, family, src, map ? 2 : 1);
    *next = vm.origNativeNext[family];
    retain(*next);
    return true;
}

bool tableWalk(VM& vm, JSValue src, JSValue* state)
{
    if (!isObject(src) || !tablePristine(vm, asObject(src)))
        return false;
    JSObject* o = asObject(src);
    const TableState* t = tableOf(o);
    const std::uint64_t first = t->entries.empty() ? t->nextSeq : t->entries.front().seq;
    // (The numbers have gaps after entries moved up over deleted ones: an iterator that knows its place walks such a table,
    // where it has more than a few.)
    if (t->entries.size() > 8 && t->entries.back().seq - first != t->entries.size() - 1)
        return false;
    t->walked = true;
    *state = JSValue::boxNumber(double(first - 1));
    const bool map = o->cls() == ObjClass::Map;
    std::uint32_t(&shapes)[2] = vm.tableShapes[map];
    if (const Shape* s = o->shapeOf(vm); vm.tableEpoch[map] == vm.globalEpoch && !(s->root->flags & Shape::kOwnRoot) &&
                                         s->id != shapes[0] && s->id != shapes[1])
        shapes[shapes[0] ? 1 : 0] = s->id;
    return true;
}

bool walksTable(JSValue src, JSValue state) noexcept
{
    return state.isNumber() && isObject(src) && (asObject(src)->cls() == ObjClass::Map || asObject(src)->cls() == ObjClass::Set);
}

/// The state of a walk as the number `last` of the entry given last, and what a step gives: 0 a Map's pair or a Set's value, 1 and
/// 2 the key and the value of a Map's entry (`WalkState`).
static int walkGives(double state, std::uint64_t* last) noexcept
{
    if (state >= 0) {
        *last = std::uint64_t(state);
        return 0;
    }
    if (state >= -2147483648.0) {
        const auto bits = std::uint32_t(std::int32_t(state));
        *last = bits & (walk::kLimit - 1);
        return bits & walk::kLimit ? 2 : 1;
    }
    const auto far = std::uint64_t(-state - 4294967296.0);
    *last = far >> 1;
    return far & 1 ? 2 : 1;
}
static JSValue walkState(std::uint64_t last, int gives) noexcept
{
    if (!gives)
        return JSValue::boxNumber(double(last));
    if (last < walk::kLimit)
        return JSValue::int32(std::int32_t(std::uint32_t(last) | (gives == 2 ? walk::kValues : walk::kKeys)));
    return JSValue::boxNumber(-4294967296.0 - double(last * 2 + (gives == 2)));
}

/// The next entry of a walk, whose number goes into its state then; null at the end.
static const Entry_* walkStep(JSValue src, JSValue* state) noexcept
{
    const TableState* t = tableOf(asObject(src));
    std::uint64_t last;
    const int gives = walkGives(state->asNumber(), &last);
    if (t->entries.empty() || t->entries.back().seq <= last)
        return nullptr;
    // Where the entry after `last` is while no numbers are missing before it.
    const std::uint64_t first = t->entries.front().seq;
    std::uint32_t before = last >= first ? std::uint32_t(std::min<std::uint64_t>(last - first, t->entries.size() - 1)) : ~0u;
    const Entry_* e = t->after(last, &before);
    if (e)
        *state = walkState(e->seq, gives);
    return e;
}

bool tableWalkPair(JSValue src, JSValue* state, JSValue* first, JSValue* second)
{
    const Entry_* e = walkStep(src, state);
    if (!e)
        return false;
    *first = e->key;
    *second = asObject(src)->cls() == ObjClass::Map ? e->value : e->key;
    retain(*first);
    retain(*second);
    return true;
}

JSValue tableWalkItem(VM& vm, JSValue src, JSValue* state)
{
    std::uint64_t last;
    const int gives = walkGives(state->asNumber(), &last);
    const Entry_* e = walkStep(src, state);
    if (!e)
        return JSValue::hole();
    Handle key = Handle::retained(e->key);
    if (asObject(src)->cls() == ObjClass::Set || gives == 1)
        return key.take();
    Handle value = Handle::retained(e->value);
    if (gives == 2)
        return value.take();
    JSArray* pair = vm.newArray(vm.protos.array, 0, 2);
    Handle keep = Handle::adopt(toJSValue(pair));
    pair->append(vm, key.take());
    pair->append(vm, value.take());
    return keep.take();
}

bool nativeIterates(VM& vm, JSObject* o)
{
    const IteratorState* const state = o->cls() == ObjClass::Iterator ? iteratorStateOf(o) : nullptr;
    const Shape* const shape = o->shapeOf(vm);
    return state && state->family > 0 && !shape->isDictionary() && !shape->count && o->proto(vm) == vm.protos.iteratorFamilies[state->family] &&
           familyIterates(vm, state->family);
}

bool familyIterates(VM& vm, int family)
{
    std::uint32_t& epoch = vm.nativeIterEpoch[family];
    if (epoch == vm.globalEpoch && !vm.compileRests)  // (as `arrayIterationProtosIntact`)
        return true;
    JSObject* const proto = vm.protos.iteratorFamilies[family];
    std::uint8_t attrs = 0;
    if (proto->proto(vm) != vm.protos.iterator || proto->findOwn(vm, vm.atoms.symIterator))
        return false;
    const JSValue* slot = proto->findOwn(vm, vm.atoms.next, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.origNativeNext[family].bits)
        return false;
    slot = vm.protos.iterator->findOwn(vm, vm.atoms.symIterator, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.origIteratorSelf.bits)
        return false;
    if (vm.watchMethod(proto, proto) && vm.watchMethod(vm.protos.iterator, vm.protos.iterator))
        epoch = vm.globalEpoch;
    return true;
}

bool tableItersIterate(VM& vm, bool map) { return familyIterates(vm, map ? kMapIterator : kSetIterator); }

const FastNative kTableHelpers[2] = {scriptWalks, scriptEachSlow};
int tableLoopKind(const Rare* r) noexcept { return r->native == tableForEach ? int(kindOf(r->nativeData).isMap) : -1; }

bool nothingCloses(VM& vm)
{
    if (vm.noCloseEpoch == vm.globalEpoch && !vm.compileRests)  // (a compile notes what it rests on, below)
        return true;
    for (JSObject* const p : {vm.protos.iteratorFamilies[kArrayIterator], vm.protos.iteratorFamilies[kMapIterator], vm.protos.iteratorFamilies[kSetIterator],
                              vm.protos.iterator, vm.protos.object})
        if (p->findOwn(vm, vm.atoms.return_) || !vm.watchMethod(p, p))
            return false;
    vm.noCloseEpoch = vm.globalEpoch;
    return true;
}

int tableIteratorOf(JSFunction* f, bool* map) noexcept
{
    if (f->rare()->native != tableIterator)
        return 0;
    const std::intptr_t packed = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
    *map = kKinds[packed & 3].isMap;
    const int kind = int(packed >> 2);
    return *map ? kind == 2 ? 1 : 2 + kind : kind == 1;
}

bool appendTable(VM& vm, JSArray* to, JSValue src)
{
    if (!isObject(src))
        return false;
    JSObject* const o = asObject(src);
    JSValue table = src;
    TableIter* it = nullptr;
    if (o->cls() == ObjClass::Iterator) {
        IteratorState* const state = iteratorStateOf(o);
        if (!state || (state->family != kMapIterator && state->family != kSetIterator && state->family != kArrayIterator))
            return false;
        if (!nativeIterates(vm, o))
            return false;
        if (state->family == kArrayIterator)
            return appendArrayWalk(vm, to, state);
        it = static_cast<TableIter*>(state);
        table = it->table;
        if (!isObject(table))
            return true;
    } else if (!tablePristine(vm, o)) {
        return false;
    }
    const TableState& t = *tableOf(asObject(table));
    const int kind = it ? it->kind : t.isMap ? 2 : 0;
    const Entry_* const first = it ? t.after(it->last, &it->at) : t.entries.begin();
    const Entry_* const end = t.entries.end();
    to->reserve(vm, std::uint32_t(to->length + t.size()));
    // (No code of the program runs: the entries stay where they are.)
    if (kind != 2 && to->boxed()) {
        const bool second = kind == 1 && t.isMap;
        const std::uint32_t before = to->length;
        JSValue* out = to->store + before;
        for (const Entry_* e = first; e && e != end; ++e)
            if (e->live) {
                *out = second ? e->value : e->key;
                retain(*out++);
            }
        to->length = std::uint32_t(out - to->store);
        to->repack(before);
        if (it)
            it->clear(vm);
        return true;
    }
    for (const Entry_* e = first; e && e != end; ++e) {
        if (!e->live)
            continue;
        if (kind == 2) {
            JSArray* const pair = vm.newArray(vm.protos.array, 0, 2);
            Handle keep = Handle::adopt(toJSValue(pair));
            retain(e->key);
            pair->append(vm, e->key);
            const JSValue second = t.isMap ? e->value : e->key;
            retain(second);
            pair->append(vm, second);
            to->append(vm, keep.take());
        } else {
            const JSValue v = kind == 1 && t.isMap ? e->value : e->key;
            retain(v);
            to->append(vm, v);
        }
    }
    if (it)
        it->clear(vm);
    return true;
}

JSValue tableIteratorRest(VM& vm, JSObject* o)
{
    if (o->cls() != ObjClass::Iterator || (iteratorFamilyOf(o) != kMapIterator && iteratorFamilyOf(o) != kSetIterator))
        return JSValue::undefined();
    const auto* const it = static_cast<const TableIter*>(iteratorStateOf(o));
    JSArray* const out = vm.newArray(vm.protos.array, 0, 0);
    Handle keep = Handle::adopt(toJSValue(out));
    const auto add = [&](JSValue v) {
        retain(v);
        out->append(vm, v);
    };
    if (isObject(it->table)) {
        std::uint32_t at = it->at;
        for (const Entry_* e = it->state->after(it->last, &at); e; e = it->state->after(e->seq, &at)) {
            if (it->kind != 1)
                add(e->key);
            if (it->kind != 0)
                add(it->state->isMap ? e->value : e->key);
        }
    }
    Key pairs = vm.internKey(std::string_view("pairs"));
    out->putOwn(vm, pairs, JSValue::boolean(it->kind == 2), attr::kDefault);
    detail::decRef(pairs);
    return keep.take();
}

JSArray* arrayOfTable(VM& vm, JSValue src)
{
    // (As large as the whole table: an iterator of it is nearly always a new one.)
    const JSObject* o = isObject(src) ? asObject(src) : nullptr;
    if (o && o->cls() == ObjClass::Iterator) {
        const IteratorState* const state = iteratorStateOf(asObject(src));
        o = state && (state->family == kMapIterator || state->family == kSetIterator) && isObject(static_cast<const TableIter*>(state)->table)
                ? asObject(static_cast<const TableIter*>(state)->table)
                : nullptr;
    }
    const bool table = o && (o->cls() == ObjClass::Map || o->cls() == ObjClass::Set);
    JSArray* const out = vm.newArray(vm.protos.array, 0, table ? tableSizeOf(const_cast<JSObject*>(o)) : 0);
    Handle keep = Handle::adopt(toJSValue(out));
    return appendTable(vm, out, src) ? static_cast<JSArray*>(asObject(keep.take())) : nullptr;
}

/// `values()`, `keys()` or `entries()` of a table of class `cls` from compiled code (`DirectNative`).
template <ObjClass cls, int kind>
static std::uint64_t SCRIPT_JIT_ABI directIterator(VM* vm, const JSValue* thisAndArgs, std::uint32_t) noexcept
{
    if (!isObject(thisAndArgs[0]) || asObject(thisAndArgs[0])->cls() != cls)
        return 0;
    try {
        return directResult(*vm, newNativeIterator<TableIter>(*vm, cls == ObjClass::Map ? kMapIterator : kSetIterator, thisAndArgs[0], kind));
    } catch (...) {
        return 0;
    }
}

JSValue tableWalkIterator(VM& vm, JSValue src, JSValue state)
{
    const bool map = asObject(src)->cls() == ObjClass::Map;
    const int family = map ? kMapIterator : kSetIterator;
    for (JSObject* p = vm.protos.iteratorFamilies[family]; p; p = p->proto(vm)) {
        if (p->cls() != ObjClass::Proxy && !p->findOwn(vm, vm.atoms.return_))
            continue;
        std::uint64_t last;
        const int gives = walkGives(state.asNumber(), &last);
        const JSValue it = newNativeIterator<TableIter>(vm, family, src, !map ? 1 : gives ? gives - 1 : 2);
        static_cast<TableIter*>(iteratorStateOf(asObject(it)))->last = last;
        return it;
    }
    return JSValue::undefined();
}

namespace {

// ---------------------------------------------------------- WeakRef and friends ---

/// A WeakRef. The collector takes the target for a key with no value, so the count this holds does not keep it; but in
/// the job that made the reference or read it, the target stays (the language's rule: what a program saw of a target
/// does not change before the job ends), and then it is listed as a value.
struct RefState : NativeState
{
    JSValue target = JSValue::undefined();
    VM* vm = nullptr;
    std::uint64_t kept = 0;  ///< the job (`VM::keptEpoch`) in which the target was last seen
    ~RefState() override { release(target); }
    void clear(VM&) noexcept override
    {
        release(target);
        target = JSValue::undefined();
    }
    bool ephemeron() const override { return true; }
    void values(Vec<JSValue>& out) const override
    {
        const bool strong = vm && kept == vm->keptEpoch;
        out.push_back(strong ? JSValue::undefined() : target);
        out.push_back(strong ? target : JSValue::undefined());
    }
    void dropEntries(bool (*isDead)(void*, JSValue), void* context) override
    {
        if (!isDead(context, target))
            return;
        const JSValue t = target;
        target = JSValue::undefined();
        release(t);
    }
};

NATIVE(weakRefCtor)
{
    UNUSED();
    if (vm.newTarget.isUndefined() || !isObject(self))
        return typeError(vm, "Constructor WeakRef requires 'new'");
    const JSValue t = arg(args, argc, 0);
    if (!isObject(t) && !(isSymbol(t) && !static_cast<ecmascript::SymbolCell*>(t.asCell())->registered))
        return typeError(vm, "WeakRef: invalid target");
    auto* state = new RefState();
    retain(t);
    state->target = t;
    state->vm = &vm;
    state->kept = vm.keptEpoch;
    Rare& rare = asObject(self)->rareOf(vm);
    delete rare.ext;
    rare.ext = state;
    retain(self);
    return self;
}

NATIVE(weakRefDeref)
{
    UNUSED();
    if (isObject(self))
        if (Rare* r = asObject(self)->rare())
            if (auto* state = dynamic_cast<RefState*>(r->ext)) {
                state->kept = vm.keptEpoch;
                retain(state->target);
                return state->target;
            }
    return typeError(vm, "WeakRef.prototype.deref called on incompatible receiver");
}

/// A FinalizationRegistry: for each registration a target and a token, held as a WeakRef holds its target, and a value
/// held for good. When the collector finds a target dead, the value goes to `ready` and a job is queued that calls the
/// callback with each (`runRegistryCleanup`); a registry that is dead itself calls nothing.
struct RegistryState : NativeState
{
    struct Cell
    {
        JSValue target, held, token;  ///< a target that is undefined: unregistered
        std::uint32_t next = 0;       ///< the next in the list of `byToken`, one more than its index
    };
    JSValue cleanup = JSValue::undefined();
    JSValue self = JSValue::undefined();  ///< the registry's object (not counted: it owns this)
    VM* vm = nullptr;
    Vec<Cell> cells;
    Vec<std::uint32_t> byToken;  ///< by the hash of a token: the first cell with one of that hash, one more than its index
    std::size_t unregistered = 0;
    internal::Vec<JSValue> ready;
    bool queued = false;

    std::uint32_t& listOf(JSValue token) noexcept
    {
        return byToken[std::size_t((token.bits * base::kGoldenRatio64) >> 32) & (byToken.size() - 1)];
    }
    void link(std::size_t i) noexcept
    {
        if (cells[i].token.isUndefined())
            return;
        std::uint32_t& first = listOf(cells[i].token);
        cells[i].next = first;
        first = std::uint32_t(i + 1);
    }
    /// The cells that were unregistered go, and the lists are made again.
    void tidy() noexcept
    {
        std::size_t n = 0;
        for (const Cell& c : cells)
            if (!c.target.isUndefined())
                cells[n++] = c;
        cells.resize(n);
        unregistered = 0;
        std::fill(byToken.begin(), byToken.end(), 0u);
        for (std::size_t i = 0; i < n; ++i)
            link(i);
    }
    void add(JSValue target, JSValue held, JSValue token)
    {
        if (cells.size() >= byToken.size()) {
            byToken.resize(std::max<std::size_t>(16, byToken.size() * 2));
            tidy();
        }
        cells.push_back(Cell{target, held, token});
        link(cells.size() - 1);
    }
    /// The cells with `token` go; what they held to `gone`.
    void remove(JSValue token, Vec<JSValue>& gone)
    {
        if (byToken.empty())
            return;
        for (std::uint32_t* at = &listOf(token); *at;) {
            Cell& c = cells[*at - 1];
            if (c.token != token) {
                at = &c.next;
                continue;
            }
            gone.push_back(c.target);
            gone.push_back(c.held);
            gone.push_back(c.token);
            *at = c.next;
            c = Cell{};
            ++unregistered;
        }
        if (unregistered > cells.size() / 2 + 8)
            tidy();
    }
    ~RegistryState() override { clear_(); }
    void clear(VM&) noexcept override { clear_(); }
    void clear_() noexcept
    {
        release(cleanup);
        cleanup = JSValue::undefined();
        for (const Cell& c : cells) {
            release(c.target);
            release(c.held);
            release(c.token);
        }
        cells.clear();
        byToken.clear();
        unregistered = 0;
        for (JSValue v : ready)
            release(v);
        ready.clear();
    }
    bool ephemeron() const override { return true; }
    void values(Vec<JSValue>& out) const override
    {
        // Pairs of a key and a value: a value under no key is held for good.
        out.push_back(JSValue::undefined());
        out.push_back(cleanup);
        for (const Cell& c : cells) {
            if (c.target.isUndefined())
                continue;
            out.push_back(c.target);
            out.push_back(JSValue::undefined());
            out.push_back(c.token);
            out.push_back(JSValue::undefined());
            out.push_back(JSValue::undefined());
            out.push_back(c.held);
        }
        for (JSValue v : ready) {
            out.push_back(JSValue::undefined());
            out.push_back(v);
        }
    }
    void dropEntries(bool (*isDead)(void*, JSValue), void* context) override
    {
        for (std::size_t i = 0; i < cells.size();) {
            Cell& c = cells[i];
            if (c.target.isUndefined() || !isDead(context, c.target)) {
                if (isDead(context, c.token)) {  // nothing can unregister with it any more
                    const JSValue t = c.token;
                    c.token = JSValue::undefined();
                    release(t);
                }
                ++i;
                continue;
            }
            const Cell gone = c;
            try {
                ready.push_back(gone.held);  // its count goes along
            } catch (...) {
                ++i;  // no room: the cell waits for the next collection
                continue;
            }
            cells[i] = cells.back();
            cells.pop_back();
            release(gone.target);
            release(gone.token);
        }
        tidy();
        if (!ready.empty() && !queued && vm) {
            try {
                vm->enqueueJob(10, self, JSValue::undefined(), JSValue::undefined());
                queued = true;
            } catch (...) {
            }
        }
    }
};

bool canBeHeldWeakly(JSValue v)
{
    return isObject(v) || (isSymbol(v) && !static_cast<ecmascript::SymbolCell*>(v.asCell())->registered);
}

RegistryState* thisRegistry(VM& vm, JSValue self, const char* method)
{
    if (isObject(self))
        if (Rare* r = asObject(self)->rare())
            if (auto* state = dynamic_cast<RegistryState*>(r->ext))
                return state;
    typeError(vm, std::string("FinalizationRegistry.prototype.") + method + " called on incompatible receiver");
    return nullptr;
}

NATIVE(registryCtor)
{
    UNUSED();
    if (vm.newTarget.isUndefined() || !isObject(self))
        return typeError(vm, "Constructor FinalizationRegistry requires 'new'");
    if (!isFunction(arg(args, argc, 0)))
        return typeError(vm, "FinalizationRegistry: cleanup must be callable");
    auto* state = new RegistryState();
    retain(args[0]);
    state->cleanup = args[0];
    state->self = self;
    state->vm = &vm;
    Rare& rare = asObject(self)->rareOf(vm);
    delete rare.ext;
    rare.ext = state;
    retain(self);
    return self;
}

NATIVE(registryRegister)
{
    UNUSED();
    RegistryState* state = thisRegistry(vm, self, "register");
    if (!state)
        return JSValue::exception();
    const JSValue target = arg(args, argc, 0), held = arg(args, argc, 1), token = arg(args, argc, 2);
    if (!canBeHeldWeakly(target))
        return typeError(vm, "FinalizationRegistry.prototype.register: invalid target");
    if (target == held || (target.isNumber() && held.isNumber() && target.asNumber() == held.asNumber()))
        return typeError(vm, "FinalizationRegistry.prototype.register: target and holdings must not be same");
    if (!canBeHeldWeakly(token) && !token.isUndefined())
        return typeError(vm, "FinalizationRegistry.prototype.register: invalid unregister token");
    state->add(target, held, token);
    retain(target);
    retain(held);
    retain(token);
    return JSValue::undefined();
}

NATIVE(registryUnregister)
{
    UNUSED();
    RegistryState* state = thisRegistry(vm, self, "unregister");
    if (!state)
        return JSValue::exception();
    const JSValue token = arg(args, argc, 0);
    if (!canBeHeldWeakly(token))
        return typeError(vm, "FinalizationRegistry.prototype.unregister: invalid unregister token");
    Vec<JSValue> gone;  // let go of when the list is as it should be
    state->remove(token, gone);
    for (JSValue v : gone)
        release(v);
    return JSValue::boolean(!gone.empty());
}

}  // namespace

void runRegistryCleanup(VM& vm, JSValue registry)
{
    const auto stateOf = [&]() -> RegistryState* {
        Rare* r = isObject(registry) ? asObject(registry)->rare() : nullptr;
        return r ? dynamic_cast<RegistryState*>(r->ext) : nullptr;
    };
    if (RegistryState* state = stateOf())
        state->queued = false;
    // (The callback may register and unregister, and a collection under it may add to the list.)
    for (;;) {
        RegistryState* state = stateOf();
        if (!state || state->ready.empty() || !isFunction(state->cleanup))
            return;
        const Handle held = Handle::adopt(state->ready.back());
        state->ready.pop_back();
        const Handle callback = Handle::retained(state->cleanup);
        const JSValue arg0 = held.get();
        JSValue r = vm.call(callback.get(), JSValue::undefined(), &arg0, 1);
        if (!r.isException()) {
            release(r);
            continue;
        }
        JSValue e = vm.exception;
        vm.exception = JSValue::undefined();
        vm.exceptionCode = ErrorCode::Ok;
        if (vm.ctx.jobError) {
            const Value thrown = toValue(vm, e);
            release(e);
            try {
                vm.ctx.jobError(thrown);
            } catch (...) {
            }
        } else {
            release(e);
        }
    }
}

double collectionSize(JSValue v, ObjClass cls)
{
    if (isObject(v) && asObject(v)->cls() == cls)
        if (TableState* t = tableOf(asObject(v)))
            return double(t->size());
    return -1;
}

int mapLookup(JSValue map, JSValue key, JSValue* out)
{
    if (isObject(map) && asObject(map)->cls() == ObjClass::Map)
        if (TableState* t = tableOf(asObject(map)))
            if (Entry_* e = t->find(key)) {
                retain(e->value);
                *out = e->value;
                return 1;
            }
    return 0;
}

bool mapStore(JSValue map, JSValue key, JSValue value)
{
    if (isObject(map) && asObject(map)->cls() == ObjClass::Map)
        if (TableState* t = tableOf(asObject(map))) {
            t->set(key, value);
            return true;
        }
    return false;
}

void installCollections(VM& vm)
{
    JSObject* objectProto = vm.protos.object;
    JSObject** protoSlots[] = {&vm.protos.map, &vm.protos.set, &vm.protos.weakMap, &vm.protos.weakSet};
    for (int i = 0; i < 4; ++i) {
        const Kind& k = kKinds[i];
        JSObject* proto = vm.newObject(objectProto);
        vm.setIntrinsic(protoSlots[i], proto);
        release(toJSValue(proto));
        void* data = reinterpret_cast<void*>(std::intptr_t(i));
        JSFunction* ctor = constructor(vm, k.name, tableCtor, 0, proto);
        ctor->rareOf(vm).nativeData = data;
        if (!k.isMap || true) {
            method(vm, proto, k.isMap ? "get" : "add", k.isMap ? tableGet : tableSet, k.isMap ? 1 : 1, data);
        }
        if (k.isMap) {
            method(vm, proto, "set", tableSet, 2, data);
        }
        method(vm, proto, "has", tableHas, 1, data);
        if (k.isMap) {
            method(vm, proto, "getOrInsert", tableGetOrInsert, 2, data);
            method(vm, proto, "getOrInsertComputed", tableGetOrInsert, 2, reinterpret_cast<void*>(std::intptr_t(i | 4)));
        }
        method(vm, proto, "delete", tableDelete, 1, data);
        proto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view(k.name)), attr::kConfigurable);
        if (k.weak && i == 3) {
            // The last of the weak ones: the references that go with them.
            JSObject* refProto = vm.newObject(vm.protos.object);
            constructor(vm, "WeakRef", weakRefCtor, 1, refProto);
            method(vm, refProto, "deref", weakRefDeref, 0);
            refProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("WeakRef")), attr::kConfigurable);
            release(toJSValue(refProto));
            JSObject* regProto = vm.newObject(vm.protos.object);
            constructor(vm, "FinalizationRegistry", registryCtor, 1, regProto);
            method(vm, regProto, "register", registryRegister, 2);
            method(vm, regProto, "unregister", registryUnregister, 1);
            regProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("FinalizationRegistry")), attr::kConfigurable);
            release(toJSValue(regProto));
        }
        if (k.weak)
            continue;
        method(vm, proto, "clear", tableClear, 0, data);
        method(vm, proto, "forEach", tableForEach, 1, data);
        {
            Key key = vm.internKey(std::string_view("size"));
            Key fnName = vm.internKey(std::string_view("get size"));
            JSFunction* getter = vm.newNativeFunction(vm.protos.function, tableSize, data, fnName, 0);
            Handle keep = Handle::adopt(toJSValue(getter));
            defineAccessor(vm, proto, key, toJSValue(getter), JSValue::undefined(), attr::kConfigurable);
            detail::decRef(key);
            detail::decRef(fnName);
        }
        auto packed = [&](int kind) { return reinterpret_cast<void*>(std::intptr_t(i | (kind << 2))); };
        JSFunction* entries = method(vm, proto, "entries", tableIterator, 0, packed(2));
        JSFunction* values = method(vm, proto, "values", tableIterator, 0, packed(1));
        JSFunction* keys = k.isMap ? method(vm, proto, "keys", tableIterator, 0, packed(0)) : values;
        entries->rare()->direct = k.isMap ? directIterator<ObjClass::Map, 2> : directIterator<ObjClass::Set, 2>;
        values->rare()->direct = k.isMap ? directIterator<ObjClass::Map, 1> : directIterator<ObjClass::Set, 1>;
        if (k.isMap)
            keys->rare()->direct = directIterator<ObjClass::Map, 0>;
        if (!k.isMap) {
            const char* const operations[] = {"union", "intersection", "difference", "symmetricDifference", "isSubsetOf",
                                              "isSupersetOf", "isDisjointFrom"};
            for (std::intptr_t op = 0; op < 7; ++op)
                method(vm, proto, operations[op], setOperation, 1, reinterpret_cast<void*>(op));
            retain(toJSValue(values));
            value(vm, proto, "keys", toJSValue(values));
        }
        (void)keys;
        JSFunction* iter = k.isMap ? entries : values;
        retain(toJSValue(iter));
        proto->putOwn(vm, vm.atoms.symIterator, toJSValue(iter), attr::kWritable | attr::kConfigurable);
        if (!k.weak) {
            vm.tableIterators[k.isMap] = toJSValue(iter);
            retain(toJSValue(iter));
        }
    }
}

namespace {

/// A new, empty table of the kind `k`, which keeps its state in its own cell.
JSObject* newTable(VM& vm, Shape* root, const Kind& k)
{
    auto* o = static_cast<JSObject*>(vm.allocCell(JSObject::bytesFor(3) + sizeof(TableState), vm::Kind::Object, k.cls, 3));
    o->h.shape = root->id;
    o->slots = nullptr;
    ::new (static_cast<void*>(o->embeddedState())) TableState(o, k.isMap, k.weak);
    return o;
}

}  // namespace

JSObject* newMapOrSet(VM& vm, bool map)
{
    return newTable(vm, vm.rootShapeFor(map ? vm.protos.map : vm.protos.set, 3), kKinds[map ? 0 : 1]);
}

JSArray* groupInMap(VM& vm, JSValue map, JSValue key)
{
    TableState& t = *tableOf(asObject(map));
    if (key.isDouble() && key.asDouble() == 0)
        key = JSValue::int32(0);
    if (const Entry_* const e = t.find(key))
        return static_cast<JSArray*>(asObject(e->value));
    JSArray* const group = vm.newArray(vm.protos.array);
    t.set(storedKey(vm, key), toJSValue(group));
    return group;
}

bool cloneEntries(JSObject* from, JSObject* to, JSValue (*copy)(void* context, JSValue v), void* context)
{
    const TableState& source = *tableOf(from);
    TableState& t = *tableOf(to);
    if (source.size() > t.entries.capacity())
        t.entries.move(to, source.size());
    // (`copy` runs no script: the source stays as it is. The keys stay different, so none is looked up.)
    for (const Entry_& e : source.entries) {
        if (!e.live)
            continue;
        Handle key = Handle::adopt(copy(context, e.key));
        if (key.get().isHole())
            return false;
        Handle value = Handle::adopt(copy(context, e.value));
        if (value.get().isHole())
            return false;
        t.add(key.take(), value.take());
    }
    if (!t.entries.empty())
        t.index.rebuild(to, t.entries);
    return true;
}

}  // namespace bi

FastNative tableGetNative() noexcept
{
    return bi::tableGet;
}

FastNative tableHasNative() noexcept
{
    return bi::tableHas;
}

FastNative tableSetNative() noexcept
{
    return bi::tableSet;
}

FastNative tableDeleteNative() noexcept
{
    return bi::tableDelete;
}

ObjClass tableClassOf(void* data) noexcept
{
    return bi::kindOf(data).cls;
}


extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTableEntry(std::uint64_t self, std::uint64_t key, std::uint64_t cls) noexcept
{
    const JSValue o = JSValue::raw(self), k = JSValue::raw(key);
    if (asObject(o)->cls() != ObjClass(cls))
        return 1;
    bi::TableState* t = bi::tableOf(asObject(o));
    if (!t || (isString(k) && !asString(k)->hash_ && (asString(k)->bits & (StringCell::kRope | StringCell::kLatin1))) ||
        (k.isDouble() && k.asDouble() == 0))
        return 1;
    const bi::Entry_* e = t->find(k);
    return e ? reinterpret_cast<std::uint64_t>(e + 1) : 0;
}

int bi::sameTables(VM& vm, JSObject* a, JSObject* b, std::uint8_t how, std::uint32_t depth, int (*same)(VM&, JSValue, JSValue, std::uint8_t, std::uint32_t))
{
    TableState *const t = tableOf(a), *const u = tableOf(b);
    if (t->size() != u->size())
        return 0;
    for (const Entry_& e : t->entries) {
        if (!e.live)
            continue;
        if (isObject(e.key))
            return -1;
        const Entry_* const other = u->find(e.key);
        if (!other)
            return how || t->isMap ? 0 : -1;  // (`a == b` may be so of two that are not the same)
        if (const int r = t->isMap ? same(vm, e.value, other->value, how, depth) : 1; r != 1)
            return r;
    }
    return 1;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTableWalk(VM* vm, std::uint64_t self) noexcept
{
    JSValue state;
    return bi::tableWalk(*vm, JSValue::raw(self), &state) && state.isInt32() ? std::uint64_t(state.asInt32()) : ~std::uint64_t(0);
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTableStep(std::uint64_t self, std::uint64_t state) noexcept
{
    JSValue at = JSValue::int32(std::int32_t(state));
    const bi::Entry_* e = bi::walkStep(JSValue::raw(self), &at);
    return !e ? 0 : at.isInt32() ? reinterpret_cast<std::uint64_t>(e + 1) : 1;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaTableFind(std::uint64_t self, std::uint64_t key, std::uint64_t clsAndHas)
{
    const JSValue o = JSValue::raw(self), k = JSValue::raw(key);
    const auto cls = ObjClass(clsAndHas >> 1);
    if (!isObject(o) || asObject(o)->cls() != cls)
        return JSValue::exception().bits;
    bi::TableState* t = bi::tableOf(asObject(o));
    // A string key is hashed here: one whose characters are still to be joined or widened would make something, which this
    // call may not; and -0, which is 0 here, is left to the native.
    if (!t || (isString(k) && !asString(k)->hash_ && (asString(k)->bits & (StringCell::kRope | StringCell::kLatin1))) ||
        (k.isDouble() && k.asDouble() == 0))
        return JSValue::exception().bits;
    const bi::Entry_* e = t->find(k);
    if (clsAndHas & 1)
        return JSValue::boolean(e != nullptr).bits;
    return e ? e->value.bits : JSValue::undefined().bits;  // (borrowed: the table holds it)
}

void tableStorage(NativeState* table, void (*visit)(void* context, const void* at, std::size_t bytes), void* context) noexcept
{
    const auto* t = static_cast<const bi::TableState*>(table);
    const auto each = [&](const void* at, std::size_t bytes) { visit(context, at, bytes); };
    if (t->entries.own)
        each(t->entries.own, bi::TableState::kFirstBytes);
    t->entries.storage(each);
    t->index.slots.storage(each);
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaTablePut(std::uint64_t self, std::uint64_t key, std::uint64_t value,
                                                            std::uint64_t clsAndDelete)
{
    const JSValue o = JSValue::raw(self), k = JSValue::raw(key);
    const auto cls = ObjClass(clsAndDelete >> 1);
    if (!isObject(o) || asObject(o)->cls() != cls)
        return JSValue::exception().bits;
    bi::TableState* t = bi::tableOf(asObject(o));
    // (A string that is no atom may have to be made one, and a weak table takes objects only.)
    if (!t || (isString(k) && !asString(k)->interned) || (t->weak && !isObject(k)))
        return JSValue::exception().bits;
    if (clsAndDelete & 1)
        return JSValue::boolean(t->remove(k)).bits;
    try {
        t->set(k, JSValue::raw(value));
    } catch (...) {
        return JSValue::exception().bits;
    }
    return self;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTablePut(VM* vm, std::uint64_t self, std::uint64_t key, std::uint64_t value,
                                                         std::uint64_t clsAndDelete) noexcept
{
    const JSValue o = JSValue::raw(self), k = JSValue::raw(key);
    if (!isObject(o) || asObject(o)->cls() != ObjClass(clsAndDelete >> 1))
        return 0;
    bi::TableState* t = bi::tableOf(asObject(o));
    if (!t || (t->weak && !isObject(k)))
        return 0;
    try {
        if (clsAndDelete & 1)
            return JSValue::boolean(t->remove(k)).bits;
        t->set(bi::storedKey(*vm, k), t->isMap ? JSValue::raw(value) : JSValue::undefined());
        return self;
    } catch (...) {
        return 0;
    }
}

JSObject* newTableFrom(VM& vm, JSFunction* f, JSValue init)
{
    JSObject* const made = newTableObject(vm, f);
    return init.isNullish() || bi::fillPlain(vm, made, bi::kindOf(f->rare()->nativeData), init) ? made : nullptr;
}

JSObject* newTableObject(VM& vm, JSFunction* f, Shape* root)
{
    const bi::Kind& k = bi::kindOf(f->rare()->nativeData);
    if (root)
        return bi::newTable(vm, root, k);
    const JSValue pv = *f->slotAt(2);
    return bi::newTable(vm, vm.rootShapeFor(isObject(pv) ? asObject(pv) : vm.protos.object, 3), k);
}

FastNative tableCtorNative() noexcept
{
    return bi::tableCtor;
}

FastNative tableSizeNative() noexcept
{
    return bi::tableSize;
}

ObjClass tableSizeClass(void* data) noexcept
{
    return bi::kindOf(data).cls;
}

std::uint32_t tableSizeOf(JSObject* table) noexcept
{
    const bi::TableState* t = bi::tableOf(table);
    return t ? std::uint32_t(t->size()) : 0;
}

TableLayout tableLayout() noexcept
{
    static const TableLayout layout = [] {
        const bi::TableState t(nullptr, true, false);
        const char* const base = reinterpret_cast<const char*>(static_cast<const NativeState*>(&t));
        TableLayout l;
        l.entries = std::int32_t(reinterpret_cast<const char*>(&t.entries) - base);
        l.dead = std::int32_t(reinterpret_cast<const char*>(&t.dead) - base);
        l.last = std::int32_t(reinterpret_cast<const char*>(&t.last) - base);
        l.slots = std::int32_t(reinterpret_cast<const char*>(&t.index.slots) - base);
        l.used = std::int32_t(reinterpret_cast<const char*>(&t.index.used) - base);
        l.key = std::int32_t(offsetof(bi::Entry_, key));
        l.value = std::int32_t(offsetof(bi::Entry_, value));
        l.live = std::int32_t(offsetof(bi::Entry_, live));
        l.seq = std::int32_t(offsetof(bi::Entry_, seq));
        l.nextSeq = std::int32_t(reinterpret_cast<const char*>(&t.nextSeq) - base);
        l.walked = std::int32_t(reinterpret_cast<const char*>(&t.walked) - base);
        l.ok = sizeof(bi::Entry_) == 32 && sizeof(bool) == 1;
        return l;
    }();
    return layout;
}

IterLayout iterLayout() noexcept
{
    static const IterLayout layout = [] {
        alignas(bi::TableIter) char room[sizeof(bi::TableIter)] = {};
        auto* t = reinterpret_cast<bi::TableIter*>(room);
        const char* base = reinterpret_cast<const char*>(static_cast<NativeState*>(t));
        auto at = [&](const auto& field) { return std::int32_t(reinterpret_cast<const char*>(&field) - base); };
        return IterLayout{at(t->family), at(t->how), at(t->table), at(t->state), at(t->last), at(t->at), at(t->first), at(t->second),
                          std::int32_t(offsetof(bi::Entry_, seq)), bi::IteratorState::kTableValues, bi::IteratorState::kTablePairs};
    }();
    return layout;
}
}  // namespace vm
}  // namespace internal
}  // namespace script
