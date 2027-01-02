// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Where a syntax tree lives: its nodes, their lists and the texts of its literals are carved in order from blocks that go
// together, when the `TreeMemory` does. Nothing in a tree is freed by itself.
#pragma once

#include "script/internal/common.hpp"
#include "script/internal/ecmascript/names.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#endif

namespace script {
namespace internal {
namespace ecmascript {

/// The memory of the trees made while it is the thread's newest one, and the names in them. It must outlive them.
class TreeMemory
{
public:
    /// `names`: the table that the names go to, which must outlive this. Null: one of its own.
    explicit TreeMemory(NameTable* names = nullptr);
    ~TreeMemory();
    TreeMemory(const TreeMemory&) = delete;
    TreeMemory& operator=(const TreeMemory&) = delete;

    static TreeMemory& current() noexcept { return *newest(); }
    NameTable& names() noexcept { return *names_; }

    /// It is no longer the newest of this thread, which it is: another thread may `enter` it, or this one, or destroy it.
    void leave() noexcept
    {
        newest() = outer_;
        away_ = true;
    }
    void enter() noexcept
    {
        outer_ = newest();
        newest() = this;
        away_ = false;
    }

    /// `bytes` of memory for an object of an alignment up to 8.
    void* take(std::size_t bytes)
    {
        bytes = (bytes + 7) & ~std::size_t(7);
        if (std::size_t(end_ - at_) < bytes)
            more(bytes);
        char* const p = at_;
        at_ += bytes;
        used(p, bytes);
        return p;
    }
    /// Makes the last object that `take` gave, `from` bytes at `p`, `to` bytes long. False: it is not the last, or there is no room.
    bool extend(void* p, std::size_t from, std::size_t to) noexcept
    {
        from = (from + 7) & ~std::size_t(7), to = (to + 7) & ~std::size_t(7);
        if (static_cast<char*>(p) + from != at_ || std::size_t(end_ - at_) < to - from)
            return false;
        used(at_, to - from);
        at_ += to - from;
        return true;
    }
    /// An object with a destructor, which runs when the memory goes.
    template <class T, class... A>
    T* own(A&&... args)
    {
        struct Held : Owned
        {
            T object;
            explicit Held(A&&... a) : object(std::forward<A>(a)...) {}
        };
        static_assert(alignof(Held) <= 8, "the memory is for objects of an alignment up to 8");
        auto* h = ::new (take(sizeof(Held))) Held(std::forward<A>(args)...);
        h->destroy = [](Owned* o) { static_cast<Held*>(o)->~Held(); };
        h->before = owned_;
        owned_ = h;
        return &h->object;
    }
    /// A text that is no name: no table keeps it.
    Name* literal(String text) { return own<Name>(std::move(text)); }
    Name* literal(std::string_view source) { return own<Name>(source); }

    /// Where the next object goes. `rewind` puts it back there, when nothing uses what was made since: the parser drops the
    /// tree of one function after another, in memory that stays in the cache.
    struct Mark
    {
        char* at;
        const void* block;
        const void* owned;
    };
    Mark mark() const noexcept { return {at_, block_, owned_}; }
    void rewind(const Mark& mark) noexcept;

    /// While on, the blocks are of megabytes, which the system backs with huge pages: for the tree of a large source.
    void large(bool on) noexcept { large_ = on; }

    /// The first block is small and each next one twice as large: for one of many trees that wait at the same time.
    void small() noexcept { blockBytes_ = kSmallBlock; }

    std::uint32_t column = 0;  ///< the column the parser is at, which each node takes (0 outside parsing)

private:
    struct Owned
    {
        Owned* before;
        void (*destroy)(Owned*);
    };
    struct Block
    {
        Block* before;
        std::size_t capacity;  ///< what the pool gave, for its release
    };
    static TreeMemory*& newest() noexcept
    {
        static thread_local TreeMemory* t_newest = nullptr;
        return t_newest;
    }
    void more(std::size_t bytes);
    /// (For the sanitizer: what no object has is not to be touched.)
    static void used([[maybe_unused]] void* p, [[maybe_unused]] std::size_t bytes) noexcept
    {
#if defined(__SANITIZE_ADDRESS__)
        __asan_unpoison_memory_region(p, bytes);
#endif
    }

    /// A block is a mapping of the compilers' pool, not memory of the general allocator: the tree of a large program goes back
    /// to the pool whole, and the pool gives idle mappings back to the system.
    static constexpr std::size_t kBlockBytes = std::size_t(128) << 10;
    static constexpr std::size_t kSmallBlock = kBlockBytes / 8;

    char* at_ = nullptr;
    char* end_ = nullptr;
    Block* block_ = nullptr;
    Owned* owned_ = nullptr;
    std::optional<NameTable> own_;
    NameTable* names_;
    TreeMemory* outer_;
    std::size_t blockBytes_ = kBlockBytes;  ///< of the next block
    bool large_ = false;
    bool away_ = false;  ///< `leave`
};

/// Release thread-local cached tree blocks back to `compilePool()`.
void flushThreadCompileSpare() noexcept;

/// A list in the memory of a tree, of values that need no destructor. A copy shares the values.
template <class T>
struct TreeSpan
{
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>, "nobody destroys them");
    T* data = nullptr;
    std::uint32_t count = 0, room = 0;

    bool empty() const noexcept { return !count; }
    std::size_t size() const noexcept { return count; }
    T* begin() const noexcept { return data; }
    T* end() const noexcept { return data + count; }
    T& operator[](std::size_t i) const noexcept { return data[i]; }
    T& front() const noexcept { return data[0]; }
    T& back() const noexcept { return data[count - 1]; }
    void push_back(const T& value)
    {
        if (count == room) {
            const std::uint32_t more = room ? room * 2 : 4;
            T* const to = static_cast<T*>(TreeMemory::current().take(more * sizeof(T)));
            std::copy(begin(), end(), to);
            data = to, room = more;
        }
        ::new (static_cast<void*>(data + count++)) T(value);
    }
};

/// A text in the memory of the thread's newest tree, `a` and then `b`.
template <class C>
std::basic_string_view<C> treeText(std::basic_string_view<C> a, std::basic_string_view<C> b = {})
{
    auto* const to = static_cast<C*>(TreeMemory::current().take((a.size() + b.size()) * sizeof(C)));
    std::copy(b.begin(), b.end(), std::copy(a.begin(), a.end(), to));
    return {to, a.size() + b.size()};
}

/// The text of a node: a name of the tree's table or a literal, read as the `String` it holds.
class NameRef
{
public:
    NameRef() = default;
    NameRef(Name* name) noexcept : name_(name) {}
    NameRef& operator=(const String& text)
    {
        name_ = TreeMemory::current().names().name(text);
        return *this;
    }

    Name* name() const noexcept { return name_; }
    const String& str() const noexcept
    {
        if (BASE_UNLIKELY(name_ && !name_->bytes.empty())) {
            name_->text.assign(name_->bytes.begin(), name_->bytes.end());
            name_->bytes = {};
        }
        return name_ ? name_->text : none();
    }
    /// The text of a long constant as the source has it, and empty for any other.
    std::string_view bytes() const noexcept { return name_ ? name_->bytes : std::string_view(); }
    operator const String&() const noexcept { return str(); }
    operator StringView() const noexcept { return str(); }
    bool empty() const noexcept { return !name_ || (name_->text.empty() && name_->bytes.empty()); }
    std::size_t size() const noexcept { return str().size(); }
    Char operator[](std::size_t i) const noexcept { return str()[i]; }
    /// Whether it is the name `n` of the same table.
    bool is(const Name* n) const noexcept { return name_ == n; }

    friend bool operator==(const NameRef& a, const NameRef& b) noexcept
    {
        return a.name_ == b.name_ || (!(a.name_ && b.name_ && a.name_->only && b.name_->only) && a.str() == b.str());
    }
    friend bool operator!=(const NameRef& a, const NameRef& b) noexcept { return !(a == b); }
    friend bool operator==(const NameRef& a, const String& b) noexcept { return a.str() == b; }
    friend bool operator!=(const NameRef& a, const String& b) noexcept { return a.str() != b; }
    friend bool operator==(const String& a, const NameRef& b) noexcept { return a == b.str(); }
    friend bool operator!=(const String& a, const NameRef& b) noexcept { return a != b.str(); }
    template <std::size_t N>
    friend bool operator==(const NameRef& a, const Char (&b)[N]) noexcept
    {
        return a.size() == N - 1 && std::memcmp(a.str().data(), b, (N - 1) * sizeof(Char)) == 0;
    }
    template <std::size_t N>
    friend bool operator!=(const NameRef& a, const Char (&b)[N]) noexcept
    {
        return !(a == b);
    }
    friend String operator+(const NameRef& a, const String& b) { return a.str() + b; }
    friend String operator+(const String& a, const NameRef& b) { return a + b.str(); }
    friend String operator+(const NameRef& a, const Char* b) { return a.str() + b; }
    friend String operator+(const Char* a, const NameRef& b) { return a + b.str(); }

private:
    static const String& none() noexcept;
    Name* name_ = nullptr;
};

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
