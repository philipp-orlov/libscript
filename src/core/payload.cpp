// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/common.hpp"

#include <atomic>
#include <mutex>
#include <new>

namespace script {
namespace internal {

mem::SizeClassPool& payloadPool()
{
    // Never destroyed: a `Value` in a static may outlive anything else.
    static mem::SizeClassPool* const pool = [] {
        mem::PoolOptions options;
        // Four classes for each doubling from 256 bytes (the grid of `ClassTable::quarterSteps`, which starts there),
        // and three below: a name of 10 characters or a vector of 4 pointers takes 64 bytes, not 256. (The tree of a
        // source of 9 MB held 55 MB of such names.)
        std::size_t sizes[mem::ClassTable::kMaxClasses] = {64, 128, 192};
        std::size_t count = 3;
        const mem::ClassTable grid = mem::ClassTable::quarterSteps(256, std::size_t{1} << 30);
        for (std::size_t c = 0; c < grid.count(); ++c)
            sizes[count++] = grid.bytesOf(c);
        options.classes = mem::ClassTable::custom(sizes, count);
        options.smallLimit = std::size_t{16} << 10;
        options.slabBytes = std::size_t{256} << 10;
        options.maxSlabsPerClass = std::size_t{1} << 16;
        options.maxLargeBlocks = std::size_t{1} << 16;
        options.threadCacheBlocks = 32;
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

// ---- the regions of `treeArena` ----
// All of them are in one reserved range, so that `give` knows such a buffer by its address alone.
constexpr std::size_t kRegionBytes = std::size_t(1) << 20;
constexpr std::size_t kRegionCount = 2048;
constexpr std::size_t kRegionBufferMax = 256;  // a larger buffer comes from the pool as always

/// At the start of a region. The buffers in it that are not yet freed; the thread that carves from it counts as one.
struct Region
{
    std::atomic<std::uint32_t> live;
};
constexpr std::size_t kRegionFirst = 16;

struct Regions
{
    std::mutex mu;
    char* base = nullptr;
    std::uint32_t fresh = 0;  // the regions before this one have been in use
    std::uint32_t freeCount = 0;
    std::uint32_t free[kRegionCount];
};
Regions g_regions;
std::atomic<std::uintptr_t> g_regionsBase{0};  // `g_regions.base`, for `give`

/// A region for the calling thread to carve from, or null when there is no room for one.
Region* acquireRegion() noexcept
{
    Regions& r = g_regions;
    std::lock_guard<std::mutex> lock(r.mu);
    try {
        if (!r.base) {
            r.base = static_cast<char*>(sys::vmReserve(kRegionBytes * kRegionCount).base);
            g_regionsBase.store(reinterpret_cast<std::uintptr_t>(r.base), std::memory_order_release);
        }
        char* at;
        if (r.freeCount) {
            at = r.base + std::size_t(r.free[--r.freeCount]) * kRegionBytes;
        } else if (r.fresh < kRegionCount) {
            at = r.base + std::size_t(r.fresh) * kRegionBytes;
            sys::vmCommit(at, kRegionBytes);
            ++r.fresh;
        } else {
            return nullptr;
        }
        Region* region = new (at) Region;
        region->live.store(1, std::memory_order_relaxed);
        return region;
    } catch (const std::exception&) {
        return nullptr;
    }
}

/// One buffer of the region is freed, or its thread moves on. The last one gives its pages back.
void releaseRegion(Region* region) noexcept
{
    if (region->live.fetch_sub(1, std::memory_order_acq_rel) != 1)
        return;
    sys::vmDiscard(region, kRegionBytes);
    Regions& r = g_regions;
    std::lock_guard<std::mutex> lock(r.mu);
    r.free[r.freeCount++] = std::uint32_t((reinterpret_cast<char*>(region) - r.base) / kRegionBytes);
}

/// The region this thread carves from, and where in it.
struct Carving
{
    Region* region = nullptr;
    std::size_t used = 0;
    /// Buffers that the thread freed while `treeArena` was on, by size, for it to take again: a parser makes and
    /// drops many short texts on the way. They still count in their regions until `treeArena` goes off.
    void* freed[kRegionBufferMax / kGranule + 1] = {};
    ~Carving()
    {
        if (region)
            releaseRegion(region);
    }
};
thread_local Carving t_carving;

void* carve(std::size_t bytes) noexcept
{
    Carving& c = t_carving;
    if (!c.region || c.used + bytes > kRegionBytes) {
        Region* next = acquireRegion();
        if (!next)
            return nullptr;
        if (c.region)
            releaseRegion(c.region);
        c.region = next;
        c.used = kRegionFirst;
    }
    void* p = reinterpret_cast<char*>(c.region) + c.used;
    c.used += bytes;
    c.region->live.fetch_add(1, std::memory_order_relaxed);
    return p;
}

}  // namespace

Region* regionOf(std::uintptr_t regions, void* p) noexcept
{
    const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(p);
    return reinterpret_cast<Region*>(regions + (at - regions) / kRegionBytes * kRegionBytes);
}

void treeArena(bool on) noexcept
{
    t_cache.arena = on;
    Carving& c = t_carving;
    if (!on) {
        for (void*& head : c.freed) {
            while (void* p = head) {
                head = *static_cast<void**>(p);
                releaseRegion(regionOf(g_regionsBase.load(std::memory_order_relaxed), p));
            }
        }
        return;
    }
    // Nothing of the trees before is left in the thread's region: this one starts it again.
    if (c.region && c.region->live.load(std::memory_order_acquire) == 1)
        c.used = kRegionFirst;
}

void* take(std::size_t bytes)
{
    const std::size_t bin = (bytes + kGranule - 1) / kGranule;
    Cache& c = t_cache;
    if (c.arena && bin * kGranule <= kRegionBufferMax) {
        if (void*& head = t_carving.freed[bin]; head) {
            void* p = head;
            head = *static_cast<void**>(p);
            return p;
        }
        if (void* p = carve(bin * kGranule))
            return p;
    }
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
    const std::uintptr_t regions = g_regionsBase.load(std::memory_order_relaxed);
    const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(p);
    if (regions && at - regions < kRegionBytes * kRegionCount) {
        if (t_cache.arena) {
            void*& head = t_carving.freed[(bytes + kGranule - 1) / kGranule];
            *static_cast<void**>(p) = head;
            head = p;
        } else {
            releaseRegion(regionOf(regions, p));
        }
        return;
    }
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
}

void* takeLarge(std::size_t bytes)
{
    return mem::PoolAllocator<char, &payloadPool>().allocate(bytes);
}

void giveLarge(void* p, std::size_t bytes) noexcept
{
    mem::PoolAllocator<char, &payloadPool>().deallocate(static_cast<char*>(p), bytes);
}

void spill(void* p, std::size_t bytes) noexcept
{
    mem::PoolAllocator<char, &payloadPool>().deallocate(static_cast<char*>(p), bytes);
}

}  // namespace payload_cache

}  // namespace internal
}  // namespace script
