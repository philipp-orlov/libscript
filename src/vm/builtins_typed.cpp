// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// ArrayBuffer, the typed arrays and DataView. The buffers do not resize or detach.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "base/encoding.hpp"

#include "script/internal/vm/typed.hpp"
#include "builtins_util.hpp"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

/// Where `VM::typedCtors` keeps the ArrayBuffer and SharedArrayBuffer constructors, after the typed arrays'.
constexpr std::size_t kBufferSlot = 12, kSharedBufferSlot = 13;

const char* const kNames[] = {"Int8Array",  "Uint8Array",   "Uint8ClampedArray", "Int16Array",    "Uint16Array",   "Int32Array",
                              "Uint32Array", "Float32Array", "Float64Array",      "BigInt64Array", "BigUint64Array", "Float16Array"};

BufferState* bufferOf(JSValue v)
{
    if (isObject(v) && asObject(v)->cls() == ObjClass::ArrayBuffer)
        if (Rare* r = asObject(v)->rare())
            return static_cast<BufferState*>(r->ext);
    return nullptr;
}

JSTypedArray* viewOfInts(VM& vm, JSObject* proto, ElemKind kind, JSValue buffer, JSValue offset, JSValue length)
{
    BufferState* b = bufferOf(buffer);
    const std::uint32_t size = kElemSize[std::size_t(kind)];
    if (!b || b->detached || !offset.isInt32() || !length.isInt32() || offset.asInt32() < 0 || length.asInt32() < 0 ||
        (std::uint32_t(offset.asInt32()) & (size - 1)) ||
        std::uint64_t(offset.asInt32()) + std::uint64_t(length.asInt32()) * size > b->size)
        return nullptr;
    return vm.newTypedArray(proto, kind, asObject(buffer), std::uint32_t(offset.asInt32()), std::uint32_t(length.asInt32()));
}

JSTypedArray* asTyped(JSValue v)
{
    return isObject(v) && asObject(v)->cls() == ObjClass::TypedArray ? static_cast<JSTypedArray*>(asObject(v)) : nullptr;
}

/// Whether the typed array no longer fits its buffer, or the buffer is gone.
bool outOfBounds(const JSTypedArray* t)
{
    if (t->ownsBytes())
        return false;
    const BufferState* b = bufferOf(t->buffer);
    if (!b || b->detached)
        return true;
    if (t->tracking)
        return t->byteOffset > b->size;
    return std::size_t(t->byteOffset) + std::size_t(t->fixedLength) * kElemSize[std::size_t(t->kind)] > b->size;
}

/// ToIndex: false with a RangeError pending.
bool toIndex(VM& vm, JSValue v, const char* what, double* out)
{
    if (v.isUndefined()) {
        *out = 0;
        return true;
    }
    double d;
    if (!toNumber(vm, v, &d))
        return false;
    d = d != d ? 0 : std::trunc(d);
    if (d < 0 || d > 9007199254740991.0) {
        vm.throwError(ErrorCode::RangeError, std::string("Invalid ") + what);
        return false;
    }
    *out = d;
    return true;
}

double relative(double v, double length, double fallback, bool undefinedGivesFallback, bool isUndefined)
{
    if (isUndefined && undefinedGivesFallback)
        return fallback;
    v = v != v ? 0 : std::trunc(v);
    if (v < 0)
        return std::max(0.0, length + v);
    return std::min(v, length);
}

bool relativeArg(VM& vm, JSValue v, double length, double fallback, double* out)
{
    if (v.isUndefined()) {
        *out = fallback;
        return true;
    }
    double d;
    if (!toNumber(vm, v, &d))
        return false;
    *out = relative(d, length, fallback, false, false);
    return true;
}

/// A new typed array of `kind` with its own bytes.
JSTypedArray* makeTyped(VM& vm, ElemKind kind, JSObject* proto, std::uint32_t length)
{
    return vm.newTypedArray(proto ? proto : vm.protos.typedArrays[std::size_t(kind)], kind, length);
}

NATIVE(arrayBufferCtor)
{
    UNUSED();
    const bool shared = data != nullptr;
    JSFunction* const callee = vm.nativeCallee;
    if (vm.newTarget.isUndefined())
        return typeError(vm, shared ? "Constructor SharedArrayBuffer requires 'new'" : "Constructor ArrayBuffer requires 'new'");
    double length;
    if (!toIndex(vm, arg(args, argc, 0), "array buffer length", &length))
        return JSValue::exception();
    double maxLength = -1;
    if (isObject(arg(args, argc, 1))) {
        Key key = vm.internKey(std::string_view("maxByteLength"));
        JSValue m = getProperty(vm, args[1], key);
        detail::decRef(key);
        if (m.isException())
            return m;
        const bool present = !m.isUndefined();
        const bool ok = !present || toIndex(vm, m, "array buffer max length", &maxLength);
        release(m);
        if (!ok)
            return JSValue::exception();
        if (present && length > maxLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid array buffer max length");
    }
    Handle late;
    if (!isObject(self)) {
        late = Handle::adopt(lateThis(vm, callee));
        if (late.get().isException())
            return JSValue::exception();
        self = late.get();
    }
    JSObject* o = vm.newArrayBuffer(std::size_t(length), maxLength < 0 ? 0 : std::size_t(maxLength), maxLength >= 0);
    if (!o)
        return JSValue::exception();
    o->setProto(vm, asObject(self)->proto(vm));
    static_cast<BufferState*>(o->rare()->ext)->shared = shared;
    return toJSValue(o);
}

/// The state of a buffer of the kind a method belongs to (`shared`), or null with a TypeError.
BufferState* bufferFor(VM& vm, JSValue self, bool shared, const char* what)
{
    BufferState* b = bufferOf(self);
    if (!b || b->shared != shared) {
        typeError(vm, std::string("Method ") + (shared ? "SharedArrayBuffer" : "ArrayBuffer") + ".prototype" + what +
                          " called on incompatible receiver");
        return nullptr;
    }
    return b;
}

NATIVE(arrayBufferGetter)
{
    UNUSED();
    const auto which = reinterpret_cast<std::intptr_t>(data);
    BufferState* b = bufferFor(vm, self, (which & 16) != 0, " getter");
    if (!b)
        return JSValue::exception();
    switch (which & 15) {
        case 0: return JSValue::boxNumber(double(b->size));
        case 1: return JSValue::boolean(b->resizable);
        case 3: return JSValue::boolean(b->detached);
        case 4: return JSValue::boolean(b->immutable);
        default: return JSValue::boxNumber(double(b->resizable ? b->capacity : b->size));
    }
}

NATIVE(arrayBufferResize)
{
    UNUSED();
    const bool shared = data != nullptr;  // grow
    BufferState* b = bufferFor(vm, self, shared, shared ? ".grow" : ".resize");
    if (!b)
        return JSValue::exception();
    if (!b->resizable)
        return typeError(vm, "Method ArrayBuffer.prototype.resize called on incompatible receiver");
    double length;
    if (!toIndex(vm, arg(args, argc, 0), "array buffer length", &length))
        return JSValue::exception();
    if (b->detached)
        return typeError(vm, "Cannot perform ArrayBuffer.prototype.resize on a detached ArrayBuffer");

    if (length > double(b->capacity) || (shared && length < double(b->size)))
        return vm.throwError(ErrorCode::RangeError, "ArrayBuffer.prototype.resize: Invalid length parameter");
    const std::size_t n = std::size_t(length);
    if (n > b->size)
        std::memset(b->data + b->size, 0, n - b->size);  // what is past the size was never zeroed
    b->size = n;
    b->refreshViews();
    return JSValue::undefined();
}

/// transfer (data 0), transferToFixedLength (1) and transferToImmutable (2): the contents move to a new buffer and this
/// one is detached.
NATIVE(arrayBufferTransfer)
{
    UNUSED();
    BufferState* b = bufferFor(vm, self, false, ".transfer");
    if (!b)
        return JSValue::exception();
    double length = double(b->size);
    if (!arg(args, argc, 0).isUndefined() && !toIndex(vm, args[0], "array buffer length", &length))
        return JSValue::exception();
    if (b->detached)
        return typeError(vm, "Cannot perform ArrayBuffer.prototype.transfer on a detached ArrayBuffer");
    if (b->immutable)
        return typeError(vm, "Cannot perform ArrayBuffer.prototype.transfer on an immutable ArrayBuffer");
    const bool keepResizable = b->resizable && reinterpret_cast<std::intptr_t>(data) == 0;
    const bool immutable = reinterpret_cast<std::intptr_t>(data) == 2;
    if (keepResizable && length > double(b->capacity))
        return vm.throwError(ErrorCode::RangeError, "ArrayBuffer.prototype.transfer: the new length is above the maximum length");
    const std::size_t oldSize = b->size, newSize = std::size_t(length);
    const std::size_t capacity = keepResizable ? b->capacity : newSize;
    // Bytes the engine owns move to the new buffer where their block can stay one: as it is, or grown or shrunk where it
    // is (its pages moved). Bytes a host lent are copied, and released at the detach, as promised.
    const bool fits = capacity == b->capacity;
    const bool large = b->capacity > TraceHeap::kMaxSmall && capacity > TraceHeap::kMaxSmall && capacity <= (std::size_t(1) << 31);
    if (!b->shared && !b->release && (fits || large)) {
        JSObject* o = vm.newEmptyArrayBuffer();
        Handle made = Handle::adopt(toJSValue(o));
        auto* fresh = static_cast<BufferState*>(o->rare()->ext);
        if (std::uint8_t* const bytes = fits ? b->data : static_cast<std::uint8_t*>(vm.regrowPayload(b->data, b->capacity, capacity))) {
            b->data = nullptr;
            if (newSize > oldSize)
                std::memset(bytes + oldSize, 0, newSize - oldSize);  // (a block used before, or the room of a resizable one)
            fresh->data = bytes;
            fresh->size = newSize;
            fresh->capacity = capacity;
            fresh->resizable = keepResizable;
            fresh->immutable = immutable;
            b->size = 0;
            b->capacity = 0;
            b->detached = true;
            b->refreshViews();
            return made.take();
        }
    }
    JSObject* o = vm.newArrayBuffer(newSize, keepResizable ? capacity : 0, keepResizable);
    if (!o)
        return JSValue::exception();
    auto* fresh = static_cast<BufferState*>(o->rare()->ext);
    std::memcpy(fresh->data, b->data, std::min(newSize, oldSize));
    fresh->immutable = immutable;
    b->dropBytes();
    b->size = 0;
    b->capacity = 0;
    b->detached = true;
    b->refreshViews();
    return toJSValue(o);
}

NATIVE(arrayBufferSlice)
{
    UNUSED();
    const bool shared = data != nullptr;
    BufferState* b = bufferFor(vm, self, shared, ".slice");
    if (!b)
        return JSValue::exception();
    const double size = double(b->size);
    double from, to;
    if (!relativeArg(vm, arg(args, argc, 0), size, 0, &from) || !relativeArg(vm, arg(args, argc, 1), size, size, &to))
        return JSValue::exception();
    const double n = std::max(to - from, 0.0);
    Handle keep = Handle::retained(self);
    Handle ctor = Handle::adopt(speciesConstructor(vm, self, vm.typedCtors[shared ? kSharedBufferSlot : kBufferSlot]));
    if (ctor.get().isException())
        return ctor.get();
    const JSValue lengthArg = JSValue::boxNumber(n);
    Handle made = Handle::adopt(vm.construct(ctor.get(), &lengthArg, 1));
    if (made.get().isException())
        return made.get();
    BufferState* nb = bufferOf(made.get());
    if (!nb || nb->shared != shared || nb->detached || nb->immutable)
        return typeError(vm, "the species constructor did not make a usable buffer");
    if (made.get().bits == self.bits)
        return typeError(vm, "the species constructor returned the buffer being sliced");
    if (double(nb->size) < n)
        return typeError(vm, "the species constructor made a buffer that is too small");
    if (b->detached)
        return typeError(vm, "the buffer has been detached");
    if (from < double(b->size)) {
        const double count = std::min(n, double(b->size) - from);
        if (count > 0)
            std::memcpy(nb->data, b->data + std::size_t(from), std::size_t(count));
    }
    return made.take();
}

/// sliceToImmutable: the bytes from `start` to `end`, in a new immutable buffer.
NATIVE(arrayBufferSliceToImmutable)
{
    UNUSED();
    BufferState* b = bufferFor(vm, self, false, ".sliceToImmutable");
    if (!b)
        return JSValue::exception();
    if (b->detached)
        return typeError(vm, "the buffer has been detached");
    const double size = double(b->size);
    double from, to;
    if (!relativeArg(vm, arg(args, argc, 0), size, 0, &from) || !relativeArg(vm, arg(args, argc, 1), size, size, &to))
        return JSValue::exception();
    const double n = std::max(to - from, 0.0);
    // (Reading the arguments may have detached or resized the buffer.)
    if (b->detached)
        return typeError(vm, "the buffer has been detached");
    if (double(b->size) < to)
        return vm.throwError(ErrorCode::RangeError, "the buffer is now too short for the slice");
    JSObject* o = vm.newArrayBuffer(std::size_t(n), 0, false, /*clear=*/false);
    if (!o)
        return JSValue::exception();
    auto* fresh = static_cast<BufferState*>(o->rare()->ext);
    if (n > 0)
        std::memcpy(fresh->data, b->data + std::size_t(from), std::size_t(n));
    fresh->immutable = true;
    return toJSValue(o);
}

NATIVE(arrayBufferIsView)
{
    UNUSED();
    const JSValue v = arg(args, argc, 0);
    return JSValue::boolean(asTyped(v) || (isObject(v) && asObject(v)->cls() == ObjClass::DataView));
}

// ------------------------------------------------------------- typed arrays ---

NATIVE(typedCtor)
{
    UNUSED();
    const ElemKind kind = ElemKind(reinterpret_cast<std::intptr_t>(data) - 1);
    const std::uint32_t size = kElemSize[std::size_t(kind)];
    if (vm.newTarget.isUndefined())
        return typeError(vm, std::string("Constructor ") + kNames[std::size_t(kind)] + " requires 'new'");
    // `new` of the constructor itself gives no `this` (`kTypedCtor`): its `prototype` cannot change. For a class over
    // this one that only passes its arguments on (`callPrepare`, `speciesCreate`) the new target is the class, and what
    // is made has the class's prototype from the start: given it afterwards, each one would be moved to another shape.
    const JSValue a0 = arg(args, argc, 0);
    double plainLength = 0;
    if (!isObject(a0) && !toIndex(vm, a0, "typed array length", &plainLength))
        return JSValue::exception();
    JSObject* proto = isObject(self) ? asObject(self)->proto(vm) : vm.protos.typedArrays[std::size_t(kind)];
    Handle late;
    if (!isObject(self) && isFunction(vm.newTarget)) {
        auto* target = static_cast<JSFunction*>(asObject(vm.newTarget));
        if (!(target->flags & JSFunction::kNative) && vm.prototypeAt2(target) && isObject(*target->slotAt(2))) {
            proto = asObject(*target->slotAt(2));
        } else if (vm.newTarget.bits != vm.typedCtors[std::size_t(kind)].bits) {
            // Another new target (`VM::construct`, `kLateThis`): its `prototype` is read after the length is.
            late = Handle::adopt(lateThis(vm, static_cast<JSFunction*>(asObject(vm.typedCtors[std::size_t(kind)]))));
            if (late.get().isException())
                return JSValue::exception();
            proto = asObject(late.get())->proto(vm);
        }
    }
    if (!isObject(a0)) {
        if (plainLength * size > double(std::size_t(1) << 31))
            return vm.throwError(ErrorCode::RangeError, "Invalid typed array length: " + std::to_string(std::uint64_t(plainLength)));
        JSTypedArray* t = makeTyped(vm, kind, proto, std::uint32_t(plainLength));
        return t ? toJSValue(t) : JSValue::exception();
    }
    if (BufferState* b = bufferOf(a0)) {
        if (argc >= 3)
            if (JSTypedArray* made = viewOfInts(vm, proto, kind, a0, args[1], args[2]))
                return toJSValue(made);
        double offset, length = -1;
        if (!toIndex(vm, arg(args, argc, 1), "offset", &offset))
            return JSValue::exception();
        if (std::uint64_t(offset) & (size - 1))
            return vm.throwError(ErrorCode::RangeError, std::string("start offset of ") + kNames[std::size_t(kind)] +
                                                              " should be a multiple of " + std::to_string(size));
        if (!arg(args, argc, 2).isUndefined() && !toIndex(vm, args[2], "typed array length", &length))
            return JSValue::exception();
        // (After the places are read, as the language has it: reading one can run script that detaches the buffer.)
        if (b->detached)
            return typeError(vm, "Cannot perform Construct on a detached ArrayBuffer");
        double count;
        const bool follows = length < 0 && b->resizable;
        if (length < 0) {
            if (!b->resizable && (b->size & (size - 1)))
                return vm.throwError(ErrorCode::RangeError, std::string("byte length of ") + kNames[std::size_t(kind)] +
                                                                  " should be a multiple of " + std::to_string(size));
            if (offset > double(b->size))
                return vm.throwError(ErrorCode::RangeError, "Start offset " + std::to_string(std::uint64_t(offset)) + " is outside the bounds of the buffer");
            count = (double(b->size) - offset) / size;
        } else {
            if (offset + length * size > double(b->size))
                return vm.throwError(ErrorCode::RangeError, "Invalid typed array length: " + std::to_string(std::uint64_t(length)));
            count = length;
        }
        JSTypedArray* made = vm.newTypedArray(proto, kind, asObject(a0), std::uint32_t(offset), std::uint32_t(count));
        made->tracking = follows;
        return toJSValue(made);
    }
    Vec<Handle> items;
    if (JSTypedArray* src = asTyped(a0)) {
        if (outOfBounds(src))
            return typeError(vm, "the source typed array's buffer is detached or too short for it");
        if (isBigKind(src->kind) != isBigKind(kind))
            return typeError(vm, "Cannot mix BigInt and other types, use explicit conversions");
        JSTypedArray* t = makeTyped(vm, kind, proto, src->length);
        if (!t)
            return JSValue::exception();
        Handle keep = Handle::adopt(toJSValue(t));
        convertElements(src->kind, src->data, kind, t->data, src->length);
        return keep.take();
    }
    if (const JSValue made = typedOfNumbers(vm, kind, proto, a0); !made.isHole())
        return made;
    JSValue method = getProperty(vm, a0, vm.atoms.symIterator);
    if (method.isException())
        return method;
    Handle methodKeep = Handle::adopt(method);
    const bool iterable = isFunction(method);
    const bool absent = method.isNullish();
    if (!iterable && !absent)
        return typeError(vm, "the Symbol.iterator property of the source is not a function");
    if (iterable) {
        if (!forEachIterated(
                vm, a0,
                [&](JSValue v) {
                    items.push_back(Handle::retained(v));
                    return Step::Continue;
                },
                &method))
            return JSValue::exception();
    } else {
        JSValue len = getProperty(vm, a0, vm.atoms.length);
        if (len.isException())
            return len;
        double n = 0;
        const bool ok = toNumber(vm, len, &n);
        release(len);
        if (!ok)
            return JSValue::exception();
        n = n != n ? 0 : std::max(0.0, std::trunc(n));
        if (n > double(std::size_t(1) << 31))
            return vm.throwError(ErrorCode::RangeError, "Invalid typed array length");
        for (std::uint32_t i = 0; i < std::uint32_t(n); ++i) {
            JSValue v = getIndex(vm, a0, i);
            if (v.isException())
                return v;
            items.push_back(Handle::adopt(v));
        }
    }
    JSTypedArray* t = makeTyped(vm, kind, proto, std::uint32_t(items.size()));
    if (!t)
        return JSValue::exception();
    Handle keep = Handle::adopt(toJSValue(t));
    for (std::size_t i = 0; i < items.size(); ++i)
        if (!typedSet(vm, t, double(i), items[i].get()))
            return JSValue::exception();
    return keep.take();
}

NATIVE(typedGetter)
{
    UNUSED();
    JSTypedArray* t = asTyped(self);
    const int which = int(reinterpret_cast<std::intptr_t>(data));  // 0 length, 1 byteLength, 2 byteOffset, 3 buffer, 4 tag
    if (which == 4) {
        if (!t)
            return JSValue::undefined();
        return makeString(vm, std::string_view(kNames[std::size_t(t->kind)]));
    }
    if (!t)
        return typeError(vm, "not a typed array");
    switch (which) {
        case 0: return JSValue::boxNumber(double(t->length));
        case 1: return JSValue::boxNumber(double(t->length) * kElemSize[std::size_t(t->kind)]);
        case 2: return JSValue::boxNumber(outOfBounds(t) ? 0.0 : double(t->byteOffset));
        default: {
            JSObject* b = vm.bufferOfTyped(t);
            if (!b)
                return JSValue::undefined();
            retain(toJSValue(b));
            return toJSValue(b);
        }
    }
}

// ----------------------------------------------------------------- DataView ---


/// The view as the buffer is now: false when it no longer fits (or the buffer is gone).
bool viewBounds(const ViewState* v, std::size_t* length)
{
    const BufferState* b = bufferOf(v->buffer);
    if (!b || b->detached)
        return false;
    if (v->tracking) {
        if (v->offset > b->size)
            return false;
        *length = b->size - v->offset;
        return true;
    }
    if (std::size_t(v->offset) + v->length > b->size)
        return false;
    *length = v->length;
    return true;
}

ViewState* viewOf(JSValue v)
{
    if (isObject(v) && asObject(v)->cls() == ObjClass::DataView)
        if (Rare* r = asObject(v)->rare())
            return static_cast<ViewState*>(r->ext);
    return nullptr;
}

NATIVE(dataViewCtor)
{
    UNUSED();
    JSFunction* const callee = vm.nativeCallee;
    if (vm.newTarget.isUndefined())
        return typeError(vm, "Constructor DataView requires 'new'");
    const JSValue buf = arg(args, argc, 0);
    BufferState* b = bufferOf(buf);
    if (!b)
        return typeError(vm, "First argument to DataView constructor must be an ArrayBuffer");
    double offset, length = -1;
    if (!toIndex(vm, arg(args, argc, 1), "DataView offset", &offset))
        return JSValue::exception();
    if (b->detached)
        return typeError(vm, "the buffer has been detached");
    if (offset > double(b->size))
        return vm.throwError(ErrorCode::RangeError, "Start offset " + std::to_string(std::uint64_t(offset)) + " is outside the bounds of the buffer");
    bool follows = false;
    if (arg(args, argc, 2).isUndefined()) {
        if (b->resizable)
            follows = true;
        length = double(b->size) - offset;
    } else {
        // The conversion of the length can detach the buffer: the length is checked against the size read before it,
        // and a detached buffer is a TypeError after that.
        const double size = double(b->size);
        if (!toIndex(vm, args[2], "DataView length", &length))
            return JSValue::exception();
        if (offset + length > size)
            return vm.throwError(ErrorCode::RangeError, "Invalid DataView length " + std::to_string(std::uint64_t(length)));
        if (b->detached)
            return typeError(vm, "the buffer has been detached");
    }
    Handle late;
    if (!isObject(self)) {
        late = Handle::adopt(lateThis(vm, callee));
        if (late.get().isException())
            return JSValue::exception();
        self = late.get();
        // Reading the prototype can run script that detaches or resizes the buffer: it is looked at again.
        if (b->detached)
            return typeError(vm, "the buffer has been detached");
        if (offset > double(b->size))
            return vm.throwError(ErrorCode::RangeError, "Start offset " + std::to_string(std::uint64_t(offset)) + " is outside the bounds of the buffer");
        if (arg(args, argc, 2).isUndefined())
            length = double(b->size) - offset;
        else if (offset + length > double(b->size))
            return vm.throwError(ErrorCode::RangeError, "Invalid DataView length " + std::to_string(std::uint64_t(length)));
    }
    auto* state = new ViewState();
    retain(buf);
    state->buffer = buf;
    state->offset = std::uint32_t(offset);
    state->length = std::uint32_t(length);
    state->tracking = follows;
    JSObject* o = asObject(self);
    o->h.cls = std::uint8_t(ObjClass::DataView);
    delete o->rareOf(vm).ext;
    o->rareOf(vm).ext = state;
    retain(self);
    return self;
}

}  // namespace

/// A typed array of what the array `a0` holds, when that is numbers alone and nothing changed what iterates it: no code runs, the
/// numbers go straight in. Else a hole.
JSValue typedOfNumbers(VM& vm, ElemKind kind, JSObject* proto, JSValue a0)
{
    if (isBigKind(kind) || !hasElems(a0) || !arrayIterationIntact(vm, a0))
        return JSValue::hole();
    const auto* const from = static_cast<const JSArray*>(asObject(a0));
    if (!allNumbers(from))
        return JSValue::hole();
    JSTypedArray* const t = makeTyped(vm, kind, proto, from->length);
    if (!t)
        return JSValue::exception();
    storeNumbers(kind, t->data, from);
    return toJSValue(t);
}

NATIVE(dataViewGetter)
{
    UNUSED();
    ViewState* v = viewOf(self);
    if (!v)
        return typeError(vm, "not a DataView");
    const auto which = reinterpret_cast<std::intptr_t>(data);
    if (which == 0) {
        retain(v->buffer);
        return v->buffer;
    }
    // A view that is out of bounds, or whose buffer is detached, has the length 0 and the offset 0.
    std::size_t length = 0;
    if (!viewBounds(v, &length))
        return JSValue::int32(0);
    return JSValue::boxNumber(which == 1 ? double(length) : double(v->offset));
}

namespace {

/// Reverses `n` bytes in place: a DataView access in the other byte order.
void reverseBytes(std::uint8_t* bytes, std::size_t n) noexcept
{
    for (std::size_t lo = 0, hi = n; lo + 1 < hi; ++lo, --hi) {
        const std::uint8_t t = bytes[lo];
        bytes[lo] = bytes[hi - 1];
        bytes[hi - 1] = t;
    }
}

NATIVE(dataViewAccess)
{
    UNUSED();
    ViewState* v = viewOf(self);
    if (!v)
        return typeError(vm, "not a DataView");
    const auto bits = reinterpret_cast<std::intptr_t>(data);
    const ElemKind kind = ElemKind(bits & 255);
    const bool isSet = (bits >> 8) & 1;
    const std::uint32_t size = kElemSize[std::size_t(kind)];
    if (isSet) {
        if (const BufferState* viewed = bufferOf(v->buffer); viewed && viewed->immutable)
            return typeError(vm, "Cannot store through a DataView on an immutable ArrayBuffer");
    }
    double index;
    if (!toIndex(vm, arg(args, argc, 0), "DataView offset", &index))
        return JSValue::exception();
    JSValue value = JSValue::undefined();
    double number = 0;
    std::uint64_t big = 0;
    if (isSet) {
        if (isBigKind(kind)) {
            JSValue prim = toPrimitive(vm, arg(args, argc, 1), false);
            if (prim.isException())
                return prim;
            if (!isBigInt(prim)) {
                release(prim);
                return typeError(vm, "Cannot convert " + describe(vm, arg(args, argc, 1)) + " to a BigInt");
            }
            big = bigintLow64(prim);
            release(prim);
        } else if (!toNumber(vm, arg(args, argc, 1), &number)) {
            return JSValue::exception();
        }
    }
    const bool little = toBoolean(arg(args, argc, isSet ? 2 : 1));
    std::size_t viewLength = 0;
    if (!viewBounds(v, &viewLength))
        return typeError(vm, "the DataView is out of bounds");
    if (index + size > double(viewLength))
        return vm.throwError(ErrorCode::RangeError, "Offset is outside the bounds of the DataView");
    BufferState* b = bufferOf(v->buffer);
    std::uint8_t* p = b->data + v->offset + std::size_t(index);
    std::uint8_t tmp[8];
    if (isSet) {
        if (isBigKind(kind))
            std::memcpy(tmp, &big, 8);
        else
            storeNumber(kind, tmp, number);
        if (!little)
            reverseBytes(tmp, size);
        std::memcpy(p, tmp, size);
        return JSValue::undefined();
    }
    std::memcpy(tmp, p, size);
    if (!little)
        reverseBytes(tmp, size);
    if (isBigKind(kind)) {
        std::int64_t raw;
        std::memcpy(&raw, tmp, 8);
        return bigintFromInt64(vm, raw, kind == ElemKind::BigUint64);
    }
    value = loadNumber(kind, tmp);
    return value;
}


// ---- Uint8Array and text: base64 and hex

struct Base64Options
{
    bool url = false;
    int lastChunk = 0;  // 0 loose, 1 strict, 2 stop-before-partial
};

/// FromBase64: what it decodes, how far it read, and whether what it read was acceptable.
struct Decoded
{
    std::size_t size = 0;  ///< bytes decoded (written to `to` when it was given)
    std::size_t read = 0;
    bool bad = false;
};

/// The units of a string as they are kept: a call with the bytes of a string kept as bytes (no widening), else with its
/// UTF-16 units.
template <class F>
decltype(auto) withUnits(JSValue s, F&& f)
{
    const StringCell* cell = asString(s);
    if (const std::uint8_t* bytes = cell->latin1())
        return f(bytes, std::size_t(cell->length));
    const StringView text = cell->text();
    return f(text.data(), text.size());
}

/// What each ASCII character stands for in base64; 0xFF: nothing.
struct Base64Values
{
    std::uint8_t of[128];
};
constexpr Base64Values base64Values(bool url)
{
    Base64Values t{};
    for (int c = 0; c < 128; ++c)
        t.of[c] = std::uint8_t(c >= 'A' && c <= 'Z'   ? c - 'A'
                               : c >= 'a' && c <= 'z' ? c - 'a' + 26
                               : c >= '0' && c <= '9' ? c - '0' + 52
                               : c == (url ? '-' : '+') ? 62
                               : c == (url ? '_' : '/') ? 63
                                                        : 0xFF);
    return t;
}
constexpr Base64Values kBase64Values[2] = {base64Values(false), base64Values(true)};

/// The groups of four characters of the alphabet that `p` begins with, at most `groups`: how many there are, decoded into `to`
/// unless it is null.
template <class Ch>
std::size_t decodeGroups(const Ch* p, std::size_t groups, const std::uint8_t (&of)[128], std::uint8_t* to)
{
    std::size_t k = 0;
#if defined(__aarch64__)
    if constexpr (sizeof(Ch) == 1) {
        const uint8x16x4_t low = vld1q_u8_x4(of), high = vld1q_u8_x4(of + 64);
        const uint8x16_t flip = vdupq_n_u8(0x40);
        for (; k + 16 <= groups; k += 16) {
            const uint8x16x4_t c = vld4q_u8(reinterpret_cast<const std::uint8_t*>(p) + 4 * k);
            uint8x16x4_t v;
            uint8x16_t bad = vdupq_n_u8(0);
            for (int i = 0; i < 4; ++i) {
                v.val[i] = vqtbx4q_u8(vqtbl4q_u8(low, c.val[i]), high, veorq_u8(c.val[i], flip));
                bad = vorrq_u8(bad, vorrq_u8(v.val[i], c.val[i]));
            }
            if (vmaxvq_u8(bad) & 0x80)
                break;
            if (to) {
                // (`vst3q_u8` is a macro to Apple's clang: a braced list would be three arguments to it.)
                const uint8x16x3_t out = {{vorrq_u8(vshlq_n_u8(v.val[0], 2), vshrq_n_u8(v.val[1], 4)),
                                           vorrq_u8(vshlq_n_u8(v.val[1], 4), vshrq_n_u8(v.val[2], 2)),
                                           vorrq_u8(vshlq_n_u8(v.val[2], 6), v.val[3])}};
                vst3q_u8(to + 3 * k, out);
            }
        }
    }
#endif
    for (; k < groups; ++k) {
        const Ch* const c = p + 4 * k;
        if ((Char(c[0]) | Char(c[1]) | Char(c[2]) | Char(c[3])) & ~0x7F)
            break;
        const std::uint32_t a = of[Char(c[0])], b = of[Char(c[1])], d = of[Char(c[2])], e = of[Char(c[3])];
        if ((a | b | d | e) & 0x80)
            break;
        if (to) {
            const std::uint32_t bits = a << 18 | b << 12 | d << 6 | e;
            to[3 * k] = std::uint8_t(bits >> 16);
            to[3 * k + 1] = std::uint8_t(bits >> 8);
            to[3 * k + 2] = std::uint8_t(bits);
        }
    }
    return k;
}

/// Decode base64 into `to`, or with `to` null only count the bytes it decodes to (the first of two passes, so that the
/// result is made at its size and written in place).
template <class Ch>
Decoded decodeBase64(const Ch* sp, std::size_t sn, const Base64Options& options, std::size_t maxLength, std::uint8_t* to)
{
    Decoded out;
    if (maxLength == 0)
        return out;
    struct Units
    {
        const Ch* p;
        std::size_t n;
        std::size_t size() const noexcept { return n; }
        Char operator[](std::size_t i) const noexcept { return Char(p[i]); }
    } s{sp, sn};
    const auto isWhite = [](Char c) { return c == 9 || c == 10 || c == 12 || c == 13 || c == 32; };
    const auto value = [&](Char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == (options.url ? '-' : '+'))
            return 62;
        if (c == (options.url ? '_' : '/'))
            return 63;
        return -1;
    };
    std::size_t i = 0;
    int chunk[4];
    int have = 0;
    const auto flush = [&](int count) {
        std::uint32_t bits = 0;
        for (int k = 0; k < 4; ++k)
            bits = (bits << 6) | std::uint32_t(k < count ? chunk[k] : 0);
        if (to) {
            to[out.size] = std::uint8_t(bits >> 16);
            if (count > 2)
                to[out.size + 1] = std::uint8_t(bits >> 8);
            if (count > 3)
                to[out.size + 2] = std::uint8_t(bits);
        }
        out.size += std::size_t(count - 1);
    };
    for (;;) {
        if (have == 0) {
            const std::size_t room = std::min((s.size() - i) / 4, (maxLength - out.size) / 3);
            if (const std::size_t groups = decodeGroups(sp + i, room, kBase64Values[options.url].of, to ? to + out.size : nullptr)) {
                out.size += 3 * groups;
                out.read = i += 4 * groups;
                if (out.size == maxLength)
                    return out;
            }
        }
        while (i < s.size() && isWhite(s[i]))
            ++i;
        if (i >= s.size()) {
            if (have > 0) {
                if (options.lastChunk == 2)
                    return out;
                if (options.lastChunk == 1 || have == 1) {
                    out.bad = true;
                    return out;
                }
                flush(have);
            }
            out.read = s.size();
            return out;
        }
        const Char c = s[i++];
        if (c == '=') {
            if (have < 2) {
                out.bad = true;
                return out;
            }
            while (i < s.size() && isWhite(s[i]))
                ++i;
            if (have == 2) {
                if (i >= s.size()) {
                    if (options.lastChunk == 2) {
                        out.read = out.read;
                        return out;
                    }
                    out.bad = true;
                    return out;
                }
                if (s[i] != '=') {
                    out.bad = true;
                    return out;
                }
                ++i;
                while (i < s.size() && isWhite(s[i]))
                    ++i;
            }
            if (i < s.size()) {
                out.bad = true;
                return out;
            }
            if (options.lastChunk == 1) {
                const std::uint32_t extra = have == 2 ? std::uint32_t(chunk[1]) & 15 : std::uint32_t(chunk[2]) & 3;
                if (extra) {
                    out.bad = true;
                    return out;
                }
            }
            flush(have);
            out.read = s.size();
            return out;
        }
        const int v = value(c);
        if (v < 0) {
            out.bad = true;
            return out;
        }
        // A chunk that would decode to more bytes than there is room for is left unread.
        const std::size_t remaining = maxLength - out.size;
        if ((remaining == 1 && have == 2) || (remaining == 2 && have == 3))
            return out;
        chunk[have++] = v;
        if (have == 4) {
            if (remaining < 3)
                return out;
            flush(4);
            have = 0;
            out.read = i;
            if (out.size == maxLength)
                return out;
        }
    }
}

int hexDigit(Char c) noexcept
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}


JSTypedArray* thisBytes(VM& vm, JSValue self)
{
    JSTypedArray* t = asTyped(self);
    if (!t || t->kind != ElemKind::Uint8) {
        typeError(vm, "not a Uint8Array");
        return nullptr;
    }
    return t;
}

/// The options of toBase64 and fromBase64; false with an exception pending.
bool base64Options(VM& vm, JSValue options, bool reading, Base64Options* out, bool* omitPadding)
{
    *omitPadding = false;
    if (options.isUndefined())
        return true;
    if (!isObject(options)) {
        typeError(vm, "the options are not an object");
        return false;
    }
    auto field = [&](const char* name, JSValue* v) {
        Key key = vm.internKey(std::string_view(name));
        *v = getProperty(vm, options, key);
        detail::decRef(key);
        return !v->isException();
    };
    JSValue alphabet;
    if (!field("alphabet", &alphabet))
        return false;
    Handle keepAlphabet = Handle::adopt(alphabet);
    if (!alphabet.isUndefined()) {
        if (!isString(alphabet)) {
            typeError(vm, "alphabet is not a string");
            return false;
        }
        const StringView a = asString(alphabet)->text();
        if (a == StringView(u"base64url")) {
            out->url = true;
        } else if (a != StringView(u"base64")) {
            typeError(vm, "alphabet is not one of the two there are");
            return false;
        }
    }
    if (reading) {
        JSValue last;
        if (!field("lastChunkHandling", &last))
            return false;
        Handle keepLast = Handle::adopt(last);
        if (!last.isUndefined()) {
            if (!isString(last)) {
                typeError(vm, "lastChunkHandling is not a string");
                return false;
            }
            const StringView l = asString(last)->text();
            if (l == StringView(u"strict"))
                out->lastChunk = 1;
            else if (l == StringView(u"stop-before-partial"))
                out->lastChunk = 2;
            else if (l != StringView(u"loose")) {
                typeError(vm, "lastChunkHandling is not one of the three there are");
                return false;
            }
        }
    } else {
        JSValue omit;
        if (!field("omitPadding", &omit))
            return false;
        *omitPadding = toBoolean(omit);
        release(omit);
    }
    return true;
}

/// A string of `length` ASCII characters that `fill` writes (given a pointer to bytes or to units): kept as bytes from
/// `kLatin1Length` on, written in place in any case (a short one on the stack, then looked up as short strings are).
template <class Fill>
JSValue asciiString(VM& vm, std::size_t length, Fill fill)
{
    if (length > 0x7FFFFFFFu)  // (the text of bytes may have as many units as a cell takes: `newStringLatin1`)
        return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    if (length >= ContextImpl::kLatin1Length) {
        StringCell* cell = vm.ctx.newStringLatin1(length);
        fill(const_cast<std::uint8_t*>(cell->latin1()));
        return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
    }
    if (length <= ContextImpl::kInternedLength) {
        char16_t local[ContextImpl::kInternedLength];
        fill(local);
        return makeString(vm, StringView(local, length));
    }
    StringCell* cell = vm.ctx.newStringUnset(length);
    fill(cell->mutableChars());
    return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
}

NATIVE(bytesToBase64)
{
    UNUSED();
    JSTypedArray* t = thisBytes(vm, self);
    if (!t)
        return JSValue::exception();
    Base64Options options;
    bool omit;
    if (!base64Options(vm, arg(args, argc, 0), false, &options, &omit))
        return JSValue::exception();
    if (outOfBounds(t))  // reading the options may have detached the buffer
        return typeError(vm, "The Uint8Array is detached or out of bounds");
    const char* table = options.url ? base::kBase64UrlAlphabet : base::kBase64Alphabet;
    const std::size_t n = t->length;
    const std::size_t rest = n % 3;
    const std::size_t length = n / 3 * 4 + (rest == 0 ? 0 : omit ? rest + 1 : 4);
    const std::uint8_t* b = t->data;
    return asciiString(vm, length, [&](auto* out) {
        std::size_t i = 0;
        for (; i + 3 <= n; i += 3) {
            const std::uint32_t bits = (std::uint32_t(b[i]) << 16) | (std::uint32_t(b[i + 1]) << 8) | b[i + 2];
            out[0] = table[bits >> 18];
            out[1] = table[(bits >> 12) & 63];
            out[2] = table[(bits >> 6) & 63];
            out[3] = table[bits & 63];
            out += 4;
        }
        if (rest) {
            const std::uint32_t bits = (std::uint32_t(b[i]) << 16) | (rest == 2 ? std::uint32_t(b[i + 1]) << 8 : 0);
            *out++ = table[bits >> 18];
            *out++ = table[(bits >> 12) & 63];
            if (rest == 2)
                *out++ = table[(bits >> 6) & 63];
            if (!omit)
                for (std::size_t k = rest; k < 3; ++k)
                    *out++ = '=';
        }
    });
}

NATIVE(bytesToHex)
{
    UNUSED();
    JSTypedArray* t = thisBytes(vm, self);
    if (!t)
        return JSValue::exception();
    if (outOfBounds(t))
        return typeError(vm, "The Uint8Array is detached or out of bounds");
    const std::uint8_t* b = t->data;
    const std::size_t n = t->length;
    return asciiString(vm, n * 2, [&](auto* out) {
        // (Reckoned, not looked up: so many at a time.)
        const auto digit = [](std::uint8_t v) { return std::uint8_t(v + (v > 9 ? 'a' - 10 : '0')); };
        for (std::size_t i = 0; i < n; ++i) {
            out[2 * i] = digit(b[i] >> 4);
            out[2 * i + 1] = digit(b[i] & 15);
        }
    });
}

JSValue readWritten(VM& vm, std::size_t read, std::size_t written)
{
    JSObject* result = vm.newObject(vm.protos.object);
    value(vm, result, "read", JSValue::boxNumber(double(read)), attr::kDefault);
    value(vm, result, "written", JSValue::boxNumber(double(written)), attr::kDefault);
    return toJSValue(result);
}

/// fromBase64 (data 0), setFromBase64 (1).
NATIVE(bytesFromBase64)
{
    UNUSED();
    const bool into = data != nullptr;
    JSTypedArray* t = nullptr;
    if (into) {
        t = thisBytes(vm, self);
        if (!t)
            return JSValue::exception();
        if (immutableView(t))
            return typeError(vm, "The Uint8Array is on an immutable ArrayBuffer");
    }
    if (!isString(arg(args, argc, 0)))
        return typeError(vm, into ? "setFromBase64 takes a string" : "fromBase64 takes a string");
    Base64Options options;
    bool omit;
    if (!base64Options(vm, arg(args, argc, 1), true, &options, &omit))
        return JSValue::exception();
    if (into && outOfBounds(t))
        return typeError(vm, "The Uint8Array is detached or out of bounds");
    const auto decode = [&](std::size_t maxLength, std::uint8_t* to) {
        return withUnits(args[0], [&](const auto* p, std::size_t n) { return decodeBase64(p, n, options, maxLength, to); });
    };
    if (into) {
        // Straight into the array: what decodes before a bad character is written, as the method says.
        const Decoded decoded = decode(t->length, t->data);
        if (decoded.bad)
            return vm.throwError(ErrorCode::SyntaxError, "not valid base64");
        return readWritten(vm, decoded.read, decoded.size);
    }
    // Decoded into an array of the size it has with no white space in the text; else counted, and decoded into one of that size.
    const std::size_t most = withUnits(args[0], [](const auto* p, std::size_t n) {
        while (n && p[n - 1] == '=')
            --n;
        return n / 4 * 3 + n % 4 * 3 / 4;
    });
    if (most <= 0xFFFFFFFFu) {
        JSTypedArray* out = makeTyped(vm, ElemKind::Uint8, nullptr, std::uint32_t(most));
        if (!out)
            return JSValue::exception();
        const Decoded decoded = decode(std::size_t(-1), out->data);
        if (decoded.bad)
            return vm.throwError(ErrorCode::SyntaxError, "not valid base64");
        if (decoded.size == most)
            return toJSValue(out);
    }
    const Decoded counted = decode(std::size_t(-1), nullptr);
    if (counted.bad)
        return vm.throwError(ErrorCode::SyntaxError, "not valid base64");
    JSTypedArray* out = makeTyped(vm, ElemKind::Uint8, nullptr, std::uint32_t(counted.size));
    if (!out)
        return JSValue::exception();
    if (counted.size)
        (void)decode(std::size_t(-1), out->data);
    return toJSValue(out);
}

/// fromHex (data 0), setFromHex (1).
NATIVE(bytesFromHex)
{
    UNUSED();
    const bool into = data != nullptr;
    JSTypedArray* t = nullptr;
    if (into) {
        t = thisBytes(vm, self);
        if (!t)
            return JSValue::exception();
        if (immutableView(t))
            return typeError(vm, "The Uint8Array is on an immutable ArrayBuffer");
    }
    if (!isString(arg(args, argc, 0)))
        return typeError(vm, into ? "setFromHex takes a string" : "fromHex takes a string");
    if (into && outOfBounds(t))
        return typeError(vm, "The Uint8Array is detached or out of bounds");
    const std::size_t size = asString(args[0])->length;
    if (size % 2)
        return vm.throwError(ErrorCode::SyntaxError, "an odd number of hex digits");
    const std::size_t room = into ? t->length : size / 2;
    JSTypedArray* out = into ? t : makeTyped(vm, ElemKind::Uint8, nullptr, std::uint32_t(room));
    if (!out)
        return JSValue::exception();
    Handle keep = into ? Handle() : Handle::adopt(toJSValue(out));
    std::size_t written = 0, read = 0;
    const bool ok = withUnits(args[0], [&](const auto* s, std::size_t n) {
        while (read + 1 < n && written < room) {
            const int a = hexDigit(Char(s[read])), b = hexDigit(Char(s[read + 1]));
            if (a < 0 || b < 0)
                return false;
            out->data[written++] = std::uint8_t(a * 16 + b);
            read += 2;
        }
        return true;
    });
    if (!ok)
        return vm.throwError(ErrorCode::SyntaxError, "not a hex digit");
    if (into)
        return readWritten(vm, read, written);
    return keep.take();
}

}  // namespace

JSTypedArray* typedArrayOf(JSValue v) { return asTyped(v); }

bool typedArrayOutOfBounds(const JSTypedArray* t) { return outOfBounds(t); }

JSTypedArray* newTypedArrayOf(VM& vm, ElemKind kind, std::uint32_t length) { return makeTyped(vm, kind, nullptr, length); }

void installTypedArrays(VM& vm)
{
    JSObject* objectProto = vm.protos.object;

    // ArrayBuffer.
    JSObject* abProto = vm.newObject(objectProto);
    vm.setIntrinsic(&vm.protos.arrayBuffer, abProto);
    release(toJSValue(abProto));
    JSFunction* abCtor = constructor(vm, "ArrayBuffer", arrayBufferCtor, 1, abProto);
    abCtor->flags |= JSFunction::kLateThis;
    vm.typedCtors[kBufferSlot] = toJSValue(abCtor);
    retain(vm.typedCtors[kBufferSlot]);
    method(vm, abCtor, "isView", arrayBufferIsView, 1);
    auto getter = [&](JSObject* target, const char* name, FastNative fn, void* data) {
        Key key = vm.internKey(std::string_view(name));
        Key fnName = vm.internKey(std::string_view(std::string("get ") + name));
        JSFunction* g = vm.newNativeFunction(vm.protos.function, fn, data, fnName, 0);
        Handle keep = Handle::adopt(toJSValue(g));
        defineAccessor(vm, target, key, toJSValue(g), JSValue::undefined(), attr::kConfigurable);
        detail::decRef(key);
        detail::decRef(fnName);
    };
    {
        JSObject* sabProto = vm.newObject(objectProto);
        vm.setIntrinsic(&vm.protos.sharedArrayBuffer, sabProto);
        release(toJSValue(sabProto));
        JSFunction* sabCtor = constructor(vm, "SharedArrayBuffer", arrayBufferCtor, 1, sabProto);
        sabCtor->flags |= JSFunction::kLateThis;
        sabCtor->rareOf(vm).nativeData = reinterpret_cast<void*>(1);
        vm.typedCtors[kSharedBufferSlot] = toJSValue(sabCtor);
        retain(vm.typedCtors[kSharedBufferSlot]);
        getter(sabProto, "byteLength", arrayBufferGetter, reinterpret_cast<void*>(16));
        getter(sabProto, "growable", arrayBufferGetter, reinterpret_cast<void*>(17));
        getter(sabProto, "maxByteLength", arrayBufferGetter, reinterpret_cast<void*>(18));
        method(vm, sabProto, "grow", arrayBufferResize, 1, reinterpret_cast<void*>(1));
        method(vm, sabProto, "slice", arrayBufferSlice, 2, reinterpret_cast<void*>(1));
        sabProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("SharedArrayBuffer")), attr::kConfigurable);
    }
    getter(abProto, "byteLength", arrayBufferGetter, reinterpret_cast<void*>(0));
    getter(abProto, "resizable", arrayBufferGetter, reinterpret_cast<void*>(1));
    getter(abProto, "maxByteLength", arrayBufferGetter, reinterpret_cast<void*>(2));
    getter(abProto, "detached", arrayBufferGetter, reinterpret_cast<void*>(3));
    method(vm, abProto, "resize", arrayBufferResize, 1);
    method(vm, abProto, "transfer", arrayBufferTransfer, 0, reinterpret_cast<void*>(0));
    method(vm, abProto, "transferToFixedLength", arrayBufferTransfer, 0, reinterpret_cast<void*>(1));
    getter(abProto, "immutable", arrayBufferGetter, reinterpret_cast<void*>(4));
    method(vm, abProto, "transferToImmutable", arrayBufferTransfer, 0, reinterpret_cast<void*>(2));
    method(vm, abProto, "sliceToImmutable", arrayBufferSliceToImmutable, 2);
    method(vm, abProto, "slice", arrayBufferSlice, 2);
    abProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("ArrayBuffer")), attr::kConfigurable);

    // %TypedArray%.
    JSObject* taProto = vm.newObject(objectProto);
    JSFunction* taCtor = constructor(vm, "TypedArray", [](VM& vm2, JSValue, const JSValue*, std::uint32_t, void*) -> JSValue {
        return typeError(vm2, "Abstract class TypedArray not directly constructable");
    }, 0, taProto);
    {
        // Not a global.
        Key key = vm.internKey(std::string_view("TypedArray"));
        vm.global->deleteOwn(vm, key);
        detail::decRef(key);
    }
    getter(taProto, "length", typedGetter, reinterpret_cast<void*>(0));
    vm.protos.typedArray = taProto;  // (held by every kind's prototype)
    getter(taProto, "byteLength", typedGetter, reinterpret_cast<void*>(1));
    getter(taProto, "byteOffset", typedGetter, reinterpret_cast<void*>(2));
    getter(taProto, "buffer", typedGetter, reinterpret_cast<void*>(3));
    {
        Key fnName = vm.internKey(std::string_view("get [Symbol.toStringTag]"));
        JSFunction* g = vm.newNativeFunction(vm.protos.function, typedGetter, reinterpret_cast<void*>(4), fnName, 0);
        Handle keep = Handle::adopt(toJSValue(g));
        defineAccessor(vm, taProto, vm.atoms.symToStringTag, toJSValue(g), JSValue::undefined(), attr::kConfigurable);
        detail::decRef(fnName);
    }
    installTypedArrayMethods(vm, taProto, taCtor);
    for (int k = 0; k < int(ElemKind::Count); ++k) {
        JSObject* proto = vm.newObject(taProto);
        vm.protos.typedArrays[k] = proto;  // keeps the creation count
        retain(toJSValue(proto));
        JSFunction* ctor = constructor(vm, kNames[k], typedCtor, 3, proto);
        ctor->rareOf(vm).nativeData = reinterpret_cast<void*>(std::intptr_t(k + 1));
        ctor->flags |= JSFunction::kTypedCtor | JSFunction::kLateThis;
        ctor->setProto(vm, taCtor);
        vm.typedCtors[k] = toJSValue(ctor);
        retain(vm.typedCtors[k]);
        value(vm, ctor, "BYTES_PER_ELEMENT", JSValue::int32(std::int32_t(kElemSize[k])), 0);
        value(vm, proto, "BYTES_PER_ELEMENT", JSValue::int32(std::int32_t(kElemSize[k])), 0);
        release(toJSValue(proto));
    }
    release(toJSValue(taProto));

    // Uint8Array text.
    {
        JSObject* u8 = vm.protos.typedArrays[std::size_t(ElemKind::Uint8)];
        method(vm, u8, "toBase64", bytesToBase64, 0);
        method(vm, u8, "toHex", bytesToHex, 0);
        method(vm, u8, "setFromBase64", bytesFromBase64, 1, reinterpret_cast<void*>(1));
        method(vm, u8, "setFromHex", bytesFromHex, 1, reinterpret_cast<void*>(1));
        Key ck = vm.internKey(std::string_view("constructor"));
        JSValue* ctorSlot = u8->findOwn(vm, ck);
        detail::decRef(ck);
        if (ctorSlot && isObject(*ctorSlot)) {
            JSObject* u8ctor = asObject(*ctorSlot);
            method(vm, u8ctor, "fromBase64", bytesFromBase64, 1);
            method(vm, u8ctor, "fromHex", bytesFromHex, 1);
        }
    }

    // DataView.
    JSObject* dvProto = vm.newObject(objectProto);
    JSFunction* dvCtor = constructor(vm, "DataView", dataViewCtor, 1, dvProto);
    dvCtor->flags |= JSFunction::kLateThis;
    (void)dvCtor;
    getter(dvProto, "buffer", dataViewGetter, reinterpret_cast<void*>(0));
    getter(dvProto, "byteLength", dataViewGetter, reinterpret_cast<void*>(1));
    getter(dvProto, "byteOffset", dataViewGetter, reinterpret_cast<void*>(2));
    static const char* const viewNames[] = {"Int8", "Uint8", nullptr, "Int16", "Uint16", "Int32", "Uint32", "Float32", "Float64", "BigInt64", "BigUint64", "Float16"};
    for (int k = 0; k < int(ElemKind::Count); ++k) {
        if (!viewNames[k])
            continue;
        method(vm, dvProto, (std::string("get") + viewNames[k]).c_str(), dataViewAccess, 1, reinterpret_cast<void*>(std::intptr_t(k)));
        method(vm, dvProto, (std::string("set") + viewNames[k]).c_str(), dataViewAccess, 2, reinterpret_cast<void*>(std::intptr_t(k | 256)));
    }
    dvProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("DataView")), attr::kConfigurable);
    release(toJSValue(dvProto));
}

}  // namespace bi

JSValue newTypedQuick(VM& vm, JSObject* proto, JSFunction* f, const JSValue* args, std::uint32_t argc)
{
    const ElemKind kind = ElemKind(reinterpret_cast<std::intptr_t>(f->rare()->nativeData) - 1);
    JSTypedArray* made = nullptr;
    if (argc == 3) {
        made = bi::viewOfInts(vm, proto, kind, args[0], args[1], args[2]);
    } else if (argc == 1 && args[0].isInt32() && std::uint32_t(args[0].asInt32()) <= (1u << 24)) {
        made = vm.newTypedArray(proto, kind, std::uint32_t(args[0].asInt32()));
        if (!made)
            return JSValue::exception();
    } else if (argc == 1) {
        const BufferState* const b = bi::bufferOf(args[0]);
        if (!b)
            return bi::typedOfNumbers(vm, kind, proto, args[0]);
        const std::uint32_t size = kElemSize[std::size_t(kind)];
        if (!b->detached && !b->resizable && !(b->size & (size - 1)) && b->size <= UINT32_MAX)
            made = vm.newTypedArray(proto, kind, asObject(args[0]), 0, std::uint32_t(b->size / size));
    }
    return made ? toJSValue(made) : JSValue::hole();
}

FastNative dataViewAccessNative() noexcept
{
    return bi::dataViewAccess;
}

FastNative dataViewGetterNative() noexcept
{
    return bi::dataViewGetter;
}

FastNative typedGetterNative() noexcept
{
    return bi::typedGetter;
}

FastNative arrayBufferGetterNative() noexcept
{
    return bi::arrayBufferGetter;
}

bool VM::typedLengthSlow(JSObject* proto)
{
    JSObject* const base = protos.typedArray;
    if (!base)
        return false;
    JSObject* p = proto;
    for (; p && p != base; p = p->proto(*this)) {
        // An object of its own kind of `length` (a Proxy, an array, a string) has it some other way.
        const ObjClass c = p->cls();
        if (c == ObjClass::Proxy || c == ObjClass::String || hasElems(p) || c == ObjClass::SlowArguments || p->findOwn(*this, atoms.length))
            return false;
    }
    if (!p)
        return false;
    std::uint8_t attrs = 0;
    const JSValue* slot = base->findOwn(*this, atoms.length, &attrs);
    if (!slot || !(attrs & attr::kAccessor) || !slot->isCell() || isObject(*slot) || !isVmCell(slot->asCell()) ||
        kindOf(slot->asCell()) != Kind::GetterSetter)
        return false;
    const JSValue g = reinterpret_cast<const GetterSetter*>(slot->asCell())->getter;
    if (!isFunction(g))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(g));
    if (!(f->flags & JSFunction::kNative) || !f->rare() || f->rare()->native != bi::typedGetter || f->rare()->nativeData)
        return false;
    if (watchMethod(proto, base)) {
        // Neither entry is ever null while the epoch is current (compiled code compares a prototype that may be null).
        if (typedLengthEpoch != globalEpoch) {
            typedLengthProto[0] = typedLengthProto[1] = proto;
            typedLengthEpoch = globalEpoch;
        } else {
            typedLengthProto[1] = typedLengthProto[0];  // (the one found before stays as the second)
            typedLengthProto[0] = proto;
        }
    }
    return true;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
