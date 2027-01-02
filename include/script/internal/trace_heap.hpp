// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The memory of the cells that a tracing collector looks after: the vm core's cells and their small buffers, and the
// strings, bigints and symbols of a context that has a vm core (docs/memory.md, "The traced heap").
//
// Segments of 2 MiB, blocks of 64 KiB, each block for one size of slot. A cell never moves. There is one mark bit for each
// 16 bytes, away from the cells, so a collection does not touch what is dead: the next allocation takes the space between
// two marked slots as a run and hands it out from its start.
//
// The first block of a segment holds the marks and the records of the others, at another place in each of eight segments.
// With both at the start of each block, splay took 3% more cycles. Its misses of the second-level cache were as many (they
// are of the cells), and earley-boyer, pdfjs and typescript-octane did not differ.
#pragma once

#include <cstddef>
#include <cstdint>

#include "base/platform.hpp"
#include "script/internal/common.hpp"

namespace script {
namespace internal {

class TraceHeap
{
public:
    static constexpr std::size_t kGranule = 16;
    static constexpr std::size_t kMaxSmall = 8192;  ///< the largest slot; anything larger is not this heap's
    static constexpr std::size_t kBlockBytes = std::size_t(64) << 10;
    static constexpr std::size_t kSegmentBytes = std::size_t(2) << 20;
    static constexpr std::size_t kClassCount = 48;  ///< 16-byte steps to 512, then four for each doubling

    /// What a block holds. The collector knows from it, without a look at the cell, whether there is anything to follow.
    enum class Space : std::uint8_t
    {
        Cells,    ///< cells of the vm core
        Leaves,   ///< cells that refer to nothing: strings with their characters in place, bigints
        Links,    ///< cells of the core that may refer to others: ropes, slices, symbols
        Buffers,  ///< storage that belongs to a cell, which marks it and what is in it
    };
    static constexpr std::size_t kSpaces = 4;

    /// Where the next cells of one size go. Compiled code takes `bump`, adds the size and compares with `end`: the
    /// contract is in docs/vm-core.md ("Allocating a cell"). A run is a whole number of slots.
    struct Room
    {
        char* bump = nullptr;
        char* end = nullptr;
    };

    /// `small`: `Options::smallSegments`.
    explicit TraceHeap(std::size_t small = 2);
    ~TraceHeap();
    TraceHeap(const TraceHeap&) = delete;
    TraceHeap& operator=(const TraceHeap&) = delete;

    static BASE_ALWAYS_INLINE std::size_t classOf(std::size_t bytes) noexcept
    {
        if (bytes <= 512)
            return (bytes + (bytes == 0) - 1) / kGranule;
        const unsigned top = 63u - unsigned(base::countLeadingZeros(std::uint64_t(bytes - 1)));  // 9 to 12
        return 32 + (top - 9) * 4 + (((bytes - 1) >> (top - 2)) & 3);
    }
    static constexpr std::size_t slotBytesOf(std::size_t cls) noexcept
    {
        return cls < 32 ? (cls + 1) * kGranule : (5 + (cls - 32) % 4) << ((cls - 32) / 4 + 7);
    }
    static std::size_t usableSize(std::size_t bytes) noexcept { return slotBytesOf(classOf(bytes)); }

    Room* room(Space space, std::size_t bytes) noexcept { return &classes_[std::size_t(space)][classOf(bytes)].room; }
    /// Where that is in the heap, for code that many heaps use.
    static std::ptrdiff_t roomAt(Space space, std::size_t bytes) noexcept
    {
        return std::ptrdiff_t(offsetof(TraceHeap, classes_) + (std::size_t(space) * kClassCount + classOf(bytes)) * sizeof(Class));
    }

    /// A slot, or null when the current run is used up: then `refill`, after which there is one.
    BASE_ALWAYS_INLINE void* tryAllocate(Space space, std::size_t bytes) noexcept
    {
        const std::size_t cls = classOf(bytes);
        Room& r = classes_[std::size_t(space)][cls].room;
        char* const p = r.bump;
        if (BASE_UNLIKELY(p == r.end))
            return nullptr;
        r.bump = p + slotBytesOf(cls);
        // (The cells to come are written, and new memory is seldom in a near cache: without this a small `slice` takes a quarter more time.
        // Compiled code does not ask: whole programs gain nothing by it, and some lose.)
        __builtin_prefetch(p + 640, 1, 3);
        return p;
    }
    /// Another run for this size: the bytes of it. Never collects. Throws `std::bad_alloc`.
    std::size_t refill(Space space, std::size_t bytes);
    void discardFreePages() noexcept;

    /// The next cell of every size asks for `refill`, which goes on where the run was cut: the bytes of what was cut.
    std::size_t cutRuns() noexcept;

    /// A buffer goes back before a collection finds it: the next of its size takes it. Its owner names it no more.
    void freeBuffer(void* p, std::size_t bytes) noexcept;
    /// A buffer given back by `freeBuffer`, or null.
    BASE_ALWAYS_INLINE void* takeFreed(std::size_t bytes) noexcept
    {
        Freed*& head = freed_[classOf(bytes)];
        Freed* const p = head;
        if (p) {
            head = p->next;
            freedBytes_ -= usableSize(bytes);
            if (marked(p))
                noteReusedOldBuffer(p);
        }
        return p;
    }

    // ---- where an address is ----
    /// Whether a cell (its true address) is in a traced heap: any context's.
    static BASE_ALWAYS_INLINE bool holds(const void* cell) noexcept
    {
        const std::uint64_t segment = reinterpret_cast<std::uintptr_t>(cell) / kSegmentBytes;
        return (__atomic_load_n(&segmentBits[segment >> 3], __ATOMIC_RELAXED) >> (segment & 7)) & 1;
    }
    static void* contextOf(const void* cell) noexcept { return blockOf(cell)->heap->context; }
    static Space spaceOf(const void* cell) noexcept { return blockOf(cell)->space; }
    static std::size_t slotBytesAt(const void* cell) noexcept { return blockOf(cell)->slotBytes; }
    /// The slot in use that `word` points to or into, or null: for a word that may be anything.
    void* slotAt(std::uintptr_t word) const noexcept;

    // ---- a collection ----
    /// Every slot in use becomes unmarked.
    void beginMark() noexcept;
    /// A nursery micro-sweep: old survivors keep their marks, only blocks touched since the last collection are swept.
    void beginMinorMark() noexcept;
    bool cantMinor() const noexcept { return cantMinor_; }
    /// Marks a slot (its true address): whether it was not marked. `Shared`: other threads mark at the same time.
    template <bool Shared>
    static BASE_ALWAYS_INLINE bool mark(const void* cell) noexcept
    {
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(cell);
        std::uint64_t& word = markWord(at);
        const std::uint64_t bit = std::uint64_t(1) << (at / kGranule % 64);
        if constexpr (Shared) {
            if (__atomic_load_n(&word, __ATOMIC_RELAXED) & bit)
                return false;
            return !(__atomic_fetch_or(&word, bit, __ATOMIC_RELAXED) & bit);
        } else {
            if (word & bit)
                return false;
            word |= bit;
            return true;
        }
    }
    static BASE_ALWAYS_INLINE bool marked(const void* cell) noexcept
    {
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(cell);
        return (markWord(at) >> (at / kGranule % 64)) & 1;
    }
    // ---- atoms ----
    /// The cell is in the context's table of strings, which does not keep it: a bit beside the marks, so that a collection
    /// finds the ones that die without a walk of the table. Throws `std::bad_alloc`.
    void noteAtom(const void* cell)
    {
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(cell);
        std::uint64_t*& bits = atomsOf(at);
        if (BASE_UNLIKELY(!bits)) {
            bits = PoolAlloc<std::uint64_t>().allocate(kMarkBytes / 8);
            std::memset(bits, 0, kMarkBytes);
        }
        bits[at % kSegmentBytes / kGranule / 64] |= std::uint64_t(1) << (at / kGranule % 64);
    }
    /// With the marks made, before `endMark`: calls `visit` with each cell noted that has no mark, and forgets it.
    template <class F>
    void takeDeadAtoms(F&& visit)
    {
        for (char* segment : segmentList_) {
            std::uint64_t* const atoms = atomsOf(reinterpret_cast<std::uintptr_t>(segment));
            if (!atoms)
                continue;
            const std::uint64_t* const marks = &markWord(reinterpret_cast<std::uintptr_t>(segment));
            for (std::size_t i = 0; i < kMarkBytes / 8; ++i) {
                std::uint64_t dead = atoms[i] & ~marks[i];
                atoms[i] ^= dead;
                for (; dead; dead &= dead - 1)
                    visit(segment + (i * 64 + unsigned(base::countTrailingZeros(dead))) * kGranule);
            }
        }
    }
    /// The same for a minor collection: only blocks touched since the last collection can hold dead young atoms.
    template <class F>
    void takeDeadAtomsMinor(F&& visit)
    {
        for (const Block* b : dirtyBlocks_) {
            if (b->space == Space::Buffers)
                continue;
            const std::uintptr_t baseAt = reinterpret_cast<std::uintptr_t>(b->base);
            std::uint64_t* const atoms = atomsOf(baseAt);
            if (!atoms)
                continue;
            const std::size_t firstWord = (baseAt % kSegmentBytes) / kGranule / 64;
            const std::uint64_t* const marks = marksOf(b);
            for (std::size_t i = 0; i < kMarkWords; ++i) {
                std::uint64_t dead = atoms[firstWord + i] & ~marks[i];
                atoms[firstWord + i] ^= dead;
                for (; dead; dead &= dead - 1)
                    visit(b->base + (i * 64 + unsigned(base::countTrailingZeros(dead))) * kGranule);
            }
        }
    }

    /// What is not marked is free from here on. `trim`: blocks nobody uses go back to the system. `again`: but not those
    /// that a program which goes on as before will use until the next collection.
    void endMark(bool trim, bool again) noexcept;
    void endMinorMark() noexcept;
    /// A pattern over what is free (`SCRIPT_GC_STRESS`), so that a use of a dead cell is seen.
    void scribble() noexcept;
    void scribbleMinor() noexcept;

    // ---- numbers ----
    /// Bytes of slots in use: marked by the last collection or handed out since.
    std::uint64_t liveBytes() const noexcept { return takenBytes_ - roomLeft() - freedBytes_; }
    /// Bytes of blocks in use, and of those nobody uses that keep their pages.
    std::uint64_t reservedBytes() const noexcept { return std::uint64_t(backed_) * kBlockBytes; }
    std::uint64_t countCells(Space space) const noexcept;
    /// How many cells the last collection freed.
    std::uint64_t freedCells() const noexcept { return cellsBefore_ - cellsAfter_; }
    /// Calls `visit` with every slot in use, in no useful order. Nothing may be allocated until it returns.
    void forEachSlot(Space space, void (*visit)(void* data, void* slot), void* data) const;

    void* context = nullptr;  ///< the `ContextImpl` this belongs to

private:
    struct Freed
    {
        Freed* next;
    };
    /// The record of a block.
    struct Block
    {
        TraceHeap* heap;
        char* base;             ///< where the block is
        std::uint32_t slotBytes;
        std::uint32_t inverse;  ///< 2^32 / slotBytes, rounded up: an offset times this, shifted, is the slot's number
        char* taken;            ///< every slot below this is in use; one at or above it is when `old` says so
        char* limit;            ///< the end of the last slot
        Block* next;            ///< the next block of its list
        std::uint16_t cls;
        Space space;
        bool used;
        std::uint32_t live;  ///< slots marked by the last collection
        bool backed;         ///< has pages
        bool fresh;          ///< handed out by parts (`firstPart`)
        bool inWaiting;      ///< currently linked on `Class::waiting`
        bool dirty;          ///< touched since the last collection (`dirtyBlocks_`)
    };
    static_assert(sizeof(Block) == 64, "");
    /// The first block of a segment.
    static constexpr std::size_t kBlocks = kSegmentBytes / kBlockBytes;
    static constexpr std::size_t kMarkBytes = kSegmentBytes / kGranule / 8;
    static constexpr std::size_t kMarkWords = kBlockBytes / kGranule / 64;  ///< of one block
    /// Where the first slot of a block is. A small number written over the low half of an old address, a common sight on a
    /// machine stack, then names no cell.
    static constexpr std::size_t kFirstSlot = 1024;
    static constexpr std::size_t kRecordsAt = kMarkBytes;                   ///< from the start of the marks
    static constexpr std::size_t kOldAt = kRecordsAt + kBlocks * sizeof(Block);
    static constexpr std::size_t kShift = 4096, kShifts = 8;
    static_assert(kOldAt + kMarkBytes + kShift * (kShifts - 1) <= kBlockBytes, "");
    static BASE_ALWAYS_INLINE char* marksAt(std::uintptr_t at) noexcept
    {
        return reinterpret_cast<char*>((at & ~std::uintptr_t(kSegmentBytes - 1)) + at / kSegmentBytes % kShifts * kShift);
    }
    static BASE_ALWAYS_INLINE std::uint64_t& markWord(std::uintptr_t at) noexcept
    {
        return reinterpret_cast<std::uint64_t*>(marksAt(at))[at % kSegmentBytes / kGranule / 64];
    }
    /// Which cells of the segment are atoms, one bit for each 16 bytes, once there is one: in the record of the first block,
    /// which has no other use.
    static std::uint64_t*& atomsOf(std::uintptr_t at) noexcept
    {
        return *reinterpret_cast<std::uint64_t**>(marksAt(at) + kRecordsAt);
    }
    static char* firstSlot(const Block* b) noexcept { return b->base + kFirstSlot; }
    /// The marks of a block, and those of the last collection, while there is one.
    static std::uint64_t* marksOf(const Block* b) noexcept { return &markWord(reinterpret_cast<std::uintptr_t>(b->base)); }
    static std::uint64_t* oldOf(const Block* b) noexcept { return marksOf(b) + kOldAt / 8; }
    struct Class
    {
        Room room;
        Block* current = nullptr;  ///< the block `room` is in
        Block* waiting = nullptr;  ///< blocks with free slots, not looked at since the last collection
    };
    static BASE_ALWAYS_INLINE Block* blockOf(const void* p) noexcept
    {
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(p);
        return reinterpret_cast<Block*>(marksAt(at) + kRecordsAt) + at % kSegmentBytes / kBlockBytes;
    }
    static bool bitAt(const std::uint64_t* bits, const void* p) noexcept
    {
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(p);
        return (bits[(at % kBlockBytes) / kGranule / 64] >> (at / kGranule % 64)) & 1;
    }
    static void clearBit(std::uint64_t* bits, const void* p) noexcept
    {
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(p);
        bits[(at % kBlockBytes) / kGranule / 64] &= ~(std::uint64_t(1) << (at / kGranule % 64));
    }
    void makeDirty(Block* b) noexcept;
    [[gnu::noinline]] void noteReusedOldBuffer(void* p) noexcept;
    bool nextRun(Class& c) noexcept;
    void firstPart(Class& c) noexcept;
    Block* newBlock(Space space, std::size_t cls);
    void newSegment();
    std::uint64_t roomLeft() const noexcept;
    template <class F>
    void eachUsedSlot(const Block* b, F&& visit) const;

    /// One bit for each 2 MiB of the addresses a value can name: whether a traced heap has a segment there.
    static std::uint8_t segmentBits[(std::uint64_t(1) << 47) / kSegmentBytes / 8];

    Class classes_[kSpaces][kClassCount];
    Freed* freed_[kClassCount] = {};
    Vec<Block*> blocks_;        ///< the blocks in use
    Vec<Block*> dirtyBlocks_;   ///< blocks touched since the last collection
    Vec<void*> reusedOldBuffers_;
    Block* empty_ = nullptr;  ///< blocks nobody uses, by `next`
    Vec<char*> segmentList_;
    std::size_t segments_ = 0;
    const std::size_t small_;  ///< the segments whose pages come as they are used
    std::size_t backed_ = 0;
    std::uint64_t takenBytes_ = 0;  ///< marked by the last collection, and every run taken since
    std::uint64_t freedBytes_ = 0;  ///< of buffers in `freed_`
    std::uint64_t markedBytes_ = 0;
    std::uint64_t cellsBefore_ = 0, cellsAfter_ = 0;  ///< around the last collection, without the buffers
    bool fullMark_ = false;
    bool cantMinor_ = false;
};

}  // namespace internal
}  // namespace script
