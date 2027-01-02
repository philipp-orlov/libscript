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

// ---------------------------------------------------------------- allocation ---

void* VM::allocCellSlow(std::size_t bytes)
{
    if (BASE_UNLIKELY(bytes > TraceHeap::kMaxSmall))
        throw Error(ErrorCode::OutOfMemory, "a cell of the vm core is larger than the heap's small limit");
    return ctx.allocateTracedSlow(TraceHeap::Space::Cells, bytes);
}

void* VM::allocPayload(std::size_t bytes)
{
    ctx.reserve(bytes);
    void* p = PoolAlloc<std::uint8_t>().allocate(bytes);
    ctx.charge(bytes);
    ownedBytes_ += bytes;
    return p;
}

void VM::freePayload(void* p, std::size_t bytes) noexcept
{
    PoolAlloc<std::uint8_t>().deallocate(static_cast<std::uint8_t*>(p), bytes);
    ctx.heapBytes -= bytes;
    ownedBytes_ -= bytes;
}

void* VM::allocStorage(JSObject* owner, std::size_t bytes)
{
    if (bytes <= TraceHeap::kMaxSmall) {
        void* const p = ctx.allocateBuffer(bytes);
        if (owner)
            writeBarrier(owner);
        return p;
    }
    void* p = allocPayload(bytes);
    if (owner) {
        writeBarrier(owner);
        needsFinalizer(owner);
    }
    return p;
}

void VM::freeStorage(void* p, std::size_t bytes) noexcept
{
    if (bytes <= TraceHeap::kMaxSmall)
        ctx.traced->freeBuffer(p, bytes);
    else
        freePayload(p, bytes);
}

void VM::needsFinalizer(JSObject* o)
{
    if (o->h.flags & cellflags::kFinalizer)
        return;
    finalizable_.push_back(reinterpret_cast<CellPtr>(o));
    o->h.flags |= cellflags::kFinalizer;
}

void VM::holdForeign(detail::GCObject* cell)
{
    if (cellListed(cell) || ContextImpl::isTracedCell(cell))
        return;
    foreign_.push_back(cell);
    setCellListed(cell, true);
    ::script::detail::incRef(cell);
}

void VM::chargeExternal(std::size_t bytes)
{
    ctx.reserve(bytes);
    ctx.charge(bytes);
}

void VM::unchargeExternal(std::size_t bytes) noexcept { ctx.heapBytes -= bytes; }

void* VM::regrowPayload(void* p, std::size_t oldBytes, std::size_t newBytes)
{
    if (oldBytes <= TraceHeap::kMaxSmall || newBytes <= TraceHeap::kMaxSmall)
        return nullptr;  // (a buffer of the traced heap, or to be one)
    if (newBytes > oldBytes)
        ctx.reserve(newBytes - oldBytes);
    void* q = payload_cache::regrow(p, oldBytes, newBytes);
    if (!q)
        return nullptr;
    ctx.heapBytes += newBytes;
    ctx.heapBytes -= oldBytes;
    ownedBytes_ += newBytes;
    ownedBytes_ -= oldBytes;
    if (newBytes > oldBytes) {
        ctx.totalAllocated += newBytes - oldBytes;
        ctx.nextGcBytes += std::min<std::uint64_t>(newBytes - oldBytes, std::exchange(ctx.collectedFor_, 0));
    }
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
                case ObjClass::SparseArray: return TraceHeap::slotBytesAt(cell);
                case ObjClass::TypedArray: return sizeof(JSTypedArray);
                case ObjClass::Function: return JSFunction::bytesFor(static_cast<const JSFunction*>(o)->nUpvals());
                case ObjClass::Promise: return sizeof(JSPromise);
                case ObjClass::Proxy: return sizeof(JSProxy);
                case ObjClass::RegExpCell: return JSObject::bytesFor(o->h.aux) + JSObject::kRegExpStateBytes;
                case ObjClass::Generator: case ObjClass::AsyncGenerator: case ObjClass::Iterator: case ObjClass::Map: case ObjClass::Set:
                case ObjClass::WeakMap: case ObjClass::WeakSet: case ObjClass::Date: {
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
    if (hasElems(o) && static_cast<JSArray*>(o)->ownsElems())
        bytes += 8u * static_cast<JSArray*>(o)->capacity;
    return bytes;
}

// ---------------------------------------------------------------- the end of a cell ---

void finalize(VM& vm, JSObject* o) noexcept
{
    if (NativeState* st = o->embeddedState())
        st->~NativeState();
    switch (o->cls()) {
        case ObjClass::Array:
        case ObjClass::Arguments: {
            auto* a = static_cast<JSArray*>(o);
            if (a->ownsElems())
                if (const JSArray::StoreBlock b = a->storeBlock(); b.bytes > TraceHeap::kMaxSmall)
                    vm.freePayload(b.at, b.bytes);
            break;
        }
        case ObjClass::TypedArray: {
            auto* t = static_cast<JSTypedArray*>(o);
            if (t->ownsBytes() && t->ownBytes() > TraceHeap::kMaxSmall)
                vm.freePayload(t->data, t->ownBytes());
            break;
        }
        case ObjClass::Function: {
            auto* f = static_cast<JSFunction*>(o);
            if (8u * std::size_t(f->nUpvals()) > TraceHeap::kMaxSmall)
                vm.freePayload(f->upvals(), 8u * f->nUpvals());
            break;
        }
        default: break;
    }
    if (o->slots && o->slotsHeader()->pad)
        return;  // a shared header and `Rare` (a promise's resolver): nothing of them is this object's
    if (Rare* r = o->rare()) {
        // A prototype that goes: what was learned from its chain no longer holds, and the lists of the objects above it
        // (which may live on: `Object.prototype`, a generator prototype's own) drop its cell at their next growth.
        vm.invalidateChain(o);
        if (r->validity) {
            vm.endValidity(r->validity);
            vm.releaseValidity(r->validity);
        }
        for (ValidityCell* c : r->protoUsers)
            vm.releaseValidity(c);
        if (r->childRoot && r->childRoot->proto == o)
            vm.deadRoots_.push_back(r->childRoot);
        if (r->ext) {
            if (o->cls() == ObjClass::ArrayBuffer)
                if (auto* b = static_cast<BufferState*>(r->ext); !b->release && b->capacity <= TraceHeap::kMaxSmall)
                    b->data = nullptr;  // (in the traced heap: it goes with its owner)
            vm.deadStates_.push_back(r->ext);
        }
        if (r->dict) {
            vm.dictionaryGains(*r->dict);
            r->dict->~Dictionary();
            PoolAlloc<Dictionary>().deallocate(r->dict, 1);
            Shape* s = vm.shapeById(o->h.shape);
            if (s && !(s->flags & Shape::kSharedDict))
                vm.freeShape(s);  // a cached dictionary's own (the shared one goes with its root)
        }
        r->~Rare();
    }
    if (o->slots)
        if (const std::size_t bytes = sizeof(SlotsHeader) + 8u * std::size_t(o->slotsHeader()->capacity); bytes > TraceHeap::kMaxSmall)
            vm.freePayload(o->slotsHeader(), bytes);
}

void VM::dueAtHost() noexcept
{
    if (!retiredCode_.empty())
        releaseRetiredCode();
    if (stackTrimDue_)
        trimStack();
    if (codeDropDue_)
        dropColdCode();
    if (copyDropDue_)
        dropCopies();
    if (shapeRecycleDue_)
        recycleShapeIds();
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

void VM::releaseRealmRoots(RealmState& s) noexcept
{
    if (s.jsonProtoCell)
        releaseValidity(s.jsonProtoCell);
    s.jsonProtoCell = nullptr;
}

void VM::releaseRoots() noexcept
{
    tearingDown = true;
    dropBaseJobs(*this, nullptr);
    // (A helper that compiles looks at cells.)
    codeByUid_.forEach([&](std::uint64_t, CodeBlock* code) {
        code->only = nullptr;
        dropGraphJobOf(code->tier1, this);
    });
    bi::dropAsyncWaits(*this);
    megaClear();
    for (TrapSet& s : trapSets)
        clearTrapSet(s);
    jobContexts.clear();
    jobs.clear();
    // What the host gave goes first: a finalizer of its may still ask about other cells, which are all there.
    for (CellPtr c : finalizable_) {
        auto* o = reinterpret_cast<JSObject*>(c);
        if (NativeState* st = o->embeddedState())
            st->clear(*this);
        if (Rare* r = o->rare(); r && r->ext && !o->slotsHeader()->pad)
            r->ext->clear(*this);
    }
    for (CodeBlock** slot : codeRoots_)
        if (*slot) {
            releaseCode(*slot);
            *slot = nullptr;
        }
    codeRoots_.clear();
    for (KeptFunction& k : keptFunctions)
        if (k.code)
            releaseCode(k.code);
    keptFunctions.clear();
    releaseImageStrings(*this);
    for (Key*& chunk : indexKeyChunks) {
        if (chunk)
            freePayload(chunk, kSmallIndexKeys * sizeof(Key));
        chunk = nullptr;
    }
    releaseRealmRoots(*this);
    // (The slot of the realm that runs has no global object: its state is the VM's own, released above.)
    for (RealmSlot& slot : realms_)
        if (slot.state && slot.global)
            releaseRealmRoots(*slot.state);
    // (A buffer may go before its views: they do not look at it.)
    for (CellPtr c : finalizable_)
        if (auto* o = reinterpret_cast<JSObject*>(c); o->cls() == ObjClass::TypedArray)
            if (auto* t = static_cast<JSTypedArray*>(o); !t->ownsBytes())
                t->buffer = JSValue::undefined(), t->data = nullptr;
    for (CellPtr c : finalizable_)
        finalize(*this, reinterpret_cast<JSObject*>(c));
    finalizable_.clear();
    finalizableOld_ = 0;
    resetRemembered();
    dirtyCodeUids_.clear();
    youngShapes_.clear();
    bi::forgetRegExps(*this);
    deadRoots_.clear();
    settling_.clear();
    releaseDeadStates();
    freeOrphanCode(true);
    realms_.clear();
    for (std::uint32_t id = 1; id < shapeCount_; ++id)
        if (Shape* s = shapeTable_[id]) {
            shapeTable_[id] = nullptr;
            destroyShape(s);
        }
    for (detail::GCObject* c : foreign_) {
        setCellListed(c, false);
        ::script::detail::decRef(c);
    }
    foreign_.clear();
    foreignOld_ = 0;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
