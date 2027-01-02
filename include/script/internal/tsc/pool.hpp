// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The memory of a check: millions of short lists that are made, copied and thrown away, and that all go at the end.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/hash.hpp"
#include "mem/size_class_pool.hpp"

#if defined(__SANITIZE_ADDRESS__)
#define SCRIPT_TSC_NO_POOL 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SCRIPT_TSC_NO_POOL 1
#endif
#endif

namespace script {
namespace internal {
namespace tsc {

struct AtomText;

/// While one lives, the lists of its thread (and of the threads that parallelFor starts there) take their memory from it.
/// It must outlive them, but what still uses it at the end needs no destructor.
class PoolMemory
{
public:
    PoolMemory();
    ~PoolMemory();
    PoolMemory(const PoolMemory&) = delete;
    PoolMemory& operator=(const PoolMemory&) = delete;

    static PoolMemory* current() noexcept { return thread_.memory; }
    /// The names of the outermost memory: they go with it. Null without a memory.
    static std::atomic<const AtomText*>* names() noexcept { return thread_.memory ? thread_.memory->root_->names_ : nullptr; }
    static constexpr std::size_t kNameLists = std::size_t(1) << 15;
    /// Memory of the outermost memory for a name. `untakeName`: the last one that this thread took, which nobody uses.
    static void* takeName(std::size_t bytes)
    {
        bytes = (bytes + 7) & ~std::size_t(7);
        if (thread_.nameEnd - thread_.nameAt < bytes)
            return moreNames(bytes);
        thread_.nameAt += bytes;
        return reinterpret_cast<void*>(thread_.nameAt - bytes);
    }
    static void untakeName(void* p, std::size_t bytes) noexcept
    {
        if (reinterpret_cast<std::uintptr_t>(p) + ((bytes + 7) & ~std::size_t(7)) == thread_.nameAt)
            thread_.nameAt = reinterpret_cast<std::uintptr_t>(p);
    }
    /// A block of "kBlock" bytes for its caller to keep. One that a memory inside this one had before is used again: its
    /// pages are there, and a new one costs the system a fault for each.
    static constexpr std::size_t kBlock = 256 * 1024;
    using Block = mem::SizeClassPool::Block;
    static Block takeBlock();
    static void giveBlock(Block block) noexcept;
    static void* take(std::size_t bytes)
    {
        const std::size_t c = sizeClass(bytes);
        if (c < kClasses)
            if (void* p = thread_.free[c]) {
                thread_.free[c] = *static_cast<void**>(p);
                return p;
            }
        return more(bytes, c);
    }
    static void give(void* p, std::size_t bytes) noexcept
    {
        const std::size_t c = sizeClass(bytes);
        if (c >= kClasses || !thread_.memory)
            return drop(p, bytes);
        *static_cast<void**>(p) = thread_.free[c];
        thread_.free[c] = p;
    }

private:
    // Steps of 16 bytes up to 512, then four steps for each power of two up to 1 MB. What is larger is the system's own.
    static constexpr std::size_t kSmall = 32, kClasses = kSmall + 44;
    static std::size_t sizeClass(std::size_t bytes) noexcept
    {
#if defined(SCRIPT_TSC_NO_POOL)
        return kClasses;  // a sanitizer sees each list by itself
#endif
        if (bytes <= kSmall * 16)
            return bytes ? (bytes - 1) / 16 : 0;
        std::size_t c = kSmall, step = 128;
        for (; step * 8 < bytes; step *= 2)
            c += 4;
        return c + (bytes - 1) / step - 4;
    }
    struct Thread
    {
        PoolMemory* memory;
        std::uintptr_t at, end;
        std::uintptr_t nameAt, nameEnd;
        void* free[kClasses];
    };
    static thread_local Thread thread_;
    static void* more(std::size_t bytes, std::size_t c);
    static void* moreNames(std::size_t bytes);
    static void drop(void* p, std::size_t bytes) noexcept;

public:
    /// Makes a memory the one of this thread as long as it lives.
    class Use
    {
    public:
        explicit Use(PoolMemory* memory) noexcept;
        ~Use();
        Use(const Use&) = delete;
        Use& operator=(const Use&) = delete;

    private:
        Thread before_;
    };

private:
    std::mutex mutex_;
    std::vector<Block> blocks_, large_;  ///< large: not of "kBlock" bytes
    std::vector<Block> spare_;           ///< blocks that nobody uses
    std::vector<Thread> idleThreads_;    ///< saved worker bump tails/freelists for reuse across parallelFor phases
    PoolMemory* const outer_;            ///< the one of the thread that made this one: it gets the blocks at the end
    PoolMemory* const root_;             ///< the outermost one, this one if it has no outer
    std::vector<Block> nameBlocks_;      ///< of the outermost: the lists of the names, and then the names
    std::atomic<const AtomText*>* names_ = nullptr;  ///< of the outermost: `kNameLists` lists by hash
    Use use_;
};

template <class T>
struct PoolAllocator
{
    using value_type = T;
    PoolAllocator() noexcept = default;
    template <class U>
    PoolAllocator(const PoolAllocator<U>&) noexcept {}
    T* allocate(std::size_t n) { return static_cast<T*>(PoolMemory::take(n * sizeof(T))); }
    void deallocate(T* p, std::size_t n) noexcept { PoolMemory::give(p, n * sizeof(T)); }
};
template <class T, class U>
bool operator==(const PoolAllocator<T>&, const PoolAllocator<U>&) noexcept { return true; }
template <class T, class U>
bool operator!=(const PoolAllocator<T>&, const PoolAllocator<U>&) noexcept { return false; }

template <class K, class V, class H = std::hash<K>, class E = std::equal_to<K>>
using PoolHashMap = std::unordered_map<K, V, H, E, PoolAllocator<std::pair<const K, V>>>;
template <class K, class H = std::hash<K>, class E = std::equal_to<K>>
using PoolHashSet = std::unordered_set<K, H, E, PoolAllocator<K>>;

/// As std::vector, in one pointer: the count is in front of the elements. Most lists of a type or a symbol are empty.
template <class T>
class PoolVector
{
    struct Head
    {
        std::uint32_t size, capacity;
    };
    static_assert(alignof(T) <= 16);
    static constexpr std::size_t kOffset = alignof(T) > sizeof(Head) ? alignof(T) : sizeof(Head);

public:
    using value_type = T;
    using allocator_type = PoolAllocator<T>;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T&;
    using const_reference = const T&;
    using iterator = T*;
    using const_iterator = const T*;

    PoolVector() noexcept = default;
    explicit PoolVector(std::size_t n) { resize(n); }
    PoolVector(std::size_t n, const T& value) { resize(n, value); }
    PoolVector(std::initializer_list<T> list) : PoolVector(list.begin(), list.end()) {}
    template <class It, class = typename std::iterator_traits<It>::iterator_category>
    PoolVector(It first, It last) { insert(end(), first, last); }
    PoolVector(const PoolVector& other) : PoolVector(other.begin(), other.end()) {}
    PoolVector(PoolVector&& other) noexcept : p_(std::exchange(other.p_, nullptr)) {}
    PoolVector& operator=(const PoolVector& other)
    {
        if (this != &other)
            assign(other.begin(), other.end());
        return *this;
    }
    PoolVector& operator=(PoolVector&& other) noexcept
    {
        PoolVector(std::move(other)).swap(*this);
        return *this;
    }
    ~PoolVector()
    {
        clear();
        giveBack();
    }
    void swap(PoolVector& other) noexcept { std::swap(p_, other.p_); }

    std::size_t size() const noexcept { return p_ ? head()->size : 0; }
    std::size_t capacity() const noexcept { return p_ ? head()->capacity : 0; }
    bool empty() const noexcept { return size() == 0; }
    T* data() noexcept { return p_; }
    const T* data() const noexcept { return p_; }
    T* begin() noexcept { return p_; }
    const T* begin() const noexcept { return p_; }
    T* end() noexcept { return p_ + size(); }
    const T* end() const noexcept { return p_ + size(); }
    auto rbegin() noexcept { return std::reverse_iterator<T*>(end()); }
    auto rbegin() const noexcept { return std::reverse_iterator<const T*>(end()); }
    auto rend() noexcept { return std::reverse_iterator<T*>(begin()); }
    auto rend() const noexcept { return std::reverse_iterator<const T*>(begin()); }
    T& operator[](std::size_t i) noexcept { return p_[i]; }
    const T& operator[](std::size_t i) const noexcept { return p_[i]; }
    T& front() noexcept { return *p_; }
    const T& front() const noexcept { return *p_; }
    T& back() noexcept { return end()[-1]; }
    const T& back() const noexcept { return end()[-1]; }

    void reserve(std::size_t n)
    {
        if (n > capacity())
            grow(n);
    }
    void clear() noexcept { cut(0); }
    void resize(std::size_t n)
    {
        cut(n);
        reserve(n);
        for (std::size_t i = size(); i < n; ++i)
            emplace_back();
    }
    void resize(std::size_t n, const T& value)
    {
        const T copy(value);
        cut(n);
        reserve(n);
        for (std::size_t i = size(); i < n; ++i)
            emplace_back(copy);
    }
    void assign(std::size_t n, const T& value)
    {
        const T copy(value);
        clear();
        resize(n, copy);
    }
    template <class It, class = typename std::iterator_traits<It>::iterator_category>
    void assign(It first, It last)
    {
        clear();
        insert(end(), first, last);
    }
    void push_back(const T& value) { emplace_back(value); }
    void push_back(T&& value) { emplace_back(std::move(value)); }
    template <class... Args>
    T& emplace_back(Args&&... args)
    {
        const std::size_t n = size();
        if (n == capacity()) {
            T made(std::forward<Args>(args)...);  // (an argument may be in this list)
            grow(n + 1);
            ::new (p_ + n) T(std::move(made));
        } else {
            ::new (p_ + n) T(std::forward<Args>(args)...);
        }
        ++head()->size;
        return p_[n];
    }
    void pop_back() noexcept { cut(size() - 1); }
    T* insert(const T* at, T value)
    {
        const std::size_t i = std::size_t(at - p_);
        emplace_back(std::move(value));
        std::rotate(p_ + i, end() - 1, end());
        return p_ + i;
    }
    template <class It, class = typename std::iterator_traits<It>::iterator_category>
    T* insert(const T* at, It first, It last)
    {
        const std::size_t i = std::size_t(at - p_), before = size();
        reserve(before + std::size_t(std::distance(first, last)));
        for (; first != last; ++first)
            emplace_back(*first);
        if (i != before)
            std::rotate(p_ + i, p_ + before, end());
        return p_ + i;
    }
    T* erase(const T* at) { return erase(at, at + 1); }
    T* erase(const T* first, const T* last)
    {
        T* const from = p_ + (first - p_);
        T* const rest = std::move(p_ + (last - p_), end(), from);
        cut(std::size_t(rest - p_));
        return from;
    }
    friend bool operator==(const PoolVector& a, const PoolVector& b) { return std::equal(a.begin(), a.end(), b.begin(), b.end()); }
    friend bool operator!=(const PoolVector& a, const PoolVector& b) { return !(a == b); }

private:
    Head* head() const noexcept { return reinterpret_cast<Head*>(reinterpret_cast<char*>(p_) - sizeof(Head)); }
    void cut(std::size_t n) noexcept
    {
        const std::size_t before = size();
        if (n >= before)
            return;
        if constexpr (!std::is_trivially_destructible_v<T>)
            for (std::size_t i = n; i < before; ++i)
                p_[i].~T();
        head()->size = std::uint32_t(n);
    }
    void giveBack() noexcept
    {
        if (p_)
            PoolMemory::give(reinterpret_cast<char*>(p_) - kOffset, kOffset + capacity() * sizeof(T));
        p_ = nullptr;
    }
    void grow(std::size_t least)
    {
        const std::size_t n = size(), room = std::max(least, capacity() * 2);
        // All that the block of the pool holds.
        const std::size_t bytes = (kOffset + room * sizeof(T) + 15) & ~std::size_t(15), fits = (bytes - kOffset) / sizeof(T);
        T* const to = reinterpret_cast<T*>(static_cast<char*>(PoolMemory::take(kOffset + fits * sizeof(T))) + kOffset);
        for (std::size_t i = 0; i < n; ++i) {
            ::new (to + i) T(std::move(p_[i]));
            p_[i].~T();
        }
        giveBack();
        p_ = to;
        *head() = Head{std::uint32_t(n), std::uint32_t(fits)};
    }
    T* p_ = nullptr;
};

/// The ids of some types and what else tells one instantiation from another.
using IdKey = std::basic_string<char32_t, std::char_traits<char32_t>, PoolAllocator<char32_t>>;
struct IdKeyHash
{
    std::size_t operator()(const IdKey& key) const noexcept
    {
        std::uint64_t h = key.size();
        for (const char32_t c : key)
            h = (h ^ c) * base::kGoldenRatio64, h ^= h >> 32;
        return std::size_t(h);
    }
};
/// Values by such a key: one table and the text of all keys one after the other. A value moves when another is added.
template <class V>
class IdMap
{
public:
    using PoolOnly = int;  ///< (see Arena::make)
    struct Entry
    {
        std::uint32_t at = 0, size = 0, hash = 0;  ///< the key: from ids_[at - 1]; 0 is a free place
        V second{};
    };
    const Entry* end() const noexcept { return nullptr; }
    const Entry* find(const IdKey& key) const noexcept
    {
        if (count_ == 0)
            return nullptr;
        const Entry& e = table_[placeOf(key, std::uint32_t(IdKeyHash()(key)))];
        return e.at ? &e : nullptr;
    }
    V& operator[](const IdKey& key)
    {
        if (count_ * 4 >= table_.size() * 3)
            grow();
        const std::uint32_t hash = std::uint32_t(IdKeyHash()(key));
        Entry& e = table_[placeOf(key, hash)];
        if (!e.at) {
            e = Entry{std::uint32_t(ids_.size() + 1), std::uint32_t(key.size()), hash, V{}};
            ids_.insert(ids_.end(), key.begin(), key.end());
            ++count_;
        }
        return e.second;
    }
    /// Leaves a value that is there.
    void emplace(const IdKey& key, V value)
    {
        const std::size_t before = count_;
        V& at = (*this)[key];
        if (count_ != before)
            at = value;
    }
    std::size_t size() const noexcept { return count_; }
    void clear() noexcept
    {
        if (count_ != 0)
            std::fill(table_.begin(), table_.end(), Entry());
        count_ = 0;
        ids_.clear();
    }

private:
    /// Where `key` is, or the free place for it.
    std::size_t placeOf(const IdKey& key, std::uint32_t hash) const noexcept
    {
        const std::size_t mask = table_.size() - 1;
        for (std::size_t i = hash & mask;; i = (i + 1) & mask) {
            const Entry& e = table_[i];
            if (!e.at || (e.hash == hash && e.size == key.size() && std::equal(key.begin(), key.end(), ids_.data() + (e.at - 1))))
                return i;
        }
    }
    void grow()
    {
        PoolVector<Entry> to(std::max<std::size_t>(4, table_.size() * 2));
        for (const Entry& e : table_)
            if (e.at) {
                std::size_t i = e.hash & (to.size() - 1);
                while (to[i].at)
                    i = (i + 1) & (to.size() - 1);
                to[i] = e;
            }
        table_ = std::move(to);
    }
    PoolVector<Entry> table_;  ///< a power of two of places
    PoolVector<char32_t> ids_;
    std::size_t count_ = 0;
};

/// As std::function, but copies share what the function holds, and that is never destroyed: it must need no destructor.
template <class F>
class PoolFunction;
template <class R, class... A>
class PoolFunction<R(A...)>
{
public:
    PoolFunction(std::nullptr_t = nullptr) noexcept {}
    template <class F, class = std::enable_if_t<!std::is_same_v<std::decay_t<F>, PoolFunction> && !std::is_same_v<std::decay_t<F>, std::nullptr_t>>>
    PoolFunction(F&& f)
        : object_(::new (PoolMemory::take(sizeof(std::decay_t<F>))) std::decay_t<F>(std::forward<F>(f))),
          call_([](void* o, A... a) -> R { return (*static_cast<std::decay_t<F>*>(o))(std::forward<A>(a)...); })
    {}
    R operator()(A... a) const { return call_(object_, std::forward<A>(a)...); }
    explicit operator bool() const noexcept { return call_ != nullptr; }

private:
    void* object_ = nullptr;
    R (*call_)(void*, A...) = nullptr;
};

}  // namespace tsc
}  // namespace internal
}  // namespace script
