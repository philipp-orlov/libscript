// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Allocating, sizing and destroying the cells of the new family. There are no virtual functions: each of these is a
// switch on the cell's kind and class.
#include <algorithm>
#include <cassert>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "script/internal/vm/census.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/image.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "builtins_util.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

[[noreturn]] void fatalAddress(const void* p)
{
    std::fprintf(stderr,
                 "libscript: the heap returned %p, above 2^47, where the vm core cannot name it (a pointer is a value as "
                 "it stands). Reserve address space below that limit before the first context (LC-1).\n",
                 p);
    std::abort();
}

}  // namespace

// ---------------------------------------------------------------- allocation ---

void* VM::allocCellSlow(std::size_t bytes, Kind kind, ObjClass cls, std::uint8_t aux)
{
    if (bytes > mem::LocalHeap::kMaxSmall) [[unlikely]]
        throw Error(ErrorCode::OutOfMemory, "a cell of the vm core is larger than the heap's small limit");
    // Cells left to free (`Options::freeBudget`): some of them first.
    if (!deferredFree_.empty() && !destroying_ && !ctx.tearingDown) [[unlikely]] {
        ++immediate_;
        freeDeferred(ctx.options.freeBudget);
        --immediate_;
    }
    // The zero-count table is full (`deferred`), or the young list: what no frame holds goes.
    if (deferred && ((zctCount() >= zctLimit_ && zctCount()) || (young && youngTop_ == youngEnd_)) && !destroying_ &&
        !immediate_ && !ctx.tearingDown) [[unlikely]]
        scanZct();
    ctx.maybeCollect();
    // The context's budget counts heap bytes, which the buffers of arrays and strings do not add to: a program that makes
    // little garbage of cells with large buffers would hold on to a lot of memory. Cells are counted as well.
    if (liveCells >= cellBudget_ && deferredFree_.empty() && !ctx.tearingDown && !ctx.destroying &&
        !(freeHeldBack() && liveCells < cellBudget_)) [[unlikely]] {
        // A minor collection frees young cycles only; once the cells have more than doubled since a whole look, take one.
        const bool full = liveCells > cellsAfterFull_ * 2 + std::max(kMinCellBudget, ctx.gcCellRoom() * 4);
        if (ctx.options.cycles == Context::Options::Cycles::Auto)
            ctx.collectCycles(!full, true);
        if (liveCells >= cellBudget_)  // the collection did not run its engine's part
            cellBudget_ = liveCells * 2;
    }
    ctx.reserve(bytes);
    void* memory = heap.allocate(bytes);
    if (reinterpret_cast<std::uintptr_t>(memory) + bytes > kAddressLimit) [[unlikely]]
        fatalAddress(memory);
    auto* h = static_cast<CellHeader*>(memory);
    h->shape = kNoShape;
    h->cls = std::uint8_t(cls);
    h->flags = cellflags::kYoung;
    h->aux = aux;
    h->kind = std::uint8_t(0x80 | std::uint8_t(kind));
    h->rc = 1;
    h->gc = 0;
    ctx.heapBytes += bytes;
    ownedBytes_ += bytes;
    ctx.totalAllocated += bytes;
    ++ctx.liveObjects;
    ++liveCells;
    SCRIPT_VM_CENSUS(OldCells);
    return memory;
}

void* VM::allocPayload(std::size_t bytes)
{
    ctx.reserve(bytes);
    void* p = PoolAlloc<std::uint8_t>().allocate(bytes);
    ctx.heapBytes += bytes;
    ownedBytes_ += bytes;
    ctx.totalAllocated += bytes;
    if (bytes >= kLargeCell) [[unlikely]]
        noteLarge(bytes);
    return p;
}

/// A large payload or a large cell in the zero-count table: the scan does not wait for the table to fill.
void VM::noteLarge(std::size_t bytes) noexcept
{
    largeSinceScan_ += bytes;
    if (deferred && largeSinceScan_ >= kLargeScan && zctCount() && !immediate_) {
        zctLimit_ = std::min(zctLimit_, zctCount());
        noteZct();
    }
}

void VM::chargeExternal(std::size_t bytes)
{
    ctx.reserve(bytes);
    ctx.heapBytes += bytes;
    ctx.totalAllocated += bytes;
    if (bytes >= kLargeCell) [[unlikely]]
        noteLarge(bytes);
}

void VM::unchargeExternal(std::size_t bytes) noexcept { ctx.heapBytes -= bytes; }

void VM::freePayload(void* p, std::size_t bytes) noexcept
{
    PoolAlloc<std::uint8_t>().deallocate(static_cast<std::uint8_t*>(p), bytes);
    ctx.heapBytes -= bytes;
    ownedBytes_ -= bytes;
}

void* VM::regrowPayload(void* p, std::size_t oldBytes, std::size_t newBytes)
{
    if (newBytes > oldBytes)
        ctx.reserve(newBytes - oldBytes);
    void* q = payload_cache::regrow(p, oldBytes, newBytes);
    if (!q)
        return nullptr;
    ctx.heapBytes += newBytes;
    ctx.heapBytes -= oldBytes;
    ownedBytes_ += newBytes;
    ownedBytes_ -= oldBytes;
    if (newBytes > oldBytes)
        ctx.totalAllocated += newBytes - oldBytes;
    return q;
}

void VM::disownPayload(std::size_t bytes) noexcept
{
    ctx.heapBytes -= bytes;
    ownedBytes_ -= bytes;
}

// -------------------------------------------------------------------- sizes ---

std::size_t cellBytesOf(const detail::GCObject* cell) noexcept
{
    switch (kindOf(cell)) {
        case Kind::Object: {
            const auto* o = reinterpret_cast<const JSObject*>(cell);
            switch (o->cls()) {
                case ObjClass::Array:
                case ObjClass::Arguments:
                case ObjClass::SlowArguments:
                case ObjClass::SparseArray: return sizeof(JSArray);
                case ObjClass::TypedArray: return sizeof(JSTypedArray);
                case ObjClass::Function: return JSFunction::bytesFor(static_cast<const JSFunction*>(o)->nUpvals);
                case ObjClass::Promise: return JSObject::bytesFor(o->h.aux) + JSObject::kPromiseStateBytes;
                case ObjClass::RegExpCell: return JSObject::bytesFor(o->h.aux) + JSObject::kRegExpStateBytes;
                case ObjClass::Generator: case ObjClass::Iterator: case ObjClass::Map: case ObjClass::Set:
                case ObjClass::Date: {
                    const NativeState* st = const_cast<JSObject*>(o)->embeddedState();
                    return JSObject::bytesFor(o->h.aux) + (st ? st->cellBytes() : 0);
                }
                default: return JSObject::bytesFor(o->h.aux);
            }
        }
        case Kind::Box: return sizeof(Box);
        case Kind::GetterSetter: return sizeof(GetterSetter);
    }
    return 0;
}

std::size_t heapSizeOf(const detail::GCObject* cell) noexcept
{
    std::size_t bytes = cellBytesOf(cell);
    if (kindOf(cell) != Kind::Object)
        return bytes;
    auto* o = const_cast<JSObject*>(reinterpret_cast<const JSObject*>(cell));
    if (o->slots && o->slotsHeader()->pad)
        return bytes;  // shared (a promise's resolver)
    if (o->slots)
        bytes += sizeof(SlotsHeader) + 8u * o->slotCapacity();
    if (Rare* r = o->rare())
        bytes += sizeof(Rare) + (r->dict ? sizeof(Dictionary) + r->dict->entries.capacity() * sizeof(Entry) : 0);
    if (hasElems(o))
        bytes += 8u * static_cast<JSArray*>(o)->capacity;
    return bytes;
}

namespace {

/// The number of slots of `o` that hold something counted.
std::uint32_t usedSlots(VM& vm, JSObject* o) noexcept
{
    Rare* r = o->rare();
    if (r && r->dict)
        return std::uint32_t(r->dict->entries.size());
    return vm.shapeById(o->h.shape)->count;
}

void appendIfCell(detail::GcList& out, JSValue v)
{
    if (v.isCell())
        out.push_back(v.asCell());
}

}  // namespace

void children(const detail::GCObject* cell, detail::GcList& out, bool tracing)
{
    VM& vm = vmOf(cell);
    switch (kindOf(cell)) {
        case Kind::Object: {
            auto* o = const_cast<JSObject*>(reinterpret_cast<const JSObject*>(cell));
            const std::uint32_t n = usedSlots(vm, o);
            for (std::uint32_t i = 0; i < n; ++i)
                appendIfCell(out, *o->slotAt(i));
            if (hasElems(o)) {
                auto* a = static_cast<JSArray*>(o);
                for (std::uint32_t i = a->firstCell(); i < a->length; ++i)  // no cell among the packed numbers
                    appendIfCell(out, a->store[i]);
            } else if (o->cls() == ObjClass::TypedArray) {
                appendIfCell(out, static_cast<JSTypedArray*>(o)->buffer);
            }
            if (Rare* r = o->rare(); r && r->ext && !(tracing && r->ext->ephemeron())) {
                Vec<JSValue> held;
                r->ext->values(held);
                for (JSValue v : held)
                    appendIfCell(out, v);
            }
            if (NativeState* st = o->embeddedState()) {
                Vec<JSValue> held;
                st->values(held);
                for (JSValue v : held)
                    appendIfCell(out, v);
            }
            if (o->cls() == ObjClass::Function) {
                auto* f = static_cast<JSFunction*>(o);
                for (std::uint32_t i = 0; i < f->nUpvals; ++i)
                    out.push_back(reinterpret_cast<CellPtr>(f->upvals()[i]));
                if (Rare* r = f->rare()) {
                    appendIfCell(out, r->boundTarget);
                    appendIfCell(out, r->boundThis);
                    appendIfCell(out, r->home);
                    appendIfCell(out, r->fieldInit);
                    if (r->boundArgs)
                        out.push_back(reinterpret_cast<CellPtr>(r->boundArgs));
                }
            }
            break;
        }
        case Kind::Box: appendIfCell(out, reinterpret_cast<const Box*>(cell)->value); break;
        case Kind::GetterSetter: {
            const auto* g = reinterpret_cast<const GetterSetter*>(cell);
            appendIfCell(out, g->getter);
            appendIfCell(out, g->setter);
            break;
        }
    }
}

// ------------------------------------------------------------------- destroy ---

void destroyObjectStorage(VM& vm, JSObject* o) noexcept
{
    if (NativeState* st = o->embeddedState())
        st->~NativeState();  // lets go of what it holds (already done at teardown)
    // At teardown the values are already let go of (`clearReferences`), and the shapes may be gone.
    if (!vm.tearingDown) {
        const std::uint32_t n = usedSlots(vm, o);
        for (std::uint32_t i = 0; i < n; ++i)
            release(*o->slotAt(i));
    }
    switch (o->cls()) {
        case ObjClass::Array:
        case ObjClass::Arguments: {
            auto* a = static_cast<JSArray*>(o);
            if (!vm.tearingDown) {
                std::uint32_t i = a->firstCell();  // no cell among the packed numbers
                if (i < a->length) {
                    // (Values kept of a mapping that ended: `VM::unmapArgument` leaves `packed` at zero, so here.)
                    if (o->cls() == ObjClass::Arguments && a->site & 0x80000000u) [[unlikely]]
                        vm.dropSavedArguments(a, false);
                    for (; i < a->length; ++i)
                        release(a->store[i]);
                }
            }
            if (a->ownsElems())
                a->freeStore(vm);
            break;
        }
        case ObjClass::SparseArray: break;  // (no elements: `makeSparse` freed them)
        case ObjClass::SlowArguments: {  // (no elements: `slowArguments` freed them)
            auto* a = static_cast<JSArray*>(o);
            if (!vm.tearingDown && a->site & 0x80000000u) [[unlikely]]
                vm.dropSavedArguments(a, false);
            break;
        }
        case ObjClass::TypedArray: {
            auto* t = static_cast<JSTypedArray*>(o);
            if (t->ownsBytes()) {
                vm.freePayload(t->data, t->ownBytes());
            } else if (!vm.tearingDown) {
                forgetView(vm, t);
                release(t->buffer);
            }
            break;
        }
        case ObjClass::Function: {
            auto* f = static_cast<JSFunction*>(o);
            for (std::uint32_t i = 0; i < f->nUpvals; ++i)
                if (f->upvals()[i])
                    detail::decRef(reinterpret_cast<CellPtr>(f->upvals()[i]));
            if (JSFunction::outOfLine(f->nUpvals))
                vm.freePayload(f->upvals(), 8u * f->nUpvals);
            if (f->code) {
                if (f->code->only == f)
                    f->code->only = nullptr;
                vm.releaseCode(f->code);
            }
            break;
        }
        default: break;
    }
    const bool dictionary = o->rare() && o->rare()->dict;
    if (o->slots && o->slotsHeader()->pad) {
        // A shared header and `Rare` (a promise's resolver, with no property of its own): nothing of them is this
        // object's to let go of.
        return;
    }
    if (Rare* r = o->rare()) {
        // A prototype that goes: what was learned from its chain no longer holds, and the lists of the objects above it
        // (which may live on: `Object.prototype`, a generator prototype's own) drop its cell at their next growth.
        if (r->validity) {
            r->validity->valid = 0;
            vm.releaseValidity(r->validity);
        }
        for (ValidityCell* c : r->protoUsers)
            vm.releaseValidity(c);
        if (r->fnName)
            detail::decRef(r->fnName);
        // At teardown these were let go of by `clearReferences`.
        release(r->boundTarget);
        release(r->boundThis);
        release(r->home);
        release(r->fieldInit);
        if (r->boundArgs)
            detail::decRef(reinterpret_cast<CellPtr>(r->boundArgs));
        if (r->ext) {
            r->ext->clear(vm);
            delete r->ext;
            r->ext = nullptr;
        }
        if (r->dict) {
            vm.dictionaryGains(*r->dict);
            for (const Entry& e : r->dict->entries)
                if (e.key)
                    detail::decRef(e.key);
            r->dict->~Dictionary();
            PoolAlloc<Dictionary>().deallocate(r->dict, 1);
        }
        r->~Rare();
        vm.freePayload(r, sizeof(Rare));
    }
    if (o->slots)
        vm.freePayload(o->slotsHeader(), sizeof(SlotsHeader) + 8u * o->slotsHeader()->capacity);
    if (dictionary && !vm.tearingDown)
        if (Shape* s = vm.shapeById(o->h.shape); !(s->flags & Shape::kSharedDict))
            vm.freeShape(s);  // a cached dictionary's own (the shared one goes with its root)
}

void VM::destroyNow(CellPtr cell) noexcept
{
    CellHeader* const hd = headerOf(cell);
    if (kindOf(cell) == Kind::Object && !(hd->flags & cellflags::kHasRare) && !tearingDown) {
        auto* o = reinterpret_cast<JSObject*>(cell);
        const ObjClass cls = o->cls();
        if (cls == ObjClass::Plain || cls == ObjClass::Array) {
            // An object with nothing on the side (no `Rare`, so no dictionary): its values, its buffers, its memory. What its
            // values free waits in the list `destroy` drains.
            auto drop = [this](JSValue v) {
                if (!v.isCell())
                    return;
                CellPtr c = v.asCell();
                if (--detail::cellCount(c) != 0)
                    return;
                if (isVmCell(c) && (youngHeader(headerOf(c)) || headerOf(c)->gc == kInZct))
                    return;  // freed by the scan, as young or from the table
                if (destroying_ && isVmCell(c)) {
                    try {
                        pending_.push_back(c);
                        return;
                    } catch (...) {
                    }
                }
                detail::destroyUnreferenced(c);
            };
            const std::uint32_t n = shapeById(hd->shape)->count;
            const std::uint32_t inl = n < hd->aux ? n : hd->aux;
            for (std::uint32_t i = 0; i < inl; ++i)
                drop(o->inl()[i]);
            for (std::uint32_t i = inl; i < n; ++i)
                drop(o->slots[i - hd->aux]);
            std::size_t bytes;
            if (cls == ObjClass::Array) {
                auto* a = static_cast<JSArray*>(o);
                for (std::uint32_t i = a->firstCell(); i < a->length; ++i)  // no cell among the packed numbers
                    drop(a->store[i]);
                if (a->ownsElems())
                    a->freeStore(*this);
                bytes = sizeof(JSArray);
            } else {
                bytes = JSObject::bytesFor(hd->aux);
            }
            if (o->slots)
                freePayload(o->slotsHeader(), sizeof(SlotsHeader) + 8u * o->slotsHeader()->capacity);
            heap.deallocate(cell, bytes);
            ctx.heapBytes -= bytes;
            ownedBytes_ -= bytes;
            --ctx.liveObjects;
            --liveCells;
            return;
        }
    }
    const std::size_t bytes = cellBytesOf(cell);
    switch (kindOf(cell)) {
        case Kind::Object: destroyObjectStorage(*this, reinterpret_cast<JSObject*>(cell)); break;
        case Kind::Box: release(reinterpret_cast<Box*>(cell)->value); break;
        case Kind::GetterSetter:
            release(reinterpret_cast<GetterSetter*>(cell)->getter);
            release(reinterpret_cast<GetterSetter*>(cell)->setter);
            break;
    }
    heap.deallocate(cell, bytes);
    ctx.heapBytes -= bytes;
    ownedBytes_ -= bytes;
    --ctx.liveObjects;
    --liveCells;
}

void VM::destroy(CellPtr cell) noexcept
{
    if (tearingDown)
        return;
    // A young cell is freed by the scan, which finds it in its list.
    if (youngHeader(headerOf(cell)))
        return;
    // A frame may hold it without a count, or a young cell (which counts nothing): it waits in the zero-count table for
    // the next scan.
    if (deferred && !immediate_ &&
        (frameTop != frameBase || parking_ || youngTop_ != youngBase_ || headerOf(cell)->gc == kInZct)) {
        if (headerOf(cell)->gc != kInZct) {
            zctPush(cell);
            if (zctCount() >= zctLimit_) [[unlikely]]
                noteZct();
        }
        return;
    }
    // A cell that frees a chain of cells does not recurse: what reaches zero meanwhile waits here.
    if (destroying_) {
        SCRIPT_VM_CENSUS(FreeDeferred);
        try {
            pending_.push_back(cell);
        } catch (...) {
            // Out of memory while freeing: the cell stays, as a leak and not a crash.
        }
        return;
    }
    destroying_ = true;
    Freed freed;
    destroyFrom(cell, freed);
    countFreed(freed);
    destroying_ = false;
}

void VM::countFreed(const Freed& f) noexcept
{
    ctx.heapBytes -= f.bytes;
    ownedBytes_ -= f.bytes;
    ctx.liveObjects -= f.cells;
    liveCells -= f.cells;
}

inline void VM::destroyFrom(CellPtr cell, Freed& total) noexcept
{
    // A plain object whose properties are all in its cell -- a tree's node, a record -- is freed here, its counters summed
    // and set once at the end, and the first of its values it frees is freed next without going through `pending_`.
    std::size_t freed = 0;
    CellPtr next = cell;
    for (;;) {
        CellPtr follow = nullptr;
        CellHeader* const hd = headerOf(next);
        auto* o = reinterpret_cast<JSObject*>(next);
        // A cell this one alone held: freed next, or after the others (`pending_`).
        auto drop = [&](CellPtr c) {
            if (--detail::cellCount(c) != 0)
                return;
            if (!isVmCell(c)) {
                detail::destroyUnreferenced(c);
            } else if (youngHeader(headerOf(c)) || headerOf(c)->gc == kInZct) {
                // Freed by the scan: young, or in the table (where it went at zero before, and still is).
            } else if (!follow) {
                follow = c;
            } else {
                try {
                    pending_.push_back(c);
                } catch (...) {
                    // Out of memory while freeing: the cell stays, as a leak and not a crash.
                }
            }
        };
        const Kind kind = kindOf(next);
        if (kind == Kind::Object && !(hd->flags & cellflags::kHasRare) && o->cls() == ObjClass::Plain && !o->slots) {
            const std::uint32_t count = shapeById(hd->shape)->count;
            const std::uint32_t n = count < hd->aux ? count : hd->aux;
            const JSValue* values = o->inl();
            for (std::uint32_t i = 0; i < n; ++i)
                if (values[i].isCell())
                    drop(values[i].asCell());
            const std::size_t bytes = JSObject::bytesFor(hd->aux);
            heap.deallocate(next, bytes);
            total.bytes += bytes;
            ++total.cells;
        } else if (kind == Kind::Object && !(hd->flags & cellflags::kHasRare) &&
                   (o->cls() == ObjClass::Array || o->cls() == ObjClass::Plain)) {
            // An array, or a plain object with a slot buffer: its values, its elements, its buffers (as `destroyNow`).
            const std::uint32_t count = shapeById(hd->shape)->count;
            const std::uint32_t inl = count < hd->aux ? count : hd->aux;
            for (std::uint32_t i = 0; i < inl; ++i)
                if (o->inl()[i].isCell())
                    drop(o->inl()[i].asCell());
            for (std::uint32_t i = inl; i < count; ++i)
                if (o->slots[i - hd->aux].isCell())
                    drop(o->slots[i - hd->aux].asCell());
            std::size_t bytes;
            if (o->cls() == ObjClass::Array) {
                auto* a = static_cast<JSArray*>(o);
                for (std::uint32_t i = a->firstCell(); i < a->length; ++i)  // no cell among the packed numbers
                    if (a->store[i].isCell())
                        drop(a->store[i].asCell());
                if (a->ownsElems())
                    a->freeStore(*this);
                bytes = sizeof(JSArray);
            } else {
                bytes = JSObject::bytesFor(hd->aux);
            }
            if (o->slots)
                freePayload(o->slotsHeader(), sizeof(SlotsHeader) + 8u * o->slotsHeader()->capacity);
            heap.deallocate(next, bytes);
            total.bytes += bytes;
            ++total.cells;
        } else if (kind == Kind::Object && o->cls() == ObjClass::TypedArray && !(hd->flags & cellflags::kHasRare) && !o->slots) {
            // A typed array with no property: its own bytes, or its place in its buffer's list and its count of the buffer.
            auto* t = static_cast<JSTypedArray*>(o);
            if (t->ownsBytes()) {
                freePayload(t->data, t->ownBytes());
            } else {
                forgetView(*this, t);
                if (t->buffer.isCell())
                    drop(t->buffer.asCell());
            }
            heap.deallocate(next, sizeof(JSTypedArray));
            total.bytes += sizeof(JSTypedArray);
            ++total.cells;
        } else if (kind == Kind::Object && o->cls() == ObjClass::Date && !(hd->flags & cellflags::kHasRare) && !o->slots &&
                   shapeById(hd->shape)->count == 0) {
            // A Date with no property: its state is a number.
            const std::size_t bytes = cellBytesOf(next);
            heap.deallocate(next, bytes);
            total.bytes += bytes;
            ++total.cells;
        } else if (kind == Kind::Box) {
            // A variable a closure shares: its value, the one thing it holds.
            const JSValue v = reinterpret_cast<Box*>(next)->value;
            if (v.isCell())
                drop(v.asCell());
            const std::size_t bytes = cellBytesOf(next);
            heap.deallocate(next, bytes);
            total.bytes += bytes;
            ++total.cells;
        } else if (kind == Kind::Object && o->cls() == ObjClass::Generator && !(hd->flags & cellflags::kHasRare) && !o->slots) {
            // A generator with its state in its cell: its properties, the registers it keeps, its function (as `GenState`
            // lets go of them).
            const GenLayout& L = genLayout();
            const char* state = reinterpret_cast<const char*>(o->embeddedState());
            const std::uint32_t count = shapeById(hd->shape)->count;
            const std::uint32_t n = count < hd->aux ? count : hd->aux;
            for (std::uint32_t i = 0; i < n; ++i)
                if (o->inl()[i].isCell())
                    drop(o->inl()[i].asCell());
            const auto* regs = reinterpret_cast<const JSValue*>(state + L.regs);
            const std::uint32_t kept = *reinterpret_cast<const std::uint32_t*>(state + L.count);
            for (std::uint32_t i = 0; i < kept; ++i)
                if (regs[i].isCell())
                    drop(regs[i].asCell());
            if (const JSValue callee = *reinterpret_cast<const JSValue*>(state + L.callee); callee.isCell())
                drop(callee.asCell());
            const std::size_t bytes =
                JSObject::bytesFor(hd->aux) + std::size_t(L.regs) + 8u * *reinterpret_cast<const std::uint32_t*>(state + L.room);
            heap.deallocate(next, bytes);
            total.bytes += bytes;
            ++total.cells;
        } else if (kind == Kind::Object && o->cls() == ObjClass::Promise && !(hd->flags & cellflags::kHasRare) && !o->slots) {
            // A promise with no property out of line: its inline values, its state (which lets go of its result and its
            // reactions) and its memory, as `destroyNow` does. One of Promise.prototype's root shape has no property, and
            // a state with no reaction only its two values.
            const std::size_t bytes = JSObject::bytesFor(hd->aux) + JSObject::kPromiseStateBytes;
            if (!promiseRoot || hd->shape != promiseRoot->id) {
                const std::uint32_t count = shapeById(hd->shape)->count;
                const std::uint32_t n = count < hd->aux ? count : hd->aux;
                for (std::uint32_t i = 0; i < n; ++i)
                    if (o->inl()[i].isCell())
                        drop(o->inl()[i].asCell());
            }
            JSValue held[2];
            if (bi::promiseLetGo(o->embeddedState(), held)) {
                for (const JSValue v : held)
                    if (v.isCell())
                        drop(v.asCell());
            } else {
                o->embeddedState()->~NativeState();
            }
            heap.deallocate(next, bytes);
            total.bytes += bytes;
            ++total.cells;
        } else if (kind == Kind::Object && o->cls() == ObjClass::Function && (hd->flags & cellflags::kHasRare) &&
                   o->slotsHeader()->pad) {
            // A promise's resolve or reject function: no property, no code, its promise in its one variable.
            auto* f = static_cast<JSFunction*>(o);
            for (std::uint32_t i = 0; i < f->nUpvals; ++i)
                if (Box* b = f->upvals()[i])
                    drop(reinterpret_cast<CellPtr>(b));
            const std::size_t bytes = JSFunction::bytesFor(f->nUpvals);
            heap.deallocate(next, bytes);
            total.bytes += bytes;
            ++total.cells;
        } else if (kind == Kind::Object && o->cls() == ObjClass::Function &&
                   (!(hd->flags & cellflags::kHasRare) || o->slotsHeader()->pad)) {
            // A closure: its properties, its variables, its code (as `destroyObjectStorage` lets go of them). Also a
            // promise's resolver with the shared header and `Rare` (`SlotsHeader::pad`): no property, nothing of them its own.
            auto* f = static_cast<JSFunction*>(o);
            const std::size_t bytes = cellBytesOf(next);
            const std::uint32_t n = usedSlots(*this, o);
            for (std::uint32_t i = 0; i < n; ++i)
                if (o->slotAt(i)->isCell())
                    drop(o->slotAt(i)->asCell());
            for (std::uint32_t i = 0; i < f->nUpvals; ++i)
                if (Box* b = f->upvals()[i])
                    drop(reinterpret_cast<CellPtr>(b));
            if (JSFunction::outOfLine(f->nUpvals))
                freePayload(f->upvals(), 8u * f->nUpvals);
            if (f->code) {
                if (f->code->only == f)
                    f->code->only = nullptr;
                releaseCode(f->code);
            }
            if (o->slots && !o->slotsHeader()->pad)
                freePayload(o->slotsHeader(), sizeof(SlotsHeader) + 8u * o->slotsHeader()->capacity);
            heap.deallocate(next, bytes);
            total.bytes += bytes;
            ++total.cells;
        } else {
            destroyNow(next);
        }
        ++freed;
        // A bounded pause (`Options::freeBudget`): what is left waits, freed a part at a time as the program allocates.
        if (const std::size_t budget = ctx.options.freeBudget; budget && freed >= budget) [[unlikely]] {
            try {
                if (follow)
                    deferredFree_.push_back(follow);
                for (CellPtr c : pending_)
                    deferredFree_.push_back(c);
            } catch (...) {
                // Out of memory while freeing: those cells stay, as a leak and not a crash.
            }
            pending_.clear();
            if (cellBudget_) {
                savedCellBudget_ = cellBudget_;
                cellBudget_ = 0;
            }
            break;
        }
        if (follow) {
            next = follow;
            continue;
        }
        if (pending_.empty())
            break;
        next = pending_.back();
        pending_.pop_back();
    }
}

namespace {

/// Let go of everything a cell holds a count of, leaving it holding nothing. Frees nothing.
void clearReferences(VM& vm, CellPtr cell) noexcept
{
    switch (kindOf(cell)) {
        case Kind::Object: {
            auto* o = reinterpret_cast<JSObject*>(cell);
            const std::uint32_t n = usedSlots(vm, o);
            for (std::uint32_t i = 0; i < n; ++i) {
                release(*o->slotAt(i));
                *o->slotAt(i) = JSValue::undefined();
            }
            if (Rare* r = o->rare(); r && r->ext)
                r->ext->clear(vm);
            if (NativeState* st = o->embeddedState())
                st->clear(vm);
            if (o->cls() == ObjClass::TypedArray) {
                auto* t = static_cast<JSTypedArray*>(o);
                if (!t->ownsBytes()) {
                    forgetView(vm, t);
                    release(t->buffer);
                    t->buffer = JSValue::undefined();
                    t->data = nullptr;  // not its own bytes
                    t->length = 0;
                    t->byteOffset = 0;  // out of bounds from now on: what compiled code reads for it
                }
            }
            if (hasElems(o)) {
                auto* a = static_cast<JSArray*>(o);
                a->packed = 0;
                for (std::uint32_t i = a->boxed() ? 0 : a->length; i < a->length; ++i) {
                    release(a->store[i]);
                    a->store[i] = JSValue::hole();
                }
            } else if (o->cls() == ObjClass::Function) {
                auto* f = static_cast<JSFunction*>(o);
                for (std::uint32_t i = 0; i < f->nUpvals; ++i) {
                    detail::decRef(reinterpret_cast<CellPtr>(f->upvals()[i]));
                    f->upvals()[i] = nullptr;
                }
                if (Rare* r = f->rare()) {
                    release(r->boundTarget);
                    release(r->boundThis);
                    release(r->home);
                    release(r->fieldInit);
                    r->boundTarget = r->boundThis = r->home = r->fieldInit = JSValue::undefined();
                    if (r->boundArgs)
                        detail::decRef(reinterpret_cast<CellPtr>(r->boundArgs));
                    r->boundArgs = nullptr;
                }
            }
            break;
        }
        case Kind::Box: {
            auto* b = reinterpret_cast<Box*>(cell);
            release(b->value);
            b->value = JSValue::undefined();
            break;
        }
        case Kind::GetterSetter: {
            auto* g = reinterpret_cast<GetterSetter*>(cell);
            release(g->getter);
            release(g->setter);
            g->getter = g->setter = JSValue::undefined();
            break;
        }
    }
}

}  // namespace

namespace {

constexpr std::uint32_t kInSet = 0x80000000u, kReached = 0x40000000u, kCountMask = 0x3FFFFFFFu;

}  // namespace

/// Up to `max` (0: all) of the cells left to free (`Options::freeBudget`); the cell budget back once none are left.
void VM::freeDeferred(std::size_t max) noexcept
{
    std::size_t n = 0;
    while (!deferredFree_.empty() && (!max || n < max)) {
        const CellPtr c = deferredFree_.back();
        deferredFree_.pop_back();
        const std::uint64_t before = liveCells;
        destroy(c);  // frees up to the budget, and leaves the rest here again
        n += before > liveCells ? before - liveCells : 1;
    }
    restoreCellBudget();
}

void VM::restoreCellBudget() noexcept
{
    if (!deferredFree_.empty() || (deferred && zctCount() >= zctLimit_) || cellBudget_)
        return;
    cellBudget_ = savedCellBudget_ ? savedCellBudget_ : 8 * kMinCellBudget;
    savedCellBudget_ = 0;
}

/// The table has grown to its limit: compiled code allocates through `allocCell` (cell budget 0), which scans.
void VM::noteZct() noexcept
{
    ctx.heldBackDue = true;
    if (zctLimit_ && zctCount() >= zctLimit_ && cellBudget_) [[unlikely]] {
        savedCellBudget_ = cellBudget_;
        cellBudget_ = 0;
    }
}

void VM::dueAtHost() noexcept
{
    if (!retiredCode_.empty())
        releaseRetiredCode();
    if (stackTrimDue_)
        trimStack();
    if (codeDropDue_)
        dropColdCode();
    if (shapeRecycleDue_)
        recycleShapeIds();
}

bool VM::deferOld(detail::GCObject* cell) noexcept
{
    if (!deferred || immediate_)
        return false;
    if (cell->inZct)
        return true;
    if (frameTop == frameBase && !parking_ && youngTop_ == youngBase_)
        return false;  // no frame and no young cell to hold it
    try {
        zctOld_.push(cell);
    } catch (...) {
        return true;  // out of memory: a frame may hold it, so it stays (a collection or the context's end frees it)
    }
    cell->inZct = 1;
    if (cell->gcBytes >= kLargeCell) [[unlikely]]
        noteLarge(cell->gcBytes);
    if (zctCount() >= zctLimit_) [[unlikely]]
        noteZct();
    return true;
}

JSValue* VM::liveTop() const noexcept
{
    // Every register of a live frame, and those up to `stackTop`. Above them the stack holds undefined: what returns or
    // unwinds clears its registers.
    JSValue* hi = stackTop;
    for (Frame* f = frameBase; f < frameTop; ++f)
        if (f->R + f->code->nregs > hi)
            hi = f->R + f->code->nregs;
    if (hi > stackInit)
        hi = stackInit;
    return hi;
}

namespace {

/// Calls `f` with each value a young cell holds. A young cell is a plain object or a closure without `Rare` (its
/// properties, and a closure's variables), or a box (its value).
template <class F>
inline void forEachYoungValue(VM& vm, CellPtr cell, F&& f) noexcept
{
    if (kindOf(cell) == Kind::Box) {
        f(reinterpret_cast<Box*>(cell)->value);
        return;
    }
    auto* o = reinterpret_cast<JSObject*>(cell);
    if (o->cls() == ObjClass::Function) [[unlikely]] {
        auto* fn = static_cast<JSFunction*>(o);
        const std::uint32_t n = usedSlots(vm, o);
        for (std::uint32_t i = 0; i < n; ++i)
            f(*o->slotAt(i));
        for (std::uint32_t i = 0; i < fn->nUpvals; ++i)
            if (Box* b = fn->upvals()[i])
                f(JSValue::cell(reinterpret_cast<CellPtr>(b)));
        return;
    }
    const std::uint32_t count = vm.shapeById(o->h.shape)->count;
    const std::uint32_t n = count < o->h.aux ? count : o->h.aux;
    const JSValue* values = o->inl();
    for (std::uint32_t i = 0; i < n; ++i)
        f(values[i]);
    const JSValue* more = o->slots;
    for (std::uint32_t i = 0; i < count - n; ++i)
        f(more[i]);
}

}  // namespace

void VM::makeOld(CellPtr cell) noexcept
{
    CellHeader* h = headerOf(cell);
    h->gc = 0;
    countOld(cellBytesOf(cell), 1);
    forEachYoungValue(*this, cell, [](JSValue v) noexcept {
        if (v.isCell())
            ++detail::cellCount(v.asCell());
    });
    if (h->rc == 0)
        zctPush(cell);  // a frame may hold it
}

void VM::collectYoung(bool registers) noexcept
{
    if (youngTop_ == youngBase_)
        return;
    // Mark: what a register holds, and what has a count (an old cell, a handle, the runtime holds it), and what these refer
    // to among the young. A marked cell becomes old as its values are read: each cell it refers to takes a count.
    youngWork_.clear();
    auto mark = [this](JSValue v) {
        if (!v.isCell())
            return;
        CellPtr c = v.asCell();
        if (isVmCell(c) && (headerOf(c)->gc & (kYoungGc | kYoungMarked)) == kYoungGc) {
            headerOf(c)->gc |= kYoungMarked;
            youngWork_.push_back(c);  // within its capacity, the list's
        }
    };
    // What a register holds, unless the frames' cells are counted already (a scan). A register above the live ones may name
    // what goes now: it holds undefined from here on, as after any scan.
    if (registers) {
        JSValue* const hi = liveTop();
        for (JSValue* r = hi; r < stackInit; ++r)
            *r = JSValue::undefined();
        for (JSValue* r = stackBase; r < hi; ++r)
            mark(*r);
    }
    CellPtr* const youngEnd = youngTop_;  // (nothing below adds to the list: a local, not a reload after each store)
    for (CellPtr* p = youngBase_; p < youngEnd; ++p) {
        CellHeader* h = headerOf(*p);
        // (The count and the gc word in one load: young, not marked, and counted.)
        std::uint64_t w;
        std::memcpy(&w, &h->rc, sizeof w);
        static_assert(offsetof(CellHeader, gc) == offsetof(CellHeader, rc) + 4, "the gc word follows the count");
        if ((w & (std::uint64_t(kYoungGc | kYoungMarked) << 32)) == std::uint64_t(kYoungGc) << 32 && std::uint32_t(w) != 0) [[unlikely]] {
            h->gc |= kYoungMarked;
            youngWork_.push_back(*p);
        }
    }
    while (!youngWork_.empty()) {
        const CellPtr c = youngWork_.back();
        youngWork_.pop_back();
        forEachYoungValue(*this, c, [&](JSValue v) noexcept {
            if (v.isCell()) {
                mark(v);
                ++detail::cellCount(v.asCell());
            }
        });
    }
    // Sweep: a marked cell is old now (held by nothing but a frame, it goes into the zero-count table); one not marked is
    // freed. A cell made old before is no longer young. Each site learns how many of its cells lived.
    // A cell that lives on is counted now; one freed was never counted (`uncountYoung`).
    std::size_t keptBytes = 0, keptCells = 0;
    // Each site learns how many of its cells lived from one cell in seven of the list, which counts for seven. (A count
    // for each cell cost a load and a store per cell that waited on the cell before: the sites of a loop alternate. Seven
    // divides no common period of such a loop.)
    static constexpr std::uint32_t kSiteSample = 7;
    std::uint32_t untilSample = 1;
    // The dead cells of a row in one block go back with one update of the block (nothing else uses the heap meanwhile).
    mem::LocalHeap::FreeRun dead(heap);
    // A plain object, by the class, flags, slot count and kind word of its header: kind Object, class Plain.
    static constexpr std::uint32_t kPlainMask = 0x7F000000u | kClassMask;
    static constexpr std::uint32_t kPlainBits = std::uint32_t(Kind::Object) << 24 | std::uint32_t(ObjClass::Plain);
    static_assert(offsetof(CellHeader, kind) == offsetof(CellHeader, cls) + 3, "class, flags, slots, kind in one word");
    for (CellPtr* p = youngBase_; p < youngEnd; ++p) {
        const CellPtr c = *p;
        CellHeader* h = headerOf(c);
        const std::uint32_t gc = h->gc;
        if (!(gc & kYoungGc))
            continue;
        if (--untilSample == 0) [[unlikely]] {
            untilSample = kSiteSample;
            AllocSite& site = allocSite(gc >> kSiteShift);
            site.made += kSiteSample;
            if (gc & kYoungMarked)
                site.kept += kSiteSample;
            if (site.made >= kSiteWindow) [[unlikely]] {
                if (site.kept >= site.made - site.made / 8)
                    site.old = 1;  // seven in eight lived: old from now on
                site.made = site.kept = 0;
            }
        }
        if (gc & kYoungMarked) {
            h->gc = 0;
            keptBytes += cellBytesOf(c);
            ++keptCells;
            if (h->rc == 0)
                zctPush(c);
        } else {
            std::uint32_t word;
            std::memcpy(&word, &h->cls, sizeof word);
            if ((word & kPlainMask) == kPlainBits) [[likely]] {
                // (The usual one: its properties, when they are not all in the cell, and the cell.)
                auto* o = reinterpret_cast<JSObject*>(c);
                if (o->slots) [[unlikely]]
                    freePayload(o->slotsHeader(), sizeof(SlotsHeader) + 8u * o->slotsHeader()->capacity);
                dead.add(c);
                continue;
            }
            if (kindOf(c) == Kind::Object) {
                auto* o = reinterpret_cast<JSObject*>(c);
                const ObjClass cls = o->cls();
                if (cls == ObjClass::Array || cls == ObjClass::Arguments) {
                    // A young array counts its elements (only its properties count nothing): they are let go of here,
                    // into the zero-count table, as a deferred frame does.
                    auto* a = static_cast<JSArray*>(o);
                    if (a->firstCell() < a->length || a->ownsElems()) {
                        dead.flush();
                        // (Values kept of a mapping that ended: `VM::unmapArgument` leaves `packed` at zero, so here.)
                        if (a->site & 0x80000000u && o->cls() == ObjClass::Arguments) [[unlikely]]
                            dropSavedArguments(a, true);
                        for (std::uint32_t k = a->firstCell(); k < a->length; ++k)
                            releaseDeferred(a->store[k]);
                        if (a->ownsElems())
                            a->freeStore(*this);
                    }
                }
                if (o->slots)
                    freePayload(o->slotsHeader(), sizeof(SlotsHeader) + 8u * o->slotsHeader()->capacity);
                if (cls == ObjClass::Function) {
                    // A closure counts its code. (What letting go of code frees waits in the zero-count table while the
                    // young list holds cells; the row of frees is closed first all the same.)
                    auto* f = static_cast<JSFunction*>(o);
                    if (CodeBlock* code = f->code) {
                        if (code->only == f)
                            code->only = nullptr;
                        if (code->refs > 1) {
                            --code->refs;  // others hold the code (the usual closure): nothing is freed, the row goes on
                        } else {
                            dead.flush();
                            releaseCode(code);
                        }
                    }
                }
            }
            dead.add(c);
        }
    }
    dead.flush();
    assert(youngTop_ == youngEnd && "nothing is made young while the young list is collected");
    countOld(keptBytes, keptCells);
    SCRIPT_VM_CENSUS_ADD(YoungCells, std::size_t(youngTop_ - youngBase_));
    SCRIPT_VM_CENSUS_ADD(YoungKept, keptCells);
    youngTop_ = youngBase_;
    youngEnd_ = youngBase_ + kYoungCells;
    youngStoreBytes_ = 0;
}

void VM::uncountYoung(CellPtr cell) noexcept
{
    const std::size_t bytes = cellBytesOf(cell);
    ctx.heapBytes -= bytes;
    ownedBytes_ -= bytes;
    --ctx.liveObjects;
    --liveCells;
}

void VM::youngLive(std::size_t& cells, std::size_t& bytes) const noexcept
{
    cells = bytes = 0;
    for (CellPtr* p = youngBase_; p < youngTop_; ++p)
        if (headerOf(*p)->gc & kYoungGc) {
            ++cells;
            bytes += cellBytesOf(*p);
        }
}

std::uint32_t VM::allocSiteFor(CodeBlock* code, std::uint32_t index)
{
    if (code->allocSites.size() < code->code.size())  // (merged inlining makes the code longer)
        code->allocSites.resize(code->code.size(), 0u);
    std::uint32_t& id = code->allocSites[index];
    if (id)
        return id;
    if (!freeSites_.empty()) {
        id = freeSites_.back();
        freeSites_.pop_back();
        allocSite(id) = AllocSite();
        return id;
    }
    if (siteCount_ >= (1u << (32 - kSiteShift)))
        return 0;
    if ((siteCount_ >> 10) >= siteChunks_.size()) {
        siteChunks_.push_back(nullptr);
        siteChunks_.back() = static_cast<AllocSite*>(allocPayload(1024 * sizeof(AllocSite)));
        for (std::uint32_t k = 0; k < 1024; ++k)
            ::new (static_cast<void*>(siteChunks_.back() + k)) AllocSite();
    }
    id = siteCount_++;
    return id;
}

void VM::collectYoungAtHost() noexcept
{
    if (!immediate_ && !tearingDown && !ctx.tearingDown)
        collectYoung(true);
}

void VM::noteYoungStore(CellPtr array, std::size_t bytes) noexcept
{
    (void)array;
    youngStoreBytes_ += bytes;
    if (youngStoreBytes_ > kYoungStoreBytes)
        youngEnd_ = youngTop_;  // the list reads as full: the next allocation scans, and frees what dead arrays hold
}

void VM::allYoungOld() noexcept
{
    for (CellPtr* p = youngBase_; p < youngTop_; ++p)
        if (headerOf(*p)->gc & kYoungGc)
            makeOld(*p);
    youngTop_ = youngBase_;
    youngEnd_ = youngBase_ ? youngBase_ + kYoungCells : nullptr;  // (no list: the young generation is off)
    youngStoreBytes_ = 0;
}

void VM::countRoots(int delta) noexcept
{
    JSValue* const hi = liveTop();
    if (delta > 0) {
        // A register above them (an argument of a spread call that is over) may hold what goes now: no later frame finds
        // it there. What this costs is weighed into the table's next limit.
        for (JSValue* r = hi; r < stackInit; ++r)
            *r = JSValue::undefined();
        scanned_ = std::size_t(stackInit - stackBase);
    }
    for (JSValue* r = stackBase; r < hi; ++r) {
        if (!r->isCell())
            continue;
        detail::GCObject* c = r->asCell();
        if (delta > 0) {
            ++detail::cellCount(c);
            continue;
        }
        uncountRoot(c);
    }
}

void VM::uncountRoot(detail::GCObject* c) noexcept
{
    if (--detail::cellCount(c) != 0)
        return;
    // Held by a frame only: back in the table. Out of memory, it is left to a collection, as a cell with no count.
    if (isVmCell(c)) {
        if (headerOf(c)->gc == 0)
            zctPush(c);
    } else if (!c->inZct) {
        try {
            zctOld_.push(c);
            c->inZct = 1;
        } catch (...) {
        }
    }
}

bool VM::syncShadow() noexcept
{
    JSValue* const hi = liveTop();
    // As `countRoots`: what is above the live registers goes, and the cost is weighed into the table's next limit.
    for (JSValue* r = hi; r < stackInit; ++r)
        *r = JSValue::undefined();
    scanned_ = std::size_t(stackInit - stackBase);
    const std::size_t n = std::size_t(hi - stackBase);
    if (n > shadowCap_) {
        const std::size_t cap = std::max<std::size_t>({n, 2 * shadowCap_, 256});
        JSValue* grown;
        try {
            grown = static_cast<JSValue*>(allocPayload(cap * sizeof(JSValue)));
        } catch (...) {
            dropShadow();
            return false;
        }
        if (shadowLen_)
            std::memcpy(grown, shadow_, shadowLen_ * sizeof(JSValue));
        if (shadow_)
            freePayload(shadow_, shadowCap_ * sizeof(JSValue));
        shadow_ = grown;
        shadowCap_ = cap;
    }
    // A register that changed counts its new cell first, then lets go of the old one: one that only moved keeps its count.
    // A string one register alone holds (`kSole`, appended to in place while no count is on it) is counted for this scan
    // only, and stays out of the shadow, so that the next scan looks at its register again.
    auto take = [this](JSValue v) noexcept {
        if (!v.isCell())
            return v;
        detail::GCObject* c = v.asCell();
        ++detail::cellCount(c);
        if (!isVmCell(c) && c->kind == detail::CellKind::String && (static_cast<StringCell*>(c)->bits & StringCell::kSole)) {
            try {
                transient_.push_back(c);
                return JSValue::undefined();
            } catch (...) {
                static_cast<StringCell*>(c)->bits &= std::uint8_t(~StringCell::kSole);  // shadowed: no longer appended in place
            }
        }
        return v;
    };
    std::size_t cells = shadowCells_;
    const std::size_t common = n < shadowLen_ ? n : shadowLen_;
    for (std::size_t i = 0; i < common; ++i) {
        const JSValue v = stackBase[i], was = shadow_[i];
        if (v.bits == was.bits)
            continue;
        shadow_[i] = take(v);
        cells += shadow_[i].isCell();
        if (was.isCell()) {
            uncountRoot(was.asCell());
            --cells;
        }
    }
    for (std::size_t i = common; i < n; ++i) {
        shadow_[i] = take(stackBase[i]);
        cells += shadow_[i].isCell();
    }
    for (std::size_t i = n; i < shadowLen_; ++i)
        if (shadow_[i].isCell()) {
            uncountRoot(shadow_[i].asCell());
            --cells;
        }
    shadowLen_ = n;
    shadowCells_ = cells;
    return true;
}

void VM::dropTransient() noexcept
{
    for (detail::GCObject* c : transient_)
        uncountRoot(c);
    transient_.clear();
}

void VM::dropShadow() noexcept
{
    const std::size_t n = shadowLen_;
    shadowLen_ = 0;
    shadowCells_ = 0;
    for (std::size_t i = 0; i < n; ++i)
        if (shadow_[i].isCell()) {
            if (tearingDown)
                --detail::cellCount(shadow_[i].asCell());  // the end frees every cell, whatever its count
            else
                uncountRoot(shadow_[i].asCell());
        }
}

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
/// Testing (`SCRIPT_VM_AUDIT`), with the frames' cells counted: every cell of this family has at least as many counts as
/// cells and registers hold it. A cell with fewer is reported, and the process stops.
void VM::auditCounts() noexcept
{
    static const bool on = std::getenv("SCRIPT_VM_AUDIT") != nullptr;
    if (!on)
        return;
    std::unordered_map<CellPtr, std::uint32_t> refs;
    std::unordered_map<CellPtr, CellPtr> holder;
    std::unordered_map<CellPtr, bool> live;
    heap.forEachSlot([](void* context, void* slot) { (*static_cast<std::unordered_map<CellPtr, bool>*>(context))[static_cast<CellPtr>(slot)] = true; },
                     &live);
    struct State
    {
        std::unordered_map<CellPtr, std::uint32_t>* refs;
        std::unordered_map<CellPtr, CellPtr>* holder;
        detail::GcList kids;
    } st{&refs, &holder, {}};
    heap.forEachSlot(
        [](void* context, void* slot) {
            auto& s = *static_cast<State*>(context);
            s.kids.clear();
            children(static_cast<CellPtr>(slot), s.kids);
            for (detail::GCObject* k : s.kids)
                if (k && isVmCell(k)) {
                    ++(*s.refs)[k];
                    (*s.holder)[k] = static_cast<CellPtr>(slot);
                }
        },
        &st);
    JSValue* hi = stackTop;
    for (Frame* f = frameBase; f < frameTop; ++f)
        if (f->R + f->code->nregs > hi)
            hi = f->R + f->code->nregs;
    if (hi > stackInit)
        hi = stackInit;
    for (JSValue* r = stackBase; r < hi; ++r)
        if (r->isCell() && isVmCell(r->asCell()))
            ++refs[r->asCell()];
    int bad = 0;
    for (JSValue* r = stackBase; r < hi; ++r)
        if (r->isCell() && isVmCell(r->asCell()) && !live.count(r->asCell())) {
            std::fprintf(stderr, "audit: register %ld holds freed cell %p\n", long(r - stackBase), static_cast<void*>(r->asCell()));
            ++bad;
        }
    for (const auto& [c, n] : refs) {
        if (!live.count(c)) {
            std::fprintf(stderr, "audit: cell %p (kind %d) holds freed cell %p\n", static_cast<void*>(holder[c]),
                         int(kindOf(holder[c])), static_cast<void*>(c));
            ++bad;
            continue;
        }
        const CellHeader* h = headerOf(c);
        if ((h->flags & cellflags::kImmortal) || h->rc >= n)
            continue;
        std::fprintf(stderr, "audit: cell %p kind %d class %d count %u, held %u times", static_cast<void*>(c), int(kindOf(c)),
                     int(h->cls), h->rc, n);
        if (holder.count(c))
            std::fprintf(stderr, " (by %p kind %d class %d)", static_cast<void*>(holder[c]), int(kindOf(holder[c])),
                         int(headerOf(holder[c])->cls));
        if (frameTop > frameBase) {
            const Frame* f = frameTop - 1;
            std::fprintf(stderr, " in %s at %ld", f->code->name ? toUtf8(static_cast<StringCell*>(f->code->name)->text()).c_str() : "anon",
                         f->pc ? long(f->pc - f->code->code.data()) : -1L);
        }
        std::fprintf(stderr, "\n");
        ++bad;
    }
    if (bad)
        std::abort();
}
#endif

void VM::scanZct() noexcept
{
    if (immediate_ || tearingDown || ctx.tearingDown)
        return;
    SCRIPT_VM_CENSUS(Scans);
    const bool shadowed = syncShadow();
    if (!shadowed)
        countRoots(1);
    collectYoung(false);
    freeZct();
    if (!shadowed)
        countRoots(-1);
    dropTransient();
    setZctLimit();
    restoreCellBudget();
}

void VM::zctPush(CellPtr cell) noexcept
{
    if (zctTop_ == zctCap_) {
        const std::size_t used = std::size_t(zctTop_ - zctBase_);
        const std::size_t cap = std::max<std::size_t>(2 * used, std::max<std::size_t>(zctLimit_, 1024));
        CellPtr* grown;
        try {
            grown = static_cast<CellPtr*>(allocPayload(cap * sizeof(CellPtr)));
        } catch (...) {
            return;
        }
        if (used)
            std::memcpy(grown, zctBase_, used * sizeof(CellPtr));
        if (zctBase_)
            freePayload(zctBase_, std::size_t(zctCap_ - zctBase_) * sizeof(CellPtr));
        zctBase_ = grown;
        zctTop_ = grown + used;
        zctCap_ = grown + cap;
        zctEnd_ = zctBase_ + std::min(zctLimit_, cap);
    }
    *zctTop_++ = cell;
    headerOf(cell)->gc = kInZct;
}

void VM::setZctLimit() noexcept
{
    largeSinceScan_ = 0;
    // (The cells only frames hold were in the table after a scan before the shadow: their room is still left to them.)
    zctLimit_ = std::max<std::size_t>({zctMin_, 2 * zctCount() + shadowCells_, scanned_ / 4});
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (!zctMin_)
        zctLimit_ = 0;  // testing: every allocation scans
#endif
    if (std::size_t(zctCap_ - zctBase_) < zctLimit_) {
        // Room up to the limit, so that compiled code finds its end where the limit is.
        CellPtr* grown;
        try {
            grown = static_cast<CellPtr*>(allocPayload(zctLimit_ * sizeof(CellPtr)));
        } catch (...) {
            zctEnd_ = zctCap_;
            return;
        }
        const std::size_t used = std::size_t(zctTop_ - zctBase_);
        if (used)
            std::memcpy(grown, zctBase_, used * sizeof(CellPtr));
        if (zctBase_)
            freePayload(zctBase_, std::size_t(zctCap_ - zctBase_) * sizeof(CellPtr));
        zctBase_ = grown;
        zctTop_ = grown + used;
        zctCap_ = grown + zctLimit_;
    }
    zctEnd_ = zctBase_ + zctLimit_;
}

void VM::freeZct() noexcept
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    auditCounts();
#endif
    ++immediate_;
    // Every entry leaves the table. A cell at zero now is held by nothing: freeing it frees only what it alone held, none
    // of which is in the table at zero (it had this cell's count). Nothing is added while this runs (`immediate_`).
    std::size_t kept = 0;
    for (CellPtr* p = zctBase_; p < zctTop_; ++p) {
        CellHeader* h = headerOf(*p);
        h->gc = 0;
        if (h->rc == 0)
            zctBase_[kept++] = *p;
    }
    zctTop_ = zctBase_;
    // The old-family part keeps its room, for `zeroCount` to add to in line.
    std::size_t keptOld = 0;
    std::uint64_t bigBytes = 0, bigCells = 0;
    for (detail::GCObject* c : zctOld_) {
        c->inZct = 0;
        if (detail::cellCount(c) != 0)
            continue;
        // A BigInt holds its limbs in its cell, and nothing else: it goes back at once, while it is at hand. (It is in
        // the table once: `inZct` was set.)
        if (c->kind == detail::CellKind::BigInt && !c->pinned && !ctx.tearingDown &&
            c->cellBytes - 1 < mem::LocalHeap::kMaxSmall) {
            bigBytes += c->gcBytes;
            ++bigCells;
            ctx.heap.deallocate(c, c->cellBytes);
            continue;
        }
        zctOld_[keptOld++] = c;
    }
    ctx.heapBytes -= std::min<std::uint64_t>(ctx.heapBytes, bigBytes);
    ctx.liveObjects -= bigCells;
    if (kept && !destroying_ && !tearingDown) {
        destroying_ = true;
        Freed freed;
        for (std::size_t k = 0; k < kept; ++k)
            destroyFrom(zctBase_[k], freed);
        countFreed(freed);
        destroying_ = false;
    } else {
        for (std::size_t k = 0; k < kept; ++k)
            destroy(zctBase_[k]);
    }
    // A string with its characters in its cell, in no table and not pinned, or a BigInt, is given back to the heap here: what
    // `destroyUnreferenced` would do, without asking first whether a frame holds it (nothing does now).
    const bool own = !ctx.tearingDown;
    for (std::size_t k = 0; k < keptOld; ++k) {
        detail::GCObject* c = zctOld_[k];
        if (own && (c->kind == detail::CellKind::String || c->kind == detail::CellKind::BigInt) && c->rt == &ctx &&
            !c->pinned && c->cellBytes && c->cellBytes <= mem::LocalHeap::kMaxSmall) {
            // (A BigInt holds its limbs in its cell, and nothing else.)
            const bool plain = c->kind == detail::CellKind::BigInt ||
                               (!static_cast<const StringCell*>(c)->interned &&
                                !(static_cast<const StringCell*>(c)->bits & StringCell::kOutOfLine));
            if (plain) {
                ctx.heapBytes -= std::min<std::uint64_t>(ctx.heapBytes, c->gcBytes);
                if (c->kind == detail::CellKind::String)
                    --ctx.liveStrings;
                else
                    --ctx.liveObjects;
                ctx.heap.deallocate(c, c->cellBytes);
                continue;
            }
        }
        detail::destroyUnreferenced(c);
    }
    zctOld_.clear();
    --immediate_;
}

bool VM::freeHeldBack() noexcept
{
    if (!deferred || (!zctCount() && youngTop_ == youngBase_) || immediate_ || destroying_ || tearingDown)
        return false;
    scanZct();
    return true;
}

void VM::rootsBegin() noexcept
{
    if (!deferred || immediate_ || tearingDown)
        return;
    // The table is empty for the whole collection, which writes the `gc` word of every cell it looks at, and no cell is
    // young.
    rootsCounted_ = true;
    rootsTransient_ = !syncShadow();
    if (rootsTransient_)
        countRoots(1);
    collectYoung(false);
    freeZct();
    ++immediate_;
}

void VM::rootsEnd() noexcept
{
    if (!rootsCounted_)
        return;
    rootsCounted_ = false;
    --immediate_;
    if (rootsTransient_)
        countRoots(-1);
    dropTransient();
    setZctLimit();
    restoreCellBudget();
}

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
    // The world: the young cells of a minor collection, every cell otherwise. What lies outside it, and a cell that is never
    // freed, counts as a reference from outside.
    Vec<CellPtr> set;
    Vec<CellPtr> work;
    Vec<JSObject*> tables;
    Vec<CellPtr> garbage;
    // Everything up to the garbage list can fail for want of memory, and the collector runs when memory is tight. Until the
    // loop over the garbage, the only thing written to a cell is its `gc` word, so giving up is putting that back.
    try {
    struct Collect
    {
        VM* vm;
        bool minor;
        Vec<CellPtr>* set;
        Vec<CellPtr>* work;
    } collect{this, minor, &set, &work};
    // Each cell is sorted as the heap shows it: there is no list of all of them to make and read again.
    heap.forEachSlot(
        [](void* context, void* slot) {
            auto& c = *static_cast<Collect*>(context);
            const CellPtr cell = static_cast<CellPtr>(slot);
            CellHeader* h = headerOf(cell);
            if (h->flags & cellflags::kImmortal) {
                // Its objects hold their prototypes without a count: what they inherit from stays.
                if (kindOf(cell) == Kind::Object)
                    if (JSObject* p = reinterpret_cast<JSObject*>(cell)->proto(*c.vm))
                        c.work->push_back(reinterpret_cast<CellPtr>(p));
                return;
            }
            if (c.minor && !(h->flags & cellflags::kYoung))
                return;
            c.set->push_back(cell);
            h->gc = (h->rc & kCountMask) | kInSet;
        },
        &collect);

    // A prototype is counted once by the root of the shapes of what inherits from it. That count is not a reference from
    // outside, but a collection that sees the whole heap can tell: whatever inherits from it reaches it below.
    if (!minor) {
        for (CellPtr cell : set) {
            if (kindOf(cell) != Kind::Object || !(headerOf(cell)->flags & cellflags::kIsProto))
                continue;
            Rare* r = reinterpret_cast<JSObject*>(cell)->rare();
            CellHeader* h = headerOf(cell);
            for (const Shape* s = r ? r->childRoot : nullptr; s; s = s->nextAux)
                if (s->proto == reinterpret_cast<JSObject*>(cell) && (h->gc & kCountMask))
                    --h->gc;
        }
    }
    // A plain object with its values all in its cell (no `Rare`): its values are its children, read in place.
    auto plainValues = [&](CellPtr cell, std::uint32_t* count) -> const JSValue* {
        if (kindOf(cell) != Kind::Object)
            return nullptr;
        CellHeader* h = headerOf(cell);
        auto* o = reinterpret_cast<JSObject*>(cell);
        if ((h->flags & cellflags::kHasRare) || o->cls() != ObjClass::Plain || o->slots)
            return nullptr;
        const std::uint32_t n = shapeById(h->shape)->count;
        *count = n < h->aux ? n : h->aux;
        return o->inl();
    };
    detail::GcList kids;
    for (CellPtr cell : set) {
        std::uint32_t n = 0;
        if (const JSValue* values = plainValues(cell, &n)) {
            for (std::uint32_t k = 0; k < n; ++k) {
                if (!values[k].isCell() || !isVmCell(values[k].asCell()))
                    continue;
                CellHeader* kh = headerOf(values[k].asCell());
                if ((kh->gc & kInSet) && (kh->gc & kCountMask))
                    --kh->gc;
            }
            continue;
        }
        kids.clear();
        children(cell, kids);
        for (detail::GCObject* kid : kids) {
            if (!kid || !isVmCell(kid))
                continue;
            CellHeader* kh = headerOf(kid);
            if ((kh->gc & kInSet) && (kh->gc & kCountMask))
                --kh->gc;
        }
    }
    // Whatever still has a reference is reachable from outside the world, and so is what it refers to.
    auto reach = [&](CellPtr cell) {
        CellHeader* h = headerOf(cell);
        if ((h->gc & kInSet) && !(h->gc & kReached)) {
            h->gc |= kReached;
            work.push_back(cell);
        }
    };
    Vec<CellPtr> seeds;
    seeds.swap(work);
    for (CellPtr cell : seeds)
        reach(cell);
    for (CellPtr cell : set) {
        CellHeader* h = headerOf(cell);
        if (h->gc & kCountMask)
            reach(cell);
    }
    while (!work.empty()) {
        CellPtr cell = work.back();
        work.pop_back();
        std::uint32_t n = 0;
        if (const JSValue* values = plainValues(cell, &n)) {
            for (std::uint32_t k = 0; k < n; ++k)
                if (values[k].isCell() && isVmCell(values[k].asCell()))
                    reach(values[k].asCell());
        } else {
            kids.clear();
            children(cell, kids, true);
            for (detail::GCObject* kid : kids)
                if (kid && isVmCell(kid))
                    reach(kid);
        }
        if (kindOf(cell) == Kind::Object) {
            auto* o = reinterpret_cast<JSObject*>(cell);
            if (JSObject* p = o->proto(*this))
                reach(reinterpret_cast<CellPtr>(p));
            if (Rare* r = o->rare(); r && r->ext && r->ext->ephemeron())
                tables.push_back(o);
        }
        if (work.empty() && !tables.empty()) {
            // A weak table keeps a value while its key is reached; a key outside the world counts as reached.
            for (JSObject* t : tables) {
                Vec<JSValue> held;
                t->rare()->ext->values(held);
                for (std::size_t i = 0; i + 1 < held.size(); i += 2) {
                    const JSValue key = held[i], value = held[i + 1];
                    if (!value.isCell() || !isVmCell(value.asCell()))
                        continue;
                    bool alive = true;
                    if (key.isCell() && isVmCell(key.asCell())) {
                        CellHeader* kh = headerOf(key.asCell());
                        alive = !(kh->gc & kInSet) || (kh->gc & kReached);
                    }
                    if (alive)
                        reach(value.asCell());
                }
            }
        }
    }
    garbage.reserve(set.size());
    } catch (...) {
        for (CellPtr cell : set)
            headerOf(cell)->gc = 0;
        return;
    }
    for (CellPtr cell : set) {
        CellHeader* h = headerOf(cell);
        if (!(h->gc & kReached)) {
            ++h->rc;  // held until it has been emptied: nothing frees it on the way
            garbage.push_back(cell);  // keeps its gc word, for the tables below to tell it is dead
        } else {
            h->gc = 0;
            h->flags &= std::uint8_t(~cellflags::kYoung);
        }
    }
    // A table that lives lets go of the entries of keys that do not.
    for (JSObject* t : tables)
        t->rare()->ext->dropEntries(
            [](void*, JSValue key) {
                if (!key.isCell() || !isVmCell(key.asCell()))
                    return false;
                const std::uint32_t gc = headerOf(key.asCell())->gc;
                return (gc & kInSet) && !(gc & kReached);
            },
            nullptr);
    for (CellPtr cell : garbage)
        headerOf(cell)->gc = 0;
    ctx.gcFreed += garbage.size();
    if (minor)
        SCRIPT_VM_CENSUS(CycleMinor);
    else
        SCRIPT_VM_CENSUS(CycleFull);
    SCRIPT_VM_CENSUS_ADD(CycleCells, set.size());
    SCRIPT_VM_CENSUS_ADD(CycleGarbage, garbage.size());
    for (CellPtr cell : garbage)
        clearReferences(*this, cell);
    // A dead prototype lets go of its root's count; its shapes are freed once what had them is gone.
    Vec<Shape*> deadRoots;
    for (CellPtr cell : garbage) {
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
    for (CellPtr cell : garbage)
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
    if (garbage.size() * 8 < set.size())
        room = std::max<std::uint64_t>(room, liveCells * 3);
    cellBudget_ = liveCells + room;
}

void VM::releaseRealmRoots(RealmState& s) noexcept
{
    for (JSValue& v : s.scriptCallbacks) {
        release(v);
        v = JSValue::undefined();
    }
    for (JSValue& v : s.scriptBuiltins) {
        release(v);
        v = JSValue::undefined();
    }
    release(s.intl);
    s.intl = JSValue::undefined();
    release(s.temporal);
    s.temporal = JSValue::undefined();
    for (auto& [name, key] : s.lexicalKeys) {
        detail::decRef(name);
        detail::decRef(key);
    }
    s.lexicalKeys.clear();
    for (const RegExpSlot& s : s.regexpSlots) {
        release(s.value);
        release(toJSValue(s.owner));
        detail::decRef(s.key);
    }
    s.regexpSlots.clear();
    if (s.jsonProtoCell)
        releaseValidity(s.jsonProtoCell);
    s.jsonProtoCell = nullptr;
    for (RegExpLiteral& l : s.regexpLiterals) {
        if (l.pattern.bits)
            release(l.pattern);
        if (l.flags.bits)
            release(l.flags);
        if (l.shared.bits)
            release(l.shared);
        l = RegExpLiteral{};
    }
    release(s.regexpCtor);
    release(s.regexpExec);
    release(s.promiseCtor);
    release(s.promiseThen);
    for (JSValue& v : s.tableIterators) {
        release(v);
        v = JSValue::undefined();
    }
    release(s.arraySpecies);
    s.arraySpecies = JSValue::undefined();
    release(s.promiseSpecies);
    release(s.promiseResolveFn);
    release(s.promiseWithResolversFn);
    s.promiseThen = s.promiseSpecies = s.promiseResolveFn = s.promiseWithResolversFn = JSValue::undefined();
    release(s.typedSpecies);
    s.typedSpecies = JSValue::undefined();
    release(s.arrayConstructor);
    release(s.legacyInput);
    s.legacyInput = JSValue::undefined();
    for (JSValue& c : s.typedCtors) {
        release(c);
        c = JSValue::undefined();
    }
    s.regexpCtor = s.regexpExec = s.promiseCtor = s.arrayConstructor = JSValue::undefined();
    if (s.global) {
        detail::decRef(reinterpret_cast<CellPtr>(s.global));
        s.global = nullptr;
    }
    for (auto& entry : s.hostBindings) {
        for (JSObject* o : {entry.second.first, entry.second.second})
            if (o)
                detail::decRef(reinterpret_cast<CellPtr>(o));
    }
    s.hostBindings.clear();
    for (JSObject* p : s.ctorProtos)
        detail::decRef(reinterpret_cast<CellPtr>(p));
    s.ctorProtos.clear();
    for (JSObject*& p : s.errorProtos) {
        if (p)
            detail::decRef(reinterpret_cast<CellPtr>(p));
        p = nullptr;
    }
    for (JSObject*& p : s.protos.iteratorFamilies) {
        if (p)
            detail::decRef(reinterpret_cast<CellPtr>(p));
        p = nullptr;
    }
    for (JSObject*& p : s.protos.typedArrays) {
        if (p)
            detail::decRef(reinterpret_cast<CellPtr>(p));
        p = nullptr;
    }
    for (JSObject** p : {&s.protos.object, &s.protos.function, &s.protos.array, &s.protos.number, &s.protos.string, &s.protos.boolean,
                         &s.protos.symbol, &s.protos.bigint, &s.protos.generator, &s.protos.iterator,
                          &s.protos.nativeIterator, &s.protos.map, &s.protos.set, &s.protos.weakMap, &s.protos.weakSet, &s.protos.regexp, &s.protos.date, &s.protos.promise, &s.protos.arrayBuffer, &s.protos.asyncGenerator, &s.protos.sharedArrayBuffer, &s.protos.iteratorHelper,
                         &s.protos.wrapForValidIterator, &s.protos.suppressedError, &s.protos.disposableStack, &s.protos.asyncDisposableStack, &s.protos.arguments, &s.protos.generatorFunction, &s.protos.asyncFunction,
                         &s.protos.asyncGeneratorFunction}) {
        if (*p)
            detail::decRef(reinterpret_cast<CellPtr>(*p));
        *p = nullptr;
    }
}

void VM::releaseRoots() noexcept
{
    bi::dropAsyncWaits(*this);
    allYoungOld();
    megaClear();
    for (JSValue& v : smallStrings) {
        release(v);
        v = JSValue::undefined();
    }
    release(stackSeenText);
    stackSeenText = JSValue::undefined();
    for (JSValue& v : scriptCallbacks) {
        release(v);
        v = JSValue::undefined();
    }
    for (JSValue& v : scriptBuiltins) {
        release(v);
        v = JSValue::undefined();
    }
    release(intl);
    intl = JSValue::undefined();
    release(temporal);
    temporal = JSValue::undefined();
    for (JSValue& v : recentParts) {
        release(v);
        v = JSValue::undefined();
    }
    for (NumberText& n : numberTexts) {
        if (n.text)
            detail::decRef(n.text);
        n = NumberText{};
    }
    tearingDown = true;
    // (Cells go without leaving their lists from here on.)
    std::fill(std::begin(freshViews), std::end(freshViews), nullptr);
    freshViewLive = 0;
    dropShadow();
    for (MicroJob& job : jobs) {
        release(job.a);
        release(job.b);
        release(job.c);
    }
    for (JSValue& v : jobContexts)
        release(v);
    jobContexts.clear();
    release(asyncContext);
    asyncContext = JSValue::undefined();
    jobs.clear();
    for (JSValue& p : rejectedUnhandled)
        release(p);
    rejectedUnhandled.clear();
    for (Key& k : symbolRegistry)
        if (k)
            detail::decRef(std::exchange(k, nullptr));
    Vec<Key>().swap(symbolRegistry);
    symbolsRegistered = 0;
    for (Key* k : {&atoms.length, &atoms.prototype, &atoms.constructor, &atoms.name, &atoms.value, &atoms.toString_, &atoms.valueOf_, &atoms.done, &atoms.next,
                   &atoms.symIterator, &atoms.symAsyncIterator, &atoms.symToPrimitive, &atoms.symToStringTag,
                   &atoms.symHasInstance, &atoms.symSpecies, &atoms.lastIndex, &atoms.index, &atoms.input,
                   &atoms.groups, &atoms.indices, &atoms.symMatch, &atoms.symMatchAll, &atoms.symReplace, &atoms.symSearch,
                   &atoms.symSplit, &atoms.symIsConcatSpreadable, &atoms.symUnscopables, &atoms.symDispose, &atoms.symAsyncDispose, &atoms.symMetadata, &atoms.errorStack, &atoms.message, &atoms.stackTraceLimit, &atoms.then, &atoms.return_,
                   &atoms.join, &atoms.callee, &atoms.flags, &atoms.exec, &atoms.add, &atoms.set, &atoms.get, &atoms.enumerable,
                   &atoms.configurable, &atoms.writable, &atoms.undefined_, &atoms.null_, &atoms.true_,
                   &atoms.false_}) {
        if (*k)
            detail::decRef(*k);
        *k = nullptr;
    }
    for (TrapKey& t : trapKeys) {
        if (t.key)
            detail::decRef(t.key);
        t = TrapKey{};
    }
    for (KeyOnce& k : keyOnce)
        detail::decRef(k.key);
    keyOnce.clear();
    for (JSValue& name : typeofNames) {
        if (name.bits)
            release(name);
        name = JSValue::raw(0);
    }
    for (JoinSeen& entry : joinsSeen) {
        if (entry.joined) {  // (only then are the counts held)
            detail::decRef(entry.head);
            detail::decRef(entry.tail);
            detail::decRef(entry.joined);
        }
        entry = JoinSeen{};
    }
    for (ForInNames& entry : forInNames) {
        for (Key k : entry.names)
            release(JSValue::cell(k));
        release(entry.keys);
        entry = ForInNames{};
    }
    for (JsonShapeKeys& entry : jsonShapes) {
        for (Key k : entry.names)
            release(JSValue::cell(k));
        entry = JsonShapeKeys{};
    }
    for (JsonStep& step : jsonSteps) {
        if (step.key)
            release(JSValue::cell(step.key));
        step = JsonStep{};
    }
    if (jsonToJson)
        release(JSValue::cell(jsonToJson));
    jsonToJson = nullptr;
    release(exception);
    exception = JSValue::undefined();
    release(returnMarker);
    release(returnValue);
    returnMarker = returnValue = JSValue::undefined();
    for (CodeBlock** slot : codeRoots_)
        if (*slot) {
            releaseCode(*slot);
            *slot = nullptr;
        }
    codeRoots_.clear();
    releaseImageStrings(*this);
    for (Key& k : smallIndexKeys) {
        if (k)
            detail::decRef(k);
        k = nullptr;
    }
    for (Key*& chunk : indexKeyChunks) {
        if (!chunk)
            continue;
        for (std::size_t i = 0; i < kSmallIndexKeys; ++i)
            if (chunk[i])
                detail::decRef(chunk[i]);
        freePayload(chunk, kSmallIndexKeys * sizeof(Key));
        chunk = nullptr;
    }
    releaseRealmRoots(*this);
    // (The slot of the realm that runs has no global object: its state is the VM's own, released above.)
    for (RealmSlot& slot : realms_)
        if (slot.state && slot.global)
            releaseRealmRoots(*slot.state);
    realms_.clear();

    // What is still alive is held by a handle the embedder forgot or sits in a cycle. Pin everything, cut every edge,
    // then give back the memory, so that nothing is touched after it is freed.
    detail::GcList all;
    heap.forEachSlot([](void* list, void* slot) { static_cast<detail::GcList*>(list)->push_back(static_cast<CellPtr>(slot)); },
                     &all);
    for (CellPtr c : all)
        ++headerOf(c)->rc;
    for (CellPtr c : all)
        clearReferences(*this, c);
    // The constants of a merged block that are cells of this family (`mergeInline`): the blocks go with the functions below.
    codeByUid_.forEach([this](std::uint64_t, CodeBlock* code) {
        for (JSValue& v : code->consts)
            if (v.isCell() && isVmCell(v.asCell())) {
                release(v);
                v = JSValue::undefined();
            }
    });
    for (std::uint32_t id = 1; id < shapeCount_; ++id)
        if (Shape* s = shapeTable_[id]) {
            shapeTable_[id] = nullptr;
            destroyShape(s);
        }
    for (CellPtr c : all)
        destroyNow(c);
    pending_.clear();
}

}  // namespace vm
}  // namespace internal
}  // namespace script
