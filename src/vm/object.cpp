// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include <cstdlib>
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/image.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/jit.hpp"

#include <cstring>

#include "script/internal/code_region.hpp"
#include "jit/opt_analysis.hpp"

#include "script/internal/heap.hpp"
#include "script/internal/ecmascript/object.hpp"

namespace script {
namespace internal {
namespace vm {

// ------------------------------------------------------------------ creation ---

JSObject* VM::newObject(Shape* root, std::uint8_t aux)
{
    if (root->aux != aux)
        root = rootShapeFor(root->proto, aux);
    auto* o = static_cast<JSObject*>(allocCell(JSObject::bytesFor(aux), Kind::Object, ObjClass::Plain, aux));
    o->h.shape = root->id;
    o->slots = nullptr;
    return o;
}

JSObject* VM::newObject(JSObject* proto, std::uint8_t aux)
{
    return newObject(rootShapeFor(proto, aux), aux);
}

JSObject* VM::newDictionaryObject(JSObject* proto, std::uint8_t aux, std::uint32_t capacity)
{
    JSObject* const o = newObject(proto, aux);
    o->toDictionary(*this);
    if (capacity > aux)
        o->reserveSlot(*this, capacity - 1);
    o->rare()->dict->entries.reserve(capacity);
    return o;
}

std::uint8_t VM::createSlots(JSObject* proto)
{
    // (Objects under none and plain ones are of too many kinds for one of them to tell of the next.)
    if (!proto || proto == protos.object)
        return 3;
    const Shape* const root = rootShapeFor(proto, 3);
    return std::max<std::uint8_t>(3, root->base ? root->base->slotHint : 0);
}

JSObject* VM::createObject(JSObject* proto)
{
    return newObject(proto, createSlots(proto));
}

BufferState::~BufferState() { dropBytes(); }

void BufferState::dropBytes() noexcept
{
    if (release) {
        vm->unchargeExternal(capacity);
        void (*fn)(void*, void*) = release;
        release = nullptr;
        fn(data, owner);
    } else if (data) {
        vm->freeStorage(data, capacity ? capacity : 1);
    }
    data = nullptr;
}

void BufferState::refreshViews() noexcept
{
    for (JSTypedArray* t : views) {
        const std::size_t esz = kElemSize[std::size_t(t->kind)];
        t->data = data ? data + t->byteOffset : nullptr;
        if (detached || t->byteOffset > size) {
            t->length = 0;
        } else if (t->tracking) {
            t->length = std::uint32_t((size - t->byteOffset) / esz);
        } else {
            t->length = t->byteOffset + std::size_t(t->fixedLength) * esz <= size ? t->fixedLength : 0;
        }
        if (std::exchange(t->rested, false))
            vm->epochMoved(t);
    }
}

void VM::listView(JSObject* buffer, JSTypedArray* view)
{
    ViewList& views = static_cast<BufferState*>(buffer->rare()->ext)->views;
    if (views.empty())
        viewed_.push_back(reinterpret_cast<CellPtr>(buffer));
    views.push_back(view);
}

JSObject* VM::newEmptyArrayBuffer()
{
    JSObject* o = newObject(protos.arrayBuffer);
    o->h.cls = std::uint8_t(ObjClass::ArrayBuffer);
    auto* state = new BufferState();
    state->vm = this;
    o->rareOf(*this).ext = state;
    return o;
}

JSObject* VM::newArrayBuffer(std::size_t bytes, std::size_t maxBytes, bool resizable, bool clear)
{
    const std::size_t capacity = resizable ? maxBytes : bytes;
    if (capacity > (std::size_t(1) << 31)) {
        throwError(ErrorCode::RangeError, "Array buffer allocation failed");
        return nullptr;
    }
    // The bytes come from the payload pool and count as heap bytes: a program that drops large buffers reaches the next
    // scan and the collector by them (`noteLarge`), and the general allocator is not called. Only the bytes in use are
    // zeroed; a resize zeroes what it adds.
    // (The object first: until it has the bytes, nothing says that they are in use.)
    JSObject* o = newEmptyArrayBuffer();
    auto* state = static_cast<BufferState*>(o->rare()->ext);
    try {
        state->data = static_cast<std::uint8_t*>(allocStorage(o, capacity ? capacity : 1));
    } catch (const std::bad_alloc&) {
        throwError(ErrorCode::RangeError, "Array buffer allocation failed");
        return nullptr;
    }
    if (clear)
        std::memset(state->data, 0, bytes);
    state->resizable = resizable;
    state->capacity = capacity;
    state->size = bytes;
    return o;
}

JSObject* VM::newExternalArrayBuffer(void* bytes, std::size_t size, void (*releaseFn)(void*, void*), void* owner)
{
    chargeExternal(size);
    auto* state = new BufferState();
    state->vm = this;
    state->capacity = size;
    state->size = size;
    state->data = static_cast<std::uint8_t*>(bytes);
    state->release = releaseFn;
    state->owner = owner;
    JSObject* o = newObject(protos.arrayBuffer);
    o->h.cls = std::uint8_t(ObjClass::ArrayBuffer);
    o->rareOf(*this).ext = state;
    return o;
}

JSTypedArray* VM::newTypedArray(JSObject* proto, ElemKind kind, JSObject* buffer, std::uint32_t byteOffset, std::uint32_t length)
{
    return newTypedArrayOfShape(rootShapeFor(proto, 0)->id, kind, buffer, byteOffset, length);
}

JSTypedArray* VM::newTypedArrayOfShape(std::uint32_t shape, ElemKind kind, JSObject* buffer, std::uint32_t byteOffset, std::uint32_t length)
{
    return newViewOfShape(shape, kind, buffer, static_cast<BufferState*>(buffer->rare()->ext)->data + byteOffset, byteOffset, length);
}

JSTypedArray* VM::newViewOfShape(std::uint32_t shape, ElemKind kind, JSObject* buffer, std::uint8_t* data, std::uint32_t byteOffset,
                                 std::uint32_t length)
{
    auto* t = static_cast<JSTypedArray*>(allocCell(sizeof(JSTypedArray), Kind::Object, ObjClass::TypedArray, 0));
    t->h.shape = shape;
    t->slots = nullptr;
    t->data = data;
    t->length = length;
    t->kind = kind;
    t->byteOffset = byteOffset;
    t->fixedLength = length;
    t->tracking = t->rested = false;
    t->buffer = toJSValue(buffer);
    detail::incRef(reinterpret_cast<CellPtr>(buffer));
    if (static_cast<BufferState*>(buffer->rare()->ext)->immutable)
        t->h.cls = std::uint8_t(ObjClass::FixedTypedArray);
    listView(buffer, t);
    return t;
}

JSTypedArray* VM::newTypedArray(JSObject* proto, ElemKind kind, std::uint32_t length, bool clear)
{
    return newTypedArrayOfShape(rootShapeFor(proto, 0)->id, kind, length, clear);
}

JSTypedArray* VM::newTypedArrayOfShape(std::uint32_t shape, ElemKind kind, std::uint32_t length, bool clear)
{
    const std::size_t bytes = std::size_t(length) * kElemSize[std::size_t(kind)];
    // (The cell first, with no elements: until it has the bytes, nothing says that they are in use.)
    auto* t = static_cast<JSTypedArray*>(allocCell(sizeof(JSTypedArray), Kind::Object, ObjClass::TypedArray, 0));
    t->h.shape = shape;
    t->slots = nullptr;
    t->data = nullptr;
    t->length = 0;
    t->kind = kind;
    t->byteOffset = 0;
    t->fixedLength = 0;
    t->tracking = t->rested = false;
    t->buffer = JSValue::undefined();
    if (bytes <= (std::size_t(1) << 31)) {
        try {
            t->data = static_cast<std::uint8_t*>(allocStorage(t, bytes ? bytes : 1));
        } catch (const std::bad_alloc&) {
        }
    }
    if (!t->data) {
        throwError(ErrorCode::RangeError, "Array buffer allocation failed");
        return nullptr;
    }
    t->length = t->fixedLength = length;
    if (clear)
        std::memset(t->data, 0, bytes);
    return t;
}

JSObject* VM::bufferOfTyped(JSTypedArray* t)
{
    if (isObject(t->buffer))
        return asObject(t->buffer);
    if (!t->data)
        return nullptr;
    // The buffer takes the bytes over where they are: the typed array's `data` stays good.
    auto* state = new BufferState();
    state->vm = this;
    state->capacity = state->size = std::size_t(t->fixedLength) * kElemSize[std::size_t(t->kind)];
    state->data = t->data;
    JSObject* o = newObject(protos.arrayBuffer);
    o->h.cls = std::uint8_t(ObjClass::ArrayBuffer);
    o->rareOf(*this).ext = state;
    t->buffer = toJSValue(o);
    writeBarrier(t);
    listView(o, t);
    return o;
}

JSArray* VM::newArray(JSObject* proto, std::uint32_t length, std::uint32_t capacity)
{
    Shape* root = rootShapeFor(proto, 0);
    if (capacity < length)
        capacity = length;
    const std::uint32_t inCell = capacity > JSArray::kSmall && capacity <= JSArray::kMostSmall ? capacity : JSArray::kSmall;
    auto* a = static_cast<JSArray*>(allocCell(JSArray::bytesFor(inCell), Kind::Object, ObjClass::Array, 0));
    a->h.shape = root->id;
    a->slots = nullptr;
    a->store = a->small;
    a->length = 0;
    a->packed = 0;
    a->site = 0;
    a->capacity = inCell;
    if (capacity > inCell)
        a->reserve(*this, capacity);
    if (length) {
        for (std::uint32_t i = 0; i < length; ++i)
            a->store[i] = JSValue::hole();
        a->length = length;
    }
    return a;
}

Box* VM::newBox(JSValue value)
{
    auto* b = static_cast<Box*>(allocCell(sizeof(Box), Kind::Box, ObjClass::Plain));
    b->value = value;
    return b;
}

GetterSetter* VM::newGetterSetter(JSValue getter, JSValue setter)
{
    auto* g = static_cast<GetterSetter*>(allocCell(sizeof(GetterSetter), Kind::GetterSetter, ObjClass::Plain));
    g->getter = getter;
    g->setter = setter;
    return g;
}

CodeBlock* VM::newCodeBlock(Key name, std::uint32_t length, bool constructor, bool listed)
{
    freeDeadCode(kDeadPerNew);
    auto* code = ::new (PoolAlloc<CodeBlock>().allocate(1)) CodeBlock();
    code->length = length;
    code->constructor = constructor;
    code->name = name;
    if (name)
        detail::incRef(name);
    code->rootUid = code->uid = nextCodeUid_++;
    if (listed) {
        codeByUid_.insert(code->uid, code);
        dirtyCode(code);
    }
    ctx.hastenCollection(sizeof(CodeBlock));
    return code;
}

namespace {

/// SCRIPT_VM_STUB_GUARD=1 (test builds): each stub ends at a page that cannot be read, so that reading past a
/// `CodeHead` of a function that has not run stops the program at once.
bool stubGuard() noexcept
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool on = [] {
        const char* v = std::getenv("SCRIPT_VM_STUB_GUARD");
        return v && *v == '1';
    }();
    return on;
#else
    return false;
#endif
}

void* allocStub()
{
    if (!stubGuard())
        return PoolAlloc<CodeHead>().allocate(1);
    const std::size_t page = sys::pageSize();
    const sys::VmRegion r = sys::vmReserve(2 * page);  // no access; the first page is given some
    sys::vmCommit(r.base, page);
    return static_cast<char*>(r.base) + page - sizeof(CodeHead);
}

void freeStub(CodeHead* head) noexcept
{
    if (!stubGuard()) {
        PoolAlloc<CodeHead>().deallocate(head, 1);
        return;
    }
    const std::size_t page = sys::pageSize();
    sys::vmUnmap(reinterpret_cast<char*>(head) + sizeof(CodeHead) - page, 2 * page);
}

}  // namespace

CodeBlock* VM::newCodeStub(Key name, bool constructor)
{
    static_assert(sizeof(CodeHead) % alignof(CodeBlock) == 0 && sizeof(CodeHead) <= 192, "a stub is one block of 192 bytes");
    freeDeadCode(kDeadPerNew);
    auto* head = ::new (allocStub()) CodeHead();
    head->flags = CodeBlock::kSmall;
    head->constructor = constructor;
    head->name = name;
    if (name)
        detail::incRef(name);
    head->rootUid = head->uid = nextCodeUid_++;
    return static_cast<CodeBlock*>(head);
}

void JSFunction::setCode(CodeBlock* c) noexcept
{
    code = c;
    root = c ? c->rootId() : 0;
}

CodeBlock* VM::fullCode(CodeBlock* code)
{
    if (BASE_LIKELY(!(code->flags & CodeBlock::kSmall)))
        return code;
    auto* full = ::new (PoolAlloc<CodeBlock>().allocate(1)) CodeBlock();
    CodeHead& head = *code;
    static_cast<CodeHead&>(*full) = std::move(head);
    full->flags &= ~std::uint32_t(CodeBlock::kSmall);
    if (full->parent)
        full->parent->children[full->stubIndex] = full;
    if (full->only)
        full->only->setCode(full);
    if (full->flags & CodeBlock::kOrphan)
        *std::find(orphanCode_.begin(), orphanCode_.end(), code) = full;
    head.~CodeHead();
    freeStub(&head);
    if (full->lazy)
        listCode(full);  // (one from an image is listed once its body is read)
    return full;
}

void VM::listCode(CodeBlock* code)
{
    codeByUid_.insert(code->uid, code);
    dirtyCode(code);
}

void VM::releaseCode(CodeBlock* code) noexcept
{
    if (--code->refs != 0 || (code->flags & CodeBlock::kOrphan))
        return;
    try {
        orphanCode_.push_back(code);
        code->flags |= CodeBlock::kOrphan;
    } catch (...) {
        // (Out of memory: it stays until the context ends.)
    }
}

void VM::freeOrphanCode(bool all) noexcept
{
    // (A block that goes may leave others behind, at the end of the list.)
    std::size_t kept = 0;
    for (std::size_t i = 0; i < orphanCode_.size(); ++i) {
        CodeBlock* const code = orphanCode_[i];
        if (!all && !code->refs && code->markedAt == markEpoch_) {
            orphanCode_[kept++] = code;
            continue;
        }
        code->flags &= ~std::uint32_t(CodeBlock::kOrphan);
        if (code->refs)
            continue;
        cutCode(code);
        try {
            deadCode_.push_back(code);
        } catch (...) {
            freeCode(code);
        }
    }
    orphanCode_.resize(kept);
    if (all)
        freeDeadCode(deadCode_.size());
}

void VM::dropCopy(CodeBlock* code) noexcept
{
    cutCode(code);
    freeCode(code);
}

void VM::freeDeadCode(std::size_t most) noexcept
{
    for (; most && !deadCode_.empty(); --most) {
        CodeBlock* const code = deadCode_.back();
        deadCode_.pop_back();
        freeCode(code);
    }
}

/// `code` is dead: from here on nothing leads to it, and it holds nothing that others count.
void VM::cutCode(CodeBlock* code) noexcept
{
    if (!keyPairs.empty())
        keyPairs.erase(code);
    if (code->name)
        detail::decRef(code->name);
    release(code->sourceText);
    if (code->flags & CodeBlock::kSmall)
        return;  // a stub: a head and no more (no code, no children, in no list)
    for (JSValue v : code->consts)
        release(v);
    for (Key k : code->atoms)
        detail::decRef(k);
    for (const InlineCache& c : code->caches)
        if (c.validity)
            releaseValidity(c.validity);
    for (const PolyCache& p : code->poly)
        for (std::uint8_t i = 0; i < p.n; ++i)
            if (p.e[i].validity)
                releaseValidity(p.e[i].validity);
    for (const ElemCache& e : code->elemCaches) {
        if (e.validity)
            releaseValidity(e.validity);
        if (e.key)
            detail::decRef(e.key);
    }
    for (const SuperCache& s : code->superCaches)
        if (s.validity)
            releaseValidity(s.validity);
    for (const auto& [at, h] : code->holeRecs) {
        if (h->cell)
            releaseValidity(h->cell);
        delete h;
    }
    for (CodeBlock* child : code->children) {
        if (child->parent == code)
            child->parent = nullptr;  // (it may live on, in its function)
        releaseCode(child);
    }
    for (const InlineSite& s : code->inlineSites)
        if (s.callee)
            releaseCode(s.callee);
    if (code->gen && code->gen->of) {
        if (code->gen->of->gen->step == code)
            code->gen->of->gen->step = nullptr;
        releaseCode(code->gen->of);
    }
    if (code->gen && code->gen->starts) {
        if (code->gen->starts->gen->start == code)
            code->gen->starts->gen->start = nullptr;
        releaseCode(code->gen->starts);
    }
    if (code->tier2) {
        releaseTier2(code->tier2, this);
        code->tier2 = nullptr;
    }
    if (code->tier1) {
        releaseTier1(code->tier1, this);
        code->tier1 = nullptr;
        code->argsEntry = nullptr;
        code->flags &= ~std::uint32_t(CodeBlock::kPlainAll);
    }
    codeByUid_.erase(code->uid);
    for (const auto& [at, id] : code->arraySites) {
        arraySites_[id] = ArraySite{};
        try {
            arraySitesFree_.push_back(id);
        } catch (...) {  // (the number is not given again)
        }
    }
    if (CodeBlock* from = code->mergedFrom) {
        if (from->mergedCopy == code)
            from->mergedCopy = nullptr;
        releaseCode(from);
    }
    if (CodeBlock* from = code->inlinedFrom) {
        if (from->selfInlined == code)
            from->selfInlined = nullptr;
        releaseCode(from);
    }
}

void VM::freeCode(CodeBlock* code) noexcept
{
    if (!baseJobs.empty())
        dropBaseJobs(*this, code);
    delete code->lazy;
    if (code->flags & CodeBlock::kSmall) {
        CodeHead* head = code;
        head->~CodeHead();
        freeStub(head);
        return;
    }
    code->~CodeBlock();
    PoolAlloc<CodeBlock>().deallocate(code, 1);
}

/// The block that `code` is a copy of, or itself.
static CodeBlock* firstBlock(CodeBlock* code) noexcept
{
    while (!(code->flags & CodeBlock::kSmall) && (code->mergedFrom || code->inlinedFrom))
        code = code->mergedFrom ? code->mergedFrom : code->inlinedFrom;
    return code;
}

Box* VM::sharedBox(CodeBlock* code, std::uint32_t k, bool guess)
{
    for (code = firstBlock(code); k < code->upvals.size(); k = code->upvals[k].index, code = code->parent) {
        if (!code->tries.bornMore) {
            // The one function of it, wherever that has gone.
            const CodeBlock* c = code;
            while (!c->only && (c->mergedCopy || c->selfInlined))
                c = c->mergedCopy ? c->mergedCopy : c->selfInlined;
            if (c->only && k < c->only->nUpvals()) {
                if (!guess) {
                    code->tries.bornAssumed = true;
                    restOn(code);
                }
                return c->only->upvals()[k];
            }
        }
        if (code->upvals[k].fromParentLocal || !code->parent)
            break;
    }
    return nullptr;
}

JSFunction* VM::newFunction(JSObject* proto, CodeBlock* code, Box* const* upvalues, std::uint32_t n)
{
    const std::size_t bytes = JSFunction::bytesFor(n);
    // Generator and async functions inherit from prototypes of their own kind.
    if (code->flags & CodeBlock::kGenerator) {
        JSObject* kind = (code->flags & CodeBlock::kAsync)
                             ? ((code->flags & CodeBlock::kAsyncGen) ? protos.asyncGeneratorFunction : protos.asyncFunction)
                             : protos.generatorFunction;
        if (kind)
            proto = kind;
    }
    // A stub has one function at most: its place is known when the whole block takes it.
    if ((code->flags & CodeBlock::kSmall) && code->made)
        code = fullCode(code);
    CodeBlock* const first = firstBlock(code);
    if (!first->tries.born) {
        first->tries.born = true;
    } else if (!first->tries.bornMore) {
        first->tries.bornMore = true;
        if (first->tries.bornAssumed)
            epochMoved(first);
    }
    JSFunction* f;
    Box** outside = nullptr;  // the variables of a closure of more than its cell holds (`JSFunction::outOfLine`)
    try {
        if (JSFunction::outOfLine(n))
            outside = static_cast<Box**>(allocStorage(nullptr, 8u * n));
        Shape* root = rootShapeFor(proto, 0);
        f = static_cast<JSFunction*>(allocCell(bytes, Kind::Object, ObjClass::Function, 0));
        f->h.shape = root->id;
    } catch (...) {
        if (outside)
            freeStorage(outside, 8u * n);
        throw;
    }
    // What a call of a generator or an async function runs, when that is a block of its own by now (asked now: making the
    // cell may have freed one).
    if (BASE_UNLIKELY(!(code->flags & CodeBlock::kSmall) && code->gen && code->gen->start)) {
        functionMade(code, nullptr);  // (one more that has its body)
        code = code->gen->start;
    }
    // The copy of the block with its calls (`mergeInline`) or its calls of itself (`selfInline`) run in place, when a function of it has one.
    while (BASE_UNLIKELY(code->mergedCopy || code->selfInlined))
        code = code->mergedCopy ? code->mergedCopy : code->selfInlined;
    f->slots = nullptr;
    f->setCode(code);
    f->flags = JSFunction::kLazyProps | (code->constructor ? JSFunction::kConstructor : 0u) | realmBits;
    if (outside) {
        *reinterpret_cast<Box***>(f + 1) = outside;
        if (8u * std::size_t(n) > TraceHeap::kMaxSmall)
            needsFinalizer(f);
    }
    f->h.own16 = std::uint16_t(n);
    functionMade(code, f);
    for (std::uint32_t i = 0; i < n; ++i) {
        f->upvals()[i] = upvalues[i];
        detail::incRef(reinterpret_cast<CellPtr>(upvalues[i]));
    }
    return f;
}

std::uint8_t newSlotsOf(VM& vm, JSFunction* f, Shape* root) noexcept
{
    Shape* base = root->base;
    if (!base->hintTried) {
        unsigned n = 0;
        bool all = true;
        for (JSObject* g = f; g && g->cls() == ObjClass::Function; g = g->proto(vm)) {
            auto* fn = static_cast<JSFunction*>(g);
            if ((fn->flags & JSFunction::kNative) || !fn->code)
                break;
            all = all && !(fn->code->flags & CodeBlock::kLazy);
            n += thisStoresOf(fn->code);
            if (Rare* r = fn->rare(); r && isFunction(r->fieldInit)) {
                auto* init = static_cast<JSFunction*>(asObject(r->fieldInit));
                if (init->code && !(init->flags & JSFunction::kNative)) {
                    all = all && !(init->code->flags & CodeBlock::kLazy);
                    n += thisStoresOf(init->code);
                }
            }
        }
        base->hintTried = all;
        if (n > 3 && base->slotHint < slotsFor(n))
            base->hintSlots(slotsFor(n));
    }
    return newSlotsOf(f->code, root);
}

/// The most properties of a shape of the tree `all[0]`, and all its shapes.
static std::uint32_t mostOf(Vec<Shape*>& all)
{
    std::uint32_t most = 0;
    for (std::size_t k = 0; k < all.size(); ++k) {
        most = std::max(most, all[k]->count);
        for (std::size_t i = 0, n = all[k]->transitions.size(); i < n; ++i)
            all.push_back(all[k]->transitions.next(i));
    }
    return most;
}

/// The slots in place for the objects of `f`, whose first root is `base`, as another function made from its code shows; 0 when
/// none does, or when some objects of `f` are made already.
std::uint8_t VM::slotsOfKin(JSFunction* f, Shape* base)
{
    for (const Shape* s = base->nextAux; s; s = s->nextAux)
        if (s->flags & Shape::kOwnRoot)
            return 0;
    CodeBlock* const c = f->code;
    if (!c->kin.slots && c->constructor && c->firstTree) {
        Vec<Shape*> all;
        if (Shape* const t = shapeById(c->firstTree); t && t->id == c->firstTree)
            all.push_back(t);
        c->kin.slots = std::max(newSlotsOf(*this, f, base), slotsFor(mostOf(all)));
    }
    return c->kin.slots;
}

// A class whose constructors show what they give `this` (`plainConstructor`) is settled at once, by the text.
// The first objects of any other are made with 13 slots, or as many as the text tells of, in a tree of shapes of their own, as nothing tells yet how many it takes
// (what a constructor calls may add most of them). When some are made, the tree is one of objects with the slots they
// had use for: a slot in place stays where it is, and none past those was used. So one class has one tree; with a guess
// that grows, every cache would meet the objects made before under another shape.
bool plainConstructor(const CodeBlock& C) noexcept
{
    int fieldInit = -1;  // the register of the field initialiser, whose call is the only one
    for (std::uint32_t j = 0; j < C.code.size(); j = opt::nextOf(C, j)) {
        const Ins& in = C.code[j];
        switch (in.opcode()) {
        case Op::FieldInit:
            fieldInit = in.a;
            break;
        case Op::Call:
            if (int(in.b) != fieldInit)
                return false;
            break;
        case Op::Nop: case Op::Cache: case Op::PutProp: case Op::LoadUndef: case Op::LoadInt: case Op::LoadK: case Op::LoadNull:
        case Op::LoadTrue: case Op::LoadFalse: case Op::Mov: case Op::Ret: case Op::JUndefined: case Op::DefPrivate: case Op::InitProp:
            break;
        case Op::GetUpval: {
            const std::uint32_t k = opt::nextOf(C, j);
            if (!(C.flags & CodeBlock::kPrivate) || k >= C.code.size() || C.code[k].opcode() != Op::PutElem || C.code[k].a != 0 ||
                C.code[k].b != in.a)
                return false;
            j = k;  // (the store is passed over with the read)
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

Shape::FirstMade* VM::settlingOf(const Shape* base) noexcept
{
    for (auto& [of, first] : settling_)
        if (of == base)
            return &first;
    return nullptr;
}

JSObject* VM::newThis(JSFunction* f, Shape* root)
{
    Shape* const base = root->base;
    if (BASE_LIKELY(base->settled))
        return newObject(root, newSlotsOf(*this, f, root));
    if (f->code->made == 2) {
        // A class made again from the same source (a class in a function that runs often): as the one before.
        if (const std::uint8_t aux = slotsOfKin(f, base)) {
            base->settled = 1;
            base->hintTried = true;
            base->hintSlots(aux > 3 ? aux : 0);
            return newObject(rootShapeFor(base->proto, aux), aux);
        }
    }
    if (!settlingOf(base)) {
        // (The constructors and what makes the fields run now in any case, so they are compiled first: `newSlotsOf` reads their code.)
        bool plain = true;
        for (JSObject* g = f; g && g->cls() == ObjClass::Function && !(static_cast<JSFunction*>(g)->flags & JSFunction::kNative); g = g->proto(*this)) {
            auto* const fn = static_cast<JSFunction*>(g);
            const Rare* const r = fn->rare();
            auto* const init = r && isFunction(r->fieldInit) ? static_cast<JSFunction*>(asObject(r->fieldInit)) : nullptr;
            if (!fn->code || !ensureCompiled(fn) || (init && !ensureCompiled(init))) {
                clearException();  // (it comes again when the code runs)
                plain = false;
                break;
            }
            plain = plain && plainConstructor(*fn->code) && (!init || (init->code && plainConstructor(*init->code)));
        }
        // (A value that the prototype has, no method, is one that objects get their own of later: `Node.prototype.left = null`.)
        if (plain && base->proto)
            base->proto->forEachOwn(*this, [&](Key, std::uint8_t attrs, JSValue v) {
                plain = plain && ((attrs & attr::kAccessor) || isFunction(v));
            });
        if (plain) {
            // (An object that `Object.create` made may have grown before: it says nothing of those that `new` makes.)
            base->hintSlots(0);
            base->hintTried = false;
            const std::uint8_t aux = newSlotsOf(*this, f, base);
            // ES6 class constructors usually initialize every field inside the body/fieldInit. Classic ES5 function
            // constructors often assign only a few base fields and attach the rest in helpers right after `new`, so
            // let small non-class constructors go through FirstMade trial settling.
            if ((f->code && (f->code->flags & CodeBlock::kClassConstructor)) || aux >= 16) {
                base->settled = 1;
                base->hintSlots(aux > 3 ? aux : 0);
                return newObject(rootShapeFor(base->proto, aux), aux);
            }
        }
    }
    Shape::FirstMade* first = settlingOf(base);
    if (!first) {
        settling_.emplace_back(base, Shape::FirstMade{});
        first = &settling_.back().second;
    }
    if (!first->root) {
        const std::uint8_t aux = std::max<std::uint8_t>(25, newSlotsOf(*this, f, base));
        Shape* const t = newShape();
        first = settlingOf(base);  // (a collection moves the entries)
        first->root = t;
        t->root = t;
        t->flags = Shape::kRoot | Shape::kOwnRoot;
        t->aux = aux;
        if (base->proto) {
            t->proto = base->proto;
            detail::incRef(reinterpret_cast<CellPtr>(base->proto));
        }
        t->base = base;
        t->nextAux = base->nextAux;
        base->nextAux = t;
        if (f->code->constructor && !(f->code->flags & CodeBlock::kSmall) && !f->code->firstTree)
            f->code->firstTree = t->id;
    }
    if (first->n == Shape::FirstMade::kMost) {
        settleSlots(f, base);
        return newThis(f, rootShapeFor(base->proto, 3));
    }
    Shape* const tree = first->root;
    JSObject* o = newObject(tree, tree->aux);
    if (Shape::FirstMade* const now = settlingOf(base))  // (a collection moves the entries)
        now->made[now->n++] = o;
    return o;
}

void VM::settleSlots(JSFunction* f, Shape* base)
{
    if (base->settled)
        return;
    // (All shapes of the first objects' tree: one is made when an object gets there.)
    Shape::FirstMade* const first = settlingOf(base);
    Vec<Shape*> all;
    if (first && first->root)
        all.push_back(first->root);
    const std::uint32_t most = mostOf(all);
    base->settled = 1;
    // (An object that `Object.create` made may have grown before: it says nothing of those that `new` makes.)
    if (!all.empty() || base->slotHint == Shape::kUnsettled) {
        base->hintSlots(0);
        base->hintTried = false;
    }
    std::uint8_t aux = newSlotsOf(*this, f, base);
    if (all.empty())
        return;
    aux = std::min(std::max(aux, slotsFor(most)), first->root->aux);
    base->hintSlots(aux > 3 ? aux : 0);
    for (Shape* s : all)
        s->aux = aux;
    for (JSObject* o : first->made)
        if (o && o->shapeOf(*this)->root == first->root)
            o->h.aux = aux;
    first->root->flags &= std::uint8_t(~Shape::kOwnRoot);
    *base->auxId(aux) = first->root->id;
    std::fill(std::begin(rootHits_), std::end(rootHits_), RootHit{});
    *std::find_if(settling_.begin(), settling_.end(), [base](const auto& entry) { return entry.first == base; }) =
        std::move(settling_.back());
    settling_.pop_back();
}

JSFunction* VM::newNativeFunction(JSObject* proto, FastNative fn, void* data, Key name, std::uint32_t length)
{
    Shape* root = rootShapeFor(proto, 0);
    auto* f = static_cast<JSFunction*>(allocCell(sizeof(JSFunction), Kind::Object, ObjClass::Function, 0));
    f->h.shape = root->id;
    f->slots = nullptr;
    f->setCode(nullptr);
    f->flags = JSFunction::kLazyProps | JSFunction::kNative | realmBits;
    f->h.own16 = std::uint16_t(0);
    try {
        Rare& r = f->leafRareOf(*this);
        r.native = fn;
        r.nativeData = data;
        r.fnLength = length;
        r.fnName = name;
        if (name)
            detail::incRef(name);
    } catch (...) {
        f->h.cls = std::uint8_t(ObjClass::Plain);  // (a function without what it runs)
        throw;
    }
    return f;
}

JSFunction* VM::newBoundFunction(JSFunction* target, const JSValue* args, std::uint32_t bound, Key name, std::uint32_t length)
{
    constexpr std::size_t kHeader = 48;  // (past the function, so that slots would stay aligned)
    static_assert(kHeader >= sizeof(JSFunction) && kHeader % 16 == 0, "");
    JSArray* const more = !bound ? nullptr : bound < JSArray::kSmall ? smallArray(*this, bound) : newArray(protos.array, 0, bound);
    if (more) {
        if (bound < JSArray::kSmall)
            std::copy_n(args + 1, bound, more->store);
        else
            more->appendAll(*this, args + 1, bound);
        more->vals();  // values, which compiled code copies as they are (the array is never seen by a program)
    }
    Shape* const root = rootShapeFor(protos.function, 0);
    auto* f = static_cast<JSFunction*>(allocCell(kHeader + sizeof(SlotsHeader) + sizeof(Rare), Kind::Object, ObjClass::Function, 0));
    auto* const header = reinterpret_cast<SlotsHeader*>(reinterpret_cast<char*>(f) + kHeader);
    header->capacity = 0;
    header->pad = 2;
    Rare* const r = header->rare = ::new (static_cast<void*>(header + 1)) Rare();
    f->h.shape = root->id;
    f->slots = reinterpret_cast<JSValue*>(header + 1);
    f->setCode(nullptr);
    const bool constructible = (target->flags & JSFunction::kNative) ? (target->flags & JSFunction::kConstructor) != 0 : target->code->constructor;
    f->flags = JSFunction::kLazyProps | JSFunction::kNative | JSFunction::kBound | (constructible ? std::uint32_t(JSFunction::kConstructor) : 0u) | realmBits;
    f->h.own16 = std::uint16_t(0);
    f->h.flags |= cellflags::kHasRare;
    r->native = boundCallNative;
    r->nativeData = f;
    r->fnLength = length;
    r->fnName = name;
    detail::incRef(name);
    r->boundTarget = toJSValue(target);
    r->boundThis = args[0];
    r->boundArgs = more;
    retain(r->boundTarget);
    retain(r->boundThis);
    return f;
}

// ------------------------------------------------------------- slots and rare ---

void JSObject::growSlots(VM& vm, std::uint32_t capacity)
{
    const std::uint32_t old = slotCapacity();
    auto* header = static_cast<SlotsHeader*>(vm.allocStorage(this, sizeof(SlotsHeader) + 8u * capacity));
    header->rare = slots ? slotsHeader()->rare : nullptr;
    header->capacity = capacity;
    header->pad = 0;
    auto* fresh = reinterpret_cast<JSValue*>(header + 1);
    if (old)
        std::memcpy(fresh, slots, 8u * old);
    for (std::uint32_t i = old; i < capacity; ++i)
        fresh[i] = JSValue::undefined();
    if (slots && slotsHeader()->pad && header->rare) {
        // A shared header (a promise's resolver, a proxy): its `Rare` is shared too, and this object takes a copy of it. What a
        // shared one holds: the native, its data, the length and the number of the kind, what it is bound to, or an empty dictionary.
        const Rare* from = header->rare;
        Rare* own;
        try {
            own = ::new (vm.allocStorage(this, sizeof(Rare))) Rare();
        } catch (...) {
            vm.freeStorage(header, sizeof(SlotsHeader) + 8u * capacity);
            throw;
        }
        own->native = from->native;
        own->nativeData = from->nativeData;
        own->fnLength = from->fnLength;
        own->fnState = from->fnState;
        own->fnName = from->fnName;
        if (from->fnName)
            detail::incRef(from->fnName);
        own->boundTarget = from->boundTarget;
        own->boundThis = from->boundThis;
        own->boundArgs = from->boundArgs;
        header->rare = own;
        if (from->dict) {
            own->dict = ::new (PoolAlloc<Dictionary>().allocate(1)) Dictionary();
            vm.needsFinalizer(this);
        }
    } else if (slots && !slotsHeader()->pad) {
        vm.freeStorage(slotsHeader(), sizeof(SlotsHeader) + 8u * old);
    }
    slots = fresh;
    if (isProto())
        vm.invalidateChain(this);  // (the megamorphic table has addresses in the old buffer: `MegaPlace::where`)
    // Compiled code finds an out-of-line slot of the global object through `slots` each time:
    // a move of the buffer changes no index, so it does not count in `globalEpoch`.
}

void JSObject::reserveSlot(VM& vm, std::uint32_t index)
{
    if (index < h.aux)
        return;
    const std::uint32_t needed = index - h.aux + 1;
    const std::uint32_t have = slotCapacity();
    if (needed <= have)
        return;
    growSlots(vm, have == 0 ? (needed < 4 ? 4 : needed) : (needed > have * 2 ? needed : have * 2));
}

Rare& JSObject::leafRareOf(VM& vm)
{
    if (h.flags & cellflags::kHasRare) {
        if (BASE_UNLIKELY(slotsHeader()->pad))
            growSlots(vm, slotCapacity());  // a shared header and `Rare` (a promise's resolver): its own from now on
        vm.writeBarrier(this);
        return *slotsHeader()->rare;
    }
    if (!slots || slotsHeader()->pad)
        growSlots(vm, slotCapacity());
    auto* r = ::new (vm.allocStorage(this, sizeof(Rare))) Rare();
    slotsHeader()->rare = r;
    h.flags |= cellflags::kHasRare;
    vm.writeBarrier(this);
    return *r;
}

// ------------------------------------------------------------------ prototype ---

bool JSObject::wouldCycle(VM& vm, JSObject* next) const noexcept
{
    for (JSObject* p = next; p; p = p->proto(vm))
        if (p == this)
            return true;
    return false;
}

std::uint32_t VM::globalSlotIndex(const JSValue* slot) const noexcept
{
    const JSValue* inl = global->inl();
    return slot >= inl && slot < inl + global->h.aux ? std::uint32_t(slot - inl) : std::uint32_t(slot - global->slots) + global->h.aux;
}

void VM::globalWritten(const JSValue* slot) noexcept
{
    const std::uint32_t index = globalSlotIndex(slot);
    if (index >= kWatchable)
        return;
    std::uint8_t& w = globalWatch[index];
    if (w & kWatched) {
        w = std::uint8_t((w & ~kWatched) | kNotConstant);
        epochMoved(&w);
    } else if ((w & kWatchWrites) < kWatchWrites) {
        ++w;
    }
}

void VM::boxWritten(Box* box) noexcept
{
    writeBarrier(box);
    std::uint8_t& w = box->h.aux;
    if (w & Box::kWatched) {
        w = std::uint8_t((w & ~Box::kWatched) | Box::kNotConstant);
        epochMoved(box);
    } else if ((w & Box::kWrites) < Box::kWrites) {
        ++w;
    }
}

namespace {

/// Writes, over each of `sites` in the code at `rx`, a jump to its exit.
void patchSites(std::uint8_t* rx, const Vec<std::pair<std::uint32_t, std::uint32_t>>& sites) noexcept
{
    jit::patchJumps(rx, sites.data(), sites.size());
}

void patchEpochSites(Tier2Code* t) noexcept
{
    patchSites(t->rx, t->epochSites);
}

}  // namespace

void VM::noteMoved(const void* what) noexcept
{
    if (!moved.compiles)
        return;
    try {
        moved.what.push_back(what);
    } catch (...) {
        moved.full = true;
    }
}

bool VM::compileEnds(const Vec<const void*>& rests, std::size_t since) noexcept
{
    const bool holds = !moved.full && std::none_of(moved.what.begin() + std::ptrdiff_t(since), moved.what.end(), [&](const void* m) {
        return !m || std::binary_search(rests.begin(), rests.end(), m, std::less<const void*>());
    });
    if (--moved.compiles == 0) {
        moved.full = false;
        moved.what.clear();
    }
    return holds;
}

void VM::epochMoved(const void* what) noexcept
{
    ++globalEpoch;
    noteMoved(what);
    std::size_t kept = 0;
    for (Tier2Code* t : epochCodes) {
        if (what && !std::binary_search(t->rests.begin(), t->rests.end(), what, std::less<const void*>())) {
            epochCodes[kept++] = t;
            continue;
        }
        patchEpochSites(t);
        t->listed = nullptr;
    }
    epochCodes.resize(kept);
}

void VM::watchBox(Box* box)
{
    box->h.aux |= Box::kWatched;
    restOn(box);
}

void VM::restOnBytes(JSTypedArray* t)
{
    t->rested = true;
    restOn(t);
}

void VM::restOnChain(const JSObject* first)
{
    if (!compileRests)
        return;
    for (const JSObject* p = first; p; p = p->proto(*this))
        if (Rare* r = const_cast<JSObject*>(p)->rare(); r && r->watched)
            compileRests->push_back(r);
}

void VM::interruptArmed() noexcept
{
    for (Tier2Code* t : pollCodes) {
        patchSites(t->rx, t->pollSites);
        t->pollListed = nullptr;
    }
    pollCodes.clear();
}

void VM::functionMade(CodeBlock* code, JSFunction* f) noexcept
{
    if (code->made == 0) {
        code->made = 1;
        code->only = f;
        dirtyCode(code);
        return;
    }
    if (code->made == 2 && !code->only && !code->singleAssumed)
        return;  // (no news: no code takes it for the only one, and a compile under way does not either)
    code->made = 2;
    code->only = nullptr;
    noteMoved(code);
    if (code->singleAssumed) {
        code->singleAssumed = false;
        if (code->flags & CodeBlock::kGenerator) {
            epochMoved(code);  // (the code of its step too, whichever of them)
            return;
        }
        // Only this block's optimized code takes its function's variables for constants (`ssaUpvalConst`), and that code checks
        // them at epoch sites, written over with jumps here.
        for (Tier2Code* t = code->tier2; t; t = t->older) {
            if (!t->listed)
                continue;
            patchEpochSites(t);
            epochCodes.erase(std::find(epochCodes.begin(), epochCodes.end(), t));
            t->listed = nullptr;
        }
    }
}

void VM::protoWritten(const JSObject* o, const JSValue* slot) noexcept
{
    if (BASE_UNLIKELY(!realms_.empty())) {
        if (RealmSlot* other = otherGlobal(o)) {
            // The global object of a realm that does not run: its own record of its slots, as `globalWritten` keeps it.
            const JSValue* inl = const_cast<JSObject*>(o)->inl();
            const std::uint32_t index =
                slot >= inl && slot < inl + o->h.aux ? std::uint32_t(slot - inl) : std::uint32_t(slot - o->slots) + o->h.aux;
            if (std::uint8_t* watch = other->state->globalWatch.get(); watch && index < kWatchable) {
                std::uint8_t& w = watch[index];
                if (w & kWatched) {
                    w = std::uint8_t((w & ~kWatched) | kNotConstant);
                    epochMoved(&w);
                } else if ((w & kWatchWrites) < kWatchWrites) {
                    ++w;
                }
            }
        }
    }
    if (Rare* r = const_cast<JSObject*>(o)->rare(); r && r->watched && r->ownShapes) {
        const std::uint32_t index = r->fields ? const_cast<JSObject*>(o)->indexOfSlot(slot) : 64;
        if (index >= 64 || !(r->fields >> index & 1))
            watchedChanged(*r);
    }
}

bool VM::watchGlobal(std::uint32_t index)
{
    // Written once or twice (a declaration, what initializes it) says nothing; more says it is a variable.
    if (!globalWatch || index >= kWatchable || (globalWatch[index] & kNotConstant) ||
        (globalWatch[index] & kWatchWrites) == kWatchWrites)
        return false;
    globalWatch[index] |= kWatched;
    restOn(&globalWatch[index]);
    return true;
}

void JSObject::toDictionary(VM& vm)
{
    if (vm.isGlobal(this))
        vm.epochMoved();
    Shape* s = shapeOf(vm);
    if (s->isDictionary())
        return;
    Rare& r = rareOf(vm);
    auto* d = ::new (PoolAlloc<Dictionary>().allocate(1)) Dictionary();
    Shape* ds = nullptr;
    try {
        if (s->count)
            d->entries.reserve(s->count + 1);
        for (std::uint32_t i = 0; i < s->count; ++i)
            d->entries.push_back(s->entryAt(i));
        d->live = s->count;
        if (s->count)
            d->rebuild();
        // No id of its own: no cache holds a dictionary until it is read often (`cacheDictionary`).
        ds = vm.sharedDictShape(s->proto, h.aux);
        for (const Entry& e : d->entries)
            detail::incRef(e.key);
    } catch (...) {
        d->~Dictionary();
        PoolAlloc<Dictionary>().deallocate(d, 1);
        throw;
    }
    r.dict = d;
    vm.shapeLeft(s);
    h.shape = ds->id;
}

void JSObject::leaveDictionary(VM& vm)
{
    Shape* const s = shapeOf(vm);
    if (!s->isDictionary() || cls() != ObjClass::Plain || vm.isGlobal(this))
        return;
    Dictionary* const d = rare()->dict;
    if (d->live != d->entries.size() || d->live > kMaxPrototypeProperties)
        return;
    Shape* t = vm.rootShapeFor(s->proto, h.aux);
    for (std::size_t i = 0; t && i < d->entries.size(); ++i)
        t = t->after(vm, d->entries[i].key, d->entries[i].attrs);
    if (!t)
        return;
    vm.dictionaryGains(*d);
    vm.shapeLeft(t);  // (it may have been of that shape before, with other values)
    h.shape = t->id;
    rare()->dict = nullptr;
    d->~Dictionary();
    PoolAlloc<Dictionary>().deallocate(d, 1);
    if (s->flags & Shape::kCachedDict)
        vm.freeShape(s);
}

void JSObject::dictionaryChanging(VM& vm)
{
    Shape* s = shapeOf(vm);
    if (!(s->flags & Shape::kCachedDict))
        return;  // a shape no cache holds (`kSharedDict`)
    h.shape = vm.sharedDictShape(s->proto, h.aux)->id;
    vm.freeShape(s);
    Dictionary& d = *rare()->dict;
    d.misses = 0;
    if (d.changes < 255)
        ++d.changes;
}

bool JSObject::cacheDictionary(VM& vm) noexcept
{
    Shape* s = shapeOf(vm);
    if (s->flags & Shape::kCachedDict)
        return true;
    // A dictionary used as a map, keys coming and going, would spend an id each time: after a few, it is read uncached.
    // (`cachedDictionaries` counts those alive: a program that keeps making such objects is not cut off for good.)
    constexpr std::uint32_t kBudget = 1u << 14;
    Dictionary& d = *rare()->dict;
    if (d.changes >= 4 || vm.cachedDictionaries >= kBudget)
        return false;
    if (++d.misses < 8)
        return false;
    // An id of its own, which a cache may hold: it goes when a key goes, moves or changes (`dictionaryChanging`).
    Shape* n;
    try {
        n = vm.newShape();
    } catch (...) {
        return false;
    }
    n->flags = Shape::kDictionary | Shape::kCachedDict;
    n->proto = s->proto;
    n->aux = h.aux;
    h.shape = n->id;
    ++vm.cachedDictionaries;
    return true;
}

void JSObject::setProto(VM& vm, JSObject* next)
{
    if (next == proto(vm))
        return;
    if (cls() == ObjClass::Function)
        vm.forgetSupers();
    materialize(vm);
    Shape* s = shapeOf(vm);
    if (!s->isDictionary() && (s->count > (isProto() ? kMaxPrototypeProperties : kMaxReplayedProperties) || cls() == ObjClass::String)) {  // (a String: `megaFindRead`)
        toDictionary(vm);
        s = shapeOf(vm);
    }
    // (A function whose `length` and `name` are not made yet has the empty shape without slots of its prototype: no other
    // object may have it, whose absent `length` a cache would take for the function's.)
    if (!s->isDictionary() && !h.aux && cls() != ObjClass::Function)
        for (const JSObject* o = next; o; o = o->proto(vm))
            if (o->cls() == ObjClass::Function) {
                toDictionary(vm);
                s = shapeOf(vm);
                break;
            }
    if (s->isDictionary()) {
        // The shared dictionary shape of `next`'s root (which holds a count of `next` for as long as the VM lives).
        Shape* ds = vm.sharedDictShape(next, h.aux);
        vm.dictionaryGains(*rare()->dict);
        dictionaryChanging(vm);
        rare()->dict->dropInts();  // (what it inherits is another: `askInts`)
        h.shape = ds->id;
    } else {
        Shape* t = vm.rootShapeFor(next, h.aux);
        if (Shape* const moved = t->moved(vm, s))
            t = moved;
        else
            for (std::uint32_t i = 0; t && i < s->count; ++i) {
                const Entry e = s->entryAt(i);
                t = t->after(vm, e.key, e.attrs);
            }
        if (!t) {
            toDictionary(vm);
            h.shape = vm.sharedDictShape(next, h.aux)->id;
        } else {
            vm.shapeLeft(s);
            if (s->root->flags & Shape::kOwnRoot)
                vm.shapeLeft(t);  // (it may have been of that shape before, with other values)
            h.shape = t->id;
        }
    }
    if (next) {
        next->h.flags |= cellflags::kIsProto;
        vm.writeBarrier(this);
    }
    if (isProto()) {
        vm.noteProtoChain(next);
        if (vm.hasInstanceSeen && vm.inheritsHasInstance(next))
            vm.hasInstanceGained();
        vm.invalidateChain(this);
        vm.protoLosesNames();
        vm.forgetInstances();
    }
}

// ------------------------------------------------------------------ properties ---

std::uint32_t JSObject::propertyCount(VM& vm) noexcept
{
    materialize(vm);
    Shape* s = shapeOf(vm);
    return s->isDictionary() ? rare()->dict->live : s->count;
}

JSValue* JSObject::findOwn(VM& vm, Key key, std::uint8_t* attrs)
{
    if (h.cls == std::uint8_t(ObjClass::Function) && (static_cast<JSFunction*>(this)->flags & JSFunction::kLazyProps)) {
        // While the properties are not made, the own ones are exactly these three: another name finds nothing, and asking
        // for it must not make a slot buffer, a `prototype` object and the cycle between it and the function.
        if (key != vm.atoms.length && key != vm.atoms.name && key != vm.atoms.prototype)
            return nullptr;
        materialize(vm);
    }
    Shape* s = shapeOf(vm);
    if (s->isDictionary()) {
        const Dictionary& d = *rare()->dict;
        const std::int32_t i = d.find(key);
        if (i < 0)
            return nullptr;
        if (attrs)
            *attrs = d.entries[i].attrs;
        return slotAt(std::uint32_t(i));
    }
    const std::int32_t i = s->indexOf(key, attrs);
    return i < 0 ? nullptr : slotAt(std::uint32_t(i));
}

void JSObject::wantsRoom(VM& vm, Shape* s) noexcept
{
    if (s->count >= h.aux && !isProto() && cls() == ObjClass::Plain) {
        const std::uint32_t want = s->count + 1;
        const std::uint8_t hint = want <= 9 ? 9 : want <= 17 ? 17 : want <= 33 ? 33 : kMostInPlace;
        // (Of objects made before they are filled some always outgrow what was settled for them. When `new` gives the next ones more,
        // those and the first have different shapes from then on: only where many do.)
        constexpr unsigned kMany = 128;
        if (Shape* const first = s->root ? s->root->base : nullptr; first && first->slotHint < hint && (!first->settled || ++first->settled > kMany)) {
            first->hintSlots(hint);
            // (And the objects of classes made from the same source later: `slotsOfKin`.)
            std::uint8_t attrs = 0;
            const JSValue* const c = s->proto ? s->proto->findOwn(vm, vm.atoms.constructor, &attrs) : nullptr;
            if (c && !(attrs & attr::kAccessor) && isFunction(*c) && !(static_cast<JSFunction*>(asObject(*c))->flags & JSFunction::kNative))
                if (CodeBlock* const code = static_cast<JSFunction*>(asObject(*c))->code; !(code->flags & CodeBlock::kSmall) && code->kin.slots && code->kin.slots < hint)
                    code->kin.slots = hint;
        }
    }
}

void JSObject::addProperty(VM& vm, Key key, JSValue value, std::uint8_t attrs)
{
    if (BASE_UNLIKELY(key == vm.atoms.symHasInstance))
        vm.hasInstanceGained();  // (each time: a function that inherits from this object may have had none until now)
    Shape* s = shapeOf(vm);
    if (s->isDictionary()) {
        if (slotsHeader()->pad)
            growSlots(vm, 0);
        Dictionary& d = *rare()->dict;
        vm.dictionaryGains(d);
        const std::uint32_t index = std::uint32_t(d.entries.size());
        reserveSlot(vm, index);
        d.add(key, attrs);
        detail::incRef(key);  // a dictionary entry holds a count of its key; a shape holds its own
        *slotAt(index) = value;
    } else {
        // (A plain object that goes on gaining whole numbers for names is a table: `Dictionary::ints`.)
        const bool table = s->count >= kTableNames && (s->flags & Shape::kIndexNames) && cls() == ObjClass::Plain && cellKind(key) == detail::CellKind::String &&
                           startsAsIndex(key) && !isProto() && !vm.isGlobal(this);
        const std::uint32_t most = isProto() && !vm.isGlobal(this) ? kMaxPrototypeProperties : kMaxFastProperties;
        Shape* next = s->count < most && !table ? s->after(vm, key, attrs) : nullptr;
        if (!next) {
            toDictionary(vm);
            addProperty(vm, key, value, attrs);
            return;
        }
        wantsRoom(vm, s);
        reserveSlot(vm, s->count);
        *slotAt(s->count) = value;
        h.shape = next->id;
    }
    if (value.isCell() || s->isDictionary())
        vm.writeBarrier(this);
    if (isProto())
        vm.invalidateChain(this);
}

void JSObject::addInt(VM& vm, Key key, std::uint32_t n, JSValue value)
{
    if (slotsHeader()->pad)
        growSlots(vm, 0);
    Dictionary& d = *rare()->dict;
    vm.dictionaryGains(d);
    const std::uint32_t index = std::uint32_t(d.entries.size());
    reserveSlot(vm, index);
    d.addInt(key, n);
    detail::incRef(key);
    *slotAt(index) = value;
    vm.writeBarrier(this);
}

bool JSObject::takeAllFrom(VM& vm, JSObject* from, const JSArray* but)
{
    Shape* const mine = shapeOf(vm);
    Shape* const theirs = from->shapeOf(vm);
    // A pair met before: the shapes of ids that are alive do not change (`releaseShapeId` forgets the pairs).
    VM::Taken& pair = vm.taken[(theirs->id + mine->id * 5) * 0x9E3779B1u >> 26];
    const bool known = !but && pair.from == theirs->id && pair.root == mine->id;
    if (cls() != ObjClass::Plain || from->cls() != ObjClass::Plain || mine->count != 0 || theirs->isDictionary() ||
        (mine->flags & (Shape::kDictionary | Shape::kOwnRoot)) || (h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) ||
        // (Another name can have the same bit: `keyBits` alone does not tell.)
        (!known && (theirs->keyBits & keyBit(vm.atoms.symHasInstance)) && theirs->indexOf(vm.atoms.symHasInstance) >= 0))
        return false;
    constexpr std::uint32_t kMost = 256;  // (`places` below)
    std::uint32_t count = theirs->count;
    if (count > kMost)
        return false;
    if (count == 0)
        return true;
    Shape* last;
    std::uint8_t places[kMost];  // (with `but`)
    if (known) {
        last = vm.shapeById(pair.to);
    } else {
        Key keys[kMost];
        Shape* s = theirs;
        bool plain = true;
        for (std::uint32_t k = count; k > 0; --k, s = s->parent) {
            if ((s->attrs & (attr::kEnumerable | attr::kAccessor)) != attr::kEnumerable)
                return false;
            plain = plain && s->attrs == attr::kDefault;
            keys[k - 1] = s->key;
        }
        if (but) {
            std::uint32_t left = 0;
            for (std::uint32_t k = 0; k < count; ++k) {
                bool out = false;
                for (std::uint32_t i = 0; i < but->length; ++i)
                    out = out || but->get(i).asCell() == keys[k];
                if (out)
                    continue;
                places[left] = std::uint8_t(k);
                keys[left++] = keys[k];
            }
            if ((count = left) == 0)
                return true;
        }
        last = theirs;
        if (s != mine || but || !plain) {
            // Another tree, or a frozen object (another number of slots in place, another prototype): the shape of the same names in this one.
            last = mine;
            for (std::uint32_t k = 0; k < count && last; ++k)
                last = last->after(vm, keys[k], attr::kDefault);
            if (!last || last->isDictionary())
                return false;
            if (count > h.aux && !isProto()) {
                // Past the slots in place: `new` gives the next objects of this tree more, as `addProperty` sees to.
                if (mine->base && mine->base->slotHint < slotsFor(count))
                    mine->base->hintSlots(slotsFor(count));
            }
        }
        if (!but) {
            pair = {theirs->id, mine->id, last->id};
            vm.takenIds |= std::uint64_t(1) << (theirs->id & 63) | std::uint64_t(1) << (mine->id & 63) | std::uint64_t(1) << (last->id & 63);
        }
    }
    if (count > h.aux)
        reserveSlot(vm, count - 1);
    vm.writeBarrier(this);
    for (std::uint32_t i = 0; i < count; ++i)
        *slotAt(i) = *from->slotAt(but ? places[i] : i);
    h.shape = last->id;
    return true;
}

bool JSObject::mergeFrom(VM& vm, JSObject* from)
{
    Shape* const mine = shapeOf(vm);
    Shape* const theirs = from->shapeOf(vm);
    constexpr std::uint32_t kMost = 256;
    const std::uint32_t count = theirs->count;
    if (cls() != ObjClass::Plain || from->cls() != ObjClass::Plain || isProto() || count > kMost ||
        ((mine->flags | theirs->flags) & (Shape::kDictionary | Shape::kIndexNames)) ||
        (h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)))
        return false;
    VM::Merged& pair = vm.merged[(theirs->id + mine->id * 5) * 0x9E3779B1u >> 26];
    if (pair.onto == mine->id && pair.from == theirs->id) {
        Shape* const to = vm.shapeById(pair.to);
        if (to != mine && to->count > h.aux) {
            wantsRoom(vm, to->parent);
            reserveSlot(vm, to->count - 1);
        }
        vm.writeBarrier(this);
        for (std::uint32_t k = 0; k < count; ++k) {
            *slotAt(pair.places[k]) = *from->slotAt(k);
            if (pair.places[k] < mine->count)
                vm.slotReplaced(mine, pair.places[k]);
        }
        h.shape = to->id;
        return true;
    }
    // All the places first: nothing is written before it is known that all can be.
    const Shape* names[kMost];
    std::uint32_t places[kMost];
    const Shape* n = theirs;
    for (std::uint32_t k = count; k > 0; --k, n = n->parent)
        names[k - 1] = n;
    Shape* last = mine;
    for (std::uint32_t k = 0; k < count; ++k) {
        const Key key = names[k]->key;
        std::uint8_t attrs = attr::kDefault;
        const std::int32_t at = mine->indexOf(key, &attrs);
        if ((names[k]->attrs & (attr::kEnumerable | attr::kAccessor)) != attr::kEnumerable || attrs != attr::kDefault || key == vm.atoms.symHasInstance)
            return false;
        places[k] = at >= 0 ? std::uint32_t(at) : last->count;
        if (at >= 0)
            continue;
        wantsRoom(vm, last);
        last = last->count < kMaxFastProperties ? last->after(vm, key, attr::kDefault) : nullptr;
        if (!last)
            return false;
    }
    if (last != mine)
        reserveSlot(vm, last->count - 1);
    vm.writeBarrier(this);
    for (std::uint32_t k = 0; k < count; ++k) {
        *slotAt(places[k]) = *from->slotAt(k);
        if (places[k] < mine->count)
            vm.slotReplaced(mine, places[k]);
    }
    h.shape = last->id;
    if (count <= std::size(pair.places) && last->count <= 0xFF) {
        pair.onto = mine->id, pair.from = theirs->id, pair.to = last->id;
        std::copy(places, places + count, pair.places);
        vm.takenIds |= std::uint64_t(1) << (theirs->id & 63) | std::uint64_t(1) << (mine->id & 63) | std::uint64_t(1) << (last->id & 63);
    }
    return true;
}

void JSObject::putOwn(VM& vm, Key key, JSValue value, std::uint8_t attrs)
{
    materialize(vm);
    std::uint8_t old = 0;
    if (JSValue* slot = findOwn(vm, key, &old)) {
        if (old != attrs) {
            setAttrs(vm, key, attrs);
            slot = findOwn(vm, key);
        }
        const JSValue previous = *slot;
        *slot = value;
        if (previous != value)
            vm.slotWritten(this, slot);
        release(previous);
        return;
    }
    addProperty(vm, key, value, attrs);
}

/// The shape of a plain object of shape `s` whose properties from the place `i` on have the attributes `attrsOf` gives for each: the
/// same properties, in the same places. Null when the object is to become a dictionary. `counted`: as for `shapeWithout`, new
/// shapes are made only while there are few (attributes that change one by one, in any order).
template <class F>
static Shape* shapeWithAttrs(VM& vm, Shape* s, std::uint32_t i, bool counted, F&& attrsOf)
{
    constexpr std::uint32_t kMost = 32, kNewShapes = 512;
    if (s->count > kMost)
        return nullptr;
    Shape* t = s->first(vm, i);
    for (std::uint32_t k = i; t && k < s->count; ++k) {
        const Entry e = s->entryAt(k);
        const std::uint8_t attrs = attrsOf(e);
        Shape* next = t->findTransition(e.key, attrs);
        if (!next && (!counted || vm.cutShapes < kNewShapes)) {
            vm.cutShapes += counted;
            next = t->after(vm, e.key, attrs);
        }
        t = next;
    }
    return t;
}

bool JSObject::harden(VM& vm, bool freeze)
{
    if ((cls() != ObjClass::Plain && cls() != ObjClass::Function) || vm.isGlobal(this) || shapeOf(vm)->isDictionary())
        return false;
    VM::Hardened& known = vm.hardened[h.shape % std::size(vm.hardened)];
    const Shape* t = known.from == h.shape && known.frozen == freeze ? vm.shapeById(known.to) : nullptr;
    if (!t || t->id != known.to) {
        t = shapeWithAttrs(vm, shapeOf(vm), 0, false, [&](const Entry& e) {
            if (cellKind(e.key) == detail::CellKind::Symbol && static_cast<const ecmascript::SymbolCell*>(e.key)->isPrivate)
                return e.attrs;
            return std::uint8_t(e.attrs & ~(attr::kConfigurable | (freeze && !(e.attrs & attr::kAccessor) ? attr::kWritable : 0)));
        });
        if (!t)
            return false;
        known = {h.shape, t->id, freeze};
    }
    vm.shapeLeft(shapeOf(vm));
    h.shape = t->id;
    if (isProto())
        vm.invalidateChain(this);
    return true;
}

bool JSObject::setAttrs(VM& vm, Key key, std::uint8_t attrs)
{
    if (vm.isGlobal(this))
        vm.epochMoved();
    materialize(vm);
    Shape* s = shapeOf(vm);
    if (s->isDictionary()) {
        const std::int32_t i = rare()->dict->find(key);
        if (i < 0)
            return false;
        // (A binding of a program that gets its value was an accessor with nothing in it, which no cache holds: the shape
        // stays, or a program of many `const` and `class` would soon have its globals read uncached for good.)
        const std::uint8_t was = rare()->dict->entries[i].attrs;
        if (was != attrs && !(vm.isGlobal(this) && was == (attr::kAccessor | attr::kConfigurable) && slotAt(std::uint32_t(i))->isUndefined()))
            dictionaryChanging(vm);
        rare()->dict->entries[i].attrs = attrs;
        if (rare()->dict->ints && cellKind(key) == detail::CellKind::String && startsAsIndex(key))
            rare()->dict->indexInts();
    } else {
        const std::int32_t i = s->indexOf(key);
        if (i < 0)
            return false;
        if (s->entryAt(std::uint32_t(i)).attrs == attrs)
            return true;
        Shape* t = std::uint32_t(i) == s->count - 1 ? s->withLastAttrs(vm, attrs)
                   : (cls() == ObjClass::Plain || cls() == ObjClass::Function) && !vm.isGlobal(this)
                       ? shapeWithAttrs(vm, s, std::uint32_t(i), true, [&](const Entry& e) { return e.key == key ? attrs : e.attrs; })
                       : nullptr;
        if (t) {
            vm.shapeLeft(s);
            h.shape = t->id;
        } else {
            toDictionary(vm);
            rare()->dict->entries[std::uint32_t(i)].attrs = attrs;
        }
    }
    if (isProto())
        vm.invalidateChain(this);
    return true;
}

const Dictionary* JSObject::numbered(VM& vm)
{
    if (cls() != ObjClass::Plain || !shapeOf(vm)->isDictionary())
        return nullptr;
    Dictionary& d = *rare()->dict;
    if (std::uint32_t n; !d.ints && d.live / 2 >= d.intTried && d.live > 4 && d.entries[0].key && cellKind(d.entries[0].key) == detail::CellKind::String &&
                         arrayIndexOf(d.entries[0].key, &n) && (!proto(vm) || proto(vm) == vm.protos.object)) {
        d.intTried = d.live;
        d.intInside = h.aux;
        d.indexInts();
    }
    return d.allInts() ? &d : nullptr;
}

void JSObject::compactDictionary(VM& vm)
{
    Dictionary& d = *rare()->dict;
    std::uint32_t to = 0;
    for (std::uint32_t from = 0; from < d.entries.size(); ++from) {
        if (!d.entries[from].key)
            continue;
        if (to != from) {
            *slotAt(to) = *slotAt(from);
            d.entries[to] = d.entries[from];
        }
        ++to;
    }
    for (std::uint32_t i = to; i < d.entries.size(); ++i)
        *slotAt(i) = JSValue::undefined();
    d.entries.resize(to);
    d.rebuild();
    if (d.ints)
        d.indexInts();
    (void)vm;
}

/// The shape of a plain object of shape `s` once property `i`, not its last, is gone: the properties after it added again
/// without it. Null when the object is to become a dictionary: one of many properties, or a program whose deletes keep on
/// making new shapes (`VM::cutShapes`: names that come and go in any order would give a shape to each order).
static Shape* shapeWithout(VM& vm, Shape* s, std::uint32_t i)
{
    constexpr std::uint32_t kMost = 16, kNewShapes = 512;
    if (s->count > kMost)
        return nullptr;
    Shape* t = s->first(vm, i);
    for (std::uint32_t k = i + 1; t && k < s->count; ++k) {
        const Entry e = s->entryAt(k);
        Shape* next = t->findTransition(e.key, e.attrs);
        if (!next && vm.cutShapes < kNewShapes) {
            ++vm.cutShapes;
            next = t->after(vm, e.key, e.attrs);
        }
        t = next;
    }
    return t;
}

bool JSObject::deleteOwn(VM& vm, Key key)
{
    if (vm.isGlobal(this))
        vm.epochMoved();
    materialize(vm);
    VM::Cut& cut = vm.cuts[(h.shape ^ reinterpret_cast<std::uintptr_t>(key) >> 4) % std::size(vm.cuts)];
    if (const Shape* const t = cut.from == h.shape && cut.key == key && cls() == ObjClass::Plain && !vm.isGlobal(this) ? vm.shapeById(cut.to) : nullptr;
        t && t->id == cut.to) {
        vm.shapeLeft(shapeOf(vm));
        const JSValue old = *slotAt(cut.at);
        for (std::uint32_t k = cut.at; k < t->count; ++k)
            *slotAt(k) = *slotAt(k + 1);
        *slotAt(t->count) = JSValue::undefined();
        h.shape = t->id;
        release(old);
        if (isProto()) {
            vm.invalidateChain(this);
            vm.protoLosesNames();
        }
        return true;
    }
    Shape* s = shapeOf(vm);
    JSValue removed;
    if (s->isDictionary()) {
        Dictionary& d = *rare()->dict;
        const std::int32_t i = d.find(key);
        if (i < 0)
            return true;
        if (!(d.entries[i].attrs & attr::kConfigurable))
            return false;
        dictionaryChanging(vm);
        removed = *slotAt(std::uint32_t(i));
        *slotAt(std::uint32_t(i)) = JSValue::undefined();
        d.erase(std::uint32_t(i));
        const std::size_t holes = d.entries.size() - d.live;
        if (holes >= 16 && holes * 2 >= d.live)
            compactDictionary(vm);
        detail::decRef(key);
    } else {
        std::uint8_t attrs = 0;
        const std::int32_t i = s->indexOf(key, &attrs);
        if (i < 0)
            return true;
        if (!(attrs & attr::kConfigurable))
            return false;
        if (Shape* const before = std::uint32_t(i) == s->count - 1 ? s->first(vm, std::uint32_t(i)) : nullptr) {
            removed = *slotAt(std::uint32_t(i));
            *slotAt(std::uint32_t(i)) = JSValue::undefined();
            vm.shapeLeft(s);
            h.shape = before->id;
        } else if (Shape* t = cls() == ObjClass::Plain && !vm.isGlobal(this) ? shapeWithout(vm, s, std::uint32_t(i)) : nullptr) {
            removed = *slotAt(std::uint32_t(i));
            for (std::uint32_t k = std::uint32_t(i) + 1; k < s->count; ++k)
                *slotAt(k - 1) = *slotAt(k);
            *slotAt(s->count - 1) = JSValue::undefined();
            cut = {s->id, t->id, std::uint32_t(i), key};
            vm.shapeLeft(s);
            h.shape = t->id;
        } else {
            toDictionary(vm);
            return deleteOwn(vm, key);
        }
    }
    release(removed);
    if (isProto()) {
        vm.invalidateChain(this);
        vm.protoLosesNames();
    }
    return true;
}

// ---------------------------------------------------------------- functions ---

void JSObject::materialize(VM& vm)
{
    if (h.cls != std::uint8_t(ObjClass::Function))
        return;
    auto* f = static_cast<JSFunction*>(this);
    if (!(f->flags & JSFunction::kLazyProps))
        return;
    if (BASE_UNLIKELY(otherRealm(vm, f))) {
        // Its `prototype` inherits from an object of the function's realm, whichever realm asks first.
        const std::uint32_t id = f->flags >> JSFunction::kRealmShift, from = vm.realmBits >> JSFunction::kRealmShift;
        if (!vm.realms_[id].gone && vm.enterRealm(id)) {
            VM::RealmBack back{vm, from};
            materialize(vm);
            return;
        }
    }
    f->flags &= ~JSFunction::kLazyProps;

    std::uint32_t length;
    Key name;
    if (f->flags & JSFunction::kNative) {
        Rare* r = rare();
        length = r ? r->fnLength : 0;
        name = r ? r->fnName : nullptr;
    } else {
        length = f->code->length;
        Rare* r = rare();
        readImageName(vm, f->code);
        name = r && r->fnName ? r->fnName : f->code->name;
    }
    constexpr std::uint8_t kReadOnlyConfigurable = attr::kConfigurable;
    Key text = name ? name : vm.internKey(StringView());  // either way a count for the property to take
    if (name)
        detail::incRef(text);
    const bool script = !(f->flags & JSFunction::kNative);
    const std::uint32_t kind = script ? kindFlags(f->code) : 0;
    const bool plainAsync = (kind & CodeBlock::kAsync) && !(kind & CodeBlock::kAsyncGen);
    const bool generator = (kind & CodeBlock::kGenerator) && !plainAsync, constructs = !generator && script && (f->flags & JSFunction::kConstructor);
    // Most functions have the shape that the last one got: its properties come at once.
    VM::FunctionShapes& shapes = vm.functionShapes[generator || constructs];
    const std::uint32_t from = h.shape;
    reserveSlot(vm, 2);  // (first: a collection there may let go of the shape)
    vm.writeBarrier(this);
    const bool known = from == shapes.from && !isProto();
    if (known) {
        *slotAt(0) = JSValue::int32(std::int32_t(length));
        *slotAt(1) = JSValue::cell(text);
        *slotAt(2) = JSValue::undefined();
        h.shape = shapes.to;
    } else {
        putOwn(vm, vm.atoms.length, JSValue::int32(std::int32_t(length)), kReadOnlyConfigurable);
        putOwn(vm, vm.atoms.name, JSValue::cell(text), kReadOnlyConfigurable);
    }
    const auto putPrototype = [&](JSValue prototype) {
        if (known) {
            *slotAt(2) = prototype;
            vm.writeBarrier(this);
        } else
            putOwn(vm, vm.atoms.prototype, prototype, attr::kWritable);
    };
    if (generator) {
        // A generator function's `prototype` is what its generators inherit from; it has no `constructor`.
        JSObject* prototype = vm.newObject((kind & CodeBlock::kAsyncGen) ? vm.protos.asyncGenerator : vm.protos.generator);
        putPrototype(toJSValue(prototype));
    } else if (constructs) {
        JSObject* prototype = vm.newObject(vm.protos.object);
        Handle keep = Handle::adopt(toJSValue(prototype));
        // The one cycle a function makes, and only for a function that is asked about its properties.
        detail::incRef(reinterpret_cast<CellPtr>(f));
        const JSValue self = JSValue::cell(reinterpret_cast<CellPtr>(f));
        const std::uint32_t root = prototype->h.shape;
        if (shapes.root == root) {
            *prototype->slotAt(0) = self;
            prototype->h.shape = shapes.holder;
        } else {
            prototype->putOwn(vm, vm.atoms.constructor, self, attr::kWritable | attr::kConfigurable);
            shapes.root = root;
            shapes.holder = prototype->h.shape;
        }
        putPrototype(keep.take());
    }
    if (const Shape* const s = known || isProto() ? nullptr : shapeOf(vm); s && !s->isDictionary() && s->count == (generator || constructs ? 3u : 2u)) {
        shapes.from = from;
        shapes.to = s->id;
    }
}

// -------------------------------------------------------------------- arrays ---

std::uint32_t VM::literalPlaces(const Ins& in, std::uint16_t met) noexcept
{
    const std::uint32_t n = in.b;
    if (n >= JSArray::kSmall)
        return n;
    if (in.c == 2 || (met & elemprof::kGrowsMore))
        return JSArray::kSmall;
    return n ? (n + 1) & ~1u : met & elemprof::kGrows ? 2 : 0;
}

JSArray* VM::newLiteral(CodeBlock* code, std::uint32_t index)
{
    const Ins& in = code->code[index];
    const std::uint32_t places = literalPlaces(in, index < code->elemProf.size() ? code->elemProf[index] : std::uint16_t(0));
    if (places > JSArray::kMostSmall)
        return newArray(protos.array, 0, places);
    JSArray* const a = smallArray(*this, 0, places);
    if (places < JSArray::kSmall || (in.c && arrayKinds)) {
        try {
            a->site = arraySiteOf(code, index);
        } catch (...) {
        }
    }
    if (in.c && arrayKinds)
        if (const std::uint16_t turned = index < code->elemProf.size() ? code->elemProf[index] : 0; !(turned & elemprof::kArray))
            a->h.cls = std::uint8_t(turned & elemprof::kNumArray ? ObjClass::NumArray : ObjClass::IntArray);
    return a;
}

JSArray* VM::newFreshArray(CodeBlock* code, std::uint32_t index, std::uint32_t length)
{
    if (!arrayKinds)
        return newArray(protos.array, length);
    const std::uint16_t turned = code && index < code->elemProf.size() ? code->elemProf[index] : 0;
    JSArray* a = newArray(protos.array, 0, length);
    if (!(turned & elemprof::kArray)) {
        a->h.cls = std::uint8_t(turned & elemprof::kNumArray ? ObjClass::NumArray : ObjClass::IntArray);
        try {
            a->site = code ? arraySiteOf(code, index) : 0;
        } catch (...) {
        }
    }
    a->resize(*this, length);  // (room is there: nothing is thrown)
    return a;
}

std::uint32_t VM::arraySiteOf(CodeBlock* code, std::uint32_t index)
{
    // (In the order of the instructions: a function of data has thousands.)
    const auto where = std::lower_bound(code->arraySites.begin(), code->arraySites.end(), index,
                                        [](const std::pair<std::uint32_t, std::uint32_t>& s, std::uint32_t at) { return s.first < at; });
    if (where != code->arraySites.end() && where->first == index)
        return where->second;
    std::uint32_t id = 0;
    if (!arraySitesFree_.empty()) {
        id = arraySitesFree_.back();
        arraySitesFree_.pop_back();
    } else if (arraySites_.size() < kMaxArraySites) {
        id = std::uint32_t(arraySites_.size());
        arraySites_.emplace_back();
    } else {
        return 0;
    }
    arraySites_[id] = ArraySite{code->uid, index};
    try {
        code->arraySites.insert(where, std::pair<std::uint32_t, std::uint32_t>(index, id));
    } catch (...) {
        arraySites_[id] = ArraySite{};
        arraySitesFree_.push_back(id);  // (room for it: it was taken from there, or the table grew by one)
        return 0;
    }
    return id;
}

void VM::noteKindChange(const JSArray* a, std::uint8_t to) noexcept { noteSite(a->site & ~JSArray::kFronted, to); }

void VM::noteSite(std::uint32_t site, std::uint16_t to) noexcept
{
    if (!site || site >= arraySites_.size())
        return;
    ArraySite& s = arraySites_[site];
    CodeBlock* code = s.uid ? codeByUid(s.uid) : nullptr;
    if (!code)
        return;
    // (Of the code's size from the start: compiled code holds addresses of its bytes.)
    try {
        if (code->elemProf.empty())
            code->elemProf.assign(code->code.size(), 0);
    } catch (...) {
        return;
    }
    if (s.index < code->elemProf.size())
        code->elemProf[s.index] |= to;
    // Told so often, it is optimized code that makes them, from before the place knew: it is made again, twice at most, once it
    // is there (a helper may be at it now).
    if (s.again < 2 && ++s.told >= (s.again ? 4096 : 64) && makeAgain(*this, code))
        ++s.again, s.told = 0;
}

void JSArray::reserve(VM& vm, std::uint32_t wanted)
{
    if (wanted <= capacity)
        return;
    if (BASE_UNLIKELY(h.flags & cellflags::kIsProto))
        vm.invalidateChain(this);
    if (capacity < kSmall && site && h.cls != std::uint8_t(ObjClass::Arguments) && !ownsElems())
        vm.noteSite(site & ~kFronted, capacity ? elemprof::kGrowsMore : elemprof::kGrows);
    // The room `shift` left at the front, when it is enough and the elements fill half of the buffer or less: they
    // move back to its start, and nothing is allocated. (A queue of push and shift stays in one buffer.)
    if (ownsElems()) {
        const std::uint32_t f = front();
        const std::uint64_t all = std::uint64_t(capacity) + f;
        if (f && wanted <= all && length <= all / 2) {
            std::memmove(store - f, store, 8u * length);
            store -= f;
            store[-1] = JSValue::raw(0);
            capacity = std::uint32_t(all);
            return;
        }
    }
    std::uint64_t grown = capacity < 4 ? 4 : std::uint64_t(capacity) * 2;
    if (grown < wanted)
        grown = wanted;
    if (grown > 0xFFFFFFFFull)
        grown = 0xFFFFFFFFull;
    if ((grown + 1) * 8 > (std::uint64_t(1) << 32))
        throw Error(ErrorCode::OutOfMemory, "array too large");
    // A large store with nothing in front of it: its block grows where it is, or its pages move (no copy of the elements).
    if (ownsElems() && front() == 0 && capacity >= 256) {
        if (void* q = vm.regrowPayload(store - 1, 8u * (std::size_t(capacity) + 1), 8u * std::size_t(grown + 1))) {
            store = static_cast<JSValue*>(q) + 1;
            capacity = std::uint32_t(grown);
            return;
        }
    }
    // The front slot that holds how far `store` has moved (`front`).
    auto* fresh = static_cast<JSValue*>(vm.allocStorage(this, 8u * std::size_t(grown + 1)));
    fresh[0] = JSValue::raw(0);
    if (length)
        std::memcpy(fresh + 1, store, 8u * length);
    if (ownsElems())
        freeStore(vm);
    store = fresh + 1;
    capacity = std::uint32_t(grown);
}

JSArray::StoreBlock JSArray::storeBlock() const noexcept
{
    const bool plain = h.cls == std::uint8_t(ObjClass::Array) || ints() || nums();
    const std::uint32_t f = plain && !(site & kFronted) ? 0 : front();
    return {store - 1 - f, 8u * (std::size_t(capacity) + 1 + f)};
}

void JSArray::freeStore(VM& vm) noexcept
{
    const StoreBlock b = storeBlock();
    vm.freeStorage(b.at, b.bytes);
}

void JSArray::toValues() noexcept
{
    if (nums())
        for (std::uint32_t i = 0; i < length; ++i)
            store[i] = get(i);
    h.cls = std::uint8_t(ObjClass::Array);
    packed = 0;
    repack();
}

void JSArray::toNums() noexcept
{
    for (std::uint32_t i = 0; i < length; ++i)
        store[i] = store[i].isHole() ? JSValue::raw(kNumHole) : rawOf(store[i]);
    h.cls = std::uint8_t(ObjClass::NumArray);
}

/// What an array that is not one of values stores for `value` in place `index`, which holds no cell: true when it did.
/// A whole double among int32s is stored as the int32 it is. A number with a fraction makes doubles of the int32s. A
/// whole number past int32 does not (false): such an array holds words for bit operations, which read int32s fastest
/// from values.
static bool putNumber(VM& vm, JSArray* a, std::uint32_t index, JSValue value) noexcept
{
    if (!value.isNumber())
        return false;
    if (a->ints()) {
        if (value.isDouble())
            value = JSValue::boxNumber(value.asDouble());
        if (value.isInt32()) {
            a->store[index] = value;
            return true;
        }
        const double d = value.asDouble();
        if (d == std::trunc(d) && d != 0)
            return false;
        a->toNums();
        vm.noteKindChange(a, elemprof::kNumArray);
    }
    a->store[index] = JSArray::rawOf(value);
    return true;
}

void JSArray::put(VM& vm, std::uint32_t index, JSValue value) noexcept
{
    if (!boxed()) {
        if (putNumber(vm, this, index, value))
            return;
        toValues();
        vm.noteKindChange(this, elemprof::kArray);
    }
    const JSValue old = store[index];
    store[index] = value;
    noteStore(index, value);
    release(old);
}

void JSArray::append(VM& vm, JSValue value)
{
    if (length == capacity) {
        try {
            reserve(vm, length + 1);
        } catch (...) {
            release(value);
            throw;
        }
    }
    if (BASE_LIKELY(boxed())) {
        store[length++] = value;
        noteStore(length - 1, value);
        return;
    }
    ++length;
    if (putNumber(vm, this, length - 1, value))
        return;
    store[length - 1] = JSValue::raw(nums() ? kNumHole : kHole);
    toValues();
    vm.noteKindChange(this, elemprof::kArray);
    store[length - 1] = value;
    noteStore(length - 1, value);
}

void JSArray::appendAll(VM& vm, const JSValue* values, std::uint32_t n)
{
    reserve(vm, length + n);
    if (!boxed()) {
        // What the array holds as it is goes straight in; from the first value of another kind on, one by one.
        std::uint32_t i = 0;
        if (ints())
            for (; i < n && values[i].isInt32(); ++i)
                store[length + i] = values[i];
        else
            for (; i < n && values[i].isNumber(); ++i)
                store[length + i] = rawOf(values[i]);
        length += i;
        for (; i < n; ++i) {
            retain(values[i]);
            append(vm, values[i]);
        }
        return;
    }
    if (n)
        std::memcpy(store + length, values, 8u * std::size_t(n));
    if (!vm.ctx.traced)
        for (std::uint32_t i = 0; i < n; ++i)
            retain(values[i]);
    length += n;
    repack(length - n);
    if (packed < length)
        vm.writeBarrier(this);
}

void JSArray::appendRange(VM& vm, const JSArray* from, std::uint32_t start, std::uint32_t n)
{
    if (length == 0 && !from->boxed() && (h.cls == std::uint8_t(ObjClass::Array) || ints() || nums())) {
        // Into an empty array (of values, or born one of int32s or doubles) from one of int32s or doubles: the same
        // kind, one block move (nothing to count).
        reserve(vm, n);
        if (n)
            std::memcpy(store, from->store + start, 8u * std::size_t(n));
        h.cls = from->h.cls;
        length = n;
        packed = 0;
        return;
    }
    if (length == 0 && h.cls == std::uint8_t(ObjClass::Array) && from->boxed() && std::uint64_t(start) + n <= from->packed) {
        // Into an empty array of values from the part of one that holds numbers only (`packed`): one block move, with
        // nothing to count and no element to look at.
        reserve(vm, n);
        if (n)
            std::memcpy(store, from->store + start, 8u * std::size_t(n));
        length = n;
        packed = n;
        return;
    }
    if (length && ((!from->boxed() && h.cls == from->h.cls) ||
                   (h.cls == std::uint8_t(ObjClass::Array) && from->boxed() && packed == length &&
                    std::uint64_t(start) + n <= from->packed))) {
        // More of the same after what is there (concat's second array): int32s after int32s, doubles after doubles,
        // numbers of an array of values after nothing but numbers. One block move again.
        reserve(vm, length + n);
        if (n)
            std::memcpy(store + length, from->store + start, 8u * std::size_t(n));
        length += n;
        if (boxed())
            packed = length;
        return;
    }
    if (!from->nums()) {
        appendAll(vm, from->store + start, n);
        return;
    }
    reserve(vm, length + n);
    for (std::uint32_t i = 0; i < n; ++i) {
        const JSValue e = from->get(start + i);
        appendAll(vm, &e, 1);
    }
}

bool JSArray::setAt(VM& vm, std::uint32_t index, JSValue value)
{
    if (index < length) {
        put(vm, index, value);
        return true;
    }
    if (BASE_UNLIKELY(index - length > kMaxDenseGap || h.cls == std::uint8_t(ObjClass::SparseArray)))
        return sparseStore(vm, this, index, value);
    try {
        resize(vm, index + 1);
    } catch (...) {
        release(value);
        throw;
    }
    put(vm, index, value);
    return true;
}

void JSArray::resize(VM& vm, std::uint32_t newLength)
{
    if (newLength > length) {
        reserve(vm, newLength);
        const JSValue hole = JSValue::raw(nums() ? kNumHole : kHole);
        for (std::uint32_t i = length; i < newLength; ++i)
            store[i] = hole;
        length = newLength;
        return;
    }
    if (site && h.cls == std::uint8_t(ObjClass::Arguments))
        vm.unmapArguments(this, newLength);  // (mapped parameters past the end keep their values)
    // Shorten first, then let go: a release can run a destructor that looks at this array.
    const std::uint32_t old = length;
    length = newLength;
    if (!boxed()) {
        shrinkIfIdle(vm, old);
        return;
    }
    if (packed > newLength)
        packed = newLength;
    for (std::uint32_t i = newLength; i < old; ++i)
        release(store[i]);
    shrinkIfIdle(vm, old);
}

void JSArray::shrinkIfIdle(VM& vm, std::uint32_t used) noexcept
{
    if (used < length)
        used = length;
    if (length == 0 && ownsElems() &&
        (vm.ctx.options.memory == Context::Options::Memory::Counted || std::uint64_t(used) * 4 <= capacity)) {
        const StoreBlock b = storeBlock();
        if (b.bytes > 8u * 17) {
            vm.freeStorage(b.at, b.bytes);
            store = small;
            capacity = cellPlaces();
            packed = 0;
            if (h.cls != std::uint8_t(ObjClass::Arguments))
                site &= ~kFronted;
        }
        return;
    }
    // A quarter or less in use of a buffer of 64 slots or more (a burst that is over): twice what was held. A quarter, not
    // a half, so that `push` and `pop` around one size do not move the elements back and forth.
    if (!ownsElems() || capacity < 64 || std::uint64_t(used) * 4 > capacity || front())
        return;
    const std::uint32_t slots = used * 2 > kSmall ? used * 2 : kSmall;
    JSValue* fresh;
    try {
        fresh = static_cast<JSValue*>(vm.allocStorage(this, 8u * (std::size_t(slots) + 1)));
    } catch (...) {
        return;  // (no memory for a smaller one: keep the larger)
    }
    fresh[0] = JSValue::raw(0);
    if (length)
        std::memcpy(fresh + 1, store, 8u * length);
    freeStore(vm);
    store = fresh + 1;
    capacity = slots;
}

void JSArray::cutTo(VM& vm, std::uint32_t newLength)
{
    resize(vm, newLength);
    if (!ownsElems() || capacity / 2 < length)
        return;
    if (const std::uint32_t places = cellPlaces(); length <= places) {
        std::memcpy(small, store, 8u * length);
        freeStore(vm);
        store = small;
        capacity = places;
        return;
    }
    auto* fresh = static_cast<JSValue*>(vm.allocStorage(this, 8u * (std::size_t(length) + 1)));
    fresh[0] = JSValue::raw(0);
    std::memcpy(fresh + 1, store, 8u * length);
    freeStore(vm);
    store = fresh + 1;
    capacity = length;
}

void JSArray::closeGap(VM& vm, std::uint32_t from, std::uint32_t count) noexcept
{
    const bool owned = ownsElems();
    if (from || (!owned && length - count < kSmall)) {
        std::memmove(store + from, store + from + count, 8u * (length - from - count));
        length -= count;
        return;
    }
    if (!owned) {
        // From the front of many in the cell: `store` moves on there too. (Some are left, so it stays inside the cell.)
        store += count;
        capacity -= count;
        length -= count;
        return;
    }
    // From the front of an owned buffer (`shift`): `store` moves on, and no element moves.
    moveStart(std::int32_t(count));
    length -= count;
    const std::uint32_t f = front();
    if (h.cls != std::uint8_t(ObjClass::Arguments))
        site |= kFronted;
    // Much free room at the front and few elements: a smaller buffer, so that a long queue that empties gives its
    // memory back. (Not when there is no memory for it.)
    if (f >= kFrontRefit && f / 3 > length) {
        const std::uint32_t slots = length * 2 > kSmall ? length * 2 : kSmall;
        JSValue* fresh;
        try {
            fresh = static_cast<JSValue*>(vm.allocStorage(this, 8u * (std::size_t(slots) + 1)));
        } catch (...) {
            return;
        }
        fresh[0] = JSValue::raw(0);
        if (length)
            std::memcpy(fresh + 1, store, 8u * length);
        freeStore(vm);
        store = fresh + 1;
        capacity = slots;
    }
}

void JSArray::removeRange(VM& vm, std::uint32_t from, std::uint32_t count)
{
    if (from >= length)
        return;
    if (count > length - from)
        count = length - from;
    if (!count)
        return;
    const std::uint32_t old = length;
    if (!boxed()) {
        closeGap(vm, from, count);
        shrinkIfIdle(vm, old);
        return;
    }
    // Keep the removed ones aside while the gap closes, so a destructor sees a consistent array.
    JSValue few[4];
    Vec<JSValue> many;
    JSValue* removed = few;
    if (count > 4) {
        many.assign(store + from, store + from + count);
        removed = many.data();
    } else {
        for (std::uint32_t i = 0; i < count; ++i)
            few[i] = store[from + i];
    }
    closeGap(vm, from, count);
    // The numbers known below `packed` that were after the gap are now `count` places lower: the bound moves with them.
    if (packed > from)
        packed = packed >= from + count ? packed - count : from;
    for (std::uint32_t i = 0; i < count; ++i)
        release(removed[i]);
    shrinkIfIdle(vm, old);
}

void JSArray::insertGap(VM& vm, std::uint32_t at, std::uint32_t count)
{
    if (at > length)
        at = length;
    if (!count)
        return;
    if (at == 0 && ownsElems() && front() >= count) {
        // `unshift` into the room `shift` left at the front: the start moves back, no element moves.
        moveStart(-std::int32_t(count));
    } else {
        // Before more than a few: room at the front for half as many, so that a list built by `unshift` does not move each time.
        std::uint32_t lead = at == 0 && length >= 8 && length < (1u << 24) && h.cls != std::uint8_t(ObjClass::Arguments) ? length / 2 : 0;
        if (capacity >= length + count)
            lead = std::min(lead, capacity - length - count);
        reserve(vm, length + count + lead);
        if (!ownsElems())
            lead = 0;
        std::memmove(store + at + count + lead, store + at, 8u * (length - at));
        if (lead) {
            moveStart(std::int32_t(lead));
            site |= kFronted;
        }
    }
    const JSValue hole = JSValue::raw(nums() ? kNumHole : kHole);
    for (std::uint32_t i = 0; i < count; ++i)
        store[at + i] = hole;
    length += count;
    if (packed > at)
        packed = at;
}

JSValue JSArray::pop(VM& vm)
{
    if (!length)
        return JSValue::undefined();
    --length;
    if (packed > length)
        packed = length;
    const JSValue last = get(length);
    if ((length & 63) == 0)  // (now and then: a test of two words)
        shrinkIfIdle(vm);
    return last;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
