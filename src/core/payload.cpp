// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/common.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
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
constexpr std::size_t kSmallLimit = std::size_t{128} << 10;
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

// ---- the regions of `treeArena` and `startArena` ----
// All of them are in one reserved range, so that `give` knows such a buffer by its address alone.
constexpr std::size_t kRegionBytes = std::size_t(1) << 20;
constexpr std::size_t kRegionCount = 2048;
constexpr std::size_t kRegionBufferMax = 256;  // a larger buffer comes from the pool as always
// `startArena` takes larger ones too, this much in all, and asks for the pages of its regions so many at a time.
constexpr std::size_t kStartBufferMax = std::size_t(16) << 10;
constexpr std::size_t kStartBytes = std::size_t(3) << 19;
constexpr std::size_t kStartPages = std::size_t(128) << 10;

/// At the start of a region. While a thread carves from it, `kCarving` less the buffers freed; after, the buffers
/// handed out and not yet freed. The carver counts what it hands out and settles once, when it moves on.
struct Region
{
    static constexpr std::uint32_t kCarving = std::uint32_t(1) << 30;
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
        region->live.store(Region::kCarving, std::memory_order_relaxed);
        return region;
    } catch (const std::exception&) {
        return nullptr;
    }
}

/// `count` buffers of the region are freed (or its thread moves on: see `Region`). The last one gives its pages back.
void releaseRegion(Region* region, std::uint32_t count = 1) noexcept
{
    if (region->live.fetch_sub(count, std::memory_order_acq_rel) != count)
        return;
    sys::vmDiscard(region, kRegionBytes);
    Regions& r = g_regions;
    std::lock_guard<std::mutex> lock(r.mu);
    r.free[r.freeCount++] = std::uint32_t((reinterpret_cast<char*>(region) - r.base) / kRegionBytes);
}

Region* regionOf(std::uintptr_t regions, void* p) noexcept
{
    const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(p);
    return reinterpret_cast<Region*>(regions + (at - regions) / kRegionBytes * kRegionBytes);
}

/// The region this thread carves from, and where in it.
struct Carving
{
    Region* region = nullptr;
    std::size_t used = 0;
    std::uint32_t carved = 0;  ///< buffers handed out of `region`
    /// Buffers that the thread freed while `treeArena` was on, by size, for it to take again: a parser makes and
    /// drops many short texts on the way. They still count in their regions until `treeArena` goes off.
    void* freed[kMaxBytes / kGranule + 1] = {};
    std::size_t startLeft = 0;  ///< what `startArena` still takes; 0: it is off
    std::size_t backed = 0;     ///< how much of the region it has asked the pages of
    void retire() noexcept { releaseRegion(region, Region::kCarving - carved); }
    /// The buffers in `freed` go back to their regions.
    void giveBack() noexcept
    {
        const std::uintptr_t regions = g_regionsBase.load(std::memory_order_relaxed);
        for (void*& head : freed) {
            while (void* p = head) {
                head = *static_cast<void**>(p);
                releaseRegion(regionOf(regions, p));
            }
        }
    }
};
thread_local Carving t_carving;

/// The end of the thread's carving. (An object of its own, as `Flusher`: contexts in static objects end after it and still use
/// `t_carving`, which must not go on in a region that is settled.)
struct CarvingEnd
{
    ~CarvingEnd()
    {
        treeArena(false);
        if (t_carving.region)
            t_carving.retire();
        t_carving.region = nullptr;
    }
};

void* carve(std::size_t bytes) noexcept
{
    Carving& c = t_carving;
    if (!c.region || c.used + bytes > kRegionBytes) {
        Region* next = acquireRegion();
        if (!next)
            return nullptr;
        if (c.region)
            c.retire();
        c.region = next;
        c.used = kRegionFirst;
        c.carved = 0;
        c.backed = 0;
    }
    void* p = reinterpret_cast<char*>(c.region) + c.used;
    c.used += bytes;
    ++c.carved;
    return p;
}

/// `carve` for `startArena`, which ends with its bytes.
void* carveStart(std::size_t bytes) noexcept
{
    Carving& c = t_carving;
    if (c.startLeft < bytes) {
        treeArena(false);
        return nullptr;
    }
    void* const p = carve(bytes);
    if (!p)
        return nullptr;
    c.startLeft -= bytes;
    if (c.used > c.backed) {
        // One call for many pages: a fault for each costs three times as much.
        const std::size_t to = std::min(kRegionBytes, (c.used + kStartPages - 1) / kStartPages * kStartPages);
        sys::vmPrefault(reinterpret_cast<char*>(c.region) + c.backed, to - c.backed);
        c.backed = to;
    }
    return p;
}

/// Whether the buffer is one of a region.
bool inRegion(const void* p) noexcept
{
    const std::uintptr_t regions = g_regionsBase.load(std::memory_order_relaxed);
    return regions && reinterpret_cast<std::uintptr_t>(p) - regions < kRegionBytes * kRegionCount;
}

}  // namespace

void treeArena(bool on) noexcept
{
    t_cache.arena = on;
    Carving& c = t_carving;
    c.startLeft = 0;
    c.giveBack();
    if (!on)
        return;
    static thread_local CarvingEnd end;
    (void)end;
    // Nothing of the trees before is left in the thread's region (every buffer handed out is freed): this one starts
    // it again.
    if (c.region && c.region->live.load(std::memory_order_acquire) == Region::kCarving - c.carved) {
        c.region->live.store(Region::kCarving, std::memory_order_release);
        c.used = kRegionFirst;
        c.carved = 0;
    }
}

void startArena() noexcept
{
    treeArena(true);
    t_carving.startLeft = kStartBytes;
}

void* take(std::size_t bytes)
{
#if defined(SCRIPT_BUFFERS_FROM_SYSTEM)
    if (void* const p = std::malloc(bytes))
        return p;
    throw std::bad_alloc();
#endif
    const std::size_t bin = (bytes + kGranule - 1) / kGranule;
    Cache& c = t_cache;
    if (c.arena && (bin * kGranule <= kRegionBufferMax || t_carving.startLeft)) {
        if (void*& head = t_carving.freed[bin]; head) {
            void* p = head;
            head = *static_cast<void**>(p);
            return p;
        }
        if (void* p = t_carving.startLeft ? carveStart(bin * kGranule) : carve(bin * kGranule))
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
#if defined(SCRIPT_BUFFERS_FROM_SYSTEM)
    return static_cast<void>(bytes), std::free(p);
#endif
    const std::uintptr_t regions = g_regionsBase.load(std::memory_order_relaxed);
    const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(p);
    if (regions && at - regions < kRegionBytes * kRegionCount) {
        if (Carving& c = t_carving; c.region == regionOf(regions, p) && !t_cache.arena) {
            --c.carved;  // of the thread's own region: as if it had not been handed out
        } else if (t_cache.arena) {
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
    if (t_cache.arena && t_carving.startLeft && bytes && bytes <= kStartBufferMax)
        if (void* p = carveStart(blockBytes(bytes)))
            return p;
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
    if (bytes <= kStartBufferMax && inRegion(p)) {
        releaseRegion(regionOf(g_regionsBase.load(std::memory_order_relaxed), p));
        return;
    }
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
    if (oldBytes <= kStartBufferMax && inRegion(p))
        return nullptr;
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
