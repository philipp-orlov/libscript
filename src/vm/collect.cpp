// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The collector of the vm core (docs/memory.md, "The traced heap"). It marks what is in use, from the places outside the
// heap that hold cells: counted holders (`ContextImpl::held`), the VM's own fields and tables, the frames' registers and
// the machine stack. What has no mark is free. Nothing moves, and the program does not run meanwhile.
//
// A machine stack says nothing about what its words are: each one that points into a slot in use keeps that slot, and a
// buffer found so keeps what the words in it point to.
#include <algorithm>
#include <atomic>
#include <csetjmp>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <thread>
#include <utility>

#include "script/internal/context.hpp"
#include "script/internal/helpers.hpp"
#include "script/internal/stack_guard.hpp"
#include "script/internal/vm/census.hpp"
#include "script/internal/vm/image.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/vm.hpp"
#include "builtins_util.hpp"
#include "sys/proc.hpp"

// (The words the collector looks at may be anything: a sanitizer's gap, or what another thread is writing.)
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || defined(__clang__)
#define SCRIPT_NO_ASAN __attribute__((no_sanitize("address"), no_sanitize("thread")))
#elif defined(__GNUC__)
#define SCRIPT_NO_ASAN __attribute__((no_sanitize_address))
#else
#define SCRIPT_NO_ASAN
#endif

namespace script {
namespace internal {
namespace vm {

thread_local LocalStorage* localStorage = nullptr;

namespace {

/// This thread marks alone until it has looked at so many cells, in units of 256. Only if more is left, others are woken:
/// that costs as much. (How much of a heap lives is not known before.)
constexpr unsigned kAlone = 8;

}  // namespace

struct VM::Tracer
{
    VM& vm;
    ContextImpl& ctx;
    TraceHeap& heap;
    const std::uint16_t epoch;

    /// Memory outside the traced heap that belongs to a cell in it, for a pointer into it found on the stack.
    struct Outside
    {
        std::uintptr_t from, to;
        detail::GCObject* owner;
    };
    internal::Vec<Outside> outside;
    GcList tables;  ///< cells with a weak table that are in use
    /// The values of a long array that are still to be looked at: some at a time, so that no list of what waits gets long.
    struct Range
    {
        const JSValue *at, *end;
    };
    static constexpr std::ptrdiff_t kPiece = 1024;
    std::mutex mutex;
    GcList shared;  ///< cells to look at that any marker may take
    Vec<Range> sharedRanges;
    std::atomic<std::size_t> waiting{0};  ///< how many both hold: a marker with nothing looks here, and leaves the lock to the others
    std::atomic<std::uint32_t> idle{0}, markers{0};
    std::atomic<bool> done{false};

    /// Which code is in use is found out by one collection in eight. For the others all is: what it holds is then read in the order
    /// of its table, with nothing followed from block to block, and by several threads at once when there is much.
    const bool minor;
    const bool codeStays;
    bool together = false;            ///< the roots too are read with helpers at work
    const void* stackFrom = nullptr;  ///< then: where the scan of the machine stack begins (null: none)
    std::atomic<std::size_t> codeAt{0};

    Tracer(VM& v, bool accurate, bool isMinor = false) noexcept
        : vm(v),
          ctx(v.ctx),
          heap(*v.ctx.traced),
          epoch(isMinor ? v.markEpoch_ : v.nextMarkEpoch()),
          minor(isMinor),
          codeStays(!isMinor && !accurate && v.collections % 8)
    {}

    /// One thread's part. `Shared`: others mark at the same time.
    template <bool Shared>
    struct Marker
    {
        Tracer& t;
        VM& vm;
        GcList work;
        Vec<Range> ranges;
        std::uint64_t seen[256] = {};  ///< cells of long arrays that have their mark
        GcList found;                ///< for `Tracer::tables`
        Vec<JSValue> held;           ///< what a native state lists

        explicit Marker(Tracer& tracer) noexcept : t(tracer), vm(tracer.vm) {}

        BASE_ALWAYS_INLINE void value(JSValue v)
        {
            if (v.isCell())
                cell(v.asCell());
        }
        BASE_ALWAYS_INLINE void cell(detail::GCObject* c)
        {
            if (BASE_UNLIKELY(!TraceHeap::holds(c))) {
                // Too large for the traced heap (a long string, which refers to nothing), or a cell that is not traced.
                if (isStringCell(c))
                    asStringCell(c)->setFlag(StringCell::kLogged, false);
                if (!cellMarked(c))
                    setCellMarked(c, true);
                return;
            }
            if (TraceHeap::mark<Shared>(c) && TraceHeap::spaceOf(c) != TraceHeap::Space::Leaves)
                work.push_back(c);
        }
        template <class T>
        BASE_ALWAYS_INLINE void pointer(T* p)
        {
            if (p)
                cell(reinterpret_cast<detail::GCObject*>(p));
        }
        /// Storage of a cell: what is in it is the cell's to say.
        BASE_ALWAYS_INLINE void storage(const void* p, std::size_t bytes) noexcept
        {
            if (bytes <= TraceHeap::kMaxSmall)
                TraceHeap::mark<Shared>(p);
        }

        /// A word that may be anything.
        void word(std::uintptr_t w)
        {
            if (void* slot = t.heap.slotAt(w)) {
                if (TraceHeap::spaceOf(slot) != TraceHeap::Space::Buffers)
                    cell(static_cast<detail::GCObject*>(slot));
                else if (TraceHeap::mark<Shared>(slot))
                    words(slot, TraceHeap::slotBytesAt(slot));
                return;
            }
            if (t.outside.empty() || w < t.outside.front().from || w >= t.outside.back().to)
                return;
            auto it = std::upper_bound(t.outside.begin(), t.outside.end(), w, [](std::uintptr_t x, const Outside& o) { return x < o.from; });
            if (it != t.outside.begin() && w < (--it)->to)
                cell(it->owner);
        }
        SCRIPT_NO_ASAN void words(const void* from, std::size_t bytes)
        {
            auto* p = static_cast<const volatile std::uintptr_t*>(from);
            for (auto* const end = p + bytes / sizeof *p; p != end; ++p)
                if (const std::uintptr_t w = *p; w >= 4096 && !(w >> 47))
                    word(w);
        }

        void code(CodeBlock* c)
        {
            if (__atomic_load_n(&c->markedAt, __ATOMIC_RELAXED) == t.epoch)
                return;
            __atomic_store_n(&c->markedAt, t.epoch, __ATOMIC_RELAXED);
            holds(c);
            if (c->flags & CodeBlock::kSmall)
                return;
            heldBy(c, [this](CodeBlock* other) { code(other); });
            // The blocks made from it, which hold a count of it: they live as long as it does.
            if (c->mergedCopy)
                code(c->mergedCopy);
            if (c->tier1 && c->tier1->copyAhead)
                code(c->tier1->copyAhead);
            if (c->gen) {
                if (c->gen->step)
                    code(c->gen->step);
                if (c->gen->start)
                    code(c->gen->start);
            }
            offer();
        }

        /// The cells that `c` holds itself.
        void holds(CodeBlock* c)
        {
            pointer(c->name);
            value(c->sourceText);
            if (c->flags & CodeBlock::kSmall)
                return;
            for (JSValue v : c->consts)
                value(v);
            for (Key k : c->atoms)
                pointer(k);
            for (const ElemCache& e : c->elemCaches)
                pointer(e.key);
            for (const Tier2Code* made = c->tier2; made; made = made->older)
                for (JSValue v : made->held)
                    value(v);
#if SCRIPT_VM_TIERS && (defined(__aarch64__) || defined(__x86_64__))
            if (c->tier1 && c->tier1->graphJob)
                for (JSValue v : graphJobHeld(c->tier1->graphJob))
                    value(v);
#endif
        }

        /// The blocks that `c` holds a count of.
        template <class F>
        static void heldBy(CodeBlock* c, F&& visit)
        {
            for (CodeBlock* child : c->children)
                visit(child);
            for (const InlineSite& s : c->inlineSites)
                if (s.callee)
                    visit(s.callee);
            if (c->mergedFrom)
                visit(c->mergedFrom);
            if (c->inlinedFrom)
                visit(c->inlinedFrom);
            if (c->gen && c->gen->of)
                visit(c->gen->of);
            if (c->gen && c->gen->starts)
                visit(c->gen->starts);
        }

        void state(JSObject* o, NativeState* s)
        {
            if (o->cls() >= ObjClass::Map && o->cls() <= ObjClass::WeakSet)
                tableStorage(s, [](void* m, const void* at, std::size_t bytes) { static_cast<Marker*>(m)->storage(at, bytes); }, this);
            if (s->ephemeron()) {
                found.push_back(reinterpret_cast<detail::GCObject*>(o));
                return;
            }
            held.clear();
            s->values(held);
            for (JSValue v : held)
                value(v);
        }

        void rare(JSObject* o)
        {
            SlotsHeader* const h = o->slotsHeader();
            Rare* const r = h->rare;
            if (!h->pad)
                storage(r, sizeof(Rare));
            pointer(r->fnName);
            value(r->boundTarget);
            value(r->boundThis);
            pointer(r->boundArgs);
            value(r->home);
            value(r->fieldInit);
            if (r->dict)
                for (const Entry& e : r->dict->entries)
                    pointer(e.key);
            if (r->ext) {
                if (o->cls() == ObjClass::ArrayBuffer) {
                    auto* b = static_cast<BufferState*>(r->ext);
                    if (b->data && !b->release)
                        storage(b->data, b->capacity);
                }
                state(o, r->ext);
            }
        }

        void object(JSObject* o)
        {
            const Shape* s = vm.shapeById(o->h.shape);
            pointer(s->proto);
            std::uint32_t n = s->count;
            if (o->slots) {
                const SlotsHeader* h = o->slotsHeader();
                if (!h->pad)
                    storage(h, sizeof(SlotsHeader) + 8u * std::size_t(h->capacity));
                if (o->h.flags & cellflags::kHasRare) {
                    if (h->rare->dict)
                        n = std::uint32_t(h->rare->dict->entries.size());
                    rare(o);
                }
            }
            const std::uint32_t in = std::min<std::uint32_t>(n, o->h.aux);
            for (std::uint32_t i = 0; i < in; ++i)
                value(o->inl()[i]);
            for (std::uint32_t i = in; i < n; ++i)
                value(o->slots[i - in]);
            switch (o->cls()) {
                case ObjClass::Array:
                case ObjClass::Arguments: {
                    auto* a = static_cast<JSArray*>(o);
                    if (a->ownsElems()) {
                        const JSArray::StoreBlock b = a->storeBlock();
                        storage(b.at, b.bytes);
                    }
                    if (o->h.cls >= std::uint8_t(ObjClass::IntArray))
                        break;  // (int32s, or doubles as they are)
                    // The numbers at the front are not looked at again: neither by the next collection nor by a store over one.
                    if (o->h.cls == std::uint8_t(ObjClass::Array))
                        a->repack(a->packed);
                    const JSValue* const store = a->store;
                    std::uint32_t i = a->firstCell();
                    const std::uint32_t length = a->length;
                    if (length > i && length - i > kPiece) {
                        ranges.push_back({store + i, store + length});
                        break;
                    }
                    for (; i < length; ++i)
                        value(store[i]);
                    break;
                }
                case ObjClass::Function: {
                    auto* f = static_cast<JSFunction*>(o);
                    if (JSFunction::outOfLine(f->nUpvals()))
                        storage(f->upvals(), 8u * std::size_t(f->nUpvals()));
                    Box** const boxes = f->upvals();
                    for (std::uint32_t i = 0; i < f->nUpvals(); ++i)
                        pointer(boxes[i]);
                    if (f->code)
                        code(f->code);
                    break;
                }
                case ObjClass::TypedArray: {
                    auto* a = static_cast<JSTypedArray*>(o);
                    value(a->buffer);
                    if (a->ownsBytes())
                        storage(a->data, a->ownBytes());
                    break;
                }
                case ObjClass::Proxy:
                    value(static_cast<const JSProxy*>(o)->state.target);
                    value(static_cast<const JSProxy*>(o)->state.handler);
                    break;
                case ObjClass::Promise: {
                    const auto* const p = static_cast<const JSPromise*>(o);
                    value(p->first);
                    value(p->onFulfilled);
                    value(p->onRejected);
                    break;
                }
                case ObjClass::Generator:
                case ObjClass::AsyncGenerator:
                    if (CodeBlock* c = generatorCode(o))
                        code(c);
                    [[fallthrough]];
                default:
                    if (NativeState* st = o->embeddedState())
                        state(o, st);
                    break;
            }
        }

        BASE_ALWAYS_INLINE void look(detail::GCObject* c)
        {
            if (!isVmCell(c)) {
                if (cellKind(c) == CellKind::String) {
                    StringCell* const s = asStringCell(c);
                    s->setFlag(StringCell::kLogged, false);
                    s->trace([this](StringCell* part) { cell(asCell(part)); },
                             [this](void* text, std::size_t bytes) { storage(text, bytes); });
                }
                return;
            }
            __atomic_fetch_and(&headerOf(c)->gc, std::uint8_t(~kLoggedGc), __ATOMIC_RELAXED);
            switch (kindOf(c)) {
                case Kind::Object: object(reinterpret_cast<JSObject*>(c)); break;
                case Kind::Box: value(reinterpret_cast<Box*>(c)->value); break;
                case Kind::GetterSetter:
                    value(reinterpret_cast<GetterSetter*>(c)->getter);
                    value(reinterpret_cast<GetterSetter*>(c)->setter);
                    break;
            }
        }

        /// What an object that is looked at soon keeps outside its cell.
        BASE_ALWAYS_INLINE static void fetchMore(const detail::GCObject* c) noexcept
        {
            if (!isVmCell(c) || kindOf(c) != Kind::Object)
                return;
            const auto* const o = reinterpret_cast<const JSObject*>(c);
            if (o->slots)
                __builtin_prefetch(o->slots);
            if (o->cls() == ObjClass::Array)
                __builtin_prefetch(static_cast<const JSArray*>(o)->store);
        }

        /// Until this marker has nothing left (`Shared`: until none has). With `units` (not `Shared`): false when so many times
        /// 256 cells were not enough. A piece of a long array counts as 256.
        bool drain(unsigned units = 0)
        {
            std::uint32_t untilLook = 256;
            // A cell is fetched when it leaves the list and looked at some cells later: most are in no cache yet.
            constexpr unsigned kAhead = 24;
            detail::GCObject* ahead[kAhead] = {};
            unsigned at = 0;
            for (;;) {
                for (unsigned empty = 0; empty < kAhead;) {
                    detail::GCObject* next = nullptr;
                    if (!work.empty()) {
                        next = work.back();
                        work.pop_back();
                        __builtin_prefetch(next);
                        __builtin_prefetch(reinterpret_cast<const char*>(next) + 64);
                    }
                    if (const detail::GCObject* const near = ahead[(at + kAhead / 2) % kAhead])
                        fetchMore(near);
                    detail::GCObject* const c = std::exchange(ahead[at], next);
                    at = (at + 1) % kAhead;
                    if (!c) {
                        empty = next ? 0 : empty + 1;
                        continue;
                    }
                    empty = 0;
                    look(c);
                    if (--untilLook == 0) {
                        untilLook = 256;
                        offer();
                        if (units && --units == 0) {
                            std::copy_if(ahead, ahead + kAhead, std::back_inserter(work), [](detail::GCObject* left) { return left; });
                            return false;
                        }
                    }
                }
                if (!ranges.empty()) {
                    piece();
                    if (units && --units == 0)
                        return false;
                } else if constexpr (!Shared)
                    return true;
                else if (!t.take(work, ranges))
                    return true;
            }
        }
        /// The next values of a long array. Often the same few cells again and again (texts): each is marked once.
        void piece()
        {
            Range& r = ranges.back();
            const JSValue* p = r.at;
            const JSValue* const end = r.end - p > kPiece ? p + kPiece : r.end;
            if (end == r.end)
                ranges.pop_back();
            else if (r.at = end; Shared && r.end - end > kPiece && t.idle.load(std::memory_order_relaxed)) {
                const JSValue* const middle = end + (r.end - end) / 2;
                std::lock_guard<std::mutex> lock(t.mutex);
                t.sharedRanges.push_back({middle, std::exchange(r.end, middle)});
                t.waiting.fetch_add(1, std::memory_order_relaxed);
            }
            for (; p != end; ++p) {
                if (!p->isCell())
                    continue;
                std::uint64_t& last = seen[(p->bits >> 4) % 256];
                if (last != p->bits) {
                    last = p->bits;
                    cell(p->asCell());
                }
            }
        }
        void offer()
        {
            if (Shared && t.idle.load(std::memory_order_relaxed) && work.size() > 64)
                share();
        }
        /// Half of what waits here goes to the markers that have nothing. The older half: it leads to more.
        void share()
        {
            const std::size_t half = work.size() / 2;
            {
                std::lock_guard<std::mutex> lock(t.mutex);
                t.shared.insert(t.shared.end(), work.begin(), work.begin() + std::ptrdiff_t(half));
                t.waiting.fetch_add(half, std::memory_order_relaxed);
            }
            work.erase(work.begin(), work.begin() + std::ptrdiff_t(half));
        }
    };

    /// Something for a marker with nothing left; false when no marker has anything.
    bool take(GcList& work, Vec<Range>& ranges)
    {
        idle.fetch_add(1);
        for (unsigned spins = 0;; ++spins) {
            if (waiting.load(std::memory_order_relaxed) || idle.load() == markers.load()) {
                std::lock_guard<std::mutex> lock(mutex);
                if (!sharedRanges.empty()) {
                    ranges.push_back(sharedRanges.back());
                    sharedRanges.pop_back();
                    waiting.fetch_sub(1, std::memory_order_relaxed);
                    idle.fetch_sub(1);
                    return true;
                }
                if (!shared.empty()) {
                    const std::size_t n = std::min<std::size_t>(shared.size(), std::max<std::size_t>(64, shared.size() / 4));
                    work.assign(shared.end() - std::ptrdiff_t(n), shared.end());
                    shared.resize(shared.size() - n);
                    waiting.fetch_sub(n, std::memory_order_relaxed);
                    idle.fetch_sub(1);
                    return true;
                }
                if (idle.load() == markers.load())
                    done.store(true);
            }
            if (done.load())
                return false;
            if (spins > 64)
                std::this_thread::yield();
        }
    }

    static bool dead(void*, JSValue v) { return v.isCell() && !ContextImpl::markedCell(v.asCell()); }
    static bool deadMinor(void*, JSValue v)
    {
        if (!v.isCell())
            return false;
        detail::GCObject* const c = v.asCell();
        if (TraceHeap::holds(c))
            return !TraceHeap::marked(c);
        return ContextImpl::isTracedCell(c) && !cellMarked(c);
    }

    // ---- roots ----

    /// What the blocks hold when all count as in use (`codeStays`), its memory fetched ahead: some places of their table at a time.
    template <class M>
    void code(M& m)
    {
        constexpr std::size_t kPlaces = 1024;
        for (std::size_t from; (from = codeAt.fetch_add(kPlaces, std::memory_order_relaxed)) < vm.codeByUid_.places();)
            code(m, from, from + kPlaces);
    }
    template <class M>
    void code(M& m, std::size_t from, std::size_t to)
    {
        constexpr unsigned kAhead = 64;
        CodeBlock* ahead[kAhead] = {};
        unsigned at = 0;
        const auto step = [&](CodeBlock* next) {
            if (next) {
                __builtin_prefetch(next);
                __builtin_prefetch(&next->consts);
                __builtin_prefetch(&next->elemCaches);
            }
            if (CodeBlock* const near = ahead[(at + kAhead / 2) % kAhead])
                for (const void* p : {static_cast<const void*>(near->consts.begin()), static_cast<const void*>(near->atoms.begin()),
                                      static_cast<const void*>(near->elemCaches.begin()), static_cast<const void*>(near->tier2)})
                    __builtin_prefetch(p);
            CodeBlock* const c = std::exchange(ahead[at], next);
            at = (at + 1) % kAhead;
            if (!c)
                return;
            __atomic_store_n(&c->markedAt, epoch, __ATOMIC_RELAXED);
            m.holds(c);
            for (CodeBlock* child : c->children)
                if (child->flags & CodeBlock::kSmall)
                    m.code(child);
            m.offer();
        };
        vm.codeByUid_.forEach(from, to, [&](std::uint64_t, CodeBlock* c) { step(c); });
        for (unsigned k = 0; k < kAhead; ++k)
            step(nullptr);
    }

    void listOutside()
    {
        const auto add = [this](const void* p, std::size_t bytes, detail::GCObject* owner) {
            const auto at = reinterpret_cast<std::uintptr_t>(p);
            if (p && bytes > TraceHeap::kMaxSmall)
                outside.push_back(Outside{at, at + bytes, owner});
        };
        const std::size_t largeFrom = minor ? std::min(ctx.largeTracedOld_, ctx.largeTraced_.size()) : 0;
        for (std::size_t i = largeFrom; i < ctx.largeTraced_.size(); ++i) {
            detail::GCObject* const c = ctx.largeTraced_[i];
            add(c, ContextImpl::cellBytesOf(c), c);
        }
        const std::size_t ownersFrom = minor ? std::min(ctx.ownersOld_, ctx.owners.size()) : 0;
        for (std::size_t i = ownersFrom; i < ctx.owners.size(); ++i) {
            detail::GCObject* const c = ctx.owners[i];
            if (cellKind(c) == CellKind::String) {
                asStringCell(c)->trace([](StringCell*) {}, [&](void* text, std::size_t bytes) { add(text, bytes, c); });
                if (const ExternalText* of = asStringCell(c)->external())  // (a `StringView` of it keeps it too)
                    add(of->data, of->charged, c);
            }
        }
        const std::size_t finFrom = minor ? std::min(vm.finalizableOld_, vm.finalizable_.size()) : 0;
        for (std::size_t i = finFrom; i < vm.finalizable_.size(); ++i) {
            detail::GCObject* const c = vm.finalizable_[i];
            auto* o = reinterpret_cast<JSObject*>(c);
            if (o->slots && !o->slotsHeader()->pad)
                add(o->slotsHeader(), sizeof(SlotsHeader) + 8u * std::size_t(o->slotsHeader()->capacity), c);
            if (hasElems(o)) {
                if (auto* a = static_cast<JSArray*>(o); a->ownsElems()) {
                    const JSArray::StoreBlock b = a->storeBlock();
                    add(b.at, b.bytes, c);
                }
            } else if (o->cls() == ObjClass::TypedArray) {
                if (auto* a = static_cast<JSTypedArray*>(o); a->ownsBytes())
                    add(a->data, a->ownBytes(), c);
            } else if (o->cls() == ObjClass::ArrayBuffer) {
                if (Rare* r = o->rare(); r && r->ext)
                    add(static_cast<BufferState*>(r->ext)->data, static_cast<BufferState*>(r->ext)->capacity, c);
            }
        }
        std::sort(outside.begin(), outside.end(), [](const Outside& a, const Outside& b) { return a.from < b.from; });
    }

    /// What a realm holds, field by field. A new field of `RealmState` that holds a cell must be here, or be a cache that
    /// `sweepCaches` empties: nothing else marks it.
    template <class M>
    void realm(M& m, RealmState& s)
    {
        // (Caches of shapes: their prototypes are not kept for them.)
        std::fill(std::begin(s.pristineGenerators), std::end(s.pristineGenerators), PristineGenerator{});
        for (JSObject* p : s.errorProtos)
            m.pointer(p);
        m.pointer(s.global);
        static_assert(sizeof(Intrinsics) % sizeof(JSObject*) == 0, "Intrinsics has pointers to objects only");
        auto* const protos = reinterpret_cast<JSObject**>(&s.protos);
        for (std::size_t i = 0; i < sizeof(Intrinsics) / sizeof(JSObject*); ++i)
            m.pointer(protos[i]);
        for (const JSValue v : {s.origArrayValues, s.origTypedValues, s.origIteratorNext, s.origStringIterator, s.origGeneratorNext,
                                s.origGeneratorReturn, s.origIteratorSelf, s.origAsyncGenNext, s.origAsyncIteratorSelf, s.regexpCtor,
                                s.regexpExec, s.promiseCtor, s.arrayConstructor, s.legacyInput, s.legacyText, s.legacyRegExp, s.intl,
                                s.temporal, s.arraySpecies, s.typedSpecies, s.promiseThen, s.promiseSpecies, s.promiseResolveFn,
                                s.promiseWithResolversFn, s.functionApplyFn})
            m.value(v);
        for (JSValue v : s.origNativeNext)
            m.value(v);
        for (JSValue v : s.regexpTakers)
            m.value(v);
        for (JSValue v : s.typedCtors)
            m.value(v);
        for (JSValue v : s.scriptCallbacks)
            m.value(v);
        for (JSValue v : s.scriptHelpers)
            m.value(v);
        for (JSValue v : s.scriptBuiltins)
            m.value(v);
        for (JSValue v : s.tableIterators)
            m.value(v);
        for (auto* const keys : {&s.lexicalKeys, &s.hostKeys})
            for (auto& [name, key] : *keys) {
                m.pointer(name);
                m.pointer(key);
            }
        for (const RegExpSlot& r : s.regexpSlots) {
            m.value(r.value);
            m.pointer(r.owner);
            m.pointer(r.key);
        }
        for (const RegExpLiteral& l : s.regexpLiterals) {
            m.value(l.pattern);
            m.value(l.flags);
            m.value(l.shared);
        }
        for (const auto& entry : s.hostBindings) {
            m.pointer(entry.second.first);
            m.pointer(entry.second.second);
        }
        for (JSObject* p : s.ctorProtos)
            m.pointer(p);
    }

    /// The same for the VM's own fields.
    template <class M>
    void fields(M& m)
    {
        for (const JSValue v : {vm.exception, vm.lazyStack, vm.newTarget, vm.noNext, vm.becameGenerator, vm.asyncContext})
            m.value(v);
        static_assert(sizeof(Atoms) % sizeof(Key) == 0, "Atoms has keys only");
        auto* const names = reinterpret_cast<Key*>(&vm.atoms);
        for (std::size_t i = 0; i < sizeof(Atoms) / sizeof(Key); ++i)
            m.pointer(names[i]);
        for (JSValue v : vm.typeofNames)
            m.value(v);
        for (JSValue v : vm.smallStrings)
            m.value(v);
        for (Key k : vm.wordNames)
            m.pointer(k);
        for (Key k : vm.smallIndexKeys)
            m.pointer(k);
        for (const VM::TrapKey& t : vm.trapKeys)
            m.pointer(t.key);
        m.pointer(vm.jsonToJson);
        m.pointer(vm.namingSymbol);
        m.pointer(vm.symbolsName);
        // Small caches of names and short texts.
        for (const VM::Cut& c : vm.cuts)
            m.pointer(c.key);
        for (const VM::BoundName& b : vm.boundNames) {
            m.pointer(b.of);
            m.pointer(b.name);
        }
        for (const VM::TagText& t : vm.tagTexts) {
            m.value(t.tag);
            m.value(t.text);
        }
        for (const VM::ShapeKeys& k : vm.shapeKeys)
            m.pointer(k.names);
        for (const VM::JsonStep& step : vm.jsonSteps)
            m.pointer(step.key);
        for (Box* b : vm.closureBoxes)
            m.pointer(b);
        // (A native function sets it as it is entered: with nothing under way it names a call that is over.)
        if (vm.frameTop != vm.frameBase || ctx.callDepth || vm.runningJobs_ || ctx.activeEngine != EngineKind::None)
            m.pointer(vm.nativeCallee);
        else
            vm.nativeCallee = nullptr;
    }

    template <class M>
    SCRIPT_NO_ASAN void machineStack(M& m, const void* from)
    {
        const std::uintptr_t low = reinterpret_cast<std::uintptr_t>(from) & ~std::uintptr_t(7);
        // Up to where the host entered the engine. The host's own frames hold values, which have counts, and words that nothing has
        // written for long: one of those that names a cell by chance would keep all that hangs on it.
        std::uintptr_t high = reinterpret_cast<std::uintptr_t>(ctx.stackTop);
        if (!high)
            high = nativeStackCeiling();
        if (high > low)
            m.words(reinterpret_cast<const void*>(low), high - low);
        for (const LocalStorage* s = localStorage; s; s = s->next)
            m.words(s + 1, s->bytes);
    }

    template <class M>
    void roots(M& m)
    {
        ctx.dropHeld();
        for (detail::GCObject* c : ctx.held)
            m.cell(c);

        // The VM itself: whatever it keeps in a field of its own.
        std::fill(std::begin(vm.rootHits_), std::end(vm.rootHits_), RootHit{});
        vm.textFunction = nullptr;
        vm.functionText = JSValue::undefined();
        for (TextPlan& p : vm.textPlans) {
            if (p.validity)
                vm.releaseValidity(p.validity);
            p = TextPlan{};
        }
        vm.forgetSupers();
        vm.forgetInstances();
        vm.instanceNumbers.clear();
        std::fill(std::begin(vm.ownNames), std::end(vm.ownNames), VM::OwnName{});
        // (JSON.parse's texts hold a place in its source and the string made there, both of which may be large.)
        std::fill(std::begin(vm.jsonTexts), std::end(vm.jsonTexts), VM::JsonText{});
        // (The joins seen keep up to as many strings as they have places.)
        std::fill(std::begin(vm.joinsSeen), std::end(vm.joinsSeen), VM::JoinSeen{});
        std::size_t split = 0;  // (units of the texts that were split: 1 MB at most)
        for (VM::SplitHit& hit : vm.splitHits) {
            if (!hit.text.bits)
                continue;
            if (!std::exchange(hit.again, false)) {
                hit = {};
                continue;
            }
            const std::size_t units = hit.text.isCell() ? asStringCell(hit.text.asCell())->length : 0;
            if (units > (std::size_t(1) << 18) || split + units > (std::size_t(1) << 19)) {
                hit = {};
                continue;
            }
            split += units;
            m.value(hit.text);
            m.word(hit.separator.bits);  // (a string, or the number of a RegExp's pattern)
            m.pointer(hit.pieces);
        }
        fields(m);
        realm(m, vm);
        for (RealmSlot& slot : vm.realms_)
            if (slot.state)
                realm(m, *slot.state);

        JSValue* const top = vm.liveTop();
        m.words(vm.stackBase, std::size_t(top - vm.stackBase) * sizeof(JSValue));
        // (What is above names cells that may go now.)
        for (JSValue* r = top; r < vm.stackInit; ++r)
            *r = JSValue::undefined();
        for (Frame* f = vm.frameBase; f < vm.frameTop; ++f) {
            m.pointer(f->fn);
            // Compiled code does not write these for a function that reads neither: they may be of a frame that is gone.
            static_assert(offsetof(Frame, gen) == offsetof(Frame, newTarget) + sizeof(JSValue), "");
            m.words(&f->newTarget, 2 * sizeof(JSValue));
            if (f->code) {
                if (minor)
                    m.holds(f->code);
                else
                    m.code(f->code);
            }
        }

        std::size_t kept = 0;  // (units of results: 1 MB at most)
        for (std::size_t k = 0; vm.replaceHits && k < kReplaceHits; ++k) {
            ReplaceHit& hit = vm.replaceHits[k];
            if (!std::exchange(hit.again, false))
                continue;
            const JSValue result = JSValue::raw(hit.result);
            const std::size_t size = asStringCell(result.asCell())->length;
            if (kept + size <= std::size_t(1) << 19)
                kept += size, m.value(result);
        }

        for (MicroJob& job : vm.jobs) {
            m.value(job.a);
            m.value(job.b);
            m.value(job.c);
        }
        for (JSValue& v : vm.jobContexts)
            m.value(v);
        for (JSValue v : vm.rejectedUnhandled)
            m.value(v);
        for (std::uint32_t i = 0; i < vm.hostArgDepth; ++i)
            m.words(vm.hostArgs[i]->data(), vm.hostArgs[i]->size() * sizeof(JSValue));
        for (Box* b : vm.boxScratch)
            m.word(reinterpret_cast<std::uintptr_t>(b));
        for (const NumberText& n : vm.numberTexts)
            m.pointer(n.text);
        for (const NumberText& n : vm.numberNames)
            m.pointer(n.text);
        for (const KeyOnce& k : vm.keyOnce)
            m.pointer(k.key);
        for (const ForInNames& e : vm.forInNames) {
            for (Key k : e.names)
                m.pointer(k);
            m.value(e.keys);
        }
        for (const auto& e : vm.jsonShapes)
            for (Key k : e->names)
                m.pointer(k);
        for (Key* chunk : vm.indexKeyChunks)
            if (chunk)
                m.words(chunk, kSmallIndexKeys * sizeof(Key));
        for (const ImageStrings* s : vm.imageStrings)
            for (Key k : s->keys)
                m.pointer(k);
        if (!minor || vm.megaDirty_) {
            if (vm.megaRead)
                for (std::uint32_t i = 0; i < VM::kMegaPlaces; ++i)
                    m.pointer(vm.megaRead->entry[i].key);
            if (vm.megaStores)
                for (std::uint32_t i = 0; i < VM::kMegaPlaces; ++i)
                    m.pointer(vm.megaStores[i].key);
            vm.megaDirty_ = false;
        }

        if (minor) {
            for (const std::uint32_t id : vm.youngShapes_) {
                const std::uint32_t idx = id & kShapeIndexMask;
                if (idx < vm.shapeCount_)
                    if (const Shape* const s = vm.shapeTable_[idx]; s && !(s->flags & Shape::kRoot))
                        m.pointer(s->key);
            }
            vm.youngShapes_.clear();
            for (const std::uint64_t uid : vm.dirtyCodeUids_) {
                if (CodeBlock* const c = vm.codeByUid(uid)) {
                    c->tries.codeDirty = false;
                    m.holds(c);
                    for (CodeBlock* const child : c->children)
                        if (child->flags & CodeBlock::kSmall)
                            m.holds(child);
                }
            }
            return;
        }
        vm.youngShapes_.clear();
        for (const std::uint64_t uid : vm.dirtyCodeUids_)
            if (CodeBlock* const c = vm.codeByUid(uid))
                c->tries.codeDirty = false;
        vm.dirtyCodeUids_.clear();

        for (std::uint32_t id = 1; id < vm.shapeCount_; ++id) {
            if (id + 64 < vm.shapeCount_)
                __builtin_prefetch(vm.shapeTable_[id + 64]);
            if (const Shape* s = vm.shapeTable_[id]; s && !(s->flags & Shape::kRoot))
                m.pointer(s->key);
        }
        if (codeStays)
            return;  // (`code`)
        // Code that something other than code holds: what is left of the counts without those of the blocks to each other.
        const auto each = [this](auto&& visit) { vm.codeByUid_.forEach([&](std::uint64_t, CodeBlock* c) { visit(c); }); };
        each([](CodeBlock* c) { M::heldBy(c, [](CodeBlock* other) { --other->refs; }); });
        each([&](CodeBlock* c) {
            if (c->refs)
                m.code(c);
        });
        each([](CodeBlock* c) { M::heldBy(c, [](CodeBlock* other) { ++other->refs; }); });
    }

    // ---- weak tables ----

    /// What the tables in use keep: a value under a key that is in use. Again while that finds more.
    template <class M>
    void weak(M& m)
    {
        Vec<JSValue> held;
        for (;;) {
            m.drain();
            tables.insert(tables.end(), m.found.begin(), m.found.end());
            m.found.clear();
            for (std::size_t i = 0; i < tables.size(); ++i) {
                held.clear();
                stateOf(tables[i])->values(held);
                const auto isDead = minor ? &deadMinor : &dead;
                for (std::size_t k = 0; k + 1 < held.size(); k += 2)
                    if (!isDead(nullptr, held[k]))
                        m.value(held[k + 1]);
            }
            for (const SavedArg& s : vm.savedArgs_)
                if (TraceHeap::marked(s.args))
                    m.value(s.value);
            if (m.work.empty() && m.ranges.empty() && m.found.empty())
                return;
        }
    }
    static NativeState* stateOf(detail::GCObject* c) noexcept
    {
        auto* o = reinterpret_cast<JSObject*>(c);
        Rare* r = o->rare();
        return r && r->ext ? r->ext : o->embeddedState();
    }

    // ---- the whole ----

    SCRIPT_NO_ASAN BASE_NOINLINE void markMinor(bool stack, const void* here)
    {
        listOutside();
        heap.beginMinorMark();
        Marker<false> m(*this);
        detail::GCObject** const remBegin = vm.remembered_.data();
        detail::GCObject** const remStop = vm.remBump;
        for (detail::GCObject** p = remBegin; p < remStop; ++p)
            m.look(*p);
        vm.resetRemembered();
        roots(m);
        if (stack)
            machineStack(m, here);
        m.drain();
        weak(m);
    }

    /// here: where the scan of the machine stack begins; what lies below it is the collector's own.
    SCRIPT_NO_ASAN BASE_NOINLINE void mark(bool stack, const void* here)
    {
        vm.resetRemembered();
        ctx.unmarkOldLargeTraced();
        listOutside();
        heap.beginMark();
        Marker<false> m(*this);
        const unsigned helpers = ctx.options.helperThreads;
        std::size_t much = 4096;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (ctx.gcStress)
            much = 0;
#endif
        if (helpers && codeStays && vm.codeByUid_.places() >= much) {
            together = true;
            stackFrom = stack ? here : nullptr;
            markers = 1;
            runWithHelpers(helpers, &Tracer::markShared, this);
            weak(m);
            return;
        }
        roots(m);
        if (stack)
            machineStack(m, here);
        if (codeStays)
            code(m);
        if (!m.drain(helpers ? kAlone : 0)) {
            shared.swap(m.work);
            sharedRanges.swap(m.ranges);
            waiting = shared.size() + sharedRanges.size();
            markers = 1;
            runWithHelpers(helpers, &Tracer::markShared, this);
        }
        weak(m);
    }
    /// One marker of several, until nothing is left. first: the collection's own thread.
    static void markShared(void* tracer, bool first)
    {
        Tracer& t = *static_cast<Tracer*>(tracer);
        Marker<true> m(t);
        if (!first) {
            std::lock_guard<std::mutex> lock(t.mutex);
            if (t.done.load())
                return;
            ++t.markers;
        } else if (t.together) {
            t.roots(m);
            if (t.stackFrom)
                t.machineStack(m, t.stackFrom);
        }
        if (t.together)
            t.code(m);
        m.drain();
        std::lock_guard<std::mutex> lock(t.mutex);
        t.tables.insert(t.tables.end(), m.found.begin(), m.found.end());
    }

    /// The caches that do not keep what they name: what has no mark leaves them.
    void sweepCaches() noexcept
    {
        const auto ofRealm = [](RealmState& s) noexcept {
            for (const JSObject*& p : s.adderProto)
                if (p && !TraceHeap::marked(p))
                    p = nullptr;
            if (s.dateProto && !TraceHeap::marked(s.dateProto))
                s.dateProto = nullptr;
            for (JSObject*& p : s.typedLengthProto)
                if (p && !TraceHeap::marked(p))
                    p = nullptr;
            for (RealmState::SpeciesHit& h : s.speciesHits)
                if (h.proto && !TraceHeap::marked(h.proto))
                    h = {};
        };
        ofRealm(vm);
        for (RealmSlot& slot : vm.realms_)
            if (slot.state)
                ofRealm(*slot.state);
        for (VM::ForInProto& p : vm.forInProtos)
            if (p.object && !TraceHeap::marked(p.object))
                p = {};
        for (VM::InstanceEntry& e : vm.instanceCache)
            if (e.want && !TraceHeap::marked(e.want)) {
                if (e.validity)
                    vm.releaseValidity(e.validity);
                e = {};
            }
        if (vm.unitCount.whole && !ContextImpl::markedCell(vm.unitCount.whole))
            vm.unitCount = {};
        for (VM::StackSeen& s : vm.stacksSeen)
            if (s.text.isCell() && !ContextImpl::markedCell(s.text.asCell()))
                s = {};
        for (TrapSet& s : vm.trapSets) {
            if (!s.shape)
                continue;
            for (TrapSet::Slot& t : s.slot)
                if (t.known && ((t.holder && !TraceHeap::marked(t.holder)) || (t.validity && !t.validity->valid))) {
                    if (t.validity)
                        vm.releaseValidity(t.validity);
                    t = {};
                }
        }
        for (AccessorEntry& e : vm.accessors) {
            if (!e.shape)
                continue;
            if ((e.key && !ContextImpl::markedCell(e.key)) || (e.holder && !TraceHeap::marked(e.holder)) ||
                (e.validity && !e.validity->valid)) {
                if (e.validity)
                    vm.releaseValidity(e.validity);
                if (e.key)
                    detail::decRef(e.key);
                e = {};
            }
        }
    }

    /// With the marks made: whatever names a cell that has none forgets it, and what such cells own goes.
    void sweep() noexcept
    {
        sweepCaches();
        const auto isDead = minor ? &deadMinor : &dead;
        for (detail::GCObject* c : tables)
            stateOf(c)->dropEntries(isDead, nullptr);
        for (std::size_t k = 0; k < vm.savedArgs_.size();) {
            if (TraceHeap::marked(vm.savedArgs_[k].args)) {
                ++k;
                continue;
            }
            vm.savedArgs_[k] = vm.savedArgs_.back();
            vm.savedArgs_.pop_back();
        }
        for (std::size_t k = 0; vm.replaceHits && k < kReplaceHits; ++k) {
            ReplaceHit& hit = vm.replaceHits[k];
            for (const std::uint64_t cell : {hit.text, hit.with, hit.result})
                if (hit.text && isDead(nullptr, JSValue::raw(cell)))
                    hit = {};
        }
        const auto forget = [](CodeBlock* c) {
            if (c->only && !TraceHeap::marked(c->only))
                c->only = nullptr;
        };
        if (minor) {
            for (const std::uint64_t uid : vm.dirtyCodeUids_)
                if (CodeBlock* const c = vm.codeByUid(uid)) {
                    forget(c);
                    for (CodeBlock* const child : c->children)
                        if (child->flags & CodeBlock::kSmall)
                            forget(child);
                }
            vm.dirtyCodeUids_.clear();
        } else {
            vm.codeByUid_.forEach([&](std::uint64_t, CodeBlock* c) {
                forget(c);
                for (CodeBlock* child : c->children)
                    if (child->flags & CodeBlock::kSmall)
                        forget(child);
            });
        }
        for (CodeBlock* c : vm.orphanCode_)
            forget(c);

        for (std::size_t i = 0; i < vm.settling_.size();) {
            auto& [base, first] = vm.settling_[i];
            if (base->proto && !TraceHeap::marked(base->proto)) {  // (its trees go too)
                vm.settling_[i] = std::move(vm.settling_.back());
                vm.settling_.pop_back();
                continue;
            }
            for (JSObject*& o : first.made)
                if (o && !TraceHeap::marked(o))
                    o = nullptr;
            ++i;
        }

        // The views that die leave the lists of the buffers that live.
        std::size_t viewed = 0;
        for (detail::GCObject* c : vm.viewed_)
            if (TraceHeap::marked(c))
                if (ViewList& views = static_cast<BufferState*>(reinterpret_cast<JSObject*>(c)->rare()->ext)->views; views.keep([](JSTypedArray* t) { return TraceHeap::marked(t); }))
                    vm.viewed_[viewed++] = c;
        vm.viewed_.resize(viewed);

        std::size_t kept = minor ? std::min(vm.finalizableOld_, vm.finalizable_.size()) : 0;
        for (std::size_t i = kept; i < vm.finalizable_.size(); ++i) {
            detail::GCObject* const c = vm.finalizable_[i];
            if (TraceHeap::marked(c)) {
                vm.finalizable_[kept++] = c;
                continue;
            }
            finalize(vm, reinterpret_cast<JSObject*>(c));
        }
        vm.finalizable_.resize(kept);
        vm.finalizableOld_ = kept;
        vm.sweepSymbolRegistry();
        ctx.sweepTraced(minor);
        if (!minor) {
            vm.freeDeadCode(vm.deadCode_.size());
            vm.freeOrphanCode(false);
        }
        const bool hadDeadRoots = !vm.deadRoots_.empty();
        vm.retireDeadShapes();
        if (!minor || hadDeadRoots) {
            for (TrapSet& s : vm.trapSets) {
                if (!s.shape)
                    continue;
                const Shape* const sh = vm.shapeById(s.shape);
                if (!sh || sh->id != s.shape)
                    vm.clearTrapSet(s);
            }
            for (AccessorEntry& e : vm.accessors) {
                if (!e.shape)
                    continue;
                const Shape* const sh = vm.shapeById(e.shape);
                if (!sh || sh->id != e.shape) {
                    if (e.validity)
                        vm.releaseValidity(e.validity);
                    if (e.key)
                        detail::decRef(e.key);
                    e = {};
                }
            }
        }
    }
};

std::uint16_t VM::nextMarkEpoch() noexcept
{
    if (++markEpoch_)
        return markEpoch_;
    // Round once: no block says it was found by the collections to come.
    const auto forget = [](CodeBlock* c) {
        c->markedAt = 0;
        if (!(c->flags & CodeBlock::kSmall))
            for (CodeBlock* child : c->children)
                child->markedAt = 0;
    };
    codeByUid_.forEach([&](std::uint64_t, CodeBlock* c) { forget(c); });
    for (CodeBlock* c : orphanCode_)
        forget(c);
    return markEpoch_ = 1;
}

void VM::releaseDeadStates() noexcept
{
    // (A host's finalizer may come back into the VM: the list is taken first.)
    internal::Vec<NativeState*> gone;
    gone.swap(deadStates_);
    for (NativeState* s : gone) {
        s->clear(*this);
        delete s;
    }
}

void VM::rememberSlow(detail::GCObject* cell) noexcept
{
    const std::size_t used = std::size_t(remBump - remembered_.data());
    const std::size_t nextCap = remembered_.empty() ? 1024 : remembered_.size() * 2;
    try {
        remembered_.resize(nextCap);
        remembered_[used] = cell;
        remBump = remembered_.data() + used + 1;
        remEnd = remembered_.data() + remembered_.size();
    } catch (...) {
        remOverflow = true;
    }
}

extern "C" SCRIPT_JIT_ABI void scriptVmRememberGrow(VM* vm, detail::GCObject* cell) noexcept
{
    vm->rememberSlow(cell);
}

void VM::dirtyCode(CodeBlock* code) noexcept
{
    if (!code)
        return;
    while ((code->flags & CodeBlock::kSmall) && code->parent)
        code = code->parent;
    if (code->tries.codeDirty)
        return;
    try {
        dirtyCodeUids_.push_back(code->uid);
        code->tries.codeDirty = true;
    } catch (...) {
        remOverflow = true;
    }
}

void VM::noteYoungShape(std::uint32_t id) noexcept
{
    try {
        youngShapes_.push_back(id);
    } catch (...) {
        remOverflow = true;
    }
}

void VM::collectMinor() noexcept
{
    if (tearingDown || ctx.noCollect)
        return;
    if (remOverflow || ctx.traced->cantMinor()) {
        collect(true);
        return;
    }
    ++collections;
    lastCollectMinor_ = true;
    const ContextImpl::NoCollectScope only(ctx);
    const bool stack = !ctx.askedByHost || frameTop != frameBase || ctx.callDepth || runningJobs_ ||
                       ctx.activeEngine != EngineKind::None;
    if (stack)
        releaseRetiredCodeOffStack();
    else
        releaseRetiredCode();
    {
        Tracer t(*this, false, true);
        std::jmp_buf registers{};
        setjmp(registers);
        t.markMinor(stack, &registers);
#if defined(__GNUC__)
        __asm__ volatile("" : : "r"(&registers), "r"(__builtin_frame_address(0)) : "memory");
#endif
        t.sweep();
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (ctx.gcStress)
            ctx.traced->scribbleMinor();
#endif
        const std::uint64_t before = ctx.tracedBytes_;
        ctx.traced->endMinorMark();
        ctx.gcFreed += ctx.traced->freedCells();
        ctx.tracedBytes_ = ctx.traced->liveBytes();
        ctx.heapBytes = ctx.heapBytes - before + ctx.tracedBytes_;
    }
    releaseDeadStates();
    afterCollect();
    lastCollectMinor_ = false;
}

void VM::collect(bool paced) noexcept
{
    if (tearingDown || ctx.noCollect)
        return;
    lastCollectMinor_ = false;
    ++collections;
    const ContextImpl::NoCollectScope only(ctx);
    // Brought by the growth of the heap, not by the time that passed: what the program fills it fills again soon.
    const bool again = paced && ctx.heapBytes >= ctx.nextGcBytes && sys::monotonicNs() - ctx.lastCollectNs_ < ContextImpl::kCollectIntervalNs;
    // Asked for by the host with nothing of the engine under it: the machine stack holds nothing of ours, and what it has
    // of calls that are over would keep garbage.
    const bool stack = paced || !ctx.askedByHost || frameTop != frameBase || ctx.callDepth || runningJobs_ ||
                       ctx.activeEngine != EngineKind::None;
    // Code taken out of use goes first: it would keep the values it was made with.
    if (stack)
        releaseRetiredCodeOffStack();
    else
        releaseRetiredCode();
    {
        Tracer t(*this, !paced || ctx.trimsNow);
        // The registers of this function's callers that a call keeps, on the stack. (Cleared first: `setjmp` leaves parts of it
        // as they were, and an old pointer there would keep garbage.)
        std::jmp_buf registers{};
        setjmp(registers);
        t.mark(stack, &registers);
#if defined(__GNUC__)
        // (The frame's address: it makes this function save the frame pointer, which `setjmp` keeps in a changed form on x86-64.)
        __asm__ volatile("" : : "r"(&registers), "r"(__builtin_frame_address(0)) : "memory");
#endif
        t.sweep();
        const std::uint64_t before = ctx.tracedBytes_;
        ctx.traced->endMark(ctx.trimsNow, again);
        ctx.gcFreed += ctx.traced->freedCells();
        ctx.tracedBytes_ = ctx.traced->liveBytes();
        ctx.heapBytes = ctx.heapBytes - before + ctx.tracedBytes_;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (ctx.gcStress)
            ctx.traced->scribble();
#endif
    }
    std::size_t kept = 0;
    GcList gone;
    for (detail::GCObject* c : foreign_) {
        if (cellMarked(c) || detail::cellCount(c) > 1) {
            setCellMarked(c, false);
            foreign_[kept++] = c;
        } else {
            gone.push_back(c);
        }
    }
    foreign_.resize(kept);
    for (detail::GCObject* c : gone) {
        setCellListed(c, false);
        ::script::detail::decRef(c);
    }
    releaseDeadStates();
    afterCollect();
}

}  // namespace vm
}  // namespace internal
}  // namespace script
