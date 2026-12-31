// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Shared internal vocabulary: reference handles, string encoding, raw access
// to the tagged `Value` representation. Everything here is used by both
// engines and every language front end.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mem/local_heap.hpp"
#include "mem/pool_allocator.hpp"
#include "sys/vm.hpp"
#include "script/context.hpp"
#include "script/value.hpp"

/// The calling convention between compiled code and the C++ it calls, or that calls it: System V's on every x86-64
/// system. On Windows that is not the system's own, which returns a pair of words through memory and lets a function
/// write the 32 bytes above its return address; compiled code keeps the System V layout there too, and the C++ side
/// that meets it is declared with this. Elsewhere it is the default and this is empty.
#if defined(_WIN32) && defined(__x86_64__) && defined(__clang__)
#define SCRIPT_JIT_ABI __attribute__((sysv_abi))
#else
#define SCRIPT_JIT_ABI
#endif

namespace script {

class Context;

namespace internal {

/// Where a `Value`'s tag and payload sit. The code generators bake these
/// offsets into every load and store, so they ask rather than assume.
struct ValueLayout
{
    std::size_t size = 0;
    std::size_t tagOffset = 0;
    std::size_t payloadOffset = 0;

    bool isExpected() const noexcept { return size == 16 && tagOffset == 0 && payloadOffset == 8; }
};

/// Where every variable-length buffer of the engine comes from: the elements
/// of an array, a property table, a temporary string. Slabs per size class,
/// shared by all contexts and with a cache per thread, so a process that keeps
/// growing and dropping such buffers never shreds the general allocator.
/// Requests above the small classes are mappings whose idle pages go back to
/// the OS.
mem::SizeClassPool& payloadPool();
/// The pool of the compilers' large blocks (syntax tree nodes): apart from `payloadPool`, so that the mappings of a
/// large compile, idle after it, do not push the program's own large buffers out of the idle mappings that pool keeps.
mem::SizeClassPool& compilePool();
/// The vm core keeps a cell's address in a value as it stands, so cells must sit below 2^47 (`kAddressLimit`), which
/// the kernel's own placement does not promise (aarch64 Linux maps from 2^48 down). The first heap of the process asks
/// libcore to place its mappings below that limit (LC-1); every heap is made from these options. Only when needed: a
/// machine whose kernel already places mappings below the limit (x86-64 Linux, Windows) is left exactly as it was, so
/// what passes there is unchanged. The probe is one page, mapped and unmapped.
inline bool reserveLowAddressSpace() noexcept
{
    static const bool needed = [] {
        const sys::VmRegion probe = sys::tryVmMap(1);
        if (!probe.base)
            return false;
        const bool high = reinterpret_cast<std::uintptr_t>(probe.base) + probe.bytes > (std::uint64_t(1) << 47);
        sys::vmUnmap(probe);
        if (high)
            sys::vmSetAddressCeiling(std::uint64_t(1) << 47);
        return high;
    }();
    return needed;
}
/// `owner`: what `mem::LocalHeap::ownerOf` answers for a small slot of the heap.
inline mem::LocalHeap::Options payloadHeapOptions(void* owner = nullptr)
{
    reserveLowAddressSpace();
    mem::LocalHeap::Options options;
    options.owner = owner;
    options.large = &payloadPool();
    options.hugeAfter = 1;  // huge pages past the first segment: splay -2.6%, earley-boyer -1.7%; a small context stays small
    return options;
}
/// A few freed small buffers per size, kept by each thread in front of `payloadPool`: a property table or an element
/// buffer made and dropped in a loop then costs a pop and a push. Bounded, and handed back when the thread ends.
namespace payload_cache {
inline constexpr std::size_t kGranule = 16;
inline constexpr std::size_t kMaxBytes = 1024;
inline constexpr std::size_t kBins = kMaxBytes / kGranule + 1;
/// Enough for a few thousand small tables: a structure is often freed whole and then built again.
inline constexpr std::size_t kBudget = std::size_t(512) << 10;
struct Cache
{
    void* head[kBins];
    std::uint32_t count[kBins];
    /// What all the bins hold together; a thread keeps no more than `kBudget`.
    std::size_t bytes;
    bool registered;
    bool dead;
};
extern thread_local Cache t_cache;
void* refill(std::size_t bytes);
void spill(void* p, std::size_t bytes) noexcept;

/// Out of line on purpose: every vector destructor calls these, and some of those run deep in recursion.
void* take(std::size_t bytes);
void give(void* p, std::size_t bytes) noexcept;
/// Past the cache: straight to `payloadPool`, or the OS beyond its classes.
void* takeLarge(std::size_t bytes);
/// Before a mapping of this size is made, the idle blocks of other sizes go back when they are as much: else a program that
/// makes one large buffer after the other, each of another size, holds twice what it uses.
constexpr std::size_t kUnmapFirst = std::size_t{8} << 20;
void unmapIdleFor(std::size_t bytes) noexcept;
/// The size of the block that a buffer of `bytes` has.
std::size_t blockBytes(std::size_t bytes) noexcept;
/// Hand what this thread's cache holds back to `payloadPool`, as a trim does.
void flushThisThread() noexcept;
void giveLarge(void* p, std::size_t bytes) noexcept;
/// A buffer of `oldBytes` made to hold `newBytes` without a copy (contents up to the smaller size kept): the same one
/// when both sizes take the same block, a large block remapped. Null when that cannot be done; `p` is then untouched.
/// Free the result with `newBytes`.
void* regrow(void* p, std::size_t oldBytes, std::size_t newBytes) noexcept;
}  // namespace payload_cache

/// `mem::PoolAllocator` over `payloadPool`, with the thread's small cache in front.
template <class T>
class PoolAlloc
{
public:
    using value_type = T;
    using is_always_equal = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    template <class U>
    struct rebind
    {
        using other = PoolAlloc<U>;
    };
    PoolAlloc() noexcept = default;
    template <class U>
    PoolAlloc(const PoolAlloc<U>&) noexcept
    {}
    T* allocate(std::size_t n)
    {
        static_assert(alignof(T) <= 16, "the cache hands out 16-byte granules");
        if (n <= payload_cache::kMaxBytes / sizeof(T))
            return static_cast<T*>(n ? payload_cache::take(n * sizeof(T)) : payload_cache::takeLarge(0));
        if (n > ~std::size_t{0} / sizeof(T))
            throw std::bad_alloc();
        return static_cast<T*>(payload_cache::takeLarge(n * sizeof(T)));
    }
    void deallocate(T* p, std::size_t n) noexcept
    {
        if (n && n <= payload_cache::kMaxBytes / sizeof(T))
            payload_cache::give(p, n * sizeof(T));
        else
            payload_cache::giveLarge(p, n * sizeof(T));
    }
    friend bool operator==(const PoolAlloc&, const PoolAlloc&) noexcept { return true; }
    friend bool operator!=(const PoolAlloc&, const PoolAlloc&) noexcept { return false; }
};
/// A vector whose buffer comes from `payloadPool`. The kind every cell uses.
template <class T>
using Vec = std::vector<T, PoolAlloc<T>>;
template <class K, class V, class H = std::hash<K>, class E = std::equal_to<K>>
using PoolMap = std::unordered_map<K, V, H, E, PoolAlloc<std::pair<const K, V>>>;
template <class K, class V>
using PoolOrderedMap = std::map<K, V, std::less<K>, PoolAlloc<std::pair<const K, V>>>;
template <class K, class H = std::hash<K>, class E = std::equal_to<K>>
using PoolSet = std::unordered_set<K, H, E, PoolAlloc<K>>;

/// A vector that is one pointer: its size and its capacity are in front of its elements, and an empty one has no buffer.
/// For objects with many vectors that mostly stay empty (`vm::CodeBlock`). The buffer comes from `payloadPool`.
template <class T>
class LeanVec
{
public:
    using value_type = T;
    using size_type = std::size_t;
    using iterator = T*;
    using const_iterator = const T*;
    using reference = T&;
    using const_reference = const T&;

    LeanVec() noexcept = default;
    LeanVec(const LeanVec& o) { assign(o.begin(), o.end()); }
    LeanVec(LeanVec&& o) noexcept : data_(o.data_) { o.data_ = nullptr; }
    ~LeanVec() { release(); }
    LeanVec& operator=(const LeanVec& o)
    {
        if (this != &o)
            assign(o.begin(), o.end());
        return *this;
    }
    LeanVec& operator=(LeanVec&& o) noexcept
    {
        if (this != &o) {
            release();
            data_ = o.data_;
            o.data_ = nullptr;
        }
        return *this;
    }

    std::size_t size() const noexcept { return data_ ? head()->size : 0; }
    std::size_t capacity() const noexcept { return data_ ? head()->capacity : 0; }
    bool empty() const noexcept { return size() == 0; }
    T* data() noexcept { return data_; }
    const T* data() const noexcept { return data_; }
    T* begin() noexcept { return data_; }
    const T* begin() const noexcept { return data_; }
    T* end() noexcept { return data_ + size(); }
    const T* end() const noexcept { return data_ + size(); }
    T& operator[](std::size_t i) noexcept { return data_[i]; }
    const T& operator[](std::size_t i) const noexcept { return data_[i]; }
    T& front() noexcept { return data_[0]; }
    const T& front() const noexcept { return data_[0]; }
    T& back() noexcept { return data_[size() - 1]; }
    const T& back() const noexcept { return data_[size() - 1]; }

    void reserve(std::size_t n)
    {
        if (n > capacity())
            move(n);
    }
    void resize(std::size_t n)
    {
        truncate(n);
        reserve(n);
        for (std::size_t i = size(); i < n; ++i)
            ::new (static_cast<void*>(data_ + i)) T();
        setSize(n);
    }
    void resize(std::size_t n, const T& v)
    {
        truncate(n);
        reserve(n);
        for (std::size_t i = size(); i < n; ++i)
            ::new (static_cast<void*>(data_ + i)) T(v);
        setSize(n);
    }
    void clear() noexcept { truncate(0); }
    template <class... Args>
    T& emplace_back(Args&&... args)
    {
        const std::size_t n = size();
        if (n == capacity()) {
            T v(std::forward<Args>(args)...);  // made first: an argument may be one of the elements
            move(n ? 2 * n : 1);
            ::new (static_cast<void*>(data_ + n)) T(std::move(v));
        } else {
            ::new (static_cast<void*>(data_ + n)) T(std::forward<Args>(args)...);
        }
        head()->size = std::uint32_t(n + 1);
        return data_[n];
    }
    void push_back(const T& v) { emplace_back(v); }
    void push_back(T&& v) { emplace_back(std::move(v)); }
    void pop_back() noexcept { truncate(size() - 1); }
    void assign(std::size_t n, const T& v)
    {
        clear();
        resize(n, v);
    }
    /// The elements of another container.
    template <class It, class = typename std::iterator_traits<It>::iterator_category>
    void assign(It first, It last)
    {
        clear();
        reserve(std::size_t(std::distance(first, last)));
        for (; first != last; ++first)
            emplace_back(*first);
    }
    /// `first` to `last` (not elements of this vector) before `at`.
    template <class It, class = typename std::iterator_traits<It>::iterator_category>
    T* insert(const T* at, It first, It last)
    {
        const std::size_t index = std::size_t(at - data_), old = size();
        for (; first != last; ++first)
            emplace_back(*first);
        std::rotate(data_ + index, data_ + old, data_ + size());
        return data_ + index;
    }
    T* insert(const T* at, const T& v)
    {
        const std::size_t index = std::size_t(at - data_);
        emplace_back(v);
        std::rotate(data_ + index, data_ + size() - 1, data_ + size());
        return data_ + index;
    }
    T* erase(const T* first, const T* last)
    {
        T* to = data_ + (first - data_);
        truncate(std::size_t(std::move(data_ + (last - data_), end(), to) - data_));
        return to;
    }
    T* erase(const T* at) { return erase(at, at + 1); }
    void swap(LeanVec& o) noexcept { std::swap(data_, o.data_); }
    void shrink_to_fit()
    {
        if (size() < capacity())
            move(size());
    }

private:
    struct Head
    {
        std::uint32_t size, capacity;
    };
    static_assert(alignof(T) <= alignof(std::uint64_t), "the head is eight bytes in front of the elements");
    static std::size_t words(std::size_t n) noexcept { return 1 + (n * sizeof(T) + 7) / 8; }
    Head* head() const noexcept { return reinterpret_cast<Head*>(data_) - 1; }
    void setSize(std::size_t n) noexcept
    {
        if (data_)
            head()->size = std::uint32_t(n);
    }
    void truncate(std::size_t n) noexcept
    {
        for (std::size_t i = size(); i > n; --i)
            data_[i - 1].~T();
        if (n < size())
            head()->size = std::uint32_t(n);
    }
    /// Into a buffer of `n` elements (not fewer than there are); no buffer for none.
    void move(std::size_t n)
    {
        if (n > 0xFFFFFFFFu)
            throw std::bad_alloc();
        T* to = nullptr;
        const std::size_t count = size();
        if (n) {
            auto* h = reinterpret_cast<Head*>(PoolAlloc<std::uint64_t>().allocate(words(n)));
            h->size = std::uint32_t(count);
            h->capacity = std::uint32_t(n);
            to = reinterpret_cast<T*>(h + 1);
            if (std::is_trivially_copyable<T>::value) {
                if (count)
                    std::memcpy(static_cast<void*>(to), static_cast<const void*>(data_), count * sizeof(T));
            } else {
                for (std::size_t i = 0; i < count; ++i) {
                    ::new (static_cast<void*>(to + i)) T(std::move(data_[i]));
                    data_[i].~T();
                }
            }
        }
        if (data_)
            PoolAlloc<std::uint64_t>().deallocate(reinterpret_cast<std::uint64_t*>(head()), words(capacity()));
        data_ = to;
    }
    void release() noexcept
    {
        if (!data_)
            return;
        truncate(0);
        PoolAlloc<std::uint64_t>().deallocate(reinterpret_cast<std::uint64_t*>(head()), words(capacity()));
        data_ = nullptr;
    }

    T* data_ = nullptr;
};

/// Strings are UTF-16 because `string.Length`, indexing and `char` follow the
/// languages rather than the storage. Conversion to and from UTF-8 happens
/// only at the C++ boundary.
using Char = char16_t;
using String = std::basic_string<Char, std::char_traits<Char>, PoolAlloc<Char>>;
using StringView = std::u16string_view;

std::string toUtf8(StringView s);
String fromUtf8(std::string_view s);
/// Widen an ASCII literal; the engine's own names never leave ASCII.
String ascii(std::string_view s);

/// A table hash over the code units. Not stable across versions: never stored.
std::size_t hashString(StringView s) noexcept;
/// `hashString` of the units that `length` bytes widen to.
std::size_t hashLatin1(const std::uint8_t* bytes, std::size_t length) noexcept;

/// `s` as bytes, when every unit is ASCII: what the number parsers read. Short
/// text stays on the stack, so reading a number makes no heap traffic.
class AsciiText
{
public:
    explicit AsciiText(StringView s);
    bool isAscii() const noexcept { return ascii_; }
    std::string_view view() const noexcept { return view_; }

private:
    char small_[64];
    std::string large_;
    std::string_view view_;
    bool ascii_ = true;
};

/// `"s"`, escaped as JSON says.
void appendJsonQuoted(StringView s, String& out);

/// `String(number)` as ECMAScript spells it: the shortest round-tripping
/// decimal, exponential notation exactly where the language says. This is how
/// a number with no language behind it -- a host-made `Value(1e21)` -- prints.
String numberToString(double d);
/// The same text into `out`, which has room for `kMaxNumberText` units; the length. No memory is asked for.
constexpr std::size_t kMaxNumberText = 32;
std::size_t formatNumber(double d, Char* out) noexcept;
/// Appends `digits` laid out without an exponent: `1234.5`, `0.0012`, `1200`.
void appendPlainDecimal(const char* digits, int count, int pointPosition, String& out);

/// The garbage-collected cell header lives in `script::detail` so that the
/// public `Value` can name it without pulling the engine into a public header.
using GCObject = ::script::detail::GCObject;

struct StringCell;
struct Box;
struct ContextImpl;
/// A string where a cell of any kind is named (`heap.hpp`: `isStringCell`, `asStringCell` go back).
inline GCObject* asCell(StringCell* s) noexcept { return reinterpret_cast<GCObject*>(s); }
inline const GCObject* asCell(const StringCell* s) noexcept { return reinterpret_cast<const GCObject*>(s); }

/// An owning handle to a GC cell. Assignment and destruction maintain the
/// reference count; the cycle collector deals with what refcounting cannot.
template <class T>
class Ref
{
public:
    Ref() noexcept = default;
    /// `adopt` takes over an existing reference instead of adding one.
    Ref(T* p, bool adopt = false) noexcept : p_(p)
    {
        if (p_ && !adopt)
            detail::incRef(base(p_));
    }
    Ref(const Ref& o) noexcept : Ref(o.p_) {}
    Ref(Ref&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ~Ref() { reset(); }

    Ref& operator=(const Ref& o) noexcept
    {
        Ref tmp(o);
        std::swap(p_, tmp.p_);
        return *this;
    }
    Ref& operator=(Ref&& o) noexcept
    {
        if (this != &o) {
            reset();
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }

    void reset(T* p = nullptr, bool adopt = false) noexcept
    {
        T* old = p_;
        p_ = p;
        if (p_ && !adopt)
            detail::incRef(base(p_));
        if (old)
            detail::decRef(base(old));
    }

    T* get() const noexcept { return p_; }
    T* operator->() const noexcept { return p_; }
    T& operator*() const noexcept { return *p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }
    bool operator==(const Ref& o) const noexcept { return p_ == o.p_; }
    bool operator!=(const Ref& o) const noexcept { return p_ != o.p_; }

private:
    static GCObject* base(T* p) noexcept
    {
        if constexpr (std::is_same_v<T, StringCell>)
            return asCell(p);
        else
            return static_cast<GCObject*>(p);
    }
    T* p_ = nullptr;
};

}  // namespace internal

namespace detail {

inline void incRef(internal::StringCell* s) noexcept { incRef(internal::asCell(s)); }
inline void decRef(internal::StringCell* s) noexcept { decRef(internal::asCell(s)); }

/// The internals' key to the private representation of `Value`.
struct Access
{
    static GCObject* ptr(const Value& v) noexcept
    {
        return v.tag_ >= Type::String ? v.obj_ : nullptr;
    }
    static bool boolean(const Value& v) noexcept { return v.bool_; }
    static std::int32_t i4(const Value& v) noexcept { return v.int_; }
    static std::int64_t i8(const Value& v) noexcept { return v.long_; }
    static float r4(const Value& v) noexcept { return v.float_; }
    static double r8(const Value& v) noexcept { return v.double_; }

    /// Reinterpret the payload without touching the tag. The C# compiler
    /// emits the conversions it wants explicitly; this is how a slot declared
    /// `uint` gets at its bits.
    static std::uint32_t u4(const Value& v) noexcept { return std::uint32_t(v.int_); }
    static std::uint64_t u8(const Value& v) noexcept { return std::uint64_t(v.long_); }

    /// Retag in place. Used where the static type says the payload is already
    /// right, e.g. `(long)someInt` is a widening the compiler proved.
    static void retag(Value& v, Type t) noexcept { v.tag_ = t; }
    /// Move without releasing what `dst` held, field by field: the way it was most likely written, so the load of what
    /// was just stored is forwarded from the store.
    static void moveRaw(Value& dst, Value& src) noexcept
    {
        dst.tag_ = src.tag_;
        dst.long_ = src.long_;
        src.tag_ = Type::Null;
    }

    /// Wrap a cell, adding a reference.
    static Value make(Type t, GCObject* o) noexcept
    {
        Value v;
        v.tag_ = t;
        v.obj_ = o;
        if (o)
            incRef(o);
        return v;
    }
    static Value make(Type t, internal::StringCell* s) noexcept { return make(t, internal::asCell(s)); }
    static Value adopt(Type t, internal::StringCell* s) noexcept { return adopt(t, internal::asCell(s)); }
    static void lend(void* to, Type t, internal::StringCell* s) noexcept { lend(to, t, internal::asCell(s)); }
    /// Wrap a cell with no reference, at `to`: for a value that is never destroyed, of a cell that somebody else keeps.
    static void lend(void* to, Type t, GCObject* o) noexcept
    {
        Value* const v = new (to) Value();
        v->tag_ = t;
        v->obj_ = o;
    }
    /// Wrap a cell, taking over the caller's reference.
    static Value adopt(Type t, GCObject* o) noexcept
    {
        Value v;
        v.tag_ = t;
        v.obj_ = o;
        if (o && cellCount(o) == 0)
            incRef(o);  // (a new cell of a traced heap: nobody had a count)
        return v;
    }

    static CallInfo makeCallInfo(Context* ctx, const Value* self, const Value* args, std::size_t count,
                                 bool isNew) noexcept
    {
        CallInfo ci;
        ci.ctx_ = ctx;
        ci.this_ = self;
        ci.args_.data_ = args;
        ci.args_.size_ = count;
        ci.isNew_ = isNew;
        return ci;
    }

    /// Where the tag and the payload actually sit.
    static internal::ValueLayout layout() noexcept
    {
        Value v;
        const char* base = reinterpret_cast<const char*>(&v);
        internal::ValueLayout out;
        out.size = sizeof(Value);
        out.tagOffset = std::size_t(reinterpret_cast<const char*>(&v.tag_) - base);
        out.payloadOffset = std::size_t(reinterpret_cast<const char*>(&v.long_) - base);
        return out;
    }
};

}  // namespace detail

namespace internal {

/// Any numeric tag as a double. The vm core produces only `Double`,
/// so that case is the fast path; the others arrive from the host.
inline double numberOf(const Value& v) noexcept
{
    switch (v.type()) {
        case Type::Double: return detail::Access::r8(v);
        case Type::Int:
        case Type::Char: return detail::Access::i4(v);
        case Type::Long: return double(detail::Access::i8(v));
        case Type::Float: return detail::Access::r4(v);
        case Type::Bool: return detail::Access::boolean(v) ? 1 : 0;
        default: return 0;
    }
}
inline bool boolOf(const Value& v) noexcept
{
    return detail::Access::boolean(v);
}

}  // namespace internal
}  // namespace script

namespace std {
template <>
struct hash<script::internal::String>
{
    size_t operator()(const script::internal::String& s) const noexcept
    {
        return script::internal::hashString(s);
    }
};
}  // namespace std
