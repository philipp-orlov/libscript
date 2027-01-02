// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The engine instance behind `script::Context`: the heap, the string table,
// the shared VM state, and one runtime per engine, created the first time a
// language that needs it is used.
#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/hash.hpp"
#include "mem/local_heap.hpp"
#include "script/config.hpp"
#include "script/internal/common.hpp"
#include "script/internal/heap.hpp"
#include "script/internal/language.hpp"
#include "script/internal/trace_heap.hpp"

namespace script {
namespace internal {

namespace typed {
struct Runtime;
}
namespace vm {
struct VM;
}

struct ContextImpl;

/// The context's lock, when the context asks for one. Whatever has an `EngineStack` too has this one before it: what that one
/// writes is of the call that has the lock.
struct EngineLock
{
    BASE_ALWAYS_INLINE explicit EngineLock(ContextImpl* ctx);
    ~EngineLock()
    {
        if (mtx_)
            mtx_->unlock();
    }
    EngineLock(const EngineLock&) = delete;
    EngineLock& operator=(const EngineLock&) = delete;

private:
    std::recursive_mutex* mtx_;
};

/// In the frame of each function of the public API that enters the engine: the collector looks at the machine stack from
/// there on.
struct EngineStack
{
    BASE_ALWAYS_INLINE explicit EngineStack(ContextImpl* ctx) noexcept;
    ~EngineStack();
    EngineStack(const EngineStack&) = delete;
    EngineStack& operator=(const EngineStack&) = delete;

private:
    ContextImpl* ctx_;
};

/// What an engine's runtime owes the shared heap.
struct EngineRuntime
{
    virtual ~EngineRuntime() = default;
    /// Drop every root the runtime holds into the heap, before the heap is
    /// torn down. Nothing may allocate afterwards.
    virtual void releaseRoots() noexcept = 0;
    /// Called after every cycle collection: sweep engine-private tables,
    /// shrink caches.
    virtual void afterCollect() noexcept = 0;
    /// Break the reference cycles among the cells this engine owns that nothing outside them refers to. `minor`: only
    /// the cells made since the last collection are looked at.
    virtual void collectCycles(bool minor) noexcept { (void)minor; }
    /// The heap fell far below what a burst made of it, with no collection (`ContextImpl::shrinkAfterBurst`): give the
    /// engine's own pools back as a collection's end would.
    virtual void trimAfterBurst() noexcept {}
    /// Around a collection: an engine whose stack holds values without counts counts them for the time it runs.
    virtual void rootsBegin() noexcept {}
    virtual void rootsEnd() noexcept {}
    /// Bytes of the heap's total that this engine's own cells and payloads account for.
    virtual std::uint64_t ownedBytes() const noexcept { return 0; }
    /// "   at ..." lines for the frames of this engine that are live.
    virtual std::string captureStack() const = 0;
};

/// A host class as the binding layer declared it, before any engine has seen
/// it. Each engine installs the members it has not installed yet the next
/// time it compiles or wraps something, so registering bindings costs nothing
/// in an engine that is never used.
struct HostClassInfo
{
    struct Member
    {
        HostMember spec;
        NativeFunction fn;
        NativeFunction setter;
    };

    std::string name;
    const void* typeKey = nullptr;  ///< set by `Class<T>`, null for a static class
    std::vector<Member> members;
    /// How many members each engine has installed, indexed by `EngineKind - 1`.
    std::size_t installed[3] = {0, 0, 0};
};

struct ContextImpl
{
    explicit ContextImpl(Context& owner, const Context::Options& options);
    ~ContextImpl();
    ContextImpl(const ContextImpl&) = delete;
    ContextImpl& operator=(const ContextImpl&) = delete;

    Context* owner = nullptr;
    Context::Options options;
    mutable std::recursive_mutex mtx;
    /// Expires with the context, so an `Exception` that outlived it knows not
    /// to touch its value.
    std::shared_ptr<const bool> alive = std::make_shared<const bool>(true);

    // ---- heap ----
    std::uint64_t heapBytes = 0;
    std::uint64_t totalAllocated = 0;
    std::uint64_t liveObjects = 0;
    std::uint64_t liveStrings = 0;
    std::uint64_t gcRuns = 0;
    std::uint64_t minorGcRuns = 0;
    std::uint64_t gcFreed = 0;
    /// Next collection fires when either budget is passed; both are reset from
    /// the post-collection size, so a program that legitimately grows is not
    /// punished with ever more frequent collections.
    std::uint64_t nextGcBytes = 0;
    /// Set from a budget armed after a burst: a heap that falls below it again (reference counting freed the burst, so no
    /// collection follows), and stays there for a second, gives the pools' memory back (`shrinkAfterBurst`).
    std::uint64_t lowGcBytes = 0;
    /// While a burst's budget is armed: the `totalAllocated` at which the next allocation check looks at the heap (once a
    /// MiB made), so that `maybeCollect` tests one counter and not the heap's size against `lowGcBytes`. ~0: not armed.
    std::uint64_t burstCheckAt_ = ~std::uint64_t{0};
    /// When the heap was first seen below `lowGcBytes` (0: it was not): the pools are trimmed once it has stayed there
    /// for a second, so a program that ends just after its burst does not pay for giving the memory back.
    std::uint64_t burstLowSinceNs_ = 0;
    std::uint64_t lastBurstTrimNs_ = 0;  ///< when `shrinkAfterBurst` last trimmed
    std::uint64_t nextGcCells = 0;
    bool tearingDown = false;

    /// The counted cells, made with the first of them: a context of the vm core alone has few or none.
    std::unique_ptr<mem::LocalHeap> heap_;
    mem::LocalHeap& heap()
    {
        if (BASE_UNLIKELY(!heap_))
            heap_ = std::make_unique<mem::LocalHeap>(payloadHeapOptions(this));
        return *heap_;
    }
    /// Cells whose refcount hit zero while another cell was being destroyed.
    /// Threaded through `pendingNext`, so unwinding a deep object graph is a loop
    /// rather than a recursion deep enough to overflow the C++ stack.
    GCObject* pendingFree = nullptr;
    bool destroying = false;

    // ---- the traced heap (docs/memory.md) ----
    /// Made with the vm core: its cells, and from then on every string, bigint and symbol of the context. A collector finds
    /// what of them is in use (`vm::Tracer`); their counts are of the holders it does not see, a `Value` above all.
    std::unique_ptr<TraceHeap> tracedHeap;
    TraceHeap* traced = nullptr;
    /// The traced cells that had such a holder at some time since the last collection. A collection starts from those of them
    /// that still have one.
    GcList held;
    std::size_t heldRoom_ = 512;  ///< how many cells `held` takes before those without a count leave it
    void dropHeld() noexcept;
    /// The traced cells of the core that own something outside `traced`: symbols, and strings with a large buffer.
    GcList owners;
    std::uint32_t noCollect = 0;  ///< above zero: nothing may be collected now
    /// No collection while there is one of these: for code that keeps cells where the collector does not look.
    struct NoCollectScope
    {
        ContextImpl& ctx;
        explicit NoCollectScope(ContextImpl& c) noexcept : ctx(c) { ++ctx.noCollect; }
        ~NoCollectScope() { --ctx.noCollect; }
        NoCollectScope(const NoCollectScope&) = delete;
        NoCollectScope& operator=(const NoCollectScope&) = delete;
    };
    bool askedByHost = false;    ///< `Context::collectGarbage` collects, with no other call of the API under way
    bool diagnosing = false;     ///< `Context::diagnose` without `Assembly* out`: front ends check and discard without loading
    std::uint32_t apiDepth = 0;  ///< how many calls of the public API are under way (`EngineStack`)
    std::uint32_t gcStress = 0;  ///< testing (`SCRIPT_GC_STRESS`): a collection each time this many runs of cells are used up
    std::uint32_t stressed = 0;
    /// Where the host entered the engine: the end of the part of the machine stack that the engine uses (`EngineStack`).
    void* stackTop = nullptr;
    /// The deepest place on the machine stack where this call of the API took room in the traced heap, and `totalAllocated` at its
    /// start. A call that made much clears the stack from there on when it ends (`clearDeadStack`): a frame of the next one that
    /// writes only a part of itself would else show an old pointer to the collector.
    void* deepest = nullptr;
    std::uint64_t allocatedBefore = 0;
    void clearDeadStack() noexcept;
    /// Room for a cell of the traced heap: may collect first. Throws `Error(OutOfMemory)`, with nothing taken, for a context
    /// over its limit.
    BASE_ALWAYS_INLINE void* allocateTraced(TraceHeap::Space space, std::size_t bytes)
    {
        if (void* p = traced->tryAllocate(space, bytes); BASE_LIKELY(p))
            return p;
        return allocateTracedSlow(space, bytes);
    }
    [[gnu::noinline]] void* allocateTracedSlow(TraceHeap::Space space, std::size_t bytes);
    /// Storage of at most `TraceHeap::kMaxSmall` bytes for a cell, which has to be in the cell before the next cell is made.
    /// Never collects.
    void* allocateBuffer(std::size_t bytes);
    /// Room for the characters of `s`, a string that gets a buffer of its own; `s` is accounted for it.
    void* allocateText(std::size_t bytes);
    void freeText(void* p, std::size_t bytes) noexcept;
    /// A cell of `bytes` in the traced world, made by `make(memory)`: in `traced`, or alone when it is too large.
    template <class T, class... Args>
    T* newTraced(TraceHeap::Space space, std::size_t bytes, Args&&... args)
    {
        const bool small = bytes <= TraceHeap::kMaxSmall;
        void* memory;
        if (small) {
            memory = allocateTraced(space, bytes);
        } else if constexpr (std::is_same_v<T, StringCell>) {
            memory = stringHead(allocateTracedLarge(sizeof(LargeStringHead) + bytes));
        } else {
            memory = allocateTracedLarge(bytes);
        }
        T* cell = new (memory) T(std::forward<Args>(args)...);
        cell->rc = 0;
        cell->cellBytes = std::uint32_t(bytes);
        if constexpr (std::is_same_v<T, StringCell>) {
            cell->setFlag(StringCell::kInTraced | StringCell::kLogged);
        } else {
            cell->traced = 1;
            cell->young = 0;
            cell->rt = this;
            cell->gcBytes = std::uint32_t(bytes);
        }
        if (BASE_UNLIKELY(!small))
            noteLarge(asCellOf(cell));
        return cell;
    }
    [[gnu::noinline]] void* allocateTracedLarge(std::size_t bytes);
    /// Collect when the heap has grown to `nextGcBytes`. For the places that make a traced cell.
    void collectTracedIfDue();
    /// Whether the last mark found a traced cell of the core (between `beginMark` and `endMark`).
    static bool markedCell(const GCObject* cell) noexcept
    {
        return TraceHeap::holds(cell) ? TraceHeap::marked(cell) : cellMarked(cell);
    }
    /// The ends of a collection for what this class keeps: strings nothing names leave the table (before `endMark`), large
    /// cells and buffers go back.
    void sweepTraced(bool minor = false) noexcept;
    void unmarkOldLargeTraced() noexcept;
    void writeBarrier(const void* cell) noexcept;
    void collectNursery() noexcept;
    void armNurseryBudget() noexcept;
    /// Puts a string that is not in the table there, its hash known: an atom from here on.
    void enterAtom(StringCell* cell);
    Vec<StringCell*> largeAtoms_;  ///< those outside `traced`, which notes the others
    std::size_t largeTracedOld_ = 0;
    std::size_t ownersOld_ = 0;
    std::size_t largeAtomsOld_ = 0;
    std::uint64_t madeAtNursery_ = 0;
    std::uint64_t nurseryBudget_ = 0;
    unsigned nurseryShift_ = 0;
    /// What the heap weighs, to the byte: `heapBytes` counts room for cells when it is taken, a run at a time.
    std::uint64_t usedBytes() const noexcept { return traced ? heapBytes - (tracedBytes_ - traced->liveBytes()) : heapBytes; }
    std::uint64_t tracedBytes_ = 0;  ///< the part of `heapBytes` that is room taken in `traced`
    /// While it lives, what is made is there to stay, such as the code of a program: it brings the next collection no nearer.
    struct Staying
    {
        ContextImpl& ctx;
        const std::uint64_t bytes, runs;
        explicit Staying(ContextImpl& c) noexcept : ctx(c), bytes(c.heapBytes), runs(c.gcRuns) {}
        ~Staying()
        {
            if (ctx.gcRuns == runs && ctx.heapBytes > bytes) {
                ctx.nextGcBytes += ctx.heapBytes - bytes;
                ctx.madeAtNursery_ = ctx.totalAllocated;
            }
        }
        Staying(const Staying&) = delete;
        Staying& operator=(const Staying&) = delete;
    };
    /// Memory that `heapBytes` leaves out and only a collection frees (code, compiled or not): the next one comes sooner.
    void hastenCollection(std::uint64_t bytes) noexcept { nextGcBytes -= std::min(nextGcBytes, bytes); }
    /// A heap that has become small again waits long for its budget: `collectTracedIfDue` looks at the time as well.
    std::uint64_t timeCheckAt_ = 0;      ///< the `totalAllocated` of the next look
    std::uint64_t lastCollectNs_ = 0;    ///< when the last collection ended
    /// The traced heap is collected after this time too, if that costs no more than one part in `kCollectShare` of it: what a
    /// burst left goes although the program makes little since.
    static constexpr std::uint64_t kCollectIntervalNs = 1000000000u;
    std::uint64_t lastCollectComputed_ = 0;  ///< and what the process had computed by then
    std::uint64_t lastCollectTook_ = 0;  ///< the computing it took
    void useTracedHeap();

    /// The last guard: no size of a cell is cut off (`GCObject::cellBytes` has 32 bits), whatever its maker checked.
    static void refuseHugeCell(std::size_t bytes)
    {
        if (BASE_UNLIKELY(bytes > 0xFFFFFFFFu))
            throw Error(ErrorCode::OutOfMemory, "Out of memory: a cell of more than 4 GB");
    }
    /// Allocate a cell from the pool and register it with the heap. Budgets
    /// are checked first, so a refused allocation leaves nothing half-made.
    template <class T, class... Args>
    T* newCell(Args&&... args)
    {
        return newCellSized<T>(0, std::forward<Args>(args)...);
    }
    /// The same, with `extra` bytes of trailing storage -- the field slots of
    /// an instance, the elements of an array.
    template <class T, class... Args>
    T* newCellSized(std::size_t extra, Args&&... args)
    {
        const std::size_t bytes = sizeof(T) + extra;
        refuseHugeCell(bytes);
        if constexpr (T::kTraced) {
            if (traced)
                return newTraced<T>(T::kLeaf ? TraceHeap::Space::Leaves : TraceHeap::Space::Links, bytes, std::forward<Args>(args)...);
        }
        maybeCollect();
        reserve(bytes);  // a cell that would not fit is refused before any memory is taken
        constexpr bool string = std::is_same_v<T, StringCell>;
        void* memory;
        if (string && bytes > mem::LocalHeap::kMaxSmall)
            memory = stringHead(heap().allocate(sizeof(LargeStringHead) + bytes));
        else
            memory = heap().allocate(bytes);
        T* cell;
        try {
            cell = new (memory) T(std::forward<Args>(args)...);
        } catch (...) {
            freeCellMemory(memory, bytes, string);
            throw;
        }
        cell->cellBytes = std::uint32_t(bytes);
        link(asCellOf(cell));
        return cell;
    }
    static_assert(TraceHeap::kMaxSmall == mem::LocalHeap::kMaxSmall, "a string past either has a head before it");
    static GCObject* asCellOf(GCObject* cell) noexcept { return cell; }
    static GCObject* asCellOf(StringCell* s) noexcept { return asCell(s); }
    /// The place of a large string in the memory taken for it and its head.
    void* stringHead(void* memory) noexcept
    {
        return ::new (memory) LargeStringHead{this, -1, 0} + 1;
    }
    /// The memory of a cell of `bytes` from `heap`, back to it.
    void freeCellMemory(void* cell, std::size_t bytes, bool string) noexcept
    {
        if (string && bytes > mem::LocalHeap::kMaxSmall)
            heap().deallocate(static_cast<LargeStringHead*>(cell) - 1, sizeof(LargeStringHead) + bytes);
        else
            heap().deallocate(cell, bytes);
    }
    /// The memory of a cell of `allocateTracedLarge`, back to the pool of the payloads.
    static void freeTracedLarge(GCObject* cell) noexcept
    {
        if (isStringCell(cell))
            payload_cache::giveLarge(largeHead(asStringCell(cell)), sizeof(LargeStringHead) + cellBytesOf(cell));
        else
            payload_cache::giveLarge(cell, cellBytesOf(cell));
    }
    static std::uint32_t cellBytesOf(const GCObject* cell) noexcept { return isStringCell(cell) ? asStringCell(cell)->cellBytes : cell->cellBytes; }
    static bool isTracedCell(const GCObject* cell) noexcept { return isStringCell(cell) ? asStringCell(cell)->traced() : cell->traced; }
    /// The context of a string: a large one says it in its head, a small one by the heap its slot is in.
    static ContextImpl* of(const StringCell* s) noexcept
    {
        if (BASE_UNLIKELY(s->cellBytes > mem::LocalHeap::kMaxSmall))
            return largeHead(const_cast<StringCell*>(s))->rt;
        if (TraceHeap::holds(s))
            return static_cast<ContextImpl*>(TraceHeap::contextOf(s));
        return static_cast<ContextImpl*>(mem::LocalHeap::ownerOf(s));
    }
    static ContextImpl* ofCell(const GCObject* cell) noexcept { return isStringCell(cell) ? of(asStringCell(cell)) : cell->rt; }
    /// The next of the cells that wait to be destroyed (`pendingFree`): a string keeps it where its hash was.
    static GCObject* nextPending(const GCObject* cell) noexcept
    {
        return isStringCell(cell) ? reinterpret_cast<GCObject*>(asStringCell(cell)->hash_) : cell->pendingNext;
    }
    void park(GCObject* cell) noexcept
    {
        if (isStringCell(cell))
            asStringCell(cell)->hash_ = reinterpret_cast<std::uintptr_t>(pendingFree);
        else
            cell->pendingNext = pendingFree;
        pendingFree = cell;
    }
    /// Memory for a counted string of `bytes`, with its head when it is large.
    void* stringMemory(std::size_t bytes)
    {
        return bytes > mem::LocalHeap::kMaxSmall ? stringHead(heap().allocate(sizeof(LargeStringHead) + bytes)) : heap().allocate(bytes);
    }
    /// A large cell's place in `largeCells`.
    static std::int32_t& largeIndex(GCObject* cell) noexcept
    {
        return isStringCell(cell) ? largeHead(asStringCell(cell))->largeIndex : cell->gcRef;
    }
    void destroyCell(GCObject* cell) noexcept;
    void releaseAll(const Value* values, std::size_t count) noexcept;

    void link(GCObject* cell) noexcept;
    /// `link` for a cell whose size the caller knows and which is not a string: no virtual call.
    /// `head` then `tail`, in a cell with room for `room` characters, for a string that is about to be appended to.
    StringCell* newStringRoom(StringView head, StringView tail, std::size_t room);
    /// The body of `newString` and `newStringRoom`, in line in both.
    StringCell* newStringRoomImpl(StringView head, StringView tail, std::size_t room);
    /// A string made with room that is no longer appended to: with more than a quarter of its length to spare, the room goes back in place
    /// (only for a cell past the classes the pool carves from slabs; any other stays as it is).
    void trimString(StringCell* s) noexcept;
    static bool markedCell(const StringCell* s) noexcept { return markedCell(asCell(s)); }
    void linkKnown(GCObject* cell, std::uint32_t bytes) noexcept
    {
        cell->rt = this;
        cell->gcBytes = bytes;
        if (BASE_UNLIKELY(bytes > mem::LocalHeap::kMaxSmall))
            noteLarge(cell);
        heapBytes += bytes;
        totalAllocated += bytes;
        ++liveObjects;
    }
    void unlink(GCObject* cell) noexcept;
    /// Every cell there is, in no useful order. Nothing may be allocated or freed until it is done with.
    void allCells(GcList& out) const;
    /// Cells too big for the blocks `heap` can enumerate, each knowing its place here by its `gcRef`.
    GcList largeCells;
    GcList largeTraced_;  ///< the same for the traced cells of the core that are too large for `traced`
    void noteLarge(GCObject* cell);
    void forgetLarge(GCObject* cell) noexcept;
    /// Break unreachable reference cycles. Everything else is freed eagerly.
    /// `minor` looks only at what was made since the last collection: a cycle among those that nothing older or outside
    /// refers to is garbage, and survivors become old.
    /// `paced`: a collection that the program's allocations brought, which gives idle blocks of cells back to the system at
    /// most once a second. A program that collects many times a second would have the same pages faulted in again each time.
    void collectCycles(bool minor = false, bool paced = false);
    /// Whether the collection that ends now gives idle blocks of cells back.
    bool trimsNow = true;
    std::uint64_t lastTrimNs_ = 0;
    /// What the heap held after the last full collection.
    std::uint64_t bytesAfterFull = 0;
    /// Collect if either budget has been passed. Throws `OutOfMemory` when the
    /// heap is still over its limit afterwards, so it may only be called where
    /// the interpreter can unwind: cell allocation and the instruction tick.
    void maybeCollect()
    {
        // Nothing here for a program whose garbage reference counting already took care of.
        if (heapBytes < nextGcBytes && totalAllocated < burstCheckAt_ && liveObjects + liveStrings < nextGcCells &&
            !(options.memoryLimit && heapBytes > options.memoryLimit))
            return;
        collectIfDue();
    }
    std::uint64_t effectiveGcThreshold() const noexcept
    {
        if (options.memory == Context::Options::Memory::Counted &&
            options.gcThreshold == (std::size_t(16) << 20))
            return std::uint64_t(2) << 20;
        return options.gcThreshold ? options.gcThreshold : (std::uint64_t(1) << 20);
    }
    std::uint64_t effectiveMaxGcThreshold() const noexcept
    {
        if (options.maxGcThreshold)
            return std::max<std::uint64_t>(options.maxGcThreshold, 64u << 10);
        if (options.memory == Context::Options::Memory::Counted)
            return std::max<std::uint64_t>(effectiveGcThreshold() * 2, std::uint64_t(4) << 20);
        return 0;
    }
    /// The cells that may be made between two cycle collections, however small the heap (`Options::gcThreshold`).
    std::uint64_t gcCellRoom() const noexcept { return effectiveGcThreshold() / 64; }
    void collectIfDue();
    void armBudgets() noexcept;
    void paceBudget(std::uint64_t took, std::uint64_t ran) noexcept;
    bool largeBudget() const noexcept;
    std::uint64_t madeAtCollect_ = 0;  ///< `totalAllocated` at the last collection
    std::uint64_t rateBefore_ = 0;     ///< the bytes made in 1024 ns between collections with half the budget, when it was doubled last
    std::uint64_t heapBeforeTrial_ = 0;
    std::uint64_t recentPeakBytes_ = 0;
    unsigned paceTrial_ = 0;           ///< collections until it shows what the doubled budget brought
    unsigned paceRest_ = 0;            ///< collections until it may be doubled again, after it brought nothing
    unsigned budgetShare_ = 1;  ///< how many times `Options::gcThreshold` the heap may grow between collections (`paceBudget`)
    void shrinkAfterBurst() noexcept;
    /// Refuse, with `Error(OutOfMemory)`, memory that would take the heap past `Options::memoryLimit`. Call it before
    /// building anything whose size a program chooses -- a cell, an array of a given length, a joined string -- so the
    /// limit holds for what is in flight and not only for what the cells already weigh. Collects cycles once before it
    /// gives up. Free when no limit is set and the memory is less than `kCollectFirst`: garbage goes before that much is
    /// taken from the system, when a collection is due with it.
    void reserve(std::size_t bytes)
    {
        if (bytes >= kCollectFirst || (options.memoryLimit && (bytes > options.memoryLimit || heapBytes + bytes > options.memoryLimit)))
            reserveSlow(bytes);
    }
    static constexpr std::size_t kCollectFirst = 1u << 20;
    std::uint64_t collectedFor_ = 0;  ///< the bytes that `reserve` has just collected for: they are no garbage when they come
    void reserveSlow(std::size_t bytes);
    void charge(std::size_t bytes) noexcept;
    /// A cell whose trailing storage was filled in after it was linked is
    /// bigger than it was charged for. Settle the difference, or the heap's
    /// own total drifts away from what the cells say they weigh.
    void recharge(GCObject* cell) noexcept;
    /// Drop interned strings nothing refers to any more.
    void sweepStrings();

    // ---- strings ----
    StringTable stringTable;
    /// In front of the table for short texts: the atom last found for a cheap hash of a text (`recentAtomSlot`), checked
    /// with one compare instead of the full hash and a probe. Cleared whenever the table lets atoms go.
    static constexpr std::size_t kRecentAtoms = 256;
    StringCell* recentAtoms_[kRecentAtoms] = {};
    /// The hash that says where a short text goes in `recentAtoms_`: all of it, four units at a time, the last four
    /// overlapping.
    static std::uint64_t recentAtomHash(StringView text) noexcept
    {
        const std::size_t n = text.size();
        std::uint64_t h = n, w = 0;
        if (n >= 4) {
            for (std::size_t k = 0; k + 4 < n; k += 4) {
                std::memcpy(&w, text.data() + k, 8);
                h = (h ^ w) * base::kGoldenRatio64;
            }
            std::memcpy(&w, text.data() + n - 4, 8);
        } else {
            for (std::size_t k = 0; k < n; ++k)
                w = w << 16 | text[k];
        }
        return (h ^ w) * base::kGoldenRatio64;
    }
    static std::size_t recentAtomSlot(StringView text) noexcept { return std::size_t(recentAtomHash(text) >> 56); }
    /// Per slot, more of the hash of the text last made with it (`textOnce` of the regular expressions).
    std::uint32_t cutOnce_[kRecentAtoms] = {};
    /// The atom of `text` (1 to `kInternedLength` units) when `recentAtoms_` has it, else null: `intern` without the
    /// table, in line for the callers that make many short strings. (At most 64 bytes: compared a word at a time, the last
    /// word overlapping, rather than by a call.)
    StringCell* recentAtom(StringView text) const noexcept { return recentAtom(text, recentAtomSlot(text)); }
    StringCell* recentAtom(StringView text, std::size_t slot) const noexcept
    {
        const std::size_t n = text.size();
        StringCell* r = recentAtoms_[slot];
        if (!r || r->length != n)
            return nullptr;
        const char* x = reinterpret_cast<const char*>(r->text().data());
        const char* y = reinterpret_cast<const char*>(text.data());
        const std::size_t bytes = n * sizeof(Char);
        std::uint64_t p, q;
        if (bytes >= 8) {
            for (std::size_t k = 0; k + 8 < bytes; k += 8) {
                std::memcpy(&p, x + k, 8);
                std::memcpy(&q, y + k, 8);
                if (p != q)
                    return nullptr;
            }
            std::memcpy(&p, x + bytes - 8, 8);
            std::memcpy(&q, y + bytes - 8, 8);
            return p == q ? r : nullptr;
        }
        for (std::size_t k = 0; k < n; ++k)
            if (reinterpret_cast<const Char*>(x)[k] != reinterpret_cast<const Char*>(y)[k])
                return nullptr;
        return r;
    }
    /// Strings up to this long are interned by `str`.
    static constexpr std::size_t kInternedLength = 32;
    /// How many more short results of `concat` are interned as they are made. A string that was not and is used as a key sets it:
    /// a program that joins its keys does so again, and an interned one is found by its address.
    static constexpr std::uint32_t kJoinedKeyRun = 64;
    std::uint32_t joinedKeys = 0;
    static constexpr std::size_t kRopeLength = 64;
    /// The most units a string made by joining two may have (V8's limit): a RangeError past it.
    static constexpr std::size_t kMaxStringLength = (std::size_t(1) << 29) - 24;
    /// The shortest part of a string that `substring` shares instead of copying.
    static constexpr std::size_t kSliceLength = 64;
    /// A slice keeps the whole string: a smaller share of it than one in so many is copied.
    static constexpr std::size_t kSliceShare = 8;
    /// The most bytes of the whole that a slice of less than half of it may keep for nothing.
    static constexpr std::size_t kMaxSliceSlack = std::size_t(256) << 10;
    /// Whether `count` units of a string of `whole` are worth sharing; `unit`: the bytes of one.
    static bool sharesSlice(std::size_t count, std::size_t whole, std::size_t unit) noexcept
    {
        if (count < kSliceLength || count * kSliceShare < whole)
            return false;
        return count * 2 >= whole || (whole - count) * unit <= kMaxSliceSlack;
    }
    /// The interned cell for `text`. Its initial reference is the table's own,
    /// so a string nothing else names has a count of exactly one and
    /// `sweepStrings` can recognise it.
    StringCell* intern(StringView text);
    /// The interned string with `s`'s text: `s` itself when it is one, found with the hash `s` keeps.
    StringCell* intern(StringCell* s);
    /// `intern`, but a string that holds its own characters becomes the atom itself (the table takes a count of it), so that a
    /// string made by an operation and then used as a name is found marked the next time. For the cores that do not hold
    /// strings by identity.
    StringCell* atomize(StringCell* s);
    StringCell* intern(const char* asciiText) { return intern(ascii(asciiText)); }
    /// The interned string with this text if there is one, without making it: null says no property anywhere has this name.
    StringCell* findInterned(StringView text) const noexcept { return stringTable.find(text, hashString(text)); }
    /// A fresh string cell that is not interned.
    StringCell* newString(StringView text);
    /// The same with `head` and `tail` joined, without building the joined text first.
    StringCell* newString(StringView head, StringView tail);
    /// A fresh string cell of `length` units, which the caller writes before anything else sees the cell.
    StringCell* newStringUnset(std::size_t length);
    /// A fresh string cell of data in UTF-8, which is not entered in the table of names.
    StringCell* newText(std::string_view utf8);
    /// A string of `length` characters kept as bytes (`StringCell::kLatin1`), which the caller writes (`latin1()`) before
    /// anything reads the string. For a long text only: a short string is interned.
    StringCell* newStringLatin1(std::size_t length);
    /// A string over the host's `length` units at `data` (bytes each when `narrow`); `Context::newExternalString`.
    Value externalString(const void* data, std::size_t length, bool narrow, void (*release)(void*, void*), void* owner);
    /// From this length a text of characters below 256 is kept as bytes (`Context::strFill8`).
    static constexpr std::size_t kLatin1Length = 1024;
    /// A string value. Short strings are interned: a program makes them by the
    /// million and they are usually names, so one lookup saves the cell.
    Value str(StringView text);
    Value str(const char* asciiText) { return str(ascii(asciiText)); }
    /// A string value that is not interned, whatever its length: for the result of an operation, which is usually not looked up
    /// again (it becomes an atom, in place, when a program uses it as a property name).
    Value fresh(StringView text);
    Value fresh(StringView head, StringView tail);
    /// `str` of `head` and `tail` joined.
    Value concat(StringView head, StringView tail);
    /// `head + tail`, as a rope when it is long enough to be worth not copying.
    Value concat(StringCell* head, StringCell* tail);
    /// `count` characters of `s` from `start`, sharing its characters when that is worth it.
    Value substring(StringCell* s, std::size_t start, std::size_t count);
    Box* newBox(Value v);

    // ---- shared vm state ----
    /// Call depth across the typed engine and the vm core, so `stackLimit` holds however the
    /// languages nest.
    std::size_t callDepth = 0;
    std::uint32_t interruptCountdown = 0;
    /// How many times a host has come into the context through the API, for what an interrupt handler must not do.
    std::uint64_t hostEntries = 0;
    bool interrupted = false;
    /// Which engine is executing host code right now, so a wrapper made by
    /// the binding layer takes the shape its caller expects. `None` outside
    /// any script call.
    EngineKind activeEngine = EngineKind::None;
    /// The engine used most recently, which is what `Auto` falls back on.
    EngineKind lastEngine = EngineKind::None;

    std::function<bool()> interrupt;
    /// Nonzero while `interrupt` is set: what optimized loops look at on every back edge (a load, where counting down to
    /// the next look at the handler would be a load and a store each time round). A loop of the vm core's optimized code
    /// made while it was zero does not look; `interruptArmed` makes such loops leave.
    std::uint32_t interruptSet = 0;
    /// Whether the handler says to stop. So does its having come into the context for anything but a look: running code has
    /// what it knows about its objects in registers, and cannot go on from a change made under it.
    bool interruptAsked()
    {
        if (!interrupt)
            return false;
        const std::uint64_t entries = hostEntries;
        const bool stop = interrupt();
        return stop || hostEntries != entries;
    }
    std::function<void(std::string_view, bool)> print;
    std::function<bool(std::string&)> readLine;
    std::function<void(const Value& reason, const Value& promise)> unhandledRejection;
    /// What a queued plain job (`queueMicrotask`, `Context::enqueueMicrotask`) threw; unset, the exception is dropped.
    std::function<void(const Value&)> jobError;
    /// Called for an error that a program made while `Error.prepareStackTrace` is there (`Context::setPrepareStackHandler`).
    std::function<void(const Value&)> prepareStack;
    /// Called for each realm that `new ShadowRealm` makes, while that realm runs (`Context::setShadowRealmHandler`).
    std::function<void(std::uint32_t)> shadowRealm;

    void write(StringView text, bool isError);
    /// The live frames of every engine, innermost first.
    std::string captureStack() const;

    // ---- host classes ----
    std::vector<std::unique_ptr<HostClassInfo>> hostClasses;
    HostClassInfo* findHostClass(std::string_view name) noexcept;
    HostClassInfo* hostClassForKey(const void* typeKey) noexcept;

    // ---- engines ----
    /// Created on first use, so a context that only ever runs one language
    /// pays for one engine.
    typed::Runtime& typed();
    /// The vm core's runtime; `Error(NotSupported)` in a build without it.
    vm::VM& vm();
    vm::VM* vmIfAny() const noexcept;
    /// `vmIfAny` where there is one, without the way through `EngineRuntime`.
    vm::VM* vmPointer() const noexcept { return vmPointer_; }
    vm::VM* vmPointer_ = nullptr;
    /// `interrupt` has been set: tells the vm core, whose optimized loops look at `interruptSet` only when they were
    /// made while it was set.
    void interruptArmed() noexcept;
    typed::Runtime* typedIfAny() const noexcept;
    /// The engine that should shape a new host wrapper: the one running, else
    /// the one asked for, else the one used last, else the only one present.
    EngineKind engineFor(Language language) const noexcept;

    /// An argument vector for one call, for the length of that call. A native
    /// function reads its arguments as a `std::vector`; making one per call is
    /// the hottest source of heap traffic there could be, so there is one buffer
    /// per nesting level, and a call in steady state allocates nothing.
    class ArgBuffer
    {
    public:
        explicit ArgBuffer(ContextImpl& rt)
            : args(rt.argDepth_ < rt.argBuffers_.size() ? *rt.argBuffers_[rt.argDepth_] : rt.argBufferAt(rt.argDepth_)), rt_(rt)
        {
            ++rt_.argDepth_;
        }
        ~ArgBuffer()
        {
            args.clear();
            --rt_.argDepth_;
        }
        ArgBuffer(const ArgBuffer&) = delete;
        ArgBuffer& operator=(const ArgBuffer&) = delete;
        std::vector<Value>& args;

    private:
        ContextImpl& rt_;
    };

    /// Sets `activeEngine` for the duration of a host call and restores it.
    struct ActiveEngine
    {
        ActiveEngine(ContextImpl& rt, EngineKind kind) noexcept
            : rt_(rt), saved_(rt.activeEngine)
        {
            rt_.activeEngine = kind;
        }
        ~ActiveEngine() { rt_.activeEngine = saved_; }
        ActiveEngine(const ActiveEngine&) = delete;
        ActiveEngine& operator=(const ActiveEngine&) = delete;

    private:
        ContextImpl& rt_;
        EngineKind saved_;
    };

private:
    std::vector<std::unique_ptr<std::vector<Value>>> argBuffers_;
    std::size_t argDepth_ = 0;
    std::vector<Value>& argBufferAt(std::size_t depth);
    void trimBuffers() noexcept;
    std::unique_ptr<EngineRuntime> typed_;
    std::unique_ptr<EngineRuntime> vm_;
    EngineRuntime* runtimes_[2] = {nullptr, nullptr};
    std::size_t runtimeCount_ = 0;
};

BASE_ALWAYS_INLINE EngineLock::EngineLock(ContextImpl* ctx) : mtx_(ctx && ctx->options.threadSafe ? &ctx->mtx : nullptr)
{
    if (mtx_)
        mtx_->lock();
}
BASE_ALWAYS_INLINE EngineStack::EngineStack(ContextImpl* ctx) noexcept : ctx_(ctx)
{
    if (!ctx || ctx->apiDepth++)
        return;
    ctx->deepest = nullptr;
    ctx->allocatedBefore = ctx->totalAllocated;
#if defined(__GNUC__)
    ctx->stackTop = __builtin_dwarf_cfa();
#endif
}
inline EngineStack::~EngineStack()
{
    if (!ctx_ || --ctx_->apiDepth)
        return;
    ctx_->stackTop = nullptr;
    if (BASE_UNLIKELY(ctx_->deepest && ctx_->totalAllocated - ctx_->allocatedBefore > (1u << 20)))
        ctx_->clearDeadStack();
}

}  // namespace internal
}  // namespace script
