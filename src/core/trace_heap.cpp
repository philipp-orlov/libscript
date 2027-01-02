// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// See trace_heap.hpp.
#include "script/internal/trace_heap.hpp"

#include <algorithm>
#include <cstring>
#include <new>

#if defined(__SANITIZE_ADDRESS__)
#define SCRIPT_TRACE_HEAP_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SCRIPT_TRACE_HEAP_ASAN 1
#endif
#endif
#if defined(SCRIPT_TRACE_HEAP_ASAN)
#include <sanitizer/asan_interface.h>
#endif

namespace script {
namespace internal {

std::uint8_t TraceHeap::segmentBits[];

namespace {

/// Blocks nobody uses that keep their pages after a trim, as a share of the blocks in use: one in this many.
constexpr std::size_t kIdleShare = 4;
constexpr std::size_t kIdleLeast = 16;
[[maybe_unused]] constexpr std::uint8_t kScribble = 0xDB;
constexpr std::size_t kFirstPart = std::size_t(8) << 10;

void poison([[maybe_unused]] void* p, [[maybe_unused]] std::size_t bytes) noexcept
{
#if defined(SCRIPT_TRACE_HEAP_ASAN)
    __asan_poison_memory_region(p, bytes);
#endif
}
void unpoison([[maybe_unused]] void* p, [[maybe_unused]] std::size_t bytes) noexcept
{
#if defined(SCRIPT_TRACE_HEAP_ASAN)
    __asan_unpoison_memory_region(p, bytes);
#endif
}

}  // namespace

TraceHeap::TraceHeap(std::size_t small) : small_(small) { reserveLowAddressSpace(); }

TraceHeap::~TraceHeap()
{
    for (char* segment : segmentList_) {
        const std::uint64_t at = reinterpret_cast<std::uintptr_t>(segment) / kSegmentBytes;
        __atomic_fetch_and(&segmentBits[at >> 3], std::uint8_t(~(1u << (at & 7))), __ATOMIC_RELAXED);
        if (std::uint64_t* const atoms = atomsOf(reinterpret_cast<std::uintptr_t>(segment)))
            PoolAlloc<std::uint64_t>().deallocate(atoms, kMarkBytes / 8);
        unpoison(segment, kSegmentBytes);
        sys::vmUnmap(segment, kSegmentBytes);
    }
}

void TraceHeap::newSegment()
{
    segmentList_.reserve(segmentList_.size() + 1);
    const sys::VmRegion region = sys::tryVmMapAligned(kSegmentBytes, kSegmentBytes);
    if (!region.base)
        throw std::bad_alloc();
    const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(region.base);
    if (at + kSegmentBytes > (std::uint64_t(1) << 47)) {
        sys::vmUnmap(region);
        throw std::bad_alloc();  // a value cannot name a cell there (`reserveLowAddressSpace`)
    }
    // As the counted heap: a large heap is worth huge pages, a small context stays small. (The start of a program fills a
    // part of each of some 50 blocks.)
    if (segments_ >= small_)
        sys::vmAdviseHuge(region.base, region.bytes);
    else
        sys::vmAdviseNoHuge(region.base, region.bytes);
    segmentList_.push_back(static_cast<char*>(region.base));
    ++segments_;
    const std::uint64_t n = at / kSegmentBytes;
    __atomic_fetch_or(&segmentBits[n >> 3], std::uint8_t(1u << (n & 7)), __ATOMIC_RELAXED);
    for (std::size_t i = kBlocks; i-- > 1;) {
        char* const base = static_cast<char*>(region.base) + i * kBlockBytes;
        Block* const b = blockOf(base);
        b->heap = this;
        b->base = base;
        b->used = b->backed = b->fresh = b->inWaiting = b->dirty = false;
        b->next = empty_;
        empty_ = b;
    }
}

TraceHeap::Block* TraceHeap::newBlock(Space space, std::size_t cls)
{
    blocks_.reserve(blocks_.size() + 1);
    dirtyBlocks_.reserve(blocks_.size() + 1);
    if (!empty_)
        newSegment();
    Block* const b = empty_;
    empty_ = b->next;
    b->slotBytes = std::uint32_t(slotBytesOf(cls));
    b->inverse = std::uint32_t(((std::uint64_t(1) << 32) + b->slotBytes - 1) / b->slotBytes);
    b->taken = firstSlot(b);
    b->limit = b->taken + (kBlockBytes - kFirstSlot) / b->slotBytes * b->slotBytes;
    b->next = nullptr;
    b->cls = std::uint16_t(cls);
    b->space = space;
    b->used = true;
    b->live = 0;
    b->fresh = !b->backed && segments_ <= small_;
    b->inWaiting = false;
    b->dirty = false;
    backed_ += !b->backed;
    b->backed = true;
    std::memset(marksOf(b), 0, kMarkWords * 8);
    blocks_.push_back(b);
    return b;
}

void TraceHeap::makeDirty(Block* b) noexcept
{
    if (!b->dirty) {
        b->dirty = true;
        std::memcpy(oldOf(b), marksOf(b), kMarkWords * 8);
        dirtyBlocks_.push_back(b);
    }
}

void TraceHeap::noteReusedOldBuffer(void* p) noexcept
{
    try {
        reusedOldBuffers_.push_back(p);
    } catch (...) {
        cantMinor_ = true;
    }
}

/// The next run of free slots in the current block, after the one that is used up.
bool TraceHeap::nextRun(Class& c) noexcept
{
    Block* const b = c.current;
    const std::size_t slot = b->slotBytes;
    char* p = c.room.end;
    if (p == b->limit)
        return false;
    const std::size_t g = slot / kGranule;
    if (g <= 32 && (g == 1 || g == 2 || g == 3 || g == 4 || g == 6 || g == 8 || g == 16 || g == 32)) {
        static constexpr std::uint64_t kMask3[3] = {
            0x9249249249249249ULL,
            0x4924924924924924ULL,
            0x2492492492492492ULL,
        };
        static constexpr std::uint64_t kMask6[3] = {
            0x1041041041041041ULL,
            0x4104104104104104ULL,
            0x0410410410410410ULL,
        };
        const auto slotMask = [g](std::size_t w) noexcept -> std::uint64_t {
            switch (g) {
            case 1:
                return ~std::uint64_t(0);
            case 2:
                return 0x5555555555555555ULL;
            case 3:
                return kMask3[(w - 1) % 3];
            case 4:
                return 0x1111111111111111ULL;
            case 6:
                return kMask6[(w - 1) % 3];
            case 8:
                return 0x0101010101010101ULL;
            case 16:
                return 0x0001000100010001ULL;
            default:
                return 0x0000000100000001ULL;
            }
        };
        std::size_t at = std::size_t(p - b->base) / kGranule;
        const std::size_t limitAt = std::size_t(b->limit - b->base) / kGranule;
        while (at < limitAt) {
            const std::size_t w = at / 64;
            const std::uint64_t freeMask = slotMask(w) & (~marksOf(b)[w]) & (~std::uint64_t(0) << (at % 64));
            if (freeMask) {
                at = w * 64 + unsigned(base::countTrailingZeros(freeMask));
                break;
            }
            at = (w + 1) * 64;
        }
        p = at < limitAt ? b->base + at * kGranule : b->limit;
    } else {
        while (p != b->limit && bitAt(marksOf(b), p))
            p += slot;
    }
    if (p == b->limit)
        return false;
    // Only the start of a slot has a mark, so the next bit that is set is where the run ends.
    char* end = b->limit;
    if (b->live) {
        std::size_t at = (reinterpret_cast<std::uintptr_t>(p) % kBlockBytes) / kGranule;
        std::uint64_t word = marksOf(b)[at / 64] >> (at % 64) << (at % 64);
        for (std::size_t i = at / 64;;) {
            if (word) {
                end = b->base + (i * 64 + unsigned(base::countTrailingZeros(word))) * kGranule;
                break;
            }
            if (++i == kMarkWords)
                break;
            word = marksOf(b)[i];
        }
    }
    c.room.bump = p;
    c.room.end = end;
    return true;
}

std::size_t TraceHeap::refill(Space space, std::size_t bytes)
{
    const std::size_t cls = classOf(bytes);
    Class& c = classes_[std::size_t(space)][cls];
    for (;;) {
        if (c.current) {
            if (nextRun(c))
                break;
            c.current->taken = c.current->limit;
            c.current = nullptr;
        }
        Block* next = c.waiting;
        if (next) {
            c.waiting = next->next;
            next->inWaiting = false;
        } else {
            next = newBlock(space, cls);
        }
        makeDirty(next);
        c.current = next;
        c.room.bump = c.room.end = firstSlot(next);
    }
    if (c.current->fresh)
        firstPart(c);
    const std::size_t n = std::size_t(c.room.end - c.room.bump);
    unpoison(c.room.bump, n);
    takenBytes_ += n;
    return n;
}

/// A new block of a small heap is handed out by parts, each as long as those before it together, and the pages of a part
/// are asked for in one call: a fault for each costs three times as much, and most sizes need few of them at the start.
void TraceHeap::firstPart(Class& c) noexcept
{
    Block* const b = c.current;
    const std::size_t used = std::size_t(c.room.bump - b->base), slot = b->slotBytes;
    const std::size_t part = std::max(std::max(used, kFirstPart) / slot, std::size_t(1)) * slot;
    if (part < std::size_t(c.room.end - c.room.bump))
        c.room.end = c.room.bump + part;
    unpoison(c.room.bump, std::size_t(c.room.end - c.room.bump));  // (to prefault reads the pages)
    sys::vmPrefault(c.room.bump, std::size_t(c.room.end - c.room.bump));
}

std::size_t TraceHeap::cutRuns() noexcept
{
    std::size_t n = 0;
    for (Class& c : classes_[std::size_t(Space::Cells)]) {
        n += std::size_t(c.room.end - c.room.bump);
        c.room.end = c.room.bump;
    }
    takenBytes_ -= n;
    return n;
}

void TraceHeap::freeBuffer(void* p, std::size_t bytes) noexcept
{
    const std::size_t cls = classOf(bytes);
#if defined(SCRIPT_TRACE_HEAP_ASAN)
    poison(p, slotBytesOf(cls));  // (not used again before a collection finds it)
#else
    auto* f = static_cast<Freed*>(p);
    f->next = freed_[cls];
    freed_[cls] = f;
    freedBytes_ += slotBytesOf(cls);
#endif
}

void* TraceHeap::slotAt(std::uintptr_t word) const noexcept
{
    if (word >> 47)
        return nullptr;
    const std::uint64_t segment = word / kSegmentBytes;
    if (!((__atomic_load_n(&segmentBits[segment >> 3], __ATOMIC_RELAXED) >> (segment & 7)) & 1))
        return nullptr;
    const Block* const b = blockOf(reinterpret_cast<const void*>(word));
    if (b->heap != this || !b->used)
        return nullptr;
    const std::size_t offset = word % kBlockBytes;
    if (offset < kFirstSlot)
        return nullptr;
    const std::size_t index = std::size_t(std::uint64_t(offset - kFirstSlot) * b->inverse >> 32);
    char* const slot = firstSlot(b) + index * b->slotBytes;
    const bool valid = (fullMark_ || b->dirty) ? (slot < b->taken || bitAt(oldOf(b), slot)) : bitAt(marksOf(b), slot);
    if (slot >= b->limit || !valid)
        return nullptr;
    return slot;
}

std::uint64_t TraceHeap::roomLeft() const noexcept
{
    std::uint64_t n = 0;
    for (const auto& space : classes_)
        for (const Class& c : space)
            n += std::uint64_t(c.room.end - c.room.bump);
    return n;
}

void TraceHeap::beginMark() noexcept
{
    fullMark_ = true;
    cantMinor_ = false;
    for (auto& space : classes_)
        for (Class& c : space) {
            if (c.current)
                c.current->taken = c.room.bump;
            c = Class();
        }
    for (Freed*& f : freed_)
        f = nullptr;
    freedBytes_ = 0;
    dirtyBlocks_.clear();
    reusedOldBuffers_.clear();
    cellsBefore_ = 0;
    for (Block* b : blocks_) {
        b->inWaiting = false;
        b->dirty = false;
        if (b->space != Space::Buffers) {
            std::size_t n = std::size_t(b->taken - firstSlot(b)) / b->slotBytes;
            const std::size_t from = (reinterpret_cast<std::uintptr_t>(b->taken) - reinterpret_cast<std::uintptr_t>(b->base)) / kGranule;
            for (std::size_t i = from / 64; b->live && i < kMarkWords; ++i)
                n += unsigned(base::popCount(i == from / 64 ? marksOf(b)[i] >> (from % 64) : marksOf(b)[i]));
            cellsBefore_ += n;
        }
        std::memcpy(oldOf(b), marksOf(b), kMarkWords * 8);
        std::memset(marksOf(b), 0, kMarkWords * 8);
    }
}

void TraceHeap::beginMinorMark() noexcept
{
    fullMark_ = false;
    for (auto& space : classes_)
        for (Class& c : space) {
            if (c.current) {
                c.current->taken = c.room.bump;
                c.room = {};
                c.current = nullptr;
            }
        }
    for (std::size_t cls = 0; cls < kClassCount; ++cls) {
        for (Freed* f = std::exchange(freed_[cls], nullptr); f;) {
            Freed* const next = std::exchange(f->next, nullptr);
            Block* const b = blockOf(f);
            makeDirty(b);
            clearBit(marksOf(b), f);
            clearBit(oldOf(b), f);
            f = next;
        }
    }
    freedBytes_ = 0;
    for (void* p : reusedOldBuffers_) {
        Block* const b = blockOf(p);
        makeDirty(b);
        clearBit(marksOf(b), p);
    }
    reusedOldBuffers_.clear();
    cellsBefore_ = 0;
    for (const Block* b : dirtyBlocks_) {
        if (b->space == Space::Buffers)
            continue;
        std::size_t n = std::size_t(b->taken - firstSlot(b)) / b->slotBytes;
        const std::size_t from = (reinterpret_cast<std::uintptr_t>(b->taken) - reinterpret_cast<std::uintptr_t>(b->base)) / kGranule;
        for (std::size_t i = from / 64; b->live && i < kMarkWords; ++i)
            n += unsigned(base::popCount(i == from / 64 ? oldOf(b)[i] >> (from % 64) : oldOf(b)[i]));
        cellsBefore_ += n;
    }
}

void TraceHeap::endMark(bool trim, bool again) noexcept
{
    fullMark_ = false;
    const std::size_t filled = again ? std::size_t((takenBytes_ - markedBytes_) / kBlockBytes) : 0;
    takenBytes_ = 0;
    cellsAfter_ = 0;
    std::size_t kept = 0;
    // The blocks with room, by how full they are: the fullest are filled again first, so that one with a few survivors
    // is left to empty, rather than pinned by the next thing made.
    constexpr std::size_t kFills = 4;
    Block* first[kSpaces][kClassCount][kFills] = {};
    Block* last[kSpaces][kClassCount][kFills] = {};
    for (Block* b : blocks_) {
        std::uint32_t live = 0;
        for (const std::uint64_t *word = marksOf(b), *const end = word + kMarkWords; word != end; ++word)
            live += unsigned(base::popCount(*word));
        b->live = live;
        b->fresh = false;
        b->inWaiting = false;
        b->dirty = false;
        if (b->space != Space::Buffers)
            cellsAfter_ += live;
        b->taken = firstSlot(b);
        b->next = nullptr;
        if (!live) {
            b->used = false;
            b->next = empty_;
            empty_ = b;
            poison(b->base, kBlockBytes);
            continue;
        }
        blocks_[kept++] = b;
        takenBytes_ += std::uint64_t(live) * b->slotBytes;
        const std::size_t slots = std::size_t(b->limit - firstSlot(b)) / b->slotBytes;
        if (live == slots)
            continue;
#if defined(SCRIPT_TRACE_HEAP_ASAN)
        for (char* p = firstSlot(b); p != b->limit; p += b->slotBytes)
            if (!bitAt(marksOf(b), p))
                poison(p, b->slotBytes);
#endif
        if (slots >= 32 && live > slots - slots / 16)
            continue;
        b->inWaiting = true;
        const std::size_t fill = std::min<std::size_t>(live * kFills / slots, kFills - 1);
        Block*& head = first[std::size_t(b->space)][b->cls][fill];
        Block*& tail = last[std::size_t(b->space)][b->cls][fill];
        if (head)
            tail->next = b;
        else
            head = b;
        tail = b;
    }
    for (std::size_t s = 0; s < kSpaces; ++s)
        for (std::size_t k = 0; k < kClassCount; ++k) {
            Block** link = &classes_[s][k].waiting;
            for (std::size_t fill = kFills; fill-- > 0;)
                if (first[s][k][fill]) {
                    *link = first[s][k][fill];
                    link = &last[s][k][fill]->next;
                }
        }
    blocks_.resize(kept);
    markedBytes_ = takenBytes_;
    if (!trim)
        return;
    // Whole segments that nobody uses go back to the system, but for a part of what is in use, and for what the program
    // filled since the last collection: it is about to fill as much again. (No more of that than what is in use: the
    // volume of a burst that died does not stay.)
    const std::size_t idle = backed_ - kept;
    const std::size_t keep = std::max({kIdleLeast, kept / kIdleShare, std::min(filled, std::max(kIdleLeast, kept))});
    std::size_t spare = idle > keep ? idle - keep : 0;
    empty_ = nullptr;
    std::size_t left = 0;
    for (char* segment : segmentList_) {
        bool unused = segments_ > 1;
        std::size_t backed = 0;
        for (std::size_t i = 1; unused && i < kBlocks; ++i) {
            const Block* const b = blockOf(segment + i * kBlockBytes);
            unused = !b->used;
            backed += b->backed;
        }
        if (unused && backed <= spare) {
            const std::uint64_t at = reinterpret_cast<std::uintptr_t>(segment) / kSegmentBytes;
            __atomic_fetch_and(&segmentBits[at >> 3], std::uint8_t(~(1u << (at & 7))), __ATOMIC_RELAXED);
            if (std::uint64_t* const atoms = atomsOf(reinterpret_cast<std::uintptr_t>(segment)))
            PoolAlloc<std::uint64_t>().deallocate(atoms, kMarkBytes / 8);
            unpoison(segment, kSegmentBytes);
            sys::vmUnmap(segment, kSegmentBytes);
            backed_ -= backed;
            spare -= backed;
            --segments_;
            continue;
        }
        segmentList_[left++] = segment;
        for (std::size_t i = kBlocks; i-- > 1;) {
            Block* const b = blockOf(segment + i * kBlockBytes);
            if (b->used)
                continue;
            b->next = empty_;
            empty_ = b;
        }
    }
    segmentList_.resize(left);
    // Of what is spread over segments in use, the pages.
    for (Block* b = empty_; b && spare; b = b->next) {
        if (!b->backed)
            continue;
        b->backed = false;
        --backed_;
        --spare;
        unpoison(b->base, kBlockBytes);
        sys::vmDiscard(b->base, kBlockBytes);
        poison(b->base, kBlockBytes);
    }
    if (!again)
        discardFreePages();
}

void TraceHeap::endMinorMark() noexcept
{
    std::int64_t deltaBytes = 0;
    cellsAfter_ = 0;
    bool anyEmpty = false;
    for (Block* b : dirtyBlocks_) {
        std::uint32_t live = 0;
        for (const std::uint64_t *word = marksOf(b), *const end = word + kMarkWords; word != end; ++word)
            live += unsigned(base::popCount(*word));
        deltaBytes += (std::int64_t(live) - std::int64_t(b->live)) * std::int64_t(b->slotBytes);
        if (b->space != Space::Buffers)
            cellsAfter_ += live;
        b->live = live;
        b->fresh = false;
        b->taken = firstSlot(b);
        b->dirty = false;
        const std::size_t slots = std::size_t(b->limit - firstSlot(b)) / b->slotBytes;
        if (b->inWaiting) {
#if defined(SCRIPT_TRACE_HEAP_ASAN)
            for (char* p = firstSlot(b); p != b->limit; p += b->slotBytes)
                if (!bitAt(marksOf(b), p))
                    poison(p, b->slotBytes);
#endif
            continue;
        }
        if (!live) {
            b->used = false;
            b->next = empty_;
            empty_ = b;
            poison(b->base, kBlockBytes);
            anyEmpty = true;
            continue;
        }
#if defined(SCRIPT_TRACE_HEAP_ASAN)
        if (live < slots)
            for (char* p = firstSlot(b); p != b->limit; p += b->slotBytes)
                if (!bitAt(marksOf(b), p))
                    poison(p, b->slotBytes);
#endif
        if (live < slots && !(slots >= 32 && live > slots - slots / 16)) {
            Block*& waiting = classes_[std::size_t(b->space)][b->cls].waiting;
            b->next = waiting;
            waiting = b;
            b->inWaiting = true;
        } else {
            b->next = nullptr;
        }
    }
    if (anyEmpty)
        blocks_.erase(std::remove_if(blocks_.begin(), blocks_.end(), [](const Block* b) { return !b->used; }), blocks_.end());
    dirtyBlocks_.clear();
    markedBytes_ = std::uint64_t(std::int64_t(markedBytes_) + deltaBytes);
    takenBytes_ = markedBytes_;
}

/// Of a block that little is left of, the pages no live slot reaches go back.
void TraceHeap::discardFreePages() noexcept
{
    const std::size_t page = sys::pageSize();
    const std::size_t pages = kBlockBytes / page;
    if (pages < 2 || pages > 32)
        return;
    const std::uint32_t all = pages == 32 ? ~std::uint32_t(0) : (std::uint32_t(1) << pages) - 1;
    for (const Block* b : blocks_) {
        if (std::size_t(b->live) * b->slotBytes > kBlockBytes / 4)
            continue;
        // (A slot is marked at its start only, and may reach over the pages after it.)
        std::uint32_t busy = 0;
        for (std::size_t w = 0; w < kMarkWords && busy != all; ++w)
            for (std::uint64_t word = marksOf(b)[w]; word; word &= word - 1) {
                const std::size_t start = (w * 64 + unsigned(base::countTrailingZeros(word))) * kGranule;
                for (std::size_t at = start / page; at <= (start + b->slotBytes - 1) / page; ++at)
                    busy |= std::uint32_t(1) << at;
            }
        for (std::size_t from = 0; from < pages;) {
            std::size_t to = from;
            while (to < pages && !(busy >> to & 1))
                ++to;
            if (to > from)
                sys::vmDiscard(b->base + from * page, (to - from) * page);
            from = to + 1;
        }
    }
}

template <class F>
void TraceHeap::eachUsedSlot(const Block* b, F&& visit) const
{
    const char* taken = b->taken;
    for (const auto& space : classes_)
        for (const Class& c : space)
            if (c.current == b)
                taken = c.room.bump;
    for (char* p = firstSlot(b); p != b->limit; p += b->slotBytes)
        if (p < taken || bitAt(marksOf(b), p))
            visit(p);
}

void TraceHeap::scribble() noexcept
{
#if !defined(SCRIPT_TRACE_HEAP_ASAN)
    for (Block* b : blocks_)
        for (char* p = firstSlot(b); p != b->limit; p += b->slotBytes)
            if (!bitAt(marksOf(b), p))
                std::memset(p, kScribble, b->slotBytes);
    for (Block* b = empty_; b; b = b->next)
        std::memset(b->base, kScribble, kBlockBytes);
#endif
}

void TraceHeap::scribbleMinor() noexcept
{
#if !defined(SCRIPT_TRACE_HEAP_ASAN)
    for (Block* b : dirtyBlocks_)
        for (char* p = firstSlot(b); p != b->limit; p += b->slotBytes)
            if (!bitAt(marksOf(b), p))
                std::memset(p, kScribble, b->slotBytes);
#endif
}

std::uint64_t TraceHeap::countCells(Space space) const noexcept
{
    std::uint64_t n = 0;
    for (const Block* b : blocks_)
        if (b->space == space)
            eachUsedSlot(b, [&](void*) { ++n; });
    return n;
}

void TraceHeap::forEachSlot(Space space, void (*visit)(void* data, void* slot), void* data) const
{
    for (const Block* b : blocks_)
        if (b->space == space)
            eachUsedSlot(b, [&](void* slot) { visit(data, slot); });
}

}  // namespace internal
}  // namespace script
