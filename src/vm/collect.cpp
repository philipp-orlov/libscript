// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The collector of the vm core's cells: what nothing outside the heap reaches is freed, cycles and long-lived cells alike
// (docs/memory.md). The program waits while it runs. What it learns of a cell goes into a table of its own (`marks_`), so
// that a cell is read once to see what it holds, and once more to be freed: memory traffic is what a walk costs. A large
// heap is walked by several threads (`runWithHelpers`): the steps below are cut into parts, the cells of one block of the
// heap, and each worker takes the next part until none is left.
#include <atomic>
#include <condition_variable>
#include <mutex>

#include "script/internal/helpers.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/census.hpp"
#include "script/internal/vm/object.hpp"
#include "builtins_util.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

// The mark of a cell. Below, how many references cells of the set hold to it; in the upper half its count, and:
constexpr std::uint64_t kInSet = std::uint64_t(1) << 63;    ///< the collection looks at it
constexpr std::uint64_t kReached = std::uint64_t(1) << 62;
constexpr std::uint64_t kGeneral = std::uint64_t(1) << 61;  ///< not a `simpleCell`
constexpr std::uint64_t kNew = std::uint64_t(1) << 60;      ///< made since the last collection: its flag goes if it lives
constexpr std::uint32_t kMostCounts = 0x0FFFFFFFu;          ///< a cell with more is taken as reached

constexpr std::size_t kHelpedCells = 65536;    ///< a helper for each so many cells: to wake one costs as much as a few thousand
constexpr std::uintptr_t kBlockHeader = 64;    ///< where the slots of a block of the heap start

inline bool isDead(std::uint64_t mark) noexcept { return (mark & (kInSet | kReached)) == kInSet; }

/// A cell a worker can walk and free: a plain object, an array, a closure or a shared variable, with no `Rare`. It has nothing
/// on the side but buffers. A worker walks the others ("general" cells) too, but the thread of the context frees them.
inline bool simpleCell(CellPtr cell) noexcept
{
    const CellHeader* h = headerOf(cell);
    if (kindOf(cell) == Kind::Box)
        return true;
    if (kindOf(cell) != Kind::Object || (h->flags & cellflags::kHasRare))
        return false;
    const ObjClass cls = reinterpret_cast<JSObject*>(cell)->cls();
    return cls == ObjClass::Plain || cls == ObjClass::Array || cls == ObjClass::Function;
}

/// Calls `f` with each cell a simple cell holds a count of.
template <class F>
inline void forEachHeld(VM& vm, CellPtr cell, F&& f)
{
    auto value = [&](JSValue v) {
        if (v.isCell())
            f(v.asCell());
    };
    if (kindOf(cell) == Kind::Box) {
        value(reinterpret_cast<Box*>(cell)->value);
        return;
    }
    auto* o = reinterpret_cast<JSObject*>(cell);
    const std::uint32_t count = vm.shapeById(o->h.shape)->count;
    const std::uint32_t n = count < o->h.aux ? count : o->h.aux;
    for (std::uint32_t i = 0; i < n; ++i)
        value(o->inl()[i]);
    for (std::uint32_t i = n; i < count; ++i)
        value(o->slots[i - n]);
    if (o->cls() == ObjClass::Array) {
        auto* a = static_cast<JSArray*>(o);
        for (std::uint32_t i = a->firstCell(); i < a->length; ++i)  // no cell among the packed numbers
            value(a->store[i]);
    } else if (o->cls() == ObjClass::Function) {
        auto* fn = static_cast<JSFunction*>(o);
        for (std::uint32_t i = 0; i < fn->nUpvals; ++i)
            if (Box* b = fn->upvals()[i])
                f(reinterpret_cast<CellPtr>(b));
    }
}

inline std::uintptr_t blockOf(CellPtr cell) noexcept
{
    return reinterpret_cast<std::uintptr_t>(cell) & ~(std::uintptr_t{mem::LocalHeap::kBlockBytes} - 1);
}

}  // namespace

struct VM::Collector
{
    /// Cells of one block that a worker freed. All but two are in a chain, by their first words. Which blocks have a free slot
    /// is known by lists of the heap, which only one thread may change: a block goes on one when its first cell is freed, and
    /// leaves it with its last. So the thread of the context gives those two back, and puts the chain between.
    struct Chain
    {
        CellPtr first = nullptr, last = nullptr;
        void *head = nullptr, *tail = nullptr;
        std::uint32_t bytes = 0, linked = 0;

        void add(CellPtr cell, std::size_t size) noexcept
        {
            if (!first) {
                first = cell;
                bytes = std::uint32_t(size);
            } else if (!last) {
                last = cell;
            } else {
                *reinterpret_cast<void**>(cell) = head;
                head = cell;
                if (!tail)
                    tail = cell;
                ++linked;
            }
        }
        void giveTo(mem::LocalHeap& heap) const noexcept
        {
            if (!first)
                return;
            heap.deallocate(first, bytes);
            if (linked) {
                char* const block = reinterpret_cast<char*>(blockOf(first));
                auto* const free = reinterpret_cast<void**>(block + mem::LocalHeap::kBlockFreeOffset);
                *static_cast<void**>(tail) = *free;
                *free = head;
                *reinterpret_cast<std::uint32_t*>(block + mem::LocalHeap::kBlockLiveOffset) -= linked;
            }
            if (last)
                heap.deallocate(last, bytes);
        }
    };

    /// The cells of one block of the heap; the mark of the slot `i` is `marks_[at + i]`, zero when the slot is free.
    struct Part
    {
        char* slots;
        std::size_t at;
        std::uint32_t slotBytes, slotCount;
        std::uint32_t inverse;  ///< 2^32 / slotBytes, rounded up: a slot's number without a division
        Chain dead;

        CellPtr cell(std::uint32_t i) const noexcept { return reinterpret_cast<CellPtr>(slots + std::size_t(i) * slotBytes); }
    };

    /// What a worker freed and what it leaves to the thread of the context.
    struct Worker
    {
        Vec<Chain> chains;
        Vec<std::uint32_t> table;  ///< of `chains` by their block, open addressing; an entry is an index plus one
        Vec<CellPtr> zero;         ///< cells of other kinds whose last count a dead cell had
        Vec<CodeBlock*> codes;     ///< code whose last count a dead closure had (put back to one)
        Freed freed;
        std::uint64_t leafBytes = 0, strings = 0, others = 0;  ///< the strings and BigInts in `chains`

        std::uint32_t* slotFor(std::uintptr_t block) noexcept
        {
            const std::size_t mask = table.size() - 1;
            std::size_t i = std::size_t((block >> 16) * 0x9E3779B97F4A7C15u >> 32) & mask;
            while (table[i] && blockOf(chains[table[i] - 1].first) != block)
                i = (i + 1) & mask;
            return &table[i];
        }
        void add(CellPtr cell, std::size_t bytes)
        {
            if (table.size() < 2 * chains.size() + 2) {
                table.assign(std::max<std::size_t>(64, 4 * table.size()), 0);
                for (std::size_t i = 0; i < chains.size(); ++i)
                    *slotFor(blockOf(chains[i].first)) = std::uint32_t(i + 1);
            }
            std::uint32_t* at = slotFor(blockOf(cell));
            if (!*at) {
                chains.push_back(Chain{});
                *at = std::uint32_t(chains.size());
            }
            chains[*at - 1].add(cell, bytes);
        }
    };

    VM& vm;
    const bool minor;
    Vec<std::uint64_t> marks_;
    Vec<Part> parts_;
    /// The part of a block, by its address: `partOf_[k]` is a table of 32,768 blocks, made when there is one in it. (An index
    /// plus one.)
    Vec<Vec<std::uint32_t>> partOf_;
    std::uintptr_t lowest_ = 0;
    std::size_t cells_ = 0;     ///< in the heap
    std::size_t set_ = 0;       ///< looked at
    Vec<CellPtr> general_;      ///< the general cells of the set; at the end the dead ones
    Vec<CellPtr> seeds_;        ///< reached whatever holds them
    Vec<JSObject*> tables_;     ///< weak tables that are reached

    unsigned helpers_ = 0;
    std::atomic<std::size_t> next_{0};
    std::atomic<bool> failed_{false};  ///< out of memory
    std::mutex mutex_;                 ///< guards what the workers add to: the lists above and below

    // `mark`: work given away, and who is at work.
    std::condition_variable more_;
    Vec<Vec<CellPtr>> given_;
    std::atomic<unsigned> waiting_{0};
    unsigned busy_ = 0;
    bool marked_ = false;
    bool again_ = false;  ///< a round for the values of weak tables: the set was looked through before

    Worker done_;  ///< what all of them did (`chains`, `zero`, `codes` and the figures)

    Collector(VM& v, bool m) noexcept
        : vm(v), minor(m)
    {}

    /// `(this->*Step)(first)` on this thread and the helpers.
    template <void (Collector::*Step)(bool) noexcept>
    void run() noexcept
    {
        next_.store(0, std::memory_order_relaxed);
        runWithHelpers(helpers_, [](void* c, bool first) { (static_cast<Collector*>(c)->*Step)(first); }, this);
    }

    template <class F>
    void eachPart(F&& f)
    {
        for (std::size_t i; (i = next_.fetch_add(1, std::memory_order_relaxed)) < parts_.size();)
            f(parts_[i]);
    }

    template <class T>
    void addTo(Vec<T>& all, Vec<T>& mine)
    {
        if (mine.empty())
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        all.insert(all.end(), mine.begin(), mine.end());
    }

    /// The mark of a cell; null for one of the other family (a string). By the address alone: the cell is not read, which
    /// would cost more than all the rest, and may be freed already (`letGo`).
    std::uint64_t* markOf(CellPtr cell) noexcept
    {
        const std::size_t k = std::size_t((blockOf(cell) - lowest_) >> 16);  // (below the lowest: a very large number)
        if (k >> 15 >= partOf_.size() || partOf_[k >> 15].empty())
            return nullptr;
        const std::uint32_t at = partOf_[k >> 15][k & 32767];
        if (!at)
            return nullptr;
        const Part& part = parts_[at - 1];
        const auto offset = std::uint64_t(reinterpret_cast<char*>(cell) - part.slots);
        return &marks_[part.at + std::size_t(offset * part.inverse >> 32)];
    }
    bool dead(CellPtr cell) noexcept
    {
        const std::uint64_t* mark = markOf(cell);
        return mark && isDead(*mark);
    }
    void add(std::uint64_t* mark, std::uint64_t what) noexcept
    {
        if (helpers_)
            __atomic_fetch_add(mark, what, __ATOMIC_RELAXED);
        else
            *mark += what;
    }

    /// Lists the cells of the heap: the parts, with a mark for each slot.
    void list()
    {
        marks_.reserve(vm.liveCells + vm.liveCells / 4 + 64);
        struct State
        {
            Collector* c;
            std::uintptr_t block, lowest = ~std::uintptr_t{0}, highest = 0;
            const char* next;  ///< the slot after the last one listed
        } st{this, 0, ~std::uintptr_t{0}, 0, nullptr};
        vm.heap.forEachSlot(
            [](void* context, void* slot) {
                auto& s = *static_cast<State*>(context);
                Collector& c = *s.c;
                const std::uintptr_t block = blockOf(static_cast<CellPtr>(slot));
                if (block != s.block) {
                    s.block = block;
                    s.lowest = std::min(s.lowest, block);
                    s.highest = std::max(s.highest, block);
                    Part p;
                    p.slots = reinterpret_cast<char*>(block + kBlockHeader);
                    p.at = c.marks_.size();
                    p.slotBytes = *reinterpret_cast<const std::uint32_t*>(block + mem::LocalHeap::kBlockSlotBytesOffset);
                    p.slotCount = 0;
                    p.inverse = std::uint32_t((std::uint64_t(1) << 32) / p.slotBytes + 1);
                    c.parts_.push_back(p);
                    s.next = p.slots;
                }
                Part& p = c.parts_.back();
                for (; s.next != slot; s.next += p.slotBytes, ++p.slotCount)
                    c.marks_.push_back(0);  // a free slot
                c.marks_.push_back(kInSet);  // (that a cell is here: `sort` says whether the collection looks at it)
                s.next += p.slotBytes;
                ++p.slotCount;
                ++c.cells_;
            },
            &st);
        if (parts_.empty())
            return;
        lowest_ = st.lowest;
        partOf_.resize(std::size_t((st.highest - st.lowest) >> 31) + 1);
        for (std::size_t i = 0; i < parts_.size(); ++i) {
            const std::size_t k = std::size_t((reinterpret_cast<std::uintptr_t>(parts_[i].slots) - kBlockHeader - lowest_) >> 16);
            Vec<std::uint32_t>& table = partOf_[k >> 15];
            if (table.empty())
                table.resize(32768);
            table[k & 32767] = std::uint32_t(i + 1);
        }
    }

    /// The set, and the references inside it: the young cells of a minor collection, every cell otherwise. What lies outside,
    /// and a cell that is never freed, counts as a reference from outside.
    void sort(bool) noexcept
    {
        Vec<CellPtr> seeds, general;
        detail::GcList kids;
        std::size_t looked = 0;
        try {
            eachPart([&](Part& part) {
                for (std::uint32_t i = 0; i < part.slotCount; ++i) {
                    std::uint64_t* const mark = &marks_[part.at + i];
                    if (!(__atomic_load_n(mark, __ATOMIC_RELAXED) & kInSet))
                        continue;
                    const CellPtr cell = part.cell(i);
                    const CellHeader* h = headerOf(cell);
                    if ((h->flags & cellflags::kImmortal) || (minor && !(h->flags & cellflags::kYoung))) {
                        // The objects of one that is never freed hold their prototypes without a count: what they inherit
                        // from stays.
                        if ((h->flags & cellflags::kImmortal) && kindOf(cell) == Kind::Object)
                            if (JSObject* p = reinterpret_cast<JSObject*>(cell)->proto(vm))
                                seeds.push_back(reinterpret_cast<CellPtr>(p));
                        add(mark, ~kInSet + 1);
                        continue;
                    }
                    const std::uint32_t count = h->rc;
                    const bool simple = simpleCell(cell);
                    add(mark, std::uint64_t(std::min(count, kMostCounts)) << 32 | (simple ? 0 : kGeneral) |
                                  (h->flags & cellflags::kYoung ? kNew : 0));
                    ++looked;
                    if (count >= kMostCounts)
                        seeds.push_back(cell);
                    if (simple) {
                        forEachHeld(vm, cell, [&](CellPtr kid) { explain(kid); });
                        continue;
                    }
                    general.push_back(cell);
                    kids.clear();
                    children(cell, kids);
                    for (detail::GCObject* kid : kids)
                        if (kid)
                            explain(kid);
                    // A prototype is counted once by the root of the shapes of what inherits from it. That count is not a
                    // reference from outside, but a collection that sees the whole heap can tell: whatever inherits from it
                    // reaches it below.
                    if (minor || kindOf(cell) != Kind::Object || !(h->flags & cellflags::kIsProto))
                        continue;
                    Rare* r = reinterpret_cast<JSObject*>(cell)->rare();
                    for (const Shape* s = r ? r->childRoot : nullptr; s; s = s->nextAux)
                        if (s->proto == reinterpret_cast<JSObject*>(cell))
                            explain(cell);
                }
            });
            addTo(seeds_, seeds);
            addTo(general_, general);
            std::lock_guard<std::mutex> lock(mutex_);
            set_ += looked;
        } catch (...) {
            failed_ = true;
        }
    }

    /// One reference the set itself explains.
    void explain(CellPtr kid) noexcept
    {
        if (std::uint64_t* mark = markOf(kid))
            add(mark, 1);
    }

    /// Whether this is the first to reach the cell of `mark`.
    bool reach(std::uint64_t* mark) noexcept
    {
        const std::uint64_t was = __atomic_load_n(mark, __ATOMIC_RELAXED);
        if (!isDead(was))
            return false;
        if (helpers_)
            return !(__atomic_fetch_or(mark, kReached, __ATOMIC_RELAXED) & kReached);
        *mark = was | kReached;
        return true;
    }
    void reach(CellPtr cell, Vec<CellPtr>& work)
    {
        if (std::uint64_t* mark = markOf(cell); mark && reach(mark))
            work.push_back(cell);
    }

    void visit(CellPtr cell, Vec<CellPtr>& work, detail::GcList& kids)
    {
        if (simpleCell(cell)) {
            forEachHeld(vm, cell, [&](CellPtr kid) { reach(kid, work); });
        } else {
            kids.clear();
            children(cell, kids, true);
            for (detail::GCObject* kid : kids)
                if (kid)
                    reach(kid, work);
        }
        if (kindOf(cell) != Kind::Object)
            return;
        auto* o = reinterpret_cast<JSObject*>(cell);
        if (JSObject* p = o->proto(vm))
            reach(reinterpret_cast<CellPtr>(p), work);
        if (Rare* r = o->rare(); r && r->ext && r->ext->ephemeron()) {
            std::lock_guard<std::mutex> lock(mutex_);
            tables_.push_back(o);
        }
    }

    void drain(Vec<CellPtr>& work, detail::GcList& kids)
    {
        for (std::uint32_t visited = 1; !work.empty(); ++visited) {
            const CellPtr cell = work.back();
            work.pop_back();
            visit(cell, work, kids);
            if (visited % 64 == 0 && work.size() > 1 && waiting_.load(std::memory_order_relaxed)) {
                // Half of it, the part found first (it leads to the most), to one that waits.
                const std::size_t half = work.size() / 2;
                Vec<CellPtr> gift(work.begin(), work.begin() + std::ptrdiff_t(half));
                work.erase(work.begin(), work.begin() + std::ptrdiff_t(half));
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    given_.push_back(std::move(gift));
                }
                more_.notify_one();
            }
        }
    }

    /// Whatever has a count that nothing in the set explains is reachable from outside, and so is what it refers to.
    void mark(bool) noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (marked_)
                return;
            ++busy_;
        }
        Vec<CellPtr> work;
        detail::GcList kids;
        auto safely = [&](auto&& step) {
            try {
                step();
            } catch (...) {
                failed_ = true;
                work.clear();
            }
        };
        safely([&] {
            if (again_)
                return;
            eachPart([&](Part& part) {
                for (std::uint32_t i = 0; i < part.slotCount; ++i) {
                    const std::uint64_t mark = __atomic_load_n(&marks_[part.at + i], __ATOMIC_RELAXED);
                    if (isDead(mark) && std::uint32_t(mark >> 32 & kMostCounts) > std::uint32_t(mark))
                        reach(part.cell(i), work);
                }
                drain(work, kids);
            });
        });
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (!given_.empty()) {
                work.swap(given_.back());
                given_.pop_back();
                lock.unlock();
                safely([&] { drain(work, kids); });
                lock.lock();
            } else if (--busy_ == 0) {
                marked_ = true;
                lock.unlock();
                more_.notify_all();
                return;
            } else {
                waiting_.fetch_add(1, std::memory_order_relaxed);
                more_.wait(lock, [&] { return marked_ || !given_.empty(); });
                waiting_.fetch_sub(1, std::memory_order_relaxed);
                if (marked_)
                    return;
                ++busy_;
            }
        }
    }

    /// A weak table keeps a value while its key is reached; a key outside the set counts as reached.
    void markTables()
    {
        for (JSObject* t : tables_) {
            Vec<JSValue> held;
            t->rare()->ext->values(held);
            for (std::size_t i = 0; i + 1 < held.size(); i += 2) {
                const JSValue key = held[i], value = held[i + 1];
                if (!value.isCell() || !dead(value.asCell()))
                    continue;
                if (key.isCell() && dead(key.asCell()))
                    continue;
                seeds_.push_back(value.asCell());
            }
        }
    }

    /// Finds what is dead. False when memory is short: nothing was written to a cell.
    bool find() noexcept
    {
        try {
            list();
            helpers_ = unsigned(std::min<std::size_t>(vm.ctx.options.helperThreads, cells_ / kHelpedCells));
            run<&Collector::sort>();
            if (failed_)
                return false;
            const unsigned helpers = helpers_;
            do {
                marked_ = false;
                given_.emplace_back();
                for (CellPtr cell : seeds_)
                    reach(cell, given_.back());
                seeds_.clear();
                run<&Collector::mark>();
                if (failed_)
                    return false;
                markTables();
                again_ = true;
                helpers_ = 0;
            } while (!seeds_.empty());
            helpers_ = helpers;
        } catch (...) {
            return false;
        }
        return !failed_;
    }

    /// The general cells that are dead stay in `general_`, held until they have been emptied, and let go of what they refer to.
    void emptyGeneral() noexcept
    {
        std::size_t kept = 0;
        for (CellPtr cell : general_) {
            CellHeader* h = headerOf(cell);
            if (!dead(cell)) {
                h->flags &= std::uint8_t(~cellflags::kYoung);
                continue;
            }
            ++h->rc;
            general_[kept++] = cell;
        }
        general_.resize(kept);
        detail::GcList kids;
        for (CellPtr cell : general_) {
            kids.clear();
            try {
                children(cell, kids);
            } catch (...) {
                continue;  // it stays as it is: a leak and not a crash
            }
            for (detail::GCObject* kid : kids)
                if (kid)
                    pinSimple(kid);
            clearReferences(vm, cell);
        }
    }

    /// A dead simple cell is freed by `letGo`, and not by the last of the releases before it: its count does not reach zero.
    void pinSimple(CellPtr cell) noexcept
    {
        if (const std::uint64_t* mark = markOf(cell); mark && isDead(*mark) && !(*mark & kGeneral))
            headerOf(cell)->rc |= kImmortalCount;
    }

    /// A weak table that lives lets go of the entries of keys that do not.
    void dropEntries() noexcept
    {
        for (JSObject* t : tables_) {
            Vec<JSValue> held;
            try {
                t->rare()->ext->values(held);
            } catch (...) {
                continue;  // its entries wait for the next collection
            }
            for (JSValue v : held)
                if (v.isCell())
                    pinSimple(v.asCell());
            t->rare()->ext->dropEntries(
                [](void* collector, JSValue key) { return key.isCell() && static_cast<Collector*>(collector)->dead(key.asCell()); }, this);
        }
    }

    /// The last count of `c`, which is no dead simple cell, is gone.
    static void lastCount(Worker& w, CellPtr c) noexcept
    {
        try {
            // A string with its characters in its cell, in no table, or a BigInt: nothing but its memory.
            const bool plain =
                mem::LocalHeap::kCanPopInline && !isVmCell(c) && !c->pinned && c->cellBytes && c->cellBytes <= mem::LocalHeap::kMaxSmall &&
                (c->kind == detail::CellKind::BigInt ||
                 (c->kind == detail::CellKind::String && !static_cast<const StringCell*>(c)->interned &&
                  !(static_cast<const StringCell*>(c)->bits & StringCell::kOutOfLine)));
            if (!plain) {
                w.zero.push_back(c);
                return;
            }
            const std::uint32_t charged = c->gcBytes;
            const bool string = c->kind == detail::CellKind::String;
            w.add(c, c->cellBytes);
            w.leafBytes += charged;
            ++(string ? w.strings : w.others);
        } catch (...) {
            // Out of memory while freeing: it stays, as a leak and not a crash.
        }
    }

    /// A dead simple cell lets go of what outlives it (what is dead with it does not have to be told), of its buffers and of its
    /// memory.
    void letGo(bool first) noexcept
    {
        Worker w;
        auto give = [&](void* p, std::size_t bytes) {
            PoolAlloc<std::uint8_t>().deallocate(static_cast<std::uint8_t*>(p), bytes);
            w.freed.bytes += bytes;
        };
        eachPart([&](Part& part) {
            for (std::uint32_t i = 0; i < part.slotCount; ++i) {
                const std::uint64_t mark = marks_[part.at + i];
                if (!(mark & kInSet) || (mark & kGeneral))
                    continue;
                const CellPtr cell = part.cell(i);
                if (mark & kReached) {
                    if (mark & kNew)
                        headerOf(cell)->flags &= std::uint8_t(~cellflags::kYoung);
                    continue;
                }
                const std::size_t bytes = cellBytesOf(cell);
                w.freed.bytes += bytes;
                ++w.freed.cells;
                forEachHeld(vm, cell, [&](CellPtr c) {
                    if (const std::uint64_t* held = markOf(c); held && isDead(*held) && !(*held & kGeneral))
                        return;
                    if (__atomic_sub_fetch(&detail::cellCount(c), 1u, __ATOMIC_RELAXED) == 0)
                        lastCount(w, c);
                });
                if (kindOf(cell) == Kind::Object) {
                    auto* o = reinterpret_cast<JSObject*>(cell);
                    if (o->slots)
                        give(o->slotsHeader(), sizeof(SlotsHeader) + 8u * o->slotsHeader()->capacity);
                    if (o->cls() == ObjClass::Array) {
                        if (auto* a = static_cast<JSArray*>(o); a->ownsElems()) {
                            const JSArray::StoreBlock b = a->storeBlock();
                            give(b.at, b.bytes);
                        }
                    } else if (o->cls() == ObjClass::Function) {
                        letGoOfCode(w, static_cast<JSFunction*>(o));
                        if (auto* f = static_cast<JSFunction*>(o); JSFunction::outOfLine(f->nUpvals))
                            give(f->upvals(), 8u * f->nUpvals);
                    }
                }
                if constexpr (mem::LocalHeap::kCanPopInline) {
                    part.dead.add(cell, bytes);
                } else {
                    std::lock_guard<std::mutex> lock(mutex_);
                    vm.heap.deallocate(cell, bytes);
                }
            }
        });
        if (!first)
            payload_cache::flushThisThread();
        try {
            addTo(done_.zero, w.zero);
            addTo(done_.codes, w.codes);
            addTo(done_.chains, w.chains);
        } catch (...) {
        }
        std::lock_guard<std::mutex> lock(mutex_);
        done_.freed.bytes += w.freed.bytes;
        done_.freed.cells += w.freed.cells;
        done_.leafBytes += w.leafBytes;
        done_.strings += w.strings;
        done_.others += w.others;
    }

    static void letGoOfCode(Worker& w, JSFunction* f) noexcept
    {
        CodeBlock* code = f->code;
        if (!code)
            return;
        if (__atomic_load_n(&code->only, __ATOMIC_RELAXED) == f)
            __atomic_store_n(&code->only, static_cast<JSFunction*>(nullptr), __ATOMIC_RELAXED);
        if (__atomic_sub_fetch(&code->refs, 1u, __ATOMIC_RELAXED) == 0) {
            code->refs = 1;
            try {
                w.codes.push_back(code);
            } catch (...) {
            }
        }
    }

    /// What the workers freed goes back to the heaps.
    void giveBack() noexcept
    {
        for (const Part& part : parts_)
            part.dead.giveTo(vm.heap);
        for (const Chain& chain : done_.chains)
            chain.giveTo(vm.ctx.heap);
        vm.countFreed(done_.freed);
        vm.ctx.heapBytes -= std::min<std::uint64_t>(vm.ctx.heapBytes, done_.leafBytes);
        vm.ctx.liveStrings -= done_.strings;
        vm.ctx.liveObjects -= done_.others;
    }
};

void VM::collectCycles(bool minor) noexcept
{
    lastCollectMinor_ = minor;
    if (destroying_ || tearingDown)
        return;
    // A cell left to free has no count: it is no garbage of a cycle, and goes first.
    if (!deferredFree_.empty()) {
        ++immediate_;
        freeDeferred(0);
        --immediate_;
    }
    Collector c(*this, minor);
    if (!c.find())
        return;
    // What the general cells held last is freed after the workers are done: they still look at all that was alive.
    destroying_ = true;
    c.emptyGeneral();
    c.dropEntries();
    destroying_ = false;
    c.run<&Collector::letGo>();
    c.giveBack();
    if (!pending_.empty()) {
        const CellPtr first = pending_.back();
        pending_.pop_back();
        destroy(first);  // (and the rest of them with it)
    }
    const std::size_t garbage = c.general_.size() + c.done_.freed.cells;
    ctx.gcFreed += garbage;
    if (minor)
        SCRIPT_VM_CENSUS(CycleMinor);
    else
        SCRIPT_VM_CENSUS(CycleFull);
    SCRIPT_VM_CENSUS_ADD(CycleCells, c.set_);
    SCRIPT_VM_CENSUS_ADD(CycleGarbage, garbage);
    for (CellPtr cell : c.done_.zero)
        detail::destroyUnreferenced(cell);
    for (CodeBlock* code : c.done_.codes)
        releaseCode(code);
    // A dead prototype lets go of its root's count; its shapes are freed once what had them is gone.
    Vec<Shape*> deadRoots;
    for (CellPtr cell : c.general_) {
        if (kindOf(cell) != Kind::Object || !(headerOf(cell)->flags & cellflags::kIsProto))
            continue;
        auto* o = reinterpret_cast<JSObject*>(cell);
        invalidateChain(o);
        Rare* r = o->rare();
        if (r && r->childRoot && r->childRoot->proto == o) {
            for (Shape* s = r->childRoot; s; s = s->nextAux) {
                s->proto = nullptr;
                detail::decRef(cell);
                try {
                    deadRoots.push_back(s);
                } catch (...) {
                }
            }
            r->childRoot = nullptr;
        }
    }
    for (CellPtr cell : c.general_)
        detail::decRef(cell);
    for (Shape* root : deadRoots)
        retireShapeTree(root);
    // Re-arm the budget of cells from what is alive now, whoever asked for the collection. One that found little to free
    // is a heap growing with what it keeps: the next look waits until there are four times as many cells. A small heap
    // waits for a fixed number more (`Options::gcThreshold`): each look walks the whole heap, and one that makes cycles
    // fast (a tree with parent links) would pay that walk every few thousand cells.
    if (!minor)
        cellsAfterFull_ = liveCells;
    std::uint64_t room = std::max<std::uint64_t>({2 * kMinCellBudget, ctx.gcCellRoom(), cellsAfterFull_});
    if (garbage * 8 < c.set_)
        room = std::max<std::uint64_t>(room, liveCells * 3);
    cellBudget_ = liveCells + room;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
