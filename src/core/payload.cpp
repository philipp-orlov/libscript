// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/common.hpp"

#include <atomic>
#include <cstring>
#include <new>

#if defined(__SANITIZE_ADDRESS__)
#include <cstdlib>
/// Each buffer from the system, not from a pool, where one that was freed is still good memory to the sanitizer.
#define SCRIPT_BUFFERS_FROM_SYSTEM 1
#endif

namespace script {
namespace internal {

namespace {
/// The largest block of `payloadPool` that is cut from a slab.
constexpr std::size_t kSmallLimit = std::size_t{32} << 10;
}  // namespace

mem::SizeClassPool& payloadPool()
{
    // Never destroyed: a `Value` in a static may outlive anything else.
    static mem::SizeClassPool* const pool = [] {
        mem::PoolOptions options;
        // Four classes for each doubling from 256 bytes, and 16, 32, 48, 64, 128 and 192 below: a name of 10 characters
        // takes 32 bytes and a vector of 4 pointers 48, not 256. (The tree of a source of 9 MB held 55 MB of such names.)
        options.classes = mem::ClassTable::quarterSteps(16, std::size_t{1} << 30);
        // A string built by appending passes through sizes up to this, and a mapping for each is a system call and fresh pages.
        options.smallLimit = kSmallLimit;
        options.slabBytes = std::size_t{2} << 20;
        options.retainLargeBytes = std::size_t{96} << 20;
        options.maxSlabsPerClass = std::size_t{1} << 16;
        options.maxLargeBlocks = std::size_t{1} << 16;
        options.threadCacheBlocks = 32;
        options.threadCacheMinBytes = payload_cache::kMaxBytes + 1;  // (smaller ones are cached by `payload_cache`)
        options.threadCacheMaxBytes = std::size_t{32} << 10;
        options.hugeLargeBytes = std::size_t{2} << 20;  // a large string or buffer: one page fault for each 2 MiB
        options.verifyBlocks = false;      // every caller is the allocator below; the check costs a bitmap write
        options.name = "script";
        return new mem::SizeClassPool(options);
    }();
    return *pool;
}

mem::SizeClassPool& compilePool()
{
    // Never destroyed, as the pool above.
    static mem::SizeClassPool* const pool = [] {
        mem::PoolOptions options;
        // Idle mappings kept for the next compile: few, since nothing may touch this pool again after start-up, and what
        // it holds then stays resident until a collection trims it (`ContextImpl::collectCycles`).
        options.retainLargeBytes = std::size_t{16} << 20;
        options.maxLargeBlocks = std::size_t{1} << 16;  // (a type check takes blocks of 256 KiB, of a large program thousands)
        options.threadCacheBlocks = 0;
        options.hugeLargeBytes = std::size_t{2} << 20;  // the blocks of a large tree (`Node::largeTree`)
        options.name = "script-compile";
        return new mem::SizeClassPool(options);
    }();
    return *pool;
}

namespace payload_cache {

thread_local Cache t_cache;

namespace {

void flush(Cache& c) noexcept
{
    for (std::size_t bin = 0; bin < kBins; ++bin) {
        while (void* p = c.head[bin]) {
            c.head[bin] = *static_cast<void**>(p);
            mem::PoolAllocator<char, &payloadPool>().deallocate(static_cast<char*>(p), bin * kGranule);
        }
        c.count[bin] = 0;
    }
    c.bytes = 0;
}

struct Flusher
{
    ~Flusher()
    {
        t_cache.dead = true;
        t_cache.registered = false;
        flush(t_cache);
    }
};

}  // namespace

void* take(std::size_t bytes)
{
#if defined(SCRIPT_BUFFERS_FROM_SYSTEM)
    if (void* const p = std::malloc(bytes))
        return p;
    throw std::bad_alloc();
#endif
    const std::size_t bin = (bytes + kGranule - 1) / kGranule;
    Cache& c = t_cache;
    if (void* p = c.head[bin]) {
        c.head[bin] = *static_cast<void**>(p);
        --c.count[bin];
        c.bytes -= bin * kGranule;
        return p;
    }
    return refill(bin * kGranule);
}

void give(void* p, std::size_t bytes) noexcept
{
#if defined(SCRIPT_BUFFERS_FROM_SYSTEM)
    return static_cast<void>(bytes), std::free(p);
#endif
    const std::size_t bin = (bytes + kGranule - 1) / kGranule;
    Cache& c = t_cache;
    if (c.registered && c.bytes + bin * kGranule <= kBudget) {
        *static_cast<void**>(p) = c.head[bin];
        c.head[bin] = p;
        ++c.count[bin];
        c.bytes += bin * kGranule;
        return;
    }
    spill(p, bin * kGranule);
}

void* refill(std::size_t bytes)
{
    Cache& c = t_cache;
    if (!c.registered && !c.dead) {
        // Only now does the thread get something to run at its end; the cache itself needs no constructor.
        static thread_local Flusher flusher;
        (void)flusher;
        c.registered = true;
    }
    return mem::PoolAllocator<char, &payloadPool>().allocate(bytes);
}

void flushThisThread() noexcept
{
    flush(t_cache);
    mem::SlabPool::flushAllThisThread();
}

namespace {

/// For each class of large blocks, how many the pool may hold idle (it unmaps some on its own account).
std::atomic<std::uint32_t> idleBlocks[mem::ClassTable::kMaxClasses];

/// The place of `bytes` in that table, or null for a block of a slab or one past the classes.
std::atomic<std::uint32_t>* idleOf(std::size_t bytes) noexcept
{
    const mem::ClassTable& classes = payloadPool().classes();
    return bytes > kSmallLimit && bytes <= classes.maxBytes() ? &idleBlocks[classes.classOf(bytes)] : nullptr;
}

bool takeIdle(std::atomic<std::uint32_t>* idle) noexcept
{
    std::uint32_t n = idle ? idle->load(std::memory_order_relaxed) : 0;
    while (n && !idle->compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {}
    return n != 0;
}

}  // namespace

void unmapIdleFor(std::size_t bytes) noexcept
{
    if (mem::SizeClassPool& pool = payloadPool(); bytes >= kUnmapFirst && pool.idleLargeBytes() >= bytes)
        pool.releaseIdleLarge();
}

/// The next mapping, of `bytes`, begins at a multiple of the size of a huge page. (Addresses are given out downwards, a mebibyte at
/// a time: whether a large buffer had huge pages for all of it was a matter of how many small mappings came before.)
static void alignNext(std::size_t bytes) noexcept
{
    constexpr std::size_t kHuge = std::size_t(2) << 20;
    for (int k = 0; bytes >= kHuge && k < 2; ++k) {
        const sys::VmRegion r = sys::tryVmMap(1);
        if (!r.base)
            return;
        const bool even = reinterpret_cast<std::uintptr_t>(r.base) % kHuge == 0;
        sys::vmUnmap(r);
        if (even)
            return;
    }
}

void* takeLarge(std::size_t bytes)
{
#if defined(SCRIPT_BUFFERS_FROM_SYSTEM)
    if (void* const p = std::malloc(bytes))
        return p;
    throw std::bad_alloc();
#endif
    if (!takeIdle(idleOf(bytes))) {
        unmapIdleFor(bytes);
        alignNext(bytes);
    }
    return mem::PoolAllocator<char, &payloadPool>().allocate(bytes);
}

std::size_t blockBytes(std::size_t bytes) noexcept
{
#if defined(SCRIPT_BUFFERS_FROM_SYSTEM)
    return bytes;
#endif
    const mem::ClassTable& classes = payloadPool().classes();
    return bytes <= classes.maxBytes() ? classes.bytesOf(classes.classOf(bytes)) : bytes;
}

void giveLarge(void* p, std::size_t bytes) noexcept
{
#if defined(SCRIPT_BUFFERS_FROM_SYSTEM)
    return static_cast<void>(bytes), std::free(p);
#endif
    if (std::atomic<std::uint32_t>* const idle = idleOf(bytes))
        idle->fetch_add(1, std::memory_order_relaxed);
    mem::PoolAllocator<char, &payloadPool>().deallocate(static_cast<char*>(p), bytes);
}

void* regrow(void* p, std::size_t oldBytes, std::size_t newBytes) noexcept
{
#if defined(SCRIPT_BUFFERS_FROM_SYSTEM)
    return static_cast<void>(p), static_cast<void>(oldBytes), static_cast<void>(newBytes), nullptr;
#endif
    if (oldBytes <= kMaxBytes || newBytes <= kMaxBytes) {
        // The thread's bins: one per granule.
        const bool sameBin = oldBytes <= kMaxBytes && newBytes <= kMaxBytes && oldBytes && newBytes &&
                             (oldBytes + kGranule - 1) / kGranule == (newBytes + kGranule - 1) / kGranule;
        return sameBin ? p : nullptr;
    }
    mem::SizeClassPool& pool = payloadPool();
    const mem::ClassTable& classes = pool.classes();
    if (oldBytes > classes.maxBytes() || newBytes > classes.maxBytes())
        return nullptr;  // (mapped on their own, past the classes)
    // A block that was in use has its pages: the copy takes less than the faults of a remapped block's new ones.
    if (newBytes > oldBytes && classes.classOf(newBytes) != classes.classOf(oldBytes) && takeIdle(idleOf(newBytes)))
        if (void* const to = pool.tryAcquire(newBytes).data) {
            std::memcpy(to, p, oldBytes);
            giveLarge(p, oldBytes);
            return to;
        }
    if (newBytes > oldBytes)
        alignNext(newBytes);
    return pool.tryResize({p, classes.bytesOf(classes.classOf(oldBytes))}, newBytes).data;
}

void spill(void* p, std::size_t bytes) noexcept
{
    mem::PoolAllocator<char, &payloadPool>().deallocate(static_cast<char*>(p), bytes);
}

}  // namespace payload_cache

}  // namespace internal
}  // namespace script
