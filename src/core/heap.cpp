// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The heap: the cell pool, reference counting, cycle collection, the string
// table, and the engine runtimes the context creates on demand.
#include <cassert>
#include "base/utf16.hpp"
#include "base/utf8.hpp"
#include "script/internal/context.hpp"
#include "sys/proc.hpp"

#include <algorithm>
#include <atomic>
#include <ctime>

#if SCRIPT_ENGINE_TYPED
#include "script/internal/typed/runtime.hpp"
#endif
#if SCRIPT_VM
#include "script/internal/ecmascript/tree_memory.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/vm.hpp"
#endif

namespace script {

// ---------------------------------------------------------- refcounting ---

namespace detail {

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(GCObject, rc) == kCellCountOffset, "value.hpp counts at this offset");
#pragma GCC diagnostic pop

GCObject::~GCObject() = default;

void GCObject::chargeGrowth(std::size_t bytes) noexcept
{
    if (!rt || bytes == 0)
        return;
    gcBytes += std::uint32_t(bytes);
    rt->charge(bytes);
}

void GCObject::reserveGrowth(std::size_t bytes)
{
    if (rt && bytes)
        rt->reserve(bytes);
}

/// Freeing one cell releases its children, which may free them too. Doing that
/// recursively overflows the stack on a long list or a deep tree, so only the
/// outermost call actually destroys: nested releases park their cell on a
/// worklist threaded through `pendingNext` and the outer loop drains it.
void destroyUnreferenced(GCObject* cell) noexcept
{
#if SCRIPT_VM
    // A cell of the vm core, whose collector finds it.
    if (BASE_UNLIKELY(internal::vm::isVmCell(cell)))
        return;
#endif
    internal::ContextImpl* rt;
    if (internal::isStringCell(cell)) {
        const internal::StringCell* const text = internal::asStringCell(cell);
        if (text->traced())
            return;
        rt = internal::ContextImpl::of(text);
        if (rt->tearingDown)
            return;  // the teardown loop owns every remaining cell
        // A string with its characters in its cell, in no table: nothing to let go of and no destructor that does anything.
        // What programs make by the million (a key, a joined label) goes back to the heap here.
        if (!text->interned && !(text->bits & internal::StringCell::kOutOfLine)) {
            const std::uint32_t bytes = text->cellBytes;
            rt->unlink(cell);
            rt->freeCellMemory(cell, bytes, true);
            return;
        }
    } else {
        // A pinned cell stays until its context ends, which frees it with everything else. Not every holder of one keeps a
        // count of it -- native code writes it into the objects it makes without one -- so its count says nothing.
        if (cell->pinned) {
            cellCount(cell) = 1;
            return;
        }
        if (cell->traced)
            return;
        rt = cell->rt;
        if (!rt) {
            cell->~GCObject();
            ::operator delete(cell);
            return;
        }
        if (rt->tearingDown)
            return;  // the teardown loop owns every remaining cell
        // A BigInt holds its limbs in its cell, and nothing else.
        if (cell->kind == CellKind::BigInt) {
            rt->unlink(cell);
            rt->heap().deallocate(cell, cell->cellBytes);
            return;
        }
    }
    if (rt->destroying) {
        rt->unlink(cell);
        rt->park(cell);
        return;
    }

    rt->destroying = true;
    rt->unlink(cell);
    rt->destroyCell(cell);
    while (rt->pendingFree) {
        GCObject* next = rt->pendingFree;
        rt->pendingFree = internal::ContextImpl::nextPending(next);
        if (!internal::isStringCell(next))
            next->rt = nullptr;
        rt->destroyCell(next);
    }
    rt->destroying = false;
}

void noteHeld(GCObject* cell) noexcept
{
    internal::ContextImpl* rt;
#if SCRIPT_VM
    if (internal::vm::isVmCell(cell)) {
        internal::vm::CellHeader* h = internal::vm::headerOf(cell);
        if (h->gc & internal::vm::kHeldGc)
            return;
        h->gc |= internal::vm::kHeldGc;
        rt = static_cast<internal::ContextImpl*>(internal::TraceHeap::contextOf(cell));
    } else
#endif
    if (internal::isStringCell(cell)) {
        internal::StringCell* const text = internal::asStringCell(cell);
        if (!text->traced() || text->listed())
            return;
        text->setFlag(internal::StringCell::kListed);
        rt = internal::ContextImpl::of(text);
    } else {
        // (Volatile: a byte is read, not the eight that have it. Those would wait for the ones written into them just now.)
        const volatile GCObject& c = *cell;
        if (!c.traced || c.listed)
            return;
        cell->listed = 1;
        rt = cell->rt;
    }
    if (rt->held.size() >= rt->heldRoom_)
        rt->dropHeld();
    rt->held.push_back(cell);
}

}  // namespace detail

namespace internal {

/// Most counts are taken for the length of a call. Their cells are still in the caches when this comes every few hundred,
/// and in none when a collection does it for all.
void ContextImpl::dropHeld() noexcept
{
    std::size_t kept = 0;
    for (GCObject* c : held) {
        if (detail::cellCount(c)) {
            held[kept++] = c;
            continue;
        }
#if SCRIPT_VM
        if (vm::isVmCell(c)) {
            vm::headerOf(c)->gc &= std::uint8_t(~vm::kHeldGc);
            continue;
        }
#endif
        setCellListed(c, false);
    }
    held.resize(kept);
    heldRoom_ = std::max<std::size_t>(512, kept * 2);
}

// --------------------------------------------------------- shared cells ---

StringCell::~StringCell()
{
    if (traced())
        return;  // (its context sees to what it owns, and the collector to what it refers to)
    if (interned)
        ContextImpl::of(this)->stringTable.erase(this);
    if (bits & kRope) {
        // Onto the context's worklist when they die too, so a long chain of halves frees without recursing.
        detail::decRef(halves()[0]);
        detail::decRef(halves()[1]);
    }
    if (bits & kSlice)
        detail::decRef(halves()[1]);
}

void StringCell::clearReferences() noexcept
{
    if (traced())
        return;
    if (bits & kSlice) {
        StringCell* of = halves()[1];
        halves()[1] = nullptr;
        detail::decRef(of);
        return;
    }
    if (!(bits & kRope))
        return;
    StringCell* head = halves()[0];
    StringCell* tail = halves()[1];
    halves()[0] = halves()[1] = nullptr;
    detail::decRef(head);
    detail::decRef(tail);
}


namespace {

/// The pieces of a rope still to visit: 64 in place, more in a pool `Vec` (a rope can be as deep as it is long).
class RopeStack
{
public:
    bool empty() const noexcept { return n_ == 0; }
    void push(const StringCell* s)
    {
        if (n_ < kInline)
            inline_[n_] = s;
        else
            more_.push_back(s);
        ++n_;
    }
    const StringCell* pop() noexcept
    {
        --n_;
        if (n_ < kInline)
            return inline_[n_];
        const StringCell* s = more_.back();
        more_.pop_back();
        return s;
    }

private:
    static constexpr std::size_t kInline = 64;
    const StringCell* inline_[kInline];
    std::size_t n_ = 0;
    Vec<const StringCell*> more_;
};

}  // namespace

/// A buffer for the characters of this string, whose context accounts for it when the string is traced.
void* StringCell::allocateText(std::size_t bytes)
{
    if (!traced())
        return bytes <= payload_cache::kMaxBytes ? payload_cache::take(bytes) : payload_cache::takeLarge(bytes);
    ContextImpl* const rt = ContextImpl::of(this);
    const bool addOwner = bytes > TraceHeap::kMaxSmall && !(textBytes() > TraceHeap::kMaxSmall) && !external();
    void* const p = rt->allocateText(bytes);
    if (addOwner)
        rt->owners.push_back(asCell(this));
    else if (bytes <= TraceHeap::kMaxSmall)
        rt->writeBarrier(asCell(this));
    return p;
}

void StringCell::releaseExternal(ContextImpl& context) noexcept
{
    ExternalText* const of = external();
    if (!of)
        return;
    if (readsHost())
        bits &= std::uint8_t(~(kLatin1 | kFlattened));  // (the cell no longer names them)
    halves()[1] = nullptr;
    context.heapBytes -= std::min<std::uint64_t>(context.heapBytes, of->charged);
    if (of->release)
        of->release(of->data, of->owner);
    PoolAlloc<ExternalText>().deallocate(of, 1);
}

StringView StringCell::outOfLine() noexcept
{
    if ((bits & (kLatin1 | kSlice)) == (kLatin1 | kSlice)) {
        // A part of a string kept as bytes: its own units now, and the whole is let go.
        const std::uint8_t* const narrow = latin1();
        auto* chars = static_cast<Char*>(allocateText(std::size_t(length) * sizeof(Char)));
        for (std::size_t i = 0; i < length; ++i)
            chars[i] = narrow[i];
        StringCell* const of = halves()[1];
        halves()[1] = nullptr;
        const std::size_t was = traced() ? 0 : heapSize();
        buffer() = chars;
        bits = std::uint8_t((bits & ~(kLatin1 | kSlice)) | kFlattened);
        if (!traced()) {
            ContextImpl::of(this)->heapBytes += heapSize() - was;
            detail::decRef(of);
        }
        return StringView(chars, length);
    }
    if (bits & kLatin1) {
        // Widened once into a buffer of units, as a rope is joined once; the bytes go back to the pool.
        auto* narrow = reinterpret_cast<std::uint8_t*>(buffer());
        const std::size_t bytes = std::size_t(length) * sizeof(Char);
        auto* chars = static_cast<Char*>(allocateText(bytes));
        for (std::size_t i = 0; i < length; ++i)
            chars[i] = narrow[i];
        // (Bytes slices may read stay: ours parked, the host's on their record.)
        const bool hosts = external() != nullptr, sliced = bits & kAppendable;
        ContextImpl* const rt = ContextImpl::of(this);
        const std::size_t was = traced() ? 0 : heapSize();
        if (hosts) {
        } else if (sliced)
            halves()[1] = reinterpret_cast<StringCell*>(narrow);  // (`parkedBytes`)
        else if (traced())
            rt->freeText(narrow, length);
        else if (length <= payload_cache::kMaxBytes)
            payload_cache::give(narrow, length);
        else
            payload_cache::giveLarge(narrow, length);
        buffer() = chars;
        bits = std::uint8_t((bits & ~kLatin1) | kFlattened);
        if (hosts && !sliced)
            releaseExternal(*rt);
        if (!traced())
            rt->heapBytes += heapSize() - was;
        return StringView(chars, length);
    }
    if (bits & kRope) {
        // From the payload pool, not the cell heap, whose slots are all taken for cells.
        const std::size_t bytes = std::size_t(length) * sizeof(Char);
        auto* chars = static_cast<Char*>(allocateText(bytes));
        // A piece's units go to `to`; one kept as bytes stays so.
        const auto put = [](Char* to, const StringCell* from) {
            if (const std::uint8_t* narrow = from->latin1()) {
                for (std::size_t i = 0; i < from->length; ++i)
                    to[i] = narrow[i];
            } else if (from->length) {
                std::memcpy(to, from->text().data(), from->length * sizeof(Char));
            }
        };
        // From the end, right to left: a rope built by appending (as deep as it is long, on its left) needs no stack; only
        // a left half whose right half is a rope waits on one.
        RopeStack pending;
        std::size_t at = length;
        const StringCell* piece = this;
        for (;;) {
            if (piece->bits & kRope) {
                auto* const* parts = reinterpret_cast<StringCell* const*>(piece + 1);
                std::uint32_t last = piece->parts() - 1;
                if (last == 1 && parts[0] == parts[1] && (parts[0]->bits & kRope)) {
                    // Twice the same rope (a text made by doubling): written once, then copied, for which a null waits.
                    pending.push(piece);
                    pending.push(nullptr);
                    piece = parts[1];
                    continue;
                }
                for (; last && !(parts[last]->bits & kRope); --last) {
                    at -= parts[last]->length;
                    put(chars + at, parts[last]);
                }
                for (std::uint32_t i = 0; i < last; ++i)
                    pending.push(parts[i]);
                piece = parts[last];
                continue;
            }
            at -= piece->length;
            put(chars + at, piece);
            for (piece = nullptr; !piece && !pending.empty();) {
                piece = pending.pop();
                if (!piece) {
                    const std::size_t half = pending.pop()->length / 2;
                    at -= half;
                    std::memcpy(chars + at, chars + at + half, half * sizeof(Char));
                }
            }
            if (!piece)
                break;
        }
        StringCell* head = halves()[0];
        StringCell* tail = halves()[1];
#if SCRIPT_VM
        if ((cellBytes - sizeof(*this)) % sizeof(void*)) {
            std::uint32_t site;
            std::memcpy(&site, static_cast<const void*>(halves() + parts()), sizeof site);
            ContextImpl::of(this)->vmIfAny()->noteSite(site, vm::elemprof::kRead);
        }
#endif
        const std::size_t was = traced() ? 0 : heapSize();
        buffer() = chars;
        halves()[1] = nullptr;
        bits = std::uint8_t((bits & ~(kRope | kAppendable)) | kFlattened);
        if (traced())
            return StringView(chars, length);
        ContextImpl::of(this)->heapBytes += heapSize() - was;
        detail::decRef(head);
        detail::decRef(tail);
    }
    return StringView(buffer(), length);
}

bool StringCell::eachPiece(bool (*piece)(void* context, const Char* units, const std::uint8_t* bytes, std::size_t count), void* context) const
{
    // Left to right with a stack of what is still to come, as a rope is joined.
    RopeStack pending;
    pending.push(this);
    while (!pending.empty()) {
        const StringCell* s = pending.pop();
        if (s->bits & kRope) {
            auto* const* parts = reinterpret_cast<StringCell* const*>(s + 1);
            for (std::uint32_t i = s->parts(); i-- > 0;)
                pending.push(parts[i]);
            continue;
        }
        if (!s->length)
            continue;
        const std::uint8_t* bytes = s->latin1();
        if (!piece(context, bytes ? nullptr : s->text().data(), bytes, s->length))
            return false;
    }
    return true;
}

static_assert(sizeof(std::uintptr_t) == 8, "the string table keeps hash bits above 48-bit addresses");

bool StringTable::bigIndexName(const StringCell* cell) noexcept
{
    if (cell->length < 5 || cell->length > 10)
        return false;
    const StringView text = const_cast<StringCell*>(cell)->text();
    if (text[0] < u'1' || text[0] > u'9')
        return false;
    for (const Char c : text)
        if (c < u'0' || c > u'9')
            return false;
    return true;
}

StringCell* StringTable::find(StringView text, std::size_t hash) const noexcept
{
    if (slots_.empty())
        return nullptr;
    const std::size_t mask = slots_.size() - 1;
    const std::uintptr_t tag = tagOf(hash);
    for (std::size_t i = hash & mask;; i = (i + 1) & mask) {
        const std::uintptr_t slot = slots_[i];
        if (!slot)
            return nullptr;
        if ((slot & ~kAddress) != tag)
            continue;
        // Same hash and length: the units compared as bytes (the traits' compare goes one unit at a time).
        StringCell* cell = cellOf(slot);
        if (cell->hash_ == hash && cell->length == text.size() &&
            (text.empty() || std::memcmp(cell->text().data(), text.data(), text.size() * sizeof(Char)) == 0))
            return cell;
    }
}

template <class Dead>
void StringTable::rebuild(std::size_t liveCells, Dead dead)
{
    Vec<std::uintptr_t> next(tableSizeFor(liveCells * 2, 64), 0);
    const std::size_t mask = next.size() - 1;
    std::size_t count = 0;
    for (const std::uintptr_t slot : slots_) {
        if (!slot || dead(cellOf(slot)))
            continue;
        std::size_t i = cellOf(slot)->hash_ & mask;
        while (next[i])
            i = (i + 1) & mask;
        next[i] = slot;
        ++count;
    }
    slots_.swap(next);
    count_ = count;
}

void StringTable::insert(StringCell* cell)
{
    if ((count_ + 1) * 2 > slots_.size())
        rebuild((count_ + 1) * 2, [](StringCell*) { return false; });
    const std::size_t mask = slots_.size() - 1;
    std::size_t i = cell->hash_ & mask;
    while (slots_[i])
        i = (i + 1) & mask;
    assert((reinterpret_cast<std::uintptr_t>(cell) >> kTagShift) == 0);
    slots_[i] = slotFor(cell);
    ++count_;
    bigIndexNames_ += bigIndexName(cell);
}

// Backward-shift deletion: no tombstones, so a table used as a name churn stays as
// short to probe as a fresh one.
void StringTable::erase(StringCell* cell) noexcept
{
    if (slots_.empty())
        return;
    const std::size_t mask = slots_.size() - 1;
    const std::uintptr_t mine = slotFor(cell);
    std::size_t i = cell->hash_ & mask;
    while (slots_[i] != mine) {
        if (!slots_[i])
            return;
        i = (i + 1) & mask;
    }
    for (std::size_t j = (i + 1) & mask; slots_[j]; j = (j + 1) & mask) {
        const std::size_t home = cellOf(slots_[j])->hash_ & mask;
        if (((j - home) & mask) >= ((j - i) & mask)) {
            slots_[i] = slots_[j];
            i = j;
        }
    }
    slots_[i] = 0;
    --count_;
    bigIndexNames_ -= bigIndexName(cell);
}

void Box::children(GcList& out) const
{
    if (GCObject* p = detail::Access::ptr(value))
        out.push_back(p);
}

// -------------------------------------------------------------- context ---

namespace {

/// Live cells before a collection is worth having: reference counting has freed everything but cycles by then, and a
/// collection walks every live cell whether it finds anything or not.
constexpr std::uint64_t kMinCellBudget = 1u << 17;
/// A budget at least this big was armed by a burst: the heap falling to a sixteenth of it trims the pools (`shrinkAfterBurst`).
constexpr std::uint64_t kBurstBytes = 4u << 20;
constexpr std::uint64_t kCollectShare = 32;
/// `Cycles::Manual`: the host collects. The engine does it only once the heap has grown by this many budgets.
constexpr std::uint64_t kManualShare = 4;
/// Collections that take more than one part in this of the time are dear: the heap may grow further between them (`paceBudget`).
constexpr std::uint64_t kDearShare = 20;
/// Collections before a larger budget that brought nothing is tried again.
constexpr unsigned kPaceRest = 32;
/// A budget that is large enough while collections do not take twice the share that is dear.
constexpr std::uint64_t kLargeBudget = 32u << 20;
/// At most this far for all the contexts of the process together, but `kLeastMostBudget` for each.
constexpr std::uint64_t kMostBudget = 64u << 20;
constexpr std::uint64_t kLeastMostBudget = 16u << 20;
/// The contexts with a traced heap.
std::atomic<std::uint32_t> g_tracedContexts{0};
/// With this budget and more the heap may double, whatever is in it (`armBudgets`).
constexpr std::uint64_t kWholeBudget = 16u << 20;
constexpr std::uint64_t kTimeCheckBytes = 1u << 20;  ///< made between two looks at the time
/// How much is made between two looks at whether the heap has fallen that far.
constexpr std::uint64_t kBurstCheckBytes = 1u << 20;

/// The time this process has computed. What a collection costs is told by it: the clock on the wall counts what other
/// processes ran in between as well.
std::uint64_t computedNs() noexcept { return std::uint64_t(std::clock()) * (1000000000u / CLOCKS_PER_SEC); }

}  // namespace

ContextImpl::ContextImpl(Context& ownerContext, const Context::Options& opts)
    : owner(&ownerContext), options(opts)
{
    nextGcBytes = std::max<std::uint64_t>(effectiveGcThreshold(), 1u << 20);
    if (options.cycles == Context::Options::Cycles::Manual)
        nextGcBytes *= kManualShare;
    nextGcCells = kMinCellBudget;
}

ContextImpl::~ContextImpl()
{
    prepareStack = nullptr;  // (it can hold values of the program)
    tearingDown = true;
    if (tracedHeap)
        g_tracedContexts.fetch_sub(1, std::memory_order_relaxed);
    for (std::size_t i = 0; i < runtimeCount_; ++i)
        runtimes_[i]->releaseRoots();
    sweepTraced();

    // Everything still linked is either garbage in a cycle or held by a Value
    // the embedder forgot. Pin it all first: cutting one cell's edges can free
    // another, and that would invalidate the list we are walking.
    GcList all;
    allCells(all);
    for (GCObject* cell : all)
        ++cell->rc;
    for (GCObject* cell : all)
        if (isStringCell(cell))
            asStringCell(cell)->clearReferences();
        else
            cell->clearReferences();
    pendingFree = nullptr;
    largeCells.clear();
    for (GCObject* cell : all)
        destroyCell(cell);
    stringTable.clear();
    for (GCObject* cell : largeTraced_)
        freeTracedLarge(cell);

    typed_.reset();
    vm_.reset();
}

/// Let go of what `count` values refer to, as a dying cell does: nothing is destroyed from here, so a long chain of them
/// takes no stack.
// A value may name a cell of the vm core, which has the header of a `GCObject` but no vtable: the dynamic-type check stands aside.
#if defined(__clang__) || defined(__GNUC__)
__attribute__((no_sanitize("vptr")))
#endif
void ContextImpl::releaseAll(const Value* values, std::size_t count) noexcept
{
    // A dying tree is far from the cache: ask for every child before the first one is needed.
    for (std::size_t i = 0; i < count; ++i)
        if (GCObject* child = detail::Access::ptr(values[i]))
            __builtin_prefetch(child, 1);
    const bool inTeardown = tearingDown;
    for (std::size_t i = 0; i < count; ++i) {
        GCObject* child = detail::Access::ptr(values[i]);
        if (!child || --child->rc != 0 || inTeardown)
            continue;
#if SCRIPT_VM
        if (vm::isVmCell(child) || isTracedCell(child))
            continue;
#endif
        if (!destroying || (!isStringCell(child) && !child->rt)) {
            detail::destroyUnreferenced(child);
            continue;
        }
        unlink(child);
        park(child);
    }
}

void ContextImpl::destroyCell(GCObject* cell) noexcept
{
    const std::uint32_t bytes = cellBytesOf(cell);
    const bool string = isStringCell(cell);
    // The kinds a program makes by the million get out of the virtual call.
    switch (cellKind(cell)) {
#if SCRIPT_ENGINE_TYPED
        case CellKind::Instance: {
            // By hand, not through `~Value` and `decRef`, because a dying tree spends its time here.
            auto* instance = static_cast<typed::CSInstance*>(cell);
            releaseAll(instance->slots(), instance->count);
            break;
        }
        case CellKind::Array: {
            // An array of numbers holds nothing to release, and `~GCObject` does nothing.
            auto* array = static_cast<typed::CSArray*>(cell);
            if (array->store == typed::ElemStore::Ref)
                array->typed::CSArray::~CSArray();
            break;
        }
#endif
        case CellKind::String: {
            auto* text = asStringCell(cell);
            text->releaseExternal(*this);
            if (std::uint8_t* parked = text->takeParked()) {
                if (text->length <= payload_cache::kMaxBytes)
                    payload_cache::give(parked, text->length);
                else
                    payload_cache::giveLarge(parked, text->length);
            }
            if (Char* chars = text->takeBuffer()) {
                const std::size_t bufferBytes = std::size_t(text->length) * sizeof(Char);
                if (bufferBytes <= payload_cache::kMaxBytes)
                    payload_cache::give(chars, bufferBytes);
                else
                    payload_cache::giveLarge(chars, bufferBytes);
            }
            if (std::uint8_t* latin1 = text->takeLatin1()) {
                if (text->length <= payload_cache::kMaxBytes)
                    payload_cache::give(latin1, text->length);
                else
                    payload_cache::giveLarge(latin1, text->length);
            }
            text->~StringCell();
            break;
        }
        default: cell->~GCObject(); break;
    }
    if (bytes)
        freeCellMemory(cell, bytes, string);
    else
        ::operator delete(cell);
}

void ContextImpl::link(GCObject* cell) noexcept
{
    if (isStringCell(cell)) {
        const StringCell* const text = asStringCell(cell);
        const std::size_t bytes = text->heapSize();
        heapBytes += bytes;
        totalAllocated += bytes;
        if (text->cellBytes > mem::LocalHeap::kMaxSmall)
            noteLarge(cell);
        ++liveStrings;
        return;
    }
    cell->rt = this;
    cell->gcBytes = std::uint32_t(cell->heapSize());
    heapBytes += cell->gcBytes;
    totalAllocated += cell->gcBytes;
    if (cell->cellBytes > mem::LocalHeap::kMaxSmall)
        noteLarge(cell);
    ++liveObjects;
}

void ContextImpl::unlink(GCObject* cell) noexcept
{
    if (cellBytesOf(cell) > mem::LocalHeap::kMaxSmall)
        forgetLarge(cell);
    if (isStringCell(cell)) {
        heapBytes -= std::min<std::uint64_t>(heapBytes, asStringCell(cell)->heapSize());
        --liveStrings;
        return;
    }
    heapBytes -= std::min<std::uint64_t>(heapBytes, cell->gcBytes);
    --liveObjects;
    cell->rt = nullptr;
}

void ContextImpl::noteLarge(GCObject* cell)
{
    if (isTracedCell(cell)) {
        largeTraced_.push_back(cell);
        return;
    }
    largeIndex(cell) = std::int32_t(largeCells.size());
    largeCells.push_back(cell);
}

void ContextImpl::forgetLarge(GCObject* cell) noexcept
{
    GCObject* last = largeCells.back();
    largeCells[std::size_t(largeIndex(cell))] = last;
    largeIndex(last) = largeIndex(cell);
    largeCells.pop_back();
}

void ContextImpl::allCells(GcList& out) const
{
    out.reserve(liveObjects + liveStrings);
    if (heap_)
        heap_->forEachSlot(
            [](void* list, void* slot) {
                auto* cell = static_cast<GCObject*>(slot);
                static_cast<GcList*>(list)->push_back(cell);
            },
            &out);
    out.insert(out.end(), largeCells.begin(), largeCells.end());
}

void ContextImpl::charge(std::size_t bytes) noexcept
{
    heapBytes += bytes;
    totalAllocated += bytes;
    nextGcBytes += std::min<std::uint64_t>(bytes, std::exchange(collectedFor_, 0));
    // A collection is asked for where a cell is made, and a few cells can own a lot: the next one asks.
    if (traced && (heapBytes >= nextGcBytes || (nurseryBudget_ && totalAllocated - madeAtNursery_ >= nurseryBudget_))) {
        const std::size_t cut = traced->cutRuns();
        heapBytes -= cut;
        tracedBytes_ -= cut;
    }
}

void ContextImpl::recharge(GCObject* cell) noexcept
{
    const std::size_t now = cell->heapSize();
    if (now <= cell->gcBytes)
        return;
    charge(now - cell->gcBytes);
    cell->gcBytes = std::uint32_t(now);
}

void ContextImpl::reserveSlow(std::size_t bytes)
{
    if (traced) {
        // (Of a large buffer the new pages alone cost more than a walk of few cells: then garbage of some size goes in any case.)
        const bool cheap = bytes >= payload_cache::kUnmapFirst && tracedBytes_ <= bytes / 16 && totalAllocated - madeAtCollect_ >= payload_cache::kUnmapFirst;
        if (bytes >= kCollectFirst && (cheap || heapBytes + bytes >= nextGcBytes) && !tearingDown && !noCollect) {
            collectCycles(false, true);
            collectedFor_ = bytes;
        }
        if (!options.memoryLimit || (bytes <= options.memoryLimit && usedBytes() + bytes <= options.memoryLimit))
            return;
        // Garbage may be what stands in the way.
        if (bytes <= options.memoryLimit && !tearingDown)
            collectCycles(false, true);
        if (bytes > options.memoryLimit || usedBytes() + bytes > options.memoryLimit)
            throw Error(ErrorCode::OutOfMemory, "the context exceeded its memory limit");
        return;
    }
    if (!options.memoryLimit || (bytes <= options.memoryLimit && heapBytes + bytes <= options.memoryLimit))
        return;
    // Garbage in unreachable cycles may be what stands in the way (unless the host collects them itself).
    if (!tearingDown && !destroying && bytes <= options.memoryLimit && options.cycles == Context::Options::Cycles::Auto)
        collectCycles();
    if (bytes > options.memoryLimit || heapBytes + bytes > options.memoryLimit)
        throw Error(ErrorCode::OutOfMemory, "the context exceeded its memory limit");
}

void ContextImpl::collectIfDue()
{
    if (tearingDown || destroying)
        return;
    if (traced) {
        collectTracedIfDue();
        return;
    }
    const std::uint64_t cells = liveObjects + liveStrings;
    const bool overBudget = options.memoryLimit && heapBytes > options.memoryLimit;
    if (!overBudget && heapBytes < nextGcBytes && cells < nextGcCells) {
        if (totalAllocated >= burstCheckAt_)
            shrinkAfterBurst();
        return;
    }

    // Mostly the cells made since the last time: cycles of a closure and its own cell die young. All of it when the heap
    // has doubled since it last was looked at whole (and grown by four times what a collection waits for: a walk of all
    // costs as much as what is alive, however little is found), or is over its limit. A host that collects itself: nothing here.
    if (options.cycles == Context::Options::Cycles::Auto) {
        const bool full = overBudget ||
                          heapBytes > std::max<std::uint64_t>({bytesAfterFull * 2, 4u << 20, bytesAfterFull + options.gcThreshold * 4});
        collectCycles(!full, true);
    } else {
        armBudgets();
    }
    if (options.memoryLimit && heapBytes > options.memoryLimit)
        throw Error(ErrorCode::OutOfMemory, "the context exceeded its memory limit");
}

/// A program that makes a lot and keeps little spends its time collecting a small heap again and again: twice the budget
/// halves that. Where they still take a tenth of the time, a large budget doubles once more. It goes back once collections are
/// rare or cheap, and when the program made much less in the same time with it: what it makes then no longer fits in the caches,
/// which can cost more than the collections (a loop that makes promises and keeps none: 6.6 ns each with 8 MiB, 12 with 32).
void ContextImpl::paceBudget(std::uint64_t took, std::uint64_t ran) noexcept
{
    const std::uint64_t made = totalAllocated - madeAtCollect_;
    // (Of the time without the collections. A program has parts that make more than others: only a large difference tells.)
    const std::uint64_t rate = made * 1024 / std::max<std::uint64_t>(ran, 1);
    if (paceRest_)
        --paceRest_;
    // (The first time with the new budget takes new memory from the system: the second one counts.)
    if (paceTrial_ && --paceTrial_ == 0 && rate < rateBefore_ - rateBefore_ / 3 && budgetShare_ > 1) {
        // Legitimate live-heap growth (e.g. building an AST) is not cache thrashing on ephemeral garbage.
        if (heapBytes <= heapBeforeTrial_ + heapBeforeTrial_ / 2) {
            budgetShare_ /= 2;
            paceRest_ = kPaceRest;
        }
        return;
    }
    const std::uint64_t cap = effectiveMaxGcThreshold();
    const std::uint64_t base = effectiveGcThreshold();
    const std::uint64_t most = cap ? cap : std::max<std::uint64_t>(
        kLeastMostBudget, kMostBudget / std::max<std::uint32_t>(1, g_tracedContexts.load(std::memory_order_relaxed)));
    const bool room = base * budgetShare_ * 2 <= most;
    if (took * (largeBudget() ? kDearShare / 2 : kDearShare) > ran && room && !paceTrial_ && !paceRest_) {
        // (What is made between two collections with 16 MiB and more, or in a heap of that size, fits in no cache: more of it
        // costs nothing there.)
        paceTrial_ = base * budgetShare_ < kWholeBudget && heapBytes < kWholeBudget ? 2 : 0;
        rateBefore_ = rate;
        heapBeforeTrial_ = heapBytes;
        budgetShare_ *= 2;
    } else if (took * kDearShare * 4 < ran && budgetShare_ > 1)
        budgetShare_ /= 2;
}

/// Whether the budget has grown far: then collections may take a smaller part of the time before it grows more.
bool ContextImpl::largeBudget() const noexcept
{
    return budgetShare_ > 1 && effectiveGcThreshold() * budgetShare_ * 2 > kLargeBudget;
}

/// Both budgets are re-armed from the size that survived, so a program that legitimately grows is not punished with ever
/// more frequent collections. After each collection, whoever asked for it: an engine has a budget of its own.
void ContextImpl::armBudgets() noexcept
{
    std::uint64_t baseBytes = effectiveGcThreshold();
    if (traced) {
        if (options.cycles == Context::Options::Cycles::Manual) {
            baseBytes *= kManualShare;
        } else {
            baseBytes *= budgetShare_;
            if (const std::uint64_t cap = effectiveMaxGcThreshold())
                baseBytes = std::min(baseBytes, cap);
        }
    }
    // What survived is walked each time, so a small heap waits for a fixed growth: twice a small number comes too soon.
    recentPeakBytes_ = std::max(heapBytes, recentPeakBytes_ - recentPeakBytes_ / 4);
    std::uint64_t growth = heapBytes;
    if (traced) {
        // The large buffers may be bytes that no collection walks. While the budget is small they count for a part: a program
        // that makes and drops large ones then keeps few of them, and one whose collections are dear has a large budget.
        const std::uint64_t buffers = heapBytes - std::min(heapBytes, tracedBytes_);
        growth -= buffers - buffers / kWholeBudget * std::min(baseBytes, kWholeBudget);
        if (budgetShare_ > 1)
            growth = std::max(growth, recentPeakBytes_ / 2);
        if (largeBudget() && effectiveGcThreshold() * budgetShare_ >= kLargeBudget)
            growth += growth / 2;  // (a heap whose budget has grown very far may grow by one and a half times its size)
        else if (options.memory != Context::Options::Memory::Counted && !options.maxGcThreshold &&
                 traced->liveBytes() > (std::uint64_t(8) << 20) && heapBytes < (std::uint64_t(128) << 20) &&
                 traced->freedCells() * 8 < traced->countCells(TraceHeap::Space::Cells))
            growth += growth / 2;
    }
    nextGcBytes = heapBytes + std::max(baseBytes, growth);
    const std::uint64_t living = liveObjects + liveStrings;
    nextGcCells = std::max<std::uint64_t>({kMinCellBudget, living * 2, living + gcCellRoom()});
    lowGcBytes = heapBytes * 2 >= kBurstBytes ? heapBytes / 8 : 0;
    burstCheckAt_ = lowGcBytes ? totalAllocated + kBurstCheckBytes : ~std::uint64_t{0};
    burstLowSinceNs_ = 0;
    nurseryShift_ = 0;
    armNurseryBudget();
}

void ContextImpl::armNurseryBudget() noexcept
{
    if (!traced || options.cycles == Context::Options::Cycles::Manual) {
        nurseryBudget_ = 0;
        madeAtNursery_ = totalAllocated;
        return;
    }
    const std::uint64_t thresh = effectiveGcThreshold();
    std::uint64_t base = options.memory == Context::Options::Memory::Counted
                             ? std::clamp<std::uint64_t>(thresh / 2, 512u << 10, 1u << 20)
                             : std::clamp<std::uint64_t>(thresh / 4, 1u << 20, 4u << 20);
    if (const std::uint64_t cap = effectiveMaxGcThreshold())
        base = std::min<std::uint64_t>(base, std::max<std::uint64_t>(cap / 2, 256u << 10));
    nurseryBudget_ = std::min<std::uint64_t>(base << nurseryShift_, 16u << 20);
    madeAtNursery_ = totalAllocated;
}

void ContextImpl::writeBarrier(const void* cell) noexcept
{
#if SCRIPT_VM
    if (vm::VM* const v = vmPointer())
        v->writeBarrier(cell);
#else
    (void)cell;
#endif
}

void ContextImpl::collectNursery() noexcept
{
#if SCRIPT_VM
    vm::VM* const v = vmPointer();
    if (!v || !traced || traced->cantMinor() || v->remOverflow) {
        collectCycles(false, true);
        return;
    }
    const std::uint64_t made = std::max<std::uint64_t>(totalAllocated - madeAtNursery_, 1);
    const std::uint64_t before = heapBytes;
    ++gcRuns;
    ++minorGcRuns;
    v->collectMinor();
    const std::uint64_t reclaimed = before > heapBytes ? before - heapBytes : 0;
    if (reclaimed * 4 < made) {
        if (nurseryShift_ < 3)
            ++nurseryShift_;
    } else if (reclaimed * 2 >= made) {
        if (nurseryShift_ > 0)
            --nurseryShift_;
    }
    armNurseryBudget();
#endif
}

// ------------------------------------------------------ the traced heap ---

void ContextImpl::useTracedHeap()
{
    // What there is already is counted, and the vm core counts nothing: these cells stay for as long as the context.
    GcList all;
    allCells(all);
    for (GCObject* cell : all)
        if (const CellKind kind = cellKind(cell); kind == CellKind::String || kind == CellKind::BigInt || kind == CellKind::Symbol)
            ++cell->rc;
    tracedHeap = std::make_unique<TraceHeap>(options.smallSegments);
    tracedHeap->context = this;
    traced = tracedHeap.get();
    g_tracedContexts.fetch_add(1, std::memory_order_relaxed);
    armNurseryBudget();
}

#if defined(__GNUC__)
__attribute__((noinline, no_sanitize_address))
#endif
void ContextImpl::clearDeadStack() noexcept
{
#if defined(__GNUC__)
    // (Below this function's own frame, which calls nothing.)
    auto* const end = reinterpret_cast<volatile std::uintptr_t*>((reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)) & ~std::uintptr_t(15)) - 256);
    for (auto* p = reinterpret_cast<volatile std::uintptr_t*>(deepest); p < end; ++p)
        *p = 0;
#endif
}

void ContextImpl::collectTracedIfDue()
{
#if defined(__GNUC__)
    if (void* const here = __builtin_frame_address(0); apiDepth == 1 && (!deepest || here < deepest))
        deepest = here;
#endif
    if (tearingDown || noCollect)
        return;  // (the look at the time is for one that can collect)
    bool due = heapBytes >= nextGcBytes;
    if (!due && totalAllocated >= timeCheckAt_) {
        timeCheckAt_ = totalAllocated + kTimeCheckBytes;
        const std::uint64_t now = sys::monotonicNs();
        if (!lastCollectNs_)
            lastCollectNs_ = now;
        due = options.cycles == Context::Options::Cycles::Auto &&
              now - lastCollectNs_ >= std::max(kCollectIntervalNs, lastCollectTook_ * kCollectShare);
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (!due && options.cycles == Context::Options::Cycles::Auto && gcStress && ++stressed % gcStress == 0) {
        if ((stressed / gcStress) & 1) {
            collectNursery();
            return;
        }
        due = true;
    }
#endif
    if (due) {
        collectCycles(false, true);
        return;
    }
    if (nurseryBudget_ && totalAllocated - madeAtNursery_ >= nurseryBudget_)
        collectNursery();
}

void* ContextImpl::allocateTracedSlow(TraceHeap::Space space, std::size_t bytes)
{
    collectTracedIfDue();
    if (void* p = traced->tryAllocate(space, bytes))
        return p;
    reserve(bytes);
    const std::size_t taken = traced->refill(space, bytes);
    heapBytes += taken;
    tracedBytes_ += taken;
    totalAllocated += taken;
    return traced->tryAllocate(space, bytes);
}

void* ContextImpl::allocateTracedLarge(std::size_t bytes)
{
    refuseHugeCell(bytes);
    reserve(bytes);
    collectTracedIfDue();
    void* p = payload_cache::takeLarge(bytes);
    charge(bytes);
    return p;
}

void* ContextImpl::allocateBuffer(std::size_t bytes)
{
    if (void* p = traced->takeFreed(bytes))
        return p;
    if (void* p = traced->tryAllocate(TraceHeap::Space::Buffers, bytes); BASE_LIKELY(p))
        return p;
    const std::size_t taken = traced->refill(TraceHeap::Space::Buffers, bytes);
    heapBytes += taken;
    tracedBytes_ += taken;
    totalAllocated += taken;
    return traced->tryAllocate(TraceHeap::Space::Buffers, bytes);
}

void* ContextImpl::allocateText(std::size_t bytes)
{
    if (bytes <= TraceHeap::kMaxSmall)
        return allocateBuffer(bytes);
    void* p = payload_cache::takeLarge(bytes);
    charge(bytes);
    return p;
}

void ContextImpl::freeText(void* p, std::size_t bytes) noexcept
{
    if (bytes <= TraceHeap::kMaxSmall) {
        traced->freeBuffer(p, bytes);
        return;
    }
    payload_cache::giveLarge(p, bytes);
    heapBytes -= bytes;
}

void ContextImpl::unmarkOldLargeTraced() noexcept
{
    const std::size_t n = std::min(largeTracedOld_, largeTraced_.size());
    for (std::size_t i = 0; i < n; ++i)
        setCellMarked(largeTraced_[i], false);
}

void ContextImpl::sweepTraced(bool minor) noexcept
{
    if (!traced)
        return;
    std::fill(std::begin(recentAtoms_), std::end(recentAtoms_), nullptr);
    const bool all = tearingDown;
    if (all)
        minor = false;
    if (!all) {
        Vec<StringCell*> gone;
        if (minor)
            traced->takeDeadAtomsMinor([&](void* cell) { gone.push_back(static_cast<StringCell*>(cell)); });
        else
            traced->takeDeadAtoms([&](void* cell) { gone.push_back(static_cast<StringCell*>(cell)); });
        std::size_t n = minor ? std::min(largeAtomsOld_, largeAtoms_.size()) : 0;
        for (std::size_t i = n; i < largeAtoms_.size(); ++i) {
            StringCell* const text = largeAtoms_[i];
            if (markedCell(text))
                largeAtoms_[n++] = text;
            else
                gone.push_back(text);
        }
        largeAtoms_.resize(n);
        largeAtomsOld_ = n;
        // (The mark first: it is not in the cell, which the look at a live string then leaves alone.)
        stringTable.remove(gone, [](StringCell* text) { return !markedCell(text) && text->traced(); },
                           [](StringCell* text) { text->interned = false; });
    } else {
        largeAtomsOld_ = 0;
    }
    std::size_t kept = minor ? std::min(ownersOld_, owners.size()) : 0;
    for (std::size_t i = kept; i < owners.size(); ++i) {
        GCObject* const cell = owners[i];
        if (!all && markedCell(cell)) {
            owners[kept++] = cell;
            continue;
        }
        if (!isStringCell(cell)) {  // (a symbol)
            cell->~GCObject();
            continue;
        }
        StringCell* const text = asStringCell(cell);
        text->releaseExternal(*this);
        if (text->textBytes() > TraceHeap::kMaxSmall)  // (its small buffers go with the marks)
            text->trace([](StringCell*) {}, [&](void* buffer, std::size_t n) {
                if (n > TraceHeap::kMaxSmall)
                    freeText(buffer, n);
            });
    }
    owners.resize(kept);
    ownersOld_ = kept;
    // (A large cell may be in `owners` as well, so after them.)
    kept = minor ? std::min(largeTracedOld_, largeTraced_.size()) : 0;
    for (std::size_t i = kept; i < largeTraced_.size(); ++i) {
        GCObject* const cell = largeTraced_[i];
        if (!all && cellMarked(cell)) {
            largeTraced_[kept++] = cell;
            continue;
        }
        heapBytes -= cellBytesOf(cell) + (isStringCell(cell) ? sizeof(LargeStringHead) : 0);
        freeTracedLarge(cell);
    }
    largeTraced_.resize(kept);
    largeTracedOld_ = kept;
}

void ContextImpl::collectCycles(bool minor, bool paced)
{
#if SCRIPT_VM
    if (traced) {
        const std::uint64_t now = sys::monotonicNs();
        trimsNow = !paced || !lastTrimNs_ || now - lastTrimNs_ >= 1000000000u;
        if (trimsNow)
            lastTrimNs_ = now;
        ++gcRuns;
        const std::uint64_t computed = computedNs();
        vm().collect(paced);
        const std::uint64_t end = sys::monotonicNs(), computedEnd = computedNs();
        // (Threads at the same time compute more than passes.)
        const std::uint64_t took = std::min(end - now, computedEnd - computed);
        if (paced && lastCollectNs_)
            paceBudget(took, std::min(now - lastCollectNs_, computed - lastCollectComputed_));
        madeAtCollect_ = totalAllocated;
        lastCollectNs_ = end;
        lastCollectComputed_ = computedEnd;
        lastCollectTook_ = took;
        if (!typedIfAny()) {
            if (trimsNow) {
                trimBuffers();
                if (heap_)
                    heap_->trim();
                if (!paced || heapBytes * 2 < recentPeakBytes_)
                    payloadPool().trim(!paced);
                compilePool().trim(!paced);
            }
            if (!paced)
                recentPeakBytes_ = heapBytes;
            armBudgets();
            return;
        }
        minor = false;
    }
#endif
    const std::uint64_t now = sys::monotonicNs();
    trimsNow = !paced || !lastTrimNs_ || now - lastTrimNs_ >= 1000000000u;
    if (trimsNow)
        lastTrimNs_ = now;
    // What the stacks of the engines hold counts as held from outside for the whole collection.
    struct Roots
    {
        ContextImpl* cx;
        explicit Roots(ContextImpl* c) noexcept : cx(c)
        {
            for (std::size_t i = 0; i < cx->runtimeCount_; ++i)
                cx->runtimes_[i]->rootsBegin();
        }
        ~Roots()
        {
            for (std::size_t i = 0; i < cx->runtimeCount_; ++i)
                cx->runtimes_[i]->rootsEnd();
        }
    } roots(this);
    ++gcRuns;
    // An engine with cells of its own looks at them first: what it frees may leave strings nothing names.
    for (std::size_t i = 0; i < runtimeCount_; ++i)
        runtimes_[i]->collectCycles(minor);
    GcList kids;

    // A minor collection's world is the young cells. What an old one refers to counts as a reference from outside, which
    // keeps it -- sound, since what is found is still only what nothing outside the set refers to.
    // A string, a BigInt or a symbol holds no cell a cycle could go through: it is weighed here, and stays out.
    struct World
    {
        GcList all;
        std::uint64_t leafBytes = 0, leafWas = 0;
        bool minor;
        void add(GCObject* cell)
        {
            if (isStringCell(cell)) {
                const StringCell* const text = asStringCell(cell);
                if (text->traced())
                    return;
                const std::size_t bytes = text->heapSize();  // (as it was counted: a string says what it weighs)
                leafWas += bytes;
                leafBytes += bytes;
                return;
            }
            if ((minor && !cell->young) || cell->traced)
                return;
            if (cell->kind != CellKind::BigInt && cell->kind != CellKind::Symbol) {
                cell->young = 1;
                all.push_back(cell);
                return;
            }
            leafWas += cell->gcBytes;
            cell->gcBytes = std::uint32_t(cell->heapSize());
            leafBytes += cell->gcBytes;
            cell->young = 0;
        }
    } world;
    world.minor = minor;
    // Without the typed engine there is no other cell than those: they are weighed again once a second at most.
    const bool walk = trimsNow || typedIfAny();
    if (walk) {
        if (heap_)
            heap_->forEachSlot([](void* w, void* slot) { static_cast<World*>(w)->add(static_cast<GCObject*>(slot)); }, &world);
        for (GCObject* cell : largeCells)
            world.add(cell);
    }
    GcList& all = world.all;

    // 1. Assume every reference is internal, then subtract the ones we can see.
    for (GCObject* cell : all) {
        cell->gcRef = std::int32_t(cell->rc);
        cell->gcColor = 0;
    }
    for (GCObject* cell : all) {
        kids.clear();
        cell->children(kids);
        for (GCObject* kid : kids) {
            if (kid && !isStringCell(kid) && kid->rt == this && kid->young)
                --kid->gcRef;
        }
    }

    // 2. Whatever still has a reference is reachable from outside the heap.
    GcList work;
    for (GCObject* cell : all) {
        if (cell->gcRef > 0 && !cell->gcColor) {
            cell->gcColor = 1;
            work.push_back(cell);
        }
    }
    while (!work.empty()) {
        GCObject* cell = work.back();
        work.pop_back();
        kids.clear();
        cell->children(kids);
        for (GCObject* kid : kids) {
            if (kid && !isStringCell(kid) && kid->young && !kid->gcColor) {
                kid->gcColor = 1;
                work.push_back(kid);
            }
        }
    }

    // `gcRef` was scratch until here; freeing a big cell below needs its place back.
    for (std::size_t i = 0; i < largeCells.size(); ++i)
        largeIndex(largeCells[i]) = std::int32_t(i);

    // 3. The rest is a cycle nothing can reach. Pin it, cut its edges, release.
    GcList garbage;
    std::uint64_t bytes = world.leafBytes;
    for (GCObject* cell : all) {
        const std::uint32_t was = cell->gcBytes;
        cell->gcBytes = std::uint32_t(cell->heapSize());
        bytes += cell->gcBytes;
        // Survivors are old from here on.
        cell->young = 0;
        if (!cell->gcColor) {
            ++cell->rc;
            garbage.push_back(cell);
        } else if (minor) {
            // A minor collection sees part of the heap: what it learns of a cell's size it adds as a change.
            heapBytes += cell->gcBytes;
            heapBytes -= std::min<std::uint64_t>(heapBytes, was);
        }
    }
    if (!walk) {
        // (Nothing was looked at: what the heap holds is known as it was counted.)
    } else if (!minor) {
        heapBytes = bytes + tracedBytes_;
        for (std::size_t i = 0; i < runtimeCount_; ++i)
            heapBytes += runtimes_[i]->ownedBytes();
    } else {
        heapBytes += world.leafBytes;
        heapBytes -= std::min<std::uint64_t>(heapBytes, world.leafWas);
    }
    gcFreed += garbage.size();
    GcList().swap(all);
    for (GCObject* cell : garbage)
        cell->clearReferences();
    for (GCObject* cell : garbage)
        detail::decRef(cell);
    if (!minor)
        bytesAfterFull = heapBytes;

    // In this order: an engine dropping what it held may leave strings nothing names.
    for (std::size_t i = 0; i < runtimeCount_; ++i)
        runtimes_[i]->afterCollect();
    sweepStrings();
    trimBuffers();
    if (trimsNow && heap_)
        heap_->trim();
    if (!paced || heapBytes * 2 < recentPeakBytes_)
        payloadPool().trim(!paced);
    compilePool().trim(!paced);
    if (!paced)
        recentPeakBytes_ = heapBytes;
    armBudgets();
}

/// An interned string whose only reference is the table itself is not spelled
/// anywhere in any live object, so it can go. This is what stops a program
/// that builds strings or property names at run time from growing the table
/// for as long as the process lives.
void ContextImpl::sweepStrings()
{
    // (Some of these may go now.)
    std::fill(std::begin(recentAtoms_), std::end(recentAtoms_), nullptr);
    if (traced)
        return;  // (`sweepTraced`)
    stringTable.sweep([](StringCell* text) { return text->rc <= 1; },
                      [](StringCell* text) {
                          // Clear the flag first: the destructor would otherwise look
                          // for this entry during the sweep.
                          text->interned = false;
                          detail::decRef(text);
                      });
}

// -------------------------------------------------------------- strings ---

StringCell* ContextImpl::newString(StringView text)
{
    return newString(text, StringView());
}


[[gnu::always_inline]] inline StringCell* ContextImpl::newStringRoomImpl(StringView head, StringView tail, std::size_t room)
{
    // `newCellSized` and `link` without the virtual call: a new string weighs what its cell does.
    room = std::max(room, head.size() + tail.size());
    const std::size_t bytes = sizeof(StringCell) + room * sizeof(Char);
    if (traced)
        return newTraced<StringCell>(TraceHeap::Space::Leaves, bytes, head, tail);
    refuseHugeCell(bytes);
    maybeCollect();
    reserve(bytes);
    auto* cell = new (stringMemory(bytes)) StringCell(head, tail);
    cell->cellBytes = std::uint32_t(bytes);
    heapBytes += bytes;
    totalAllocated += bytes;
    if (BASE_UNLIKELY(bytes > mem::LocalHeap::kMaxSmall))
        noteLarge(asCell(cell));
    ++liveStrings;
    return cell;
}

StringCell* ContextImpl::newString(StringView head, StringView tail)
{
    return newStringRoomImpl(head, tail, 0);
}

StringCell* ContextImpl::newStringRoom(StringView head, StringView tail, std::size_t room)
{
    return newStringRoomImpl(head, tail, room);
}

StringCell* ContextImpl::newStringUnset(std::size_t length)
{
    const std::size_t bytes = sizeof(StringCell) + length * sizeof(Char);
    if (traced) {
        StringCell* made = newTraced<StringCell>(TraceHeap::Space::Leaves, bytes, StringView());
        made->length = std::uint32_t(length);
        return made;
    }
    refuseHugeCell(bytes);
    maybeCollect();
    reserve(bytes);
    auto* cell = new (stringMemory(bytes)) StringCell(StringView());
    cell->length = std::uint32_t(length);
    cell->cellBytes = std::uint32_t(bytes);
    heapBytes += bytes;
    totalAllocated += bytes;
    if (BASE_UNLIKELY(bytes > mem::LocalHeap::kMaxSmall))
        noteLarge(asCell(cell));
    ++liveStrings;
    return cell;
}

namespace {

/// What `base::appendUtf16FromUtf8` writes into: units that are there already, for a count known beforehand.
struct UnitsThere
{
    using value_type = Char;
    Char* at;
    std::size_t n = 0;
    std::size_t capacity() const noexcept { return ~std::size_t{0}; }
    std::size_t size() const noexcept { return n; }
    void reserve(std::size_t) const noexcept {}
    void resize(std::size_t to) noexcept { n = to; }
    void push_back(Char c) noexcept { at[n++] = c; }
    Char& operator[](std::size_t i) noexcept { return at[i]; }
};

}  // namespace

StringCell* ContextImpl::newText(std::string_view utf8)
{
    for (const char c : utf8)
        if (static_cast<unsigned char>(c) >= 0x80) {
            if (!base::isValidUtf8(utf8))  // (what the replacements come to is the decoder's to say)
                return newString(fromUtf8(utf8));
            std::size_t units = 0;  // one for each character, two for one past U+FFFF
            for (const char byte : utf8) {
                const auto u = static_cast<unsigned char>(byte);
                units += std::size_t((u & 0xC0) != 0x80) + std::size_t(u >= 0xF0);
            }
            StringCell* cell = newStringUnset(units);
            UnitsThere out{cell->mutableChars()};
            base::appendUtf16FromUtf8(utf8, out);
            return cell;
        }
    if (utf8.size() >= kLatin1Length) {
        StringCell* kept = newStringLatin1(utf8.size());
        std::memcpy(const_cast<std::uint8_t*>(kept->latin1()), utf8.data(), utf8.size());
        return kept;
    }
    StringCell* cell = newStringUnset(utf8.size());
    char16_t* units = reinterpret_cast<char16_t*>(cell + 1);
    for (std::size_t i = 0; i < utf8.size(); ++i)
        units[i] = static_cast<unsigned char>(utf8[i]);
    return cell;
}

StringCell* ContextImpl::newStringLatin1(std::size_t length)
{
    if (length > 0x7FFFFFFFu)  // (a length is an int32 for the compiled code)
        throw Error(ErrorCode::RangeError, "Invalid string length");
    reserve(length);
    if (traced) {
        // The cell first: making it may collect, and the bytes are found through it.
        auto* made = newCellSized<StringCell>(StringCell::kRopeBytes, StringCell::Latin1{}, nullptr, 0u);
        const std::size_t room = std::max<std::size_t>(length, 1);
        if (room > TraceHeap::kMaxSmall)
            owners.push_back(asCell(made));
        *reinterpret_cast<void**>(made + 1) = allocateText(room);
        made->length = std::uint32_t(length);
        return made;
    }
    auto* bytes = static_cast<std::uint8_t*>(length <= payload_cache::kMaxBytes ? payload_cache::take(length)
                                                                                 : payload_cache::takeLarge(length));
    try {
        return newCellSized<StringCell>(StringCell::kRopeBytes, StringCell::Latin1{}, bytes, std::uint32_t(length));
    } catch (...) {
        if (length <= payload_cache::kMaxBytes)
            payload_cache::give(bytes, length);
        else
            payload_cache::giveLarge(bytes, length);
        throw;
    }
}


Value ContextImpl::externalString(const void* data, std::size_t length, bool narrow, void (*release)(void*, void*), void* releaseArg)
{
    if (length > kMaxStringLength)
        throw Error(ErrorCode::RangeError, "Invalid string length");
    const std::size_t bytes = narrow ? length : length * sizeof(Char);
    reserve(bytes);
    StringCell* cell = newCellSized<StringCell>(StringCell::kRopeBytes, StringCell::Latin1{}, nullptr, 0u);
    if (traced)
        owners.push_back(asCell(cell));  // (of any length: the sweep gives the memory back)
    ExternalText* const record = PoolAlloc<ExternalText>().allocate(1);
    *record = ExternalText{release, const_cast<void*>(data), releaseArg, bytes};
    cell->setExternal(record, std::uint32_t(length), narrow);
    charge(bytes);
    return detail::Access::adopt(Type::String, cell);
}

void ContextImpl::trimString(StringCell* s) noexcept
{
    const std::size_t length = s->length;
    if (s->cellBytes <= mem::LocalHeap::kMaxSmall || (s->bits & StringCell::kOutOfLine) || length < 256 ||
        s->capacity() - length <= length / 4)
        return;
    constexpr std::size_t head = sizeof(LargeStringHead);
    const std::size_t wanted = sizeof(StringCell) + length * sizeof(Char);
    if (wanted <= mem::LocalHeap::kMaxSmall)
        return;  // (by its size it would have no head)
    std::size_t taken = 0;
    if (!s->traced())
        taken = heap().shrinkLarge(largeHead(s), head + s->cellBytes, head + wanted);
    else if (payload_cache::blockBytes(head + wanted) < payload_cache::blockBytes(head + s->cellBytes) &&
             payload_cache::regrow(largeHead(s), head + s->cellBytes, head + wanted))
        taken = head + wanted;  // (made smaller where it is, or not at all)
    if (!taken)
        return;
    // (A string with room weighs what its cell does: `heapSize`.)
    const std::size_t now = taken - head;
    heapBytes -= std::min<std::uint64_t>(heapBytes, s->cellBytes - now);
    s->cellBytes = std::uint32_t(now);
}


void ContextImpl::enterAtom(StringCell* cell)
{
    if (cell->traced()) {
        if (TraceHeap::holds(cell))
            traced->noteAtom(cell);
        else
            largeAtoms_.push_back(cell);
    }
    cell->interned = true;
    stringTable.insert(cell);
}

StringCell* ContextImpl::intern(StringView text)
{
    StringCell** recent = nullptr;
    if (text.size() <= kInternedLength && !text.empty()) {
        if (StringCell* r = recentAtom(text))
            return r;
        recent = &recentAtoms_[recentAtomSlot(text)];
    }
    const std::size_t hash = hashString(text);
    StringCell* cell = stringTable.find(text, hash);
    if (!cell) {
        cell = newString(text);
        cell->hash_ = hash;
        enterAtom(cell);
    }
    if (recent)
        *recent = cell;
    return cell;
}

StringCell* ContextImpl::intern(StringCell* s)
{
    if (s->interned)
        return s;
    const StringView text = s->text();
    const std::size_t hash = s->hash();
    if (StringCell* existing = stringTable.find(text, hash))
        return existing;
    StringCell* cell = newString(text);
    cell->hash_ = hash;
    enterAtom(cell);
    return cell;
}

StringCell* ContextImpl::atomize(StringCell* s)
{
    if (s->interned)
        return s;
    if (s->length <= kInternedLength)
        joinedKeys = kJoinedKeyRun;
    const StringView text = s->text();
    const std::size_t hash = s->hash();
    if (StringCell* existing = stringTable.find(text, hash))
        return existing;
    if (!(s->bits & (StringCell::kOutOfLine | StringCell::kRope))) {
        // Its own text, not a part of another string's: the cell itself becomes the atom, so that using it as a name again
        // finds it marked. The table's count is added to the holder's.
        s->hash_ = hash;
        enterAtom(s);
        s->bits &= std::uint8_t(~StringCell::kSole);
        if (!s->traced())
            detail::incRef(s);
        return s;
    }
    StringCell* cell = newString(text);
    cell->hash_ = hash;
    enterAtom(cell);
    return cell;
}

Value ContextImpl::str(StringView text)
{
    if (text.size() <= kInternedLength)
        return detail::Access::make(Type::String, intern(text));
    return detail::Access::adopt(Type::String, newString(text));
}

Value ContextImpl::fresh(StringView text)
{
    return detail::Access::adopt(Type::String, newString(text));
}

Value ContextImpl::fresh(StringView head, StringView tail)
{
    return detail::Access::adopt(Type::String, newString(head, tail));
}

Value ContextImpl::substring(StringCell* s, std::size_t start, std::size_t count)
{
    if (start == 0 && count == s->length) {
        detail::incRef(s);
        return detail::Access::adopt(Type::String, s);
    }
    if (const std::uint8_t* const narrow = s->latin1()) {
        // Kept as bytes: a part of it is too, or is widened alone. The whole is never widened for a part.
        StringCell* const whole = s->whole();
        if (sharesSlice(count, whole->length, 1)) {
            whole->bits |= StringCell::kAppendable;  // (its bytes stay while it lives, however it is read)
            StringCell* part = newCellSized<StringCell>(StringCell::kRopeBytes, StringCell::Latin1{}, whole, narrow + start,
                                                        std::uint32_t(count));
            if (!traced)
                detail::incRef(whole);
            return detail::Access::adopt(Type::String, part);
        }
        if (count >= kLatin1Length) {
            StringCell* copy = newStringLatin1(count);
            std::memcpy(const_cast<std::uint8_t*>(copy->latin1()), narrow + start, count);
            return detail::Access::adopt(Type::String, copy);
        }
        StringCell* wide = newStringUnset(count);
        for (std::size_t i = 0; i < count; ++i)
            wide->mutableChars()[i] = narrow[start + i];
        return detail::Access::adopt(Type::String, wide);
    }
    const StringView text = s->text();
    // Shared only when it is long and a good part of the string it would keep alive (the root of a slice, not the slice:
    // `t = t.slice(k)` over and over would otherwise keep a huge text for a short tail), so that a short piece never keeps
    // a long string alive.
    if (!sharesSlice(count, s->whole()->length, sizeof(Char)))
        return detail::Access::adopt(Type::String, newString(text.substr(start, count)));
    StringCell* part = newCellSized<StringCell>(StringCell::kRopeBytes, s->whole(), text.data() + start, std::uint32_t(count));
    if (!traced)
        detail::incRef(s->whole());
    return detail::Access::adopt(Type::String, part);
}

Value ContextImpl::concat(StringCell* head, StringCell* tail)
{
    // A rope only past a length where copying starts to cost more than the cell; short ones are interned as before.
    const std::size_t total = std::size_t(head->length) + tail->length;
    if (total < kRopeLength || head->length == 0 || tail->length == 0)
        return concat(head->text(), tail->text());
    if (total > kMaxStringLength)
        throw Error(ErrorCode::RangeError, "Invalid string length");
    StringCell* rope = newCellSized<StringCell>(StringCell::kRopeBytes, head, tail);
    if (!traced) {
        detail::incRef(head);
        detail::incRef(tail);
    }
    return detail::Access::adopt(Type::String, rope);
}

Value ContextImpl::concat(StringView head, StringView tail)
{
    const std::size_t total = head.size() + tail.size();
    if (total > kInternedLength)
        return detail::Access::adopt(Type::String, newString(head, tail));
    Char joined[kInternedLength];
    if (!head.empty())
        std::memcpy(joined, head.data(), head.size() * sizeof(Char));
    if (!tail.empty())
        std::memcpy(joined + head.size(), tail.data(), tail.size() * sizeof(Char));
    if (!joinedKeys)
        return fresh(StringView(joined, total));
    --joinedKeys;
    return str(StringView(joined, total));
}

Box* ContextImpl::newBox(Value v)
{
    auto* cell = newCell<Box>();
    cell->value = std::move(v);
    return cell;
}

void ContextImpl::write(StringView text, bool isError)
{
    const std::string utf8 = toUtf8(text);
    if (print) {
        print(utf8, isError);
        return;
    }
    std::fwrite(utf8.data(), 1, utf8.size(), isError ? stderr : stdout);
}

std::string ContextImpl::captureStack() const
{
    std::string out;
    for (std::size_t i = 0; i < runtimeCount_; ++i)
        out += runtimes_[i]->captureStack();
    return out;
}

void ContextImpl::shrinkAfterBurst() noexcept
{
    // The heap is a sixteenth of what the budget was armed for, with no collection since: a burst freed by reference
    // counting alone. The pools give back what they kept for the burst (the trims a collection ends with). The budget
    // stays: the heap may grow back only to the peak it had, and a smaller budget would cost a program whose bursts come
    // back (a long promise chain built and run again and again) a run of collections each time.
    // Called once a MiB has been made since the last look. The heap above the mark: nothing to do yet.
    burstCheckAt_ = totalAllocated + kBurstCheckBytes;
    if (heapBytes >= lowGcBytes) {
        burstLowSinceNs_ = 0;
        return;
    }
    // Below it for a second first: a program that ends just after its burst (a script, a test) gives nothing back, which
    // would cost it the system's time to free pages the process is about to drop anyway.
    const std::uint64_t now = sys::monotonicNs();
    if (!burstLowSinceNs_) {
        burstLowSinceNs_ = now;
        return;
    }
    if (now - burstLowSinceNs_ < 1000000000u)
        return;
    lowGcBytes = 0;
    burstCheckAt_ = ~std::uint64_t{0};
    burstLowSinceNs_ = 0;
    // Such a program would also have its pages given back and faulted in again each time: at most one trim a second.
    if (lastBurstTrimNs_ && now - lastBurstTrimNs_ < 1000000000u)
        return;
    lastBurstTrimNs_ = now;
    for (std::size_t i = 0; i < runtimeCount_; ++i)
        runtimes_[i]->trimAfterBurst();
    trimBuffers();
    payload_cache::flushThisThread();
#if SCRIPT_VM
    ecmascript::flushThreadCompileSpare();
#endif
    if (heap_)
        heap_->trim();
    payloadPool().trim(true);
    compilePool().trim(true);
}

void ContextImpl::trimBuffers() noexcept
{
    // What a nesting spike or one huge spread call left behind; the levels in use are not touched.
    constexpr std::size_t kKeepLevels = 64;
    constexpr std::size_t kKeepCapacity = 256;
    if (argBuffers_.size() > argDepth_ + kKeepLevels)
        argBuffers_.resize(argDepth_ + kKeepLevels);
    for (std::size_t i = argDepth_; i < argBuffers_.size(); ++i) {
        if (argBuffers_[i]->capacity() > kKeepCapacity)
            std::vector<Value>().swap(*argBuffers_[i]);
    }
}

std::vector<Value>& ContextImpl::argBufferAt(std::size_t depth)
{
    // Outer buffers are in use while inner ones are added, hence one allocation per buffer.
    if (depth >= argBuffers_.size())
        argBuffers_.emplace_back(std::make_unique<std::vector<Value>>());
    return *argBuffers_[depth];
}

// -------------------------------------------------------------- engines ---

typed::Runtime& ContextImpl::typed()
{
#if SCRIPT_ENGINE_TYPED
    if (!typed_) {
        typed_ = std::make_unique<typed::Runtime>(*this);
        runtimes_[runtimeCount_++] = typed_.get();
    }
    return *typedIfAny();
#else
    throw Error(ErrorCode::NotSupported, "this build of libscript has no C# engine");
#endif
}

vm::VM& ContextImpl::vm()
{
#if SCRIPT_VM
    if (!vm_) {
        useTracedHeap();
        const NoCollectScope building(*this);
        vm_ = std::make_unique<vm::VM>(*this);
        lastTrimNs_ = sys::monotonicNs();  // (a program that starts takes the pages it gives back again at once)
        runtimes_[runtimeCount_++] = vm_.get();
    }
    return *vmIfAny();
#else
    throw Error(ErrorCode::NotSupported, "this build of libscript does not contain the vm core");
#endif
}

void ContextImpl::interruptArmed() noexcept
{
#if SCRIPT_VM
    if (vm::VM* v = vmIfAny())
        v->interruptArmed();
#endif
}

vm::VM* ContextImpl::vmIfAny() const noexcept
{
#if SCRIPT_VM
    return static_cast<vm::VM*>(vm_.get());
#else
    return nullptr;
#endif
}

typed::Runtime* ContextImpl::typedIfAny() const noexcept
{
#if SCRIPT_ENGINE_TYPED
    return static_cast<typed::Runtime*>(typed_.get());
#else
    return nullptr;
#endif
}

EngineKind ContextImpl::engineFor(Language language) const noexcept
{
    if (activeEngine != EngineKind::None)
        return activeEngine;
    if (language != Language::Auto) {
        if (const LanguageInfo* info = languageInfo(language))
            return info->engine;
    }
    if (lastEngine != EngineKind::None)
        return lastEngine;
    if (typed_ && !vm_)
        return EngineKind::Typed;
    if (vm_ && !typed_)
        return EngineKind::Vm;
    const auto& table = languageTable();
    return table.empty() ? EngineKind::None : table.front()->engine;
}

}  // namespace internal
}  // namespace script

namespace script {
namespace internal {

HostClassInfo* ContextImpl::findHostClass(std::string_view name) noexcept
{
    for (auto& info : hostClasses) {
        if (info->name == name)
            return info.get();
    }
    return nullptr;
}

HostClassInfo* ContextImpl::hostClassForKey(const void* typeKey) noexcept
{
    for (auto& info : hostClasses) {
        if (info->typeKey == typeKey)
            return info.get();
    }
    return nullptr;
}

}  // namespace internal
}  // namespace script
