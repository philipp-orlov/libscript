// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// %TypedArray%.prototype and %TypedArray%.from and .of, as the language has them: a typed array over a resizable buffer may
// shrink or grow while a callback runs, so each element is read as it is then (undefined past the end).
#include <cstring>
#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>

#include "script/internal/vm/typed.hpp"
#include "builtins_util.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

/// ValidateTypedArray: a typed array that is not out of bounds; `write`: and not on an immutable buffer.
JSTypedArray* validate(VM& vm, JSValue v, bool write = false)
{
    JSTypedArray* t = typedArrayOf(v);
    if (!t) {
        typeError(vm, "this is not a typed array");
        return nullptr;
    }
    if (write && immutableView(t)) {
        typeError(vm, "the typed array is on an immutable ArrayBuffer");
        return nullptr;
    }
    if (typedArrayOutOfBounds(t)) {
        typeError(vm, "the typed array's buffer is detached or too short for it");
        return nullptr;
    }
    return t;
}

bool integerOf(VM& vm, JSValue v, double* out)
{
    double d = 0;
    if (!toNumber(vm, v, &d))
        return false;
    *out = d != d ? 0 : std::trunc(d) + 0.0;  // (-0 is 0)
    return true;
}

/// A relative index clamped into [0, len]; `undefined` gives `fallback`.
bool relativeTo(VM& vm, JSValue v, double len, double fallback, double* out)
{
    if (v.isUndefined()) {
        *out = fallback;
        return true;
    }
    double d = 0;
    if (!integerOf(vm, v, &d))
        return false;
    *out = d < 0 ? std::max(len + d, 0.0) : std::min(d, len);
    return true;
}

/// A relative index that is an int32 or missing, brought into [0, len]: false for any other value, which the caller
/// reads the long way (it may run script).
inline bool relativeInt(const JSValue* args, std::uint32_t argc, std::uint32_t at, std::int64_t len, std::int64_t missing, std::int64_t* out)
{
    if (at >= argc || args[at].isUndefined()) {
        *out = missing;
        return true;
    }
    if (!args[at].isInt32())
        return false;
    const std::int64_t v = args[at].asInt32();
    *out = v < 0 ? std::max<std::int64_t>(len + v, 0) : std::min<std::int64_t>(v, len);
    return true;
}

/// `O[i]` as it is now: undefined when the array no longer reaches there. Owned.
JSValue elementAt(VM& vm, JSTypedArray* t, double i)
{
    if (i >= 0 && i < double(t->length) && !typedArrayOutOfBounds(t))
        return typedGet(vm, t, std::uint32_t(i));
    return JSValue::undefined();
}

/// Whether `t` has no property of its own and the prototype of its kind, whose `constructor` is the kind's constructor,
/// with the species as made: what it makes is a typed array of its kind.
bool typedSpeciesPristine(VM& vm, const JSTypedArray* t)
{
    const std::size_t k = std::size_t(t->kind);
    JSObject* proto = vm.protos.typedArrays[k];
    if (!proto || t->h.shape != vm.rootShapeFor(proto, 0)->id)
        return false;
    if (vm.typedSpeciesEpoch[k] == vm.globalEpoch)
        return true;
    std::uint8_t attrs = 0;
    const JSValue* slot = proto->findOwn(vm, vm.atoms.constructor, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.typedCtors[k].bits)
        return false;
    JSObject* ctor = asObject(vm.typedCtors[k]);
    JSObject* parent = ctor->proto(vm);
    if (ctor->findOwn(vm, vm.atoms.symSpecies, &attrs) || !parent)
        return false;
    slot = parent->findOwn(vm, vm.atoms.symSpecies, &attrs);
    if (!slot || slot->bits != vm.typedSpecies.bits)
        return false;
    if (vm.watchMethod(proto, proto) && vm.watchMethod(ctor, parent))
        vm.typedSpeciesEpoch[k] = vm.globalEpoch;
    return true;
}

/// The prototype of what the species of `t` makes, when that is a typed array of `t`'s kind made with no script run: the
/// kind's own prototype for an array as its kind makes it, the class's for one of a class that has no constructor of its
/// own right over the kind's (a Buffer). Null when it has to be found the long way. Reads data properties only, so the
/// long way that follows a null sees everything as it was.
///
/// `stable` says the answer holds for every array of `t`'s shape until `globalEpoch` moves: each object it was read
/// from is watched (`VM::watchMethod`), and none of it was read from `t` itself.
JSObject* typedSpeciesProto(VM& vm, const JSTypedArray* t, bool* stable)
{
    const std::size_t k = std::size_t(t->kind);
    *stable = false;
    if (typedSpeciesPristine(vm, t)) {
        *stable = vm.typedSpeciesEpoch[k] == vm.globalEpoch;
        return vm.protos.typedArrays[k];
    }
    std::uint8_t attrs = 0;
    const JSValue* slot = nullptr;
    JSObject* holder = nullptr;
    for (JSObject* p = const_cast<JSTypedArray*>(t); p && !slot; p = p->proto(vm)) {
        if (proxyOf(p))
            return nullptr;
        slot = p->findOwn(vm, vm.atoms.constructor, &attrs);
        holder = p;
    }
    if (!slot || (attrs & attr::kAccessor) || !isFunction(*slot))
        return nullptr;
    JSObject* const ctorHolder = holder;
    JSObject* const ctor = asObject(*slot);
    slot = nullptr;
    for (JSObject* p = ctor; p && !slot; p = p->proto(vm)) {
        if (proxyOf(p))
            return nullptr;
        slot = p->findOwn(vm, vm.atoms.symSpecies, &attrs);
        holder = p;
    }
    if (!slot)
        return nullptr;
    JSObject* species = nullptr;
    if (slot->bits == vm.typedSpecies.bits)
        species = ctor;  // the getter the language gives: the constructor itself
    else if (!(attrs & attr::kAccessor) && isFunction(*slot))
        species = asObject(*slot);
    else
        return nullptr;
    JSObject* made = nullptr;
    bool direct = true;  // nothing between the species and the kind's constructor
    if (toJSValue(species).bits == vm.typedCtors[k].bits) {
        made = vm.protos.typedArrays[k];
    } else {
        auto* f = static_cast<JSFunction*>(species);
        if ((f->flags & JSFunction::kNative) || (f->code->flags & CodeBlock::kLazy) || !(f->code->flags & CodeBlock::kImplicit) ||
            !vm.prototypeAt2(f) || !isObject(*f->slotAt(2)))
            return nullptr;
        JSFunction* under = builtinUnderImplicit(vm, f);
        if (!under || toJSValue(under).bits != vm.typedCtors[k].bits)
            return nullptr;
        made = asObject(*f->slotAt(2));
        direct = f->proto(vm) == under;
    }
    // Watched: the prototypes up to the one with `constructor`, the constructor up to where its species is, and the
    // species itself (what it inherits from decides which constructor runs). A class between the species and the
    // kind's constructor could change with nothing here noticing, so that answer is for this call only.
    JSObject* const first = t->proto(vm);
    if (direct && ctorHolder != t && first && vm.watchMethod(first, ctorHolder) && vm.watchMethod(ctor, holder) &&
        vm.watchMethod(species, species))
        *stable = true;
    return made;
}

/// The shape of what the species of `t` makes, when that is found with no script run (`typedSpeciesProto`): the id of
/// the root shape of the prototype in `proto`. 0 when it has to be found the long way. What was found for a shape is
/// kept while it holds (`VM::speciesHits`), so the usual call reads neither `constructor` nor the species.
std::uint32_t typedSpeciesShape(VM& vm, const JSTypedArray* t, JSObject** proto)
{
    VM::SpeciesHit& hit = vm.speciesHits[(t->h.shape * 0x9E3779B1u) >> 29];
    static_assert(VM::kSpeciesHits == 8, "the index is the top three bits");
    if (hit.shape == t->h.shape && hit.epoch == vm.globalEpoch && hit.kind == std::uint8_t(t->kind)) {
        // (`made` is still the root shape of `proto`: the prototype is alive, held from the shape of `t` on as the
        // comment at `VM::SpeciesHit` has it, and a prototype keeps the root shape it gave its first object.)
        *proto = hit.proto;
        return hit.made;
    }
    bool stable = false;
    JSObject* const made = typedSpeciesProto(vm, t, &stable);
    if (!made)
        return 0;
    *proto = made;
    const std::uint32_t shape = vm.rootShapeFor(made, 0)->id;
    // (Not for a shape that is one object's own list of properties: it keeps its id when the object gets another
    // prototype, so the id does not say what the object inherits from.)
    if (stable && !t->shapeOf(vm)->isDictionary())
        hit = VM::SpeciesHit{t->h.shape, vm.globalEpoch, shape, std::uint8_t(t->kind), made};
    return shape;
}

/// `O.constructor[Symbol.species]` of a typed array, or its own kind's constructor, called with `args`, and checked to be a
/// typed array of a suitable length and content type.
JSValue speciesCreate(VM& vm, JSValue exemplar, const JSValue* args, std::uint32_t argc, bool write = true)
{
    JSTypedArray* ex = typedArrayOf(exemplar);
    if (argc == 1 && args[0].isNumber() && typedSpeciesPristine(vm, ex)) {
        JSTypedArray* t = newTypedArrayOf(vm, ex->kind, std::uint32_t(args[0].asNumber()));
        return t ? toJSValue(t) : JSValue::exception();
    }
    Handle ctor = Handle::adopt(speciesConstructor(vm, exemplar, vm.typedCtors[std::size_t(ex->kind)]));
    if (ctor.get().isException())
        return ctor.get();
    JSValue made;
    JSFunction* under = nullptr;
    if (isFunction(ctor.get())) {
        // A class with no constructor of its own right over a typed array's (a Buffer's): the typed array, with the
        // class's prototype, without the constructors that only pass their arguments on.
        auto* f = static_cast<JSFunction*>(asObject(ctor.get()));
        if (!(f->flags & JSFunction::kNative) && !(f->code->flags & CodeBlock::kLazy) && (f->code->flags & CodeBlock::kImplicit) &&
            vm.prototypeAt2(f) && isObject(*f->slotAt(2)))
            under = builtinUnderImplicit(vm, f);
        if (under && !(under->flags & JSFunction::kTypedCtor))
            under = nullptr;
    }
    if (under) {
        Rare* r = under->rare();
        const JSValue saved = vm.newTarget;
        JSFunction* const callee = vm.nativeCallee;
        vm.newTarget = ctor.get();
        vm.nativeCallee = under;
        made = r->native(vm, JSValue::undefined(), args, argc, r->nativeData);
        vm.newTarget = saved;
        vm.nativeCallee = callee;
    } else {
        made = vm.construct(ctor.get(), args, argc);
    }
    if (made.isException())
        return made;
    Handle keep = Handle::adopt(made);
    JSTypedArray* t = validate(vm, made, write);
    if (!t)
        return JSValue::exception();
    if (isBigKind(t->kind) != isBigKind(ex->kind))
        return typeError(vm, "Cannot mix BigInt and other types, use explicit conversions");
    if (argc == 1 && args[0].isNumber() && double(t->length) < args[0].asNumber())
        return typeError(vm, "the typed array made is too short");
    return keep.take();
}

/// What a callback-taking method does with the result of a call, kinds as in `typedIterate`.
NATIVE(typedIterateLoop)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const int kind = int(reinterpret_cast<std::intptr_t>(data));
    // 0 forEach, 1 map, 2 filter, 3 some, 4 every, 5 find, 6 findIndex, 7 findLast, 8 findLastIndex
    const double len = t->length;
    const JSValue callback = arg(args, argc, 0), thisArg = arg(args, argc, 1);
    if (!isFunction(callback))
        return typeError(vm, describe(vm, callback) + " is not a function");
    Handle keep = Handle::retained(self);
    Handle mapped;
    if (kind == 1) {
        const JSValue lengthArg = JSValue::boxNumber(len);
        mapped = Handle::adopt(speciesCreate(vm, self, &lengthArg, 1));
        if (mapped.get().isException())
            return mapped.get();
    }
    Vec<std::uint8_t> kept;  // (the bytes of the elements that stay, as they were)
    Vec<std::uint32_t> gone;  // (which of them were undefined: a callback before had made the array shorter)
    const std::size_t size = kElemSize[std::size_t(t->kind)];
    const bool backwards = kind >= 7;
    const VM::RepeatedCall call = vm.prepareCall(callback, thisArg);
    for (double step = 0; step < len; ++step) {
        const double i = backwards ? len - 1 - step : step;
        Handle e = Handle::adopt(elementAt(vm, t, i));
        JSValue callArgs[3] = {e.get(), JSValue::boxNumber(i), self};
        std::uint8_t was[8] = {};
        const bool there = kind == 2 && i < double(t->length);
        if (there)
            std::memcpy(was, t->data + std::size_t(i) * size, size);
        JSValue r = vm.callRepeated(call, callArgs, 3);
        if (r.isException())
            return r;
        Handle rk = Handle::adopt(r);
        switch (kind) {
            case 1:
                if (!typedSet(vm, static_cast<JSTypedArray*>(asObject(mapped.get())), i, r))
                    return JSValue::exception();
                break;
            case 2:
                if (!toBoolean(r))
                    break;
                if (!there)
                    gone.push_back(std::uint32_t(kept.size() / size));
                kept.insert(kept.end(), was, was + size);
                break;
            case 3:
                if (toBoolean(r))
                    return JSValue::boolean(true);
                break;
            case 4:
                if (!toBoolean(r))
                    return JSValue::boolean(false);
                break;
            case 5:
            case 7:
                if (toBoolean(r))
                    return Handle(e).take();
                break;
            case 6:
            case 8:
                if (toBoolean(r))
                    return JSValue::boxNumber(i);
                break;
            default: break;
        }
    }
    switch (kind) {
        case 1: return mapped.take();
        case 2: {
            const std::size_t count = kept.size() / size;
            const JSValue countArg = JSValue::boxNumber(double(count));
            Handle out = Handle::adopt(speciesCreate(vm, self, &countArg, 1));
            if (out.get().isException())
                return out.get();
            auto* o = static_cast<JSTypedArray*>(asObject(out.get()));
            if (count)
                convertElements(t->kind, kept.data(), o->kind, o->data, count);
            for (const std::uint32_t k : gone)
                if (!typedSet(vm, o, k, JSValue::undefined()))
                    return JSValue::exception();
            return out.take();
        }
        case 3: return JSValue::boolean(false);
        case 4: return JSValue::boolean(true);
        case 6:
        case 8: return JSValue::int32(-1);
        default: return JSValue::undefined();
    }
}

NATIVE(typedReduceLoop)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const bool right = data != nullptr;
    const double len = t->length;
    const JSValue callback = arg(args, argc, 0);
    if (!isFunction(callback))
        return typeError(vm, describe(vm, callback) + " is not a function");
    Handle keep = Handle::retained(self);
    double step = 0;
    Handle acc;
    if (argc > 1) {
        acc = Handle::retained(args[1]);
    } else {
        if (len == 0)
            return typeError(vm, "Reduce of empty array with no initial value");
        acc = Handle::adopt(elementAt(vm, t, right ? len - 1 : 0));
        step = 1;
    }
    const VM::RepeatedCall call = vm.prepareCall(callback, JSValue::undefined());
    for (; step < len; ++step) {
        const double i = right ? len - 1 - step : step;
        Handle e = Handle::adopt(elementAt(vm, t, i));
        JSValue callArgs[4] = {acc.get(), e.get(), JSValue::boxNumber(i), self};
        JSValue r = vm.callRepeated(call, callArgs, 4);
        if (r.isException())
            return r;
        acc = Handle::adopt(r);
    }
    return acc.take();
}

/// `at` of a whole number.
SCRIPT_JIT_ABI std::uint64_t directAt(VM*, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    const JSTypedArray* const t = typedArrayOf(thisAndArgs[0]);
    if (!t || argc != 1 || !thisAndArgs[1].isInt32() || isBigKind(t->kind) || typedArrayOutOfBounds(t))
        return 0;
    const std::int64_t i = thisAndArgs[1].asInt32(), k = i < 0 ? i + t->length : i;
    return k < 0 || k >= t->length ? JSValue::undefined().bits : loadNumber(t->kind, t->data + std::size_t(k) * kElemSize[std::size_t(t->kind)]).bits;
}
NATIVE(typedAt)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const double len = t->length;
    double rel = 0;
    if (!integerOf(vm, arg(args, argc, 0), &rel))
        return JSValue::exception();
    const double k = rel >= 0 ? rel : len + rel;
    if (k < 0 || k >= len)
        return JSValue::undefined();
    return elementAt(vm, t, k);
}

NATIVE(typedFill)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self, true);
    if (!t)
        return JSValue::exception();
    const double len = t->length;
    Handle value;
    {
        JSValue converted;
        if (!typedConvert(vm, t->kind, arg(args, argc, 0), &converted))
            return JSValue::exception();
        value = Handle::adopt(converted);
    }
    double from = 0, to = 0;
    if (!relativeTo(vm, arg(args, argc, 1), len, 0, &from) || !relativeTo(vm, arg(args, argc, 2), len, len, &to))
        return JSValue::exception();
    if (typedArrayOutOfBounds(t))
        return typeError(vm, "the typed array's buffer is detached or too short for it");
    to = std::min(to, double(t->length));
    if (from < to) {
        // The first element through the conversion, then its bytes copied on, a block twice as large each time: a fill
        // costs what a memset does (the converted value cannot run code, so nothing changes the array meanwhile).
        if (!typedSet(vm, t, from, value.get()))
            return JSValue::exception();
        const std::size_t size = kElemSize[std::size_t(t->kind)];
        std::uint8_t* start = t->data + std::size_t(from) * size;
        const std::size_t total = std::size_t(to - from) * size;
        if (size == 1) {
            std::memset(start + 1, start[0], total - 1);
        } else {
            for (std::size_t done = size; done < total;) {
                const std::size_t n = std::min(done, total - done);
                std::memcpy(start + done, start, n);
                done += n;
            }
        }
    }
    retain(self);
    return self;
}

NATIVE(typedCopyWithin)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self, true);
    if (!t)
        return JSValue::exception();
    const double len = t->length;
    double to = 0, from = 0, last = 0;
    if (!relativeTo(vm, arg(args, argc, 0), len, 0, &to) || !relativeTo(vm, arg(args, argc, 1), len, 0, &from) ||
        !relativeTo(vm, arg(args, argc, 2), len, len, &last))
        return JSValue::exception();
    double count = std::min(last - from, len - to);
    if (count > 0) {
        if (typedArrayOutOfBounds(t))
            return typeError(vm, "the typed array's buffer is detached or too short for it");
        const double now = t->length;
        count = std::min(count, std::min(now - to, now - from));
        if (count > 0) {
            const std::size_t size = kElemSize[std::size_t(t->kind)];
            std::memmove(t->data + std::size_t(to) * size, t->data + std::size_t(from) * size, std::size_t(count) * size);
        }
    }
    retain(self);
    return self;
}

/// The `n` elements of `T` at `from` in the other order at `to`, which is the same place or apart from it.
template <class T>
void reversed(const std::uint8_t* from, std::uint8_t* to, std::size_t n) noexcept
{
    constexpr std::size_t kStep = 32 / sizeof(T);
    const auto turned = [](const std::uint8_t* p, T* out) {
        T in[kStep];
        std::memcpy(in, p, sizeof in);
        for (std::size_t k = 0; k < kStep; ++k)
            out[k] = in[kStep - 1 - k];
    };
    std::size_t i = 0, j = n;
    for (; j - i >= 2 * kStep; i += kStep, j -= kStep) {
        T low[kStep], high[kStep];
        turned(from + i * sizeof(T), low);
        turned(from + (j - kStep) * sizeof(T), high);
        std::memcpy(to + i * sizeof(T), high, sizeof high);
        std::memcpy(to + (j - kStep) * sizeof(T), low, sizeof low);
    }
    for (; i < j; ++i, --j) {
        T low, high;
        std::memcpy(&low, from + i * sizeof(T), sizeof low);
        std::memcpy(&high, from + (j - 1) * sizeof(T), sizeof high);
        std::memcpy(to + i * sizeof(T), &high, sizeof high);
        std::memcpy(to + (j - 1) * sizeof(T), &low, sizeof low);
    }
}

void reverseInto(const std::uint8_t* from, std::uint8_t* to, std::size_t n, std::size_t size) noexcept
{
    (size == 1 ? reversed<std::uint8_t> : size == 2 ? reversed<std::uint16_t> : size == 4 ? reversed<std::uint32_t> : reversed<std::uint64_t>)(from, to, n);
}

NATIVE(typedReverse)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self, true);
    if (!t)
        return JSValue::exception();
    if (t->length)
        reverseInto(t->data, t->data, t->length, kElemSize[std::size_t(t->kind)]);
    retain(self);
    return self;
}

NATIVE(typedSlice)
{
    UNUSED();
    // The usual call first: whole places in an array that is as its kind makes it. Nothing runs script, and the bytes
    // are copied into storage nothing else has. (A length that is not 0 says the array is within its buffer.)
    if (isObject(self) && asObject(self)->cls() == ObjClass::TypedArray) {
        auto* ta = static_cast<JSTypedArray*>(asObject(self));
        std::int64_t from = 0, to = 0;
        if (ta->length && !ta->tracking && relativeInt(args, argc, 0, ta->length, 0, &from) &&
            relativeInt(args, argc, 1, ta->length, ta->length, &to)) {
            JSObject* proto = nullptr;
            if (const std::uint32_t shape = typedSpeciesShape(vm, ta, &proto)) {
                const std::size_t count = std::size_t(std::max<std::int64_t>(to - from, 0)), size = kElemSize[std::size_t(ta->kind)];
                JSTypedArray* o = vm.newTypedArrayOfShape(shape, ta->kind, std::uint32_t(count), false);
                if (!o)
                    return JSValue::exception();
                if (count)
                    std::memcpy(o->data, ta->data + std::size_t(from) * size, count * size);
                return toJSValue(o);
            }
        }
    }
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const double len = t->length;
    double from = 0, to = 0;
    if (!relativeTo(vm, arg(args, argc, 0), len, 0, &from) || !relativeTo(vm, arg(args, argc, 1), len, len, &to))
        return JSValue::exception();
    const double count = std::max(to - from, 0.0);
    Handle keep = Handle::retained(self);
    const JSValue countArg = JSValue::boxNumber(count);
    Handle out = Handle::adopt(speciesCreate(vm, self, &countArg, 1));
    if (out.get().isException())
        return out.get();
    if (count > 0) {
        if (typedArrayOutOfBounds(t))
            return typeError(vm, "the typed array's buffer is detached or too short for it");
        auto* o = static_cast<JSTypedArray*>(asObject(out.get()));
        const double now = t->length;
        const double end = std::min(to, now);
        const std::size_t size = kElemSize[std::size_t(t->kind)];
        if (o->kind == t->kind) {
            // Bytes, one by one in the order the language copies them, so overlapping views behave.
            double n = std::max(end - from, 0.0);
            n = std::min(n, double(o->length));
            const std::uint8_t* src = t->data + std::size_t(from) * size;
            std::uint8_t* dst = o->data;
            if (o->ownsBytes())
                std::memcpy(dst, src, std::size_t(n) * size);  // no other view has its bytes
            else
                for (std::size_t b = 0; b < std::size_t(n) * size; ++b)
                    dst[b] = src[b];
        } else {
            double n = 0;
            for (double k = from; k < end; ++k, ++n) {
                Handle e = Handle::adopt(elementAt(vm, t, k));
                if (!typedSet(vm, o, n, e.get()))
                    return JSValue::exception();
            }
        }
    }
    return out.take();
}

/// `subarray` as most programs call it: the view its kind's constructor would make, without the lookups. The hole when it is
/// another case.
inline JSValue viewOf(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    if (isObject(self) && asObject(self)->cls() == ObjClass::TypedArray) {
        auto* ta = static_cast<JSTypedArray*>(asObject(self));
        std::int64_t begin = 0, end = 0;
        if (ta->length && !ta->tracking && relativeInt(args, argc, 0, ta->length, 0, &begin) &&
            relativeInt(args, argc, 1, ta->length, ta->length, &end)) {
            JSObject* proto = nullptr;
            const std::uint32_t shape = typedSpeciesShape(vm, ta, &proto);
            // (It has elements, so its bytes are there and it fits its buffer: the new view's first byte is one of its own.)
            if (JSObject* buffer = !shape ? nullptr : isObject(ta->buffer) ? asObject(ta->buffer) : vm.bufferOfTyped(ta)) {
                const std::size_t skip = std::size_t(begin) * kElemSize[std::size_t(ta->kind)];
                return toJSValue(vm.newViewOfShape(shape, ta->kind, buffer, ta->data + skip, std::uint32_t(ta->byteOffset + skip),
                                                   std::uint32_t(std::max<std::int64_t>(end - begin, 0))));
            }
        }
    }
    return JSValue::hole();
}

NATIVE(typedSubarray)
{
    UNUSED();
    if (const JSValue view = viewOf(vm, self, args, argc); !view.isHole())
        return view;
    JSTypedArray* t = typedArrayOf(self);
    if (!t)
        return typeError(vm, "this is not a typed array");
    Handle keep = Handle::retained(self);
    const double srcLength = typedArrayOutOfBounds(t) ? 0.0 : double(t->length);
    double begin = 0;
    if (!relativeTo(vm, arg(args, argc, 0), srcLength, 0, &begin))
        return JSValue::exception();
    const std::size_t size = kElemSize[std::size_t(t->kind)];
    const double beginByteOffset = double(t->byteOffset) + begin * double(size);
    JSObject* buffer = vm.bufferOfTyped(t);
    JSValue list[3] = {buffer ? toJSValue(buffer) : JSValue::undefined(), JSValue::boxNumber(beginByteOffset), JSValue::undefined()};
    std::uint32_t count = 2;
    if (!(t->tracking && arg(args, argc, 1).isUndefined())) {
        double end = 0;
        if (!relativeTo(vm, arg(args, argc, 1), srcLength, srcLength, &end))
            return JSValue::exception();
        list[2] = JSValue::boxNumber(std::max(end - begin, 0.0));
        count = 3;
        // The view its kind's constructor would make, without the lookups and the call: it fits, as `t` does.
        if (!t->tracking && typedSpeciesPristine(vm, t) && !typedArrayOutOfBounds(t))
            return toJSValue(vm.newTypedArray(vm.protos.typedArrays[std::size_t(t->kind)], t->kind, buffer,
                                              std::uint32_t(beginByteOffset), std::uint32_t(list[2].asNumber())));
    }
    return speciesCreate(vm, self, list, count, false);
}

/// The place of the first (`last`: the last) of the `n` elements at `p` that is `v`, or -1; `v` as a number is `target`.
template <class T>
std::int64_t placeOf(const std::uint8_t* p, std::size_t n, double target, bool last, bool orNaN)
{
    constexpr std::size_t kStep = 64 / sizeof(T);
    T v;
    if constexpr (std::is_integral_v<T>) {
        if (!(target >= double(std::numeric_limits<T>::min()) && target <= double(std::numeric_limits<T>::max())) || target != std::trunc(target))
            return -1;
        v = T(target);
        if (sizeof(T) == 1 && !last) {
            const void* const at = n ? std::memchr(p, std::uint8_t(v), n) : nullptr;
            return at ? static_cast<const std::uint8_t*>(at) - p : -1;
        }
    } else {
        v = T(target);
        if (target != target ? !orNaN : double(v) != target)
            return -1;
    }
    const bool nan = target != target;
    const auto is = [&](std::size_t i) {
        T e;
        std::memcpy(&e, p + i * sizeof(T), sizeof(T));
        return nan ? e != e : e == v;
    };
    // (Many at a time, and those of the step in which it is one by one.)
    const auto any = [&](std::size_t i) {
        T e[kStep];
        std::memcpy(e, p + i * sizeof(T), sizeof e);
        unsigned found = 0;
        if (nan)
            for (std::size_t k = 0; k < kStep; ++k)
                found |= e[k] != e[k];
        else
            for (std::size_t k = 0; k < kStep; ++k)
                found |= e[k] == v;
        return found != 0;
    };
    if (last) {
        while (n >= kStep && !any(n - kStep))
            n -= kStep;
        while (n)
            if (is(--n))
                return std::int64_t(n);
        return -1;
    }
    std::size_t i = 0;
    while (n - i >= kStep && !any(i))
        i += kStep;
    for (; i < n; ++i)
        if (is(i))
            return std::int64_t(i);
    return -1;
}

std::int64_t numberAt(const JSTypedArray* t, std::size_t from, std::size_t end, double target, bool last, bool orNaN)
{
    const std::uint8_t* const p = t->data + from * kElemSize[std::size_t(t->kind)];
    const auto in = [&](auto of) {
        const std::int64_t at = end > from ? placeOf<decltype(of)>(p, end - from, target, last, orNaN) : -1;
        return at < 0 ? at : at + std::int64_t(from);
    };
    switch (t->kind) {
        case ElemKind::Int8: return in(std::int8_t());
        case ElemKind::Uint8:
        case ElemKind::Uint8Clamped: return in(std::uint8_t());
        case ElemKind::Int16: return in(std::int16_t());
        case ElemKind::Uint16: return in(std::uint16_t());
        case ElemKind::Int32: return in(std::int32_t());
        case ElemKind::Uint32: return in(std::uint32_t());
        case ElemKind::Float32: return in(float());
        case ElemKind::Float64: return in(double());
        default: return -2;
    }
}

NATIVE(typedSearch)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 indexOf, 1 lastIndexOf, 2 includes
    const double len = t->length;
    if (len == 0)
        return mode == 2 ? JSValue::boolean(false) : JSValue::int32(-1);
    const JSValue target = arg(args, argc, 0);
    double n = 0;
    if (mode == 1) {
        if (argc > 1) {
            if (!integerOf(vm, args[1], &n))
                return JSValue::exception();
        } else {
            n = len - 1;
        }
        double k = (n >= 0 ? std::min(n, len - 1) : len + n) + 0.0;
        if (target.isNumber() && k >= 0) {
            const double end = typedArrayOutOfBounds(t) ? 0 : std::min(k + 1, double(t->length));
            if (const std::int64_t at = numberAt(t, 0, std::size_t(end), target.asNumber(), true, false); at != -2)
                return JSValue::boxNumber(double(at));
        }
        for (; k >= 0; --k) {
            if (k < double(t->length) && !typedArrayOutOfBounds(t)) {
                Handle e = Handle::adopt(typedGet(vm, t, std::uint32_t(k)));
                if (strictEquals(e.get(), target))
                    return JSValue::boxNumber(k);
            }
        }
        return JSValue::int32(-1);
    }
    if (!integerOf(vm, arg(args, argc, 1), &n))
        return JSValue::exception();
    double k = (n >= 0 ? n : std::max(len + n, 0.0)) + 0.0;
    if (target.isNumber()) {
        const double end = typedArrayOutOfBounds(t) ? 0 : std::min(len, double(t->length));
        if (const std::int64_t at = numberAt(t, std::size_t(std::min(k, end)), std::size_t(end), target.asNumber(), false, mode == 2); at != -2)
            return mode == 2 ? JSValue::boolean(at >= 0) : JSValue::boxNumber(double(at));
    }
    for (; k < len; ++k) {
        const bool present = k < double(t->length) && !typedArrayOutOfBounds(t);
        if (mode == 0 && !present)
            continue;
        Handle e = Handle::adopt(present ? typedGet(vm, t, std::uint32_t(k)) : JSValue::undefined());
        if (mode == 2 ? sameValueZero(e.get(), target) : strictEquals(e.get(), target))
            return mode == 2 ? JSValue::boolean(true) : JSValue::boxNumber(k);
    }
    return mode == 2 ? JSValue::boolean(false) : JSValue::int32(-1);
}

NATIVE(typedJoin)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const double len = t->length;
    String sep = u",";
    if (!arg(args, argc, 0).isUndefined()) {
        JSValue s = toStringValue(vm, args[0]);
        if (s.isException())
            return s;
        sep = String(asString(s)->text());
        release(s);
    }
    if (len > 0 && len == double(t->length) && !isBigKind(t->kind) && !typedArrayOutOfBounds(t)) {
        // Numbers: their digits one after another, in one buffer.
        const std::uint32_t n = t->length;
        const std::size_t size = kElemSize[std::size_t(t->kind)], most = size == 1 ? 4 : size == 2 && t->kind != ElemKind::Float16 ? 6 : 32;
        if (sep.size() * std::uint64_t(n - 1) > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        const std::unique_ptr<Char[]> room(new Char[std::min<std::size_t>(n, 256) * (most + sep.size())]);
        String out;
        Char* at = room.get();
        for (std::uint32_t i = 0; i < n; ++i) {
            if (i && sep.size() == 1)
                *at++ = sep[0];
            else if (i)
                at = std::copy(sep.begin(), sep.end(), at);
            const JSValue e = loadNumber(t->kind, t->data + std::size_t(i) * size);
            if (e.isInt32() && std::uint32_t(e.asInt32()) < 1000) {
                const std::uint32_t v = std::uint32_t(e.asInt32());
                if (v >= 100)
                    *at++ = Char(u'0' + v / 100);
                if (v >= 10)
                    *at++ = Char(u'0' + v / 10 % 10);
                *at++ = Char(u'0' + v % 10);
            } else {
                at += formatNumberInto(e, at);
            }
            if (i % 256 == 255 && i + 1 < n) {
                if (out.size() > ContextImpl::kMaxStringLength)
                    return vm.throwError(ErrorCode::RangeError, "Invalid string length");
                out.append(room.get(), std::size_t(at - room.get()));
                at = room.get();
            }
        }
        if (n <= 256)
            return makeString(vm, StringView(room.get(), std::size_t(at - room.get())));
        out.append(room.get(), std::size_t(at - room.get()));
        return makeBuilt(vm, out);
    }
    String out;
    for (double i = 0; i < len; ++i) {
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        if (i > 0)
            out += sep;
        Handle e = Handle::adopt(elementAt(vm, t, i));
        if (e.get().isUndefined())
            continue;
        JSValue s = toStringValue(vm, e.get());
        if (s.isException())
            return s;
        out += asString(s)->text();
        release(s);
    }
    return makeBuilt(vm, out);
}

NATIVE(typedToLocaleString)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const double len = t->length;
    Key toLocale = vm.internKey(std::string_view("toLocaleString"));
    struct Release
    {
        Key k;
        ~Release() { detail::decRef(k); }
    } guard{toLocale};
    const JSValue forElement[] = {arg(args, argc, 0), arg(args, argc, 1)};
    String out;
    for (double k = 0; k < len; ++k) {
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        if (k > 0)
            out.push_back(u',');
        Handle e = Handle::adopt(elementAt(vm, t, k));
        if (e.get().isNullish())
            continue;
        Handle f = Handle::adopt(getProperty(vm, e.get(), toLocale));
        if (f.get().isException())
            return f.get();
        if (!isFunction(f.get()))
            return typeError(vm, describe(vm, f.get()) + " is not a function");
        JSValue r = vm.call(f.get(), e.get(), forElement, 2);  // (ECMA-402: the locales and the options)
        if (r.isException())
            return r;
        Handle text = Handle::adopt(toStringValue(vm, r));
        release(r);
        if (text.get().isException())
            return text.get();
        out += asString(text.get())->text();
    }
    return makeBuilt(vm, out);
}

/// The elements of `t` sorted: numerically unless `compare` says otherwise, -0 before +0 and NaN last. False with an
/// exception pending.
bool sortElements(VM& vm, Vec<Handle>& items, JSValue compare)
{
    bool failed = false;
    const VM::RepeatedCall call = vm.prepareCall(compare, JSValue::undefined());
    auto less = [&](const Handle& a, const Handle& b) -> bool {
        if (failed)
            return false;
        if (!compare.isUndefined()) {
            JSValue pair[2] = {a.get(), b.get()};
            JSValue r = vm.callRepeated(call, pair, 2);
            if (r.isException()) {
                failed = true;
                return false;
            }
            double d = 0;
            const bool ok = toNumber(vm, r, &d);
            release(r);
            if (!ok) {
                failed = true;
                return false;
            }
            return d < 0;
        }
        const JSValue x = a.get(), y = b.get();
        if (isBigInt(x) && isBigInt(y)) {
            bool ok = true;
            return bigintCompareWith(vm, x, y, &ok) < 0;
        }
        const double dx = x.asNumber(), dy = y.asNumber();
        if (dx != dx)
            return false;
        if (dy != dy)
            return true;
        if (dx < dy)
            return true;
        if (dx > dy)
            return false;
        return dx == 0 && dy == 0 && std::signbit(dx) && !std::signbit(dy);
    };
    mergeSort(items.data(), items.data() + items.size(), less);
    return !failed;
}

/// The elements of `t` sorted where they are, by value (`backwards`: from the highest down). False, with nothing changed, when
/// `compared` (by a comparison that subtracts) and a value is not all there is to it: a NaN, or a -0.
template <class Word, class T>
bool sortValues(JSTypedArray* t, bool backwards, [[maybe_unused]] bool compared)
{
    // Each as a word without a sign in the same order: -0 before 0, and the NaNs last.
    constexpr Word kTop = Word(1) << (8 * sizeof(Word) - 1);
    T* const data = reinterpret_cast<T*>(t->data);
    const std::uint32_t n = t->length;
    Vec<Word> keys(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        T v;
        std::memcpy(&v, data + i, sizeof v);
        if constexpr (std::is_floating_point<T>::value) {
            if (compared && (v != v || (v == 0 && std::signbit(v))))
                return false;
            if (v != v)
                v = std::numeric_limits<T>::quiet_NaN();
            std::memcpy(&keys[i], &v, sizeof v);
            keys[i] ^= Word(0 - (keys[i] >> (8 * sizeof(Word) - 1))) | kTop;
        } else {
            keys[i] = Word(v) ^ (std::is_signed<T>::value ? kTop : 0);
        }
    }
    sortWords(keys);
    for (std::uint32_t i = 0; i < n; ++i) {
        Word k = keys[backwards ? n - 1 - i : i];
        if constexpr (std::is_floating_point<T>::value) {
            k ^= Word(0 - (k >> (8 * sizeof(Word) - 1) ^ 1)) | kTop;
            std::memcpy(data + i, &k, sizeof k);
        } else {
            const T v = T(k ^ (std::is_signed<T>::value ? kTop : 0));
            std::memcpy(data + i, &v, sizeof v);
        }
    }
    return true;
}

/// `sortValues` of bytes: how often each comes.
template <class T>
bool sortBytes(JSTypedArray* t, bool backwards)
{
    std::uint32_t counts[256] = {};
    const std::uint32_t flip = std::is_signed<T>::value ? 128 : 0;  // (the lowest is the first)
    for (std::uint32_t i = 0; i < t->length; ++i)
        ++counts[t->data[i] ^ flip];
    std::uint8_t* at = t->data;
    for (std::uint32_t k = 0; k < 256; ++k) {
        const std::uint32_t v = backwards ? 255 - k : k;
        if (const std::uint32_t n = counts[v]) {
            std::memset(at, int(v ^ flip), n);
            at += n;
        }
    }
    return true;
}

/// `sortValues` for a sort without a comparison, or with one that subtracts.
bool sortInPlace(JSTypedArray* t, JSValue compare)
{
    const int numeric = compare.isUndefined() ? 1 : numericComparator(compare);
    if (!numeric)
        return false;
    const bool back = numeric < 0, compared = !compare.isUndefined();
    switch (t->kind) {
    case ElemKind::Int8: return t->length < 64 ? sortValues<std::uint32_t, std::int8_t>(t, back, compared) : sortBytes<std::int8_t>(t, back);
    case ElemKind::Uint8:
    case ElemKind::Uint8Clamped: return t->length < 64 ? sortValues<std::uint32_t, std::uint8_t>(t, back, compared) : sortBytes<std::uint8_t>(t, back);
    case ElemKind::Int16: return sortValues<std::uint32_t, std::int16_t>(t, back, compared);
    case ElemKind::Uint16: return sortValues<std::uint32_t, std::uint16_t>(t, back, compared);
    case ElemKind::Int32: return sortValues<std::uint32_t, std::int32_t>(t, back, compared);
    case ElemKind::Uint32: return sortValues<std::uint32_t, std::uint32_t>(t, back, compared);
    case ElemKind::Float32: return sortValues<std::uint32_t, float>(t, back, compared);
    case ElemKind::Float64: return sortValues<std::uint64_t, double>(t, back, compared);
    case ElemKind::BigInt64: return !compared && sortValues<std::uint64_t, std::int64_t>(t, back, compared);
    case ElemKind::BigUint64: return !compared && sortValues<std::uint64_t, std::uint64_t>(t, back, compared);
    default: return false;
    }
}

NATIVE(typedSort)
{
    UNUSED();
    const JSValue compare = arg(args, argc, 0);
    if (!compare.isUndefined() && !isFunction(compare))
        return typeError(vm, "The comparison function must be either a function or undefined");
    JSTypedArray* t = validate(vm, self, true);
    if (!t)
        return JSValue::exception();
    if (sortInPlace(t, compare)) {
        retain(self);
        return self;
    }
    const double len = t->length;
    Handle keep = Handle::retained(self);
    Vec<Handle> items;
    items.reserve(std::size_t(len));
    for (double k = 0; k < len; ++k)
        items.push_back(Handle::adopt(typedGet(vm, t, std::uint32_t(k))));
    if (!sortElements(vm, items, compare))
        return JSValue::exception();
    for (std::size_t k = 0; k < items.size(); ++k)
        if (!typedSet(vm, t, double(k), items[k].get()))
            return JSValue::exception();
    retain(self);
    return self;
}

NATIVE(typedToReversed)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const std::uint32_t len = t->length;
    JSTypedArray* out = newTypedArrayOf(vm, t->kind, len);
    if (!out)
        return JSValue::exception();
    Handle keep = Handle::adopt(toJSValue(out));
    if (len)
        reverseInto(t->data, out->data, len, kElemSize[std::size_t(t->kind)]);
    return keep.take();
}

NATIVE(typedToSorted)
{
    UNUSED();
    const JSValue compare = arg(args, argc, 0);
    if (!compare.isUndefined() && !isFunction(compare))
        return typeError(vm, "The comparison function must be either a function or undefined");
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const std::uint32_t len = t->length;
    JSTypedArray* out = newTypedArrayOf(vm, t->kind, len);
    if (!out)
        return JSValue::exception();
    Handle keep = Handle::adopt(toJSValue(out));
    if (len)
        std::memcpy(out->data, t->data, std::size_t(len) * kElemSize[std::size_t(t->kind)]);
    if (sortInPlace(out, compare))
        return keep.take();
    Handle selfKeep = Handle::retained(self);
    Vec<Handle> items;
    for (std::uint32_t k = 0; k < len; ++k)
        items.push_back(Handle::adopt(typedGet(vm, t, k)));
    if (!sortElements(vm, items, compare))
        return JSValue::exception();
    for (std::uint32_t k = 0; k < len; ++k)
        if (!typedSet(vm, out, double(k), items[k].get()))
            return JSValue::exception();
    return keep.take();
}

NATIVE(typedWith)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const double len = t->length;
    double rel = 0;
    if (!integerOf(vm, arg(args, argc, 0), &rel))
        return JSValue::exception();
    const double actual = rel >= 0 ? rel : len + rel;
    JSValue converted;
    if (!typedConvert(vm, t->kind, arg(args, argc, 1), &converted))
        return JSValue::exception();
    Handle value = Handle::adopt(converted);
    if (!(actual >= 0 && actual < double(t->length)) || typedArrayOutOfBounds(t))
        return vm.throwError(ErrorCode::RangeError, "Invalid typed array index");
    JSTypedArray* out = newTypedArrayOf(vm, t->kind, std::uint32_t(len));
    if (!out)
        return JSValue::exception();
    Handle keep = Handle::adopt(toJSValue(out));
    if (double(t->length) >= len) {
        std::memcpy(out->data, t->data, std::size_t(len) * kElemSize[std::size_t(t->kind)]);
    } else {
        // (The conversion ran code, which made the array shorter: undefined from its end on.)
        for (double k = 0; k < len; ++k) {
            Handle e = Handle::adopt(k == actual ? JSValue::int32(0) : elementAt(vm, t, k));
            if (k != actual && !typedSet(vm, out, k, e.get()))
                return JSValue::exception();
        }
    }
    if (!typedSet(vm, out, actual, value.get()))
        return JSValue::exception();
    return keep.take();
}

/// `set` of a typed array into one of its own kind at a whole place, both in bounds: the bytes are the values, nothing is
/// converted, and no script runs in between. Whether it was that and is done. (The length is 0 once the buffer is gone or too
/// short, and one of a `FixedTypedArray` is of another class.)
[[gnu::always_inline]] inline bool setBytes(JSValue self, JSValue source, JSValue place) noexcept
{
    if (!isObject(self) || !isObject(source) || asObject(self)->cls() != ObjClass::TypedArray || asObject(source)->cls() != ObjClass::TypedArray)
        return false;
    auto* to = static_cast<JSTypedArray*>(asObject(self));
    const auto* from = static_cast<const JSTypedArray*>(asObject(source));
    const std::uint32_t n = from->length;
    const std::int64_t at = place.isInt32() ? place.asInt32() : place.isUndefined() ? 0 : -1;
    if (to->kind != from->kind || !n || at < 0 || at + n > to->length)
        return false;
    const std::size_t size = kElemSize[std::size_t(to->kind)];
    std::memmove(to->data + std::size_t(at) * size, from->data, n * size);
    return true;
}

NATIVE(typedSet_)
{
    UNUSED();
    if (isObject(self) && immutableView(asObject(self)))
        return typeError(vm, "the typed array is on an immutable ArrayBuffer");
    if (setBytes(self, arg(args, argc, 0), arg(args, argc, 1)))  // (the usual call)
        return JSValue::undefined();
    JSTypedArray* target = typedArrayOf(self);
    if (!target)
        return typeError(vm, "this is not a typed array");
    Handle keep = Handle::retained(self);
    double offset = 0;
    if (!integerOf(vm, arg(args, argc, 1), &offset))
        return JSValue::exception();
    if (offset < 0)
        return vm.throwError(ErrorCode::RangeError, "offset is out of bounds");
    const JSValue source = arg(args, argc, 0);
    if (typedArrayOutOfBounds(target))
        return typeError(vm, "the typed array's buffer is detached or too short for it");
    const double targetLength = target->length;
    if (JSTypedArray* src = typedArrayOf(source)) {
        if (typedArrayOutOfBounds(src))
            return typeError(vm, "the source typed array is out of bounds");
        if (isBigKind(src->kind) != isBigKind(target->kind))
            return typeError(vm, "Cannot mix BigInt and other types, use explicit conversions");
        const double srcLength = src->length;
        if (offset == HUGE_VAL || srcLength + offset > targetLength)
            return vm.throwError(ErrorCode::RangeError, "offset is out of bounds");
        const std::size_t srcSize = kElemSize[std::size_t(src->kind)], dstSize = kElemSize[std::size_t(target->kind)];
        const std::uint8_t* from = src->data;
        std::uint8_t* const to = target->data + std::size_t(offset) * dstSize;
        const std::size_t n = std::size_t(srcLength);
        // On one buffer, overlapping: the source is read first, as it was.
        Vec<std::uint8_t> copy;
        if (src->kind != target->kind && from < to + n * dstSize && to < from + n * srcSize) {
            copy.assign(from, from + n * srcSize);
            from = copy.data();
        }
        convertElements(src->kind, from, target->kind, to, n);
        return JSValue::undefined();
    }
    if (isArray(source) && hasElems(source) && !isBigKind(target->kind)) {
        // An array of numbers: no code runs. (One that is too long throws below.)
        const auto* const from = static_cast<const JSArray*>(asObject(source));
        if (from->length + offset <= targetLength && allNumbers(from)) {
            storeNumbers(target->kind, target->data + std::size_t(offset) * kElemSize[std::size_t(target->kind)], from);
            return JSValue::undefined();
        }
    }
    Handle object = Handle::adopt(toObject(vm, source));
    if (object.get().isException())
        return object.get();
    Handle lengthValue = Handle::adopt(getProperty(vm, object.get(), vm.atoms.length));
    if (lengthValue.get().isException())
        return lengthValue.get();
    double srcLength = 0;
    if (!integerOf(vm, lengthValue.get(), &srcLength))
        return JSValue::exception();
    srcLength = std::max(0.0, std::min(srcLength, 9007199254740991.0));
    if (offset == HUGE_VAL || srcLength + offset > targetLength)
        return vm.throwError(ErrorCode::RangeError, "offset is out of bounds");
    for (double k = 0; k < srcLength; ++k) {
        Handle v = Handle::adopt(getIndex(vm, object.get(), std::uint32_t(k)));
        if (v.get().isException())
            return v.get();
        if (!typedSet(vm, target, offset + k, v.get()))
            return JSValue::exception();
    }
    return JSValue::undefined();
}

NATIVE(typedIterator)
{
    UNUSED();
    if (!validate(vm, self))
        return JSValue::exception();
    return makeArrayIterator(vm, self, int(reinterpret_cast<std::intptr_t>(data)));
}

/// `target[i] = v` as the language does it: a typed array converts and ignores what is out of range.
bool setIndexOn(VM& vm, JSValue target, double i, JSValue v)
{
    if (JSTypedArray* t = typedArrayOf(target))
        return typedSet(vm, t, i, v);
    Key k = toPropertyKey(vm, JSValue::boxNumber(i));
    if (!k)
        return false;
    const bool ok = setProperty(vm, target, k, v, true);
    detail::decRef(k);
    return ok;
}

/// `new C(length)` or the like for `TypedArray.from` and `.of`, checked to be a typed array that long.
JSValue createFrom(VM& vm, JSValue c, const JSValue* args, std::uint32_t argc, double minLength)
{
    JSValue made = vm.construct(c, args, argc);
    if (made.isException())
        return made;
    Handle keep = Handle::adopt(made);
    JSTypedArray* t = validate(vm, made, true);
    if (!t)
        return JSValue::exception();
    if (double(t->length) < minLength)
        return typeError(vm, "the typed array made is too short");
    return keep.take();
}

NATIVE(typedFrom)
{
    UNUSED();
    if (!isConstructor(self))
        return typeError(vm, describe(vm, self) + " is not a constructor");
    const JSValue source = arg(args, argc, 0), mapFn = arg(args, argc, 1), thisArg = arg(args, argc, 2);
    if (!mapFn.isUndefined() && !isFunction(mapFn))
        return typeError(vm, describe(vm, mapFn) + " is not a function");
    if (mapFn.isUndefined())
        for (std::size_t k = 0; k < std::size(vm.typedCtors); ++k)
            if (self.bits == vm.typedCtors[k].bits && vm.typedCtors[k].isCell())
                if (const JSValue made = typedOfNumbers(vm, ElemKind(k), vm.protos.typedArrays[k], source); !made.isHole())
                    return made;
    Handle usingIterator = Handle::adopt(getProperty(vm, source, vm.atoms.symIterator));
    if (usingIterator.get().isException())
        return usingIterator.get();
    if (!usingIterator.get().isNullish() && !isFunction(usingIterator.get()))
        return typeError(vm, "object[Symbol.iterator] is not a function");
    // A typed array whose iteration is the built-in one, and nothing to call: its elements, with no iterator and no list.
    if (JSTypedArray* src = typedArrayOf(source); src && mapFn.isUndefined() && isFunction(usingIterator.get()) &&
                                                   !typedArrayOutOfBounds(src)) {
        auto* f = static_cast<JSFunction*>(asObject(usingIterator.get()));
        const JSValue* next = vm.protos.iteratorFamilies[kArrayIterator]->findOwn(vm, vm.atoms.next);
        if ((f->flags & JSFunction::kNative) && f->rare() && f->rare()->native == typedIterator &&
            f->rare()->nativeData == reinterpret_cast<void*>(1) && next && *next == vm.origIteratorNext) {
            Handle hold = Handle::retained(source);
            const std::uint32_t n = src->length;
            const JSValue countArg = JSValue::int32(std::int32_t(n));
            Handle target = Handle::adopt(createFrom(vm, self, &countArg, 1, double(n)));
            if (target.get().isException())
                return target.get();
            JSTypedArray* t = typedArrayOf(target.get());
            if (t && t->kind == src->kind && !typedArrayOutOfBounds(src) && t->length >= n && t->data != src->data) {
                std::memmove(t->data, src->data, std::size_t(n) * kElemSize[std::size_t(src->kind)]);
                return target.take();
            }
            for (std::uint32_t k = 0; k < n && k < src->length; ++k) {
                Handle v = Handle::adopt(typedGet(vm, src, k));
                if (!setIndexOn(vm, target.get(), double(k), v.get()))
                    return JSValue::exception();
            }
            return target.take();
        }
    }
    if (isFunction(mapFn) && thisArg.isUndefined() && arrayIterationIntact(vm, source) && static_cast<JSArray*>(asObject(source))->length <= 1u << 20 &&
        std::any_of(std::begin(vm.typedCtors), std::end(vm.typedCtors), [&](JSValue c) { return c.bits == self.bits; })) {
        // An array of numbers: the function gets them from a copy, as it can change the array.
        auto* const from = static_cast<JSArray*>(asObject(source));
        const std::uint32_t n = from->length;
        if (allNumbers(from) && worthScript(vm, n)) {
            JSArray* const copy = vm.newArray(vm.protos.array, 0, n);
            const Handle keep = Handle::adopt(toJSValue(copy));
            copy->appendRange(vm, from, 0, n);
            const JSValue countArg = JSValue::int32(std::int32_t(n));
            const Handle target = Handle::adopt(createFrom(vm, self, &countArg, 1, double(n)));
            return target.get().isException() ? JSValue::exception() : typedFromInScript(vm, target.get(), keep.get(), mapFn, countArg);
        }
    }
    Vec<Handle> values;
    const VM::RepeatedCall mapping = vm.prepareCall(mapFn, thisArg);
    if (!usingIterator.get().isNullish()) {
        Handle iterator = Handle::adopt(vm.call(usingIterator.get(), source, nullptr, 0));
        if (iterator.get().isException())
            return iterator.get();
        if (!isObject(iterator.get()))
            return typeError(vm, "Result of the Symbol.iterator method is not an object");
        Handle next = Handle::adopt(getProperty(vm, iterator.get(), vm.atoms.next));
        if (next.get().isException())
            return next.get();
        for (;;) {
            JSValue v;
            const int step = iteratorStep(vm, iterator.get(), next.get(), &v);
            if (step < 0)
                return JSValue::exception();
            if (step == 0)
                break;
            values.push_back(Handle::adopt(v));
        }
        const JSValue countArg = JSValue::boxNumber(double(values.size()));
        Handle target = Handle::adopt(createFrom(vm, self, &countArg, 1, double(values.size())));
        if (target.get().isException())
            return target.get();
        for (std::size_t k = 0; k < values.size(); ++k) {
            Handle mapped = Handle::retained(values[k].get());
            if (!mapFn.isUndefined()) {
                JSValue callArgs[2] = {values[k].get(), JSValue::boxNumber(double(k))};
                JSValue r = vm.callRepeated(mapping, callArgs, 2);
                if (r.isException())
                    return r;
                mapped = Handle::adopt(r);
            }
            if (!setIndexOn(vm, target.get(), double(k), mapped.get()))
                return JSValue::exception();
        }
        return target.take();
    }
    Handle arrayLike = Handle::adopt(toObject(vm, source));
    if (arrayLike.get().isException())
        return arrayLike.get();
    Handle lengthValue = Handle::adopt(getProperty(vm, arrayLike.get(), vm.atoms.length));
    if (lengthValue.get().isException())
        return lengthValue.get();
    double len = 0;
    if (!integerOf(vm, lengthValue.get(), &len))
        return JSValue::exception();
    len = std::max(0.0, std::min(len, 9007199254740991.0));
    const JSValue countArg = JSValue::boxNumber(len);
    Handle target = Handle::adopt(createFrom(vm, self, &countArg, 1, len));
    if (target.get().isException())
        return target.get();
    for (double k = 0; k < len; ++k) {
        Handle v = Handle::adopt(getIndex(vm, arrayLike.get(), std::uint32_t(k)));
        if (v.get().isException())
            return v.get();
        Handle mapped = Handle::retained(v.get());
        if (!mapFn.isUndefined()) {
            JSValue callArgs[2] = {v.get(), JSValue::boxNumber(k)};
            JSValue r = vm.callRepeated(mapping, callArgs, 2);
            if (r.isException())
                return r;
            mapped = Handle::adopt(r);
        }
        if (!setIndexOn(vm, target.get(), k, mapped.get()))
            return JSValue::exception();
    }
    return target.take();
}

NATIVE(typedOf)
{
    UNUSED();
    if (!isConstructor(self))
        return typeError(vm, describe(vm, self) + " is not a constructor");
    const JSValue countArg = JSValue::boxNumber(double(argc));
    JSTypedArray* usual = nullptr;
    for (std::size_t k = 0; k < std::size(vm.typedCtors) && !usual; ++k)
        if (self.bits == vm.typedCtors[k].bits && vm.typedCtors[k].isCell())
            usual = newTypedArrayOf(vm, ElemKind(k), argc);
    Handle target = Handle::adopt(usual ? toJSValue(usual) : createFrom(vm, self, &countArg, 1, double(argc)));
    if (target.get().isException())
        return target.get();
    for (std::uint32_t k = 0; k < argc; ++k)
        if (!setIndexOn(vm, target.get(), double(k), args[k]))
            return JSValue::exception();
    return target.take();
}

// ---- for compiled code (`DirectNative`) ----

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTypedSubarray(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    try {
        const JSValue view = viewOf(*vm, thisAndArgs[0], thisAndArgs + 1, argc);
        return view.isHole() ? 0 : directResult(*vm, view);
    } catch (...) {
        return 0;
    }
}

/// A native that runs no script and does not throw when `this` is a typed array with elements and its arguments are whole numbers.
template <JSValue (*native)(VM&, JSValue, const JSValue*, std::uint32_t, void*), std::intptr_t data>
SCRIPT_JIT_ABI std::uint64_t typedDirect(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    if (!argc || !isObject(thisAndArgs[0]) || asObject(thisAndArgs[0])->cls() != ObjClass::TypedArray || !static_cast<JSTypedArray*>(asObject(thisAndArgs[0]))->length ||
        immutableView(asObject(thisAndArgs[0])))
        return 0;
    for (std::uint32_t i = 1; i <= argc; ++i)
        if (!thisAndArgs[i].isInt32())
            return 0;
    try {
        return directResult(*vm, native(*vm, thisAndArgs[0], thisAndArgs + 1, argc, reinterpret_cast<void*>(data)));
    } catch (...) {
        return 0;
    }
}

/// `set` of a typed array into one of its kind.
SCRIPT_JIT_ABI std::uint64_t typedSetDirect(VM*, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    return argc && argc < 3 && isObject(thisAndArgs[0]) && !immutableView(asObject(thisAndArgs[0])) && setBytes(thisAndArgs[0], thisAndArgs[1], argc == 2 ? thisAndArgs[2] : JSValue::undefined())
               ? JSValue::undefined().bits : 0;
}

/// `fill(v, from, to)` with whole numbers, where the elements are such.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTypedFill(VM*, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    if (argc < 1 || argc > 3 || !thisAndArgs[1].isInt32() || !isObject(thisAndArgs[0]) ||
        asObject(thisAndArgs[0])->cls() != ObjClass::TypedArray || immutableView(asObject(thisAndArgs[0])))
        return 0;
    auto* const t = static_cast<JSTypedArray*>(asObject(thisAndArgs[0]));
    const std::size_t size = kElemSize[std::size_t(t->kind)];
    if (!t->length || size > 4 || t->kind == ElemKind::Uint8Clamped || t->kind == ElemKind::Float16 || t->kind == ElemKind::Float32 ||
        (!t->ownsBytes() && typedArrayOutOfBounds(t)))
        return 0;
    std::uint32_t place[2] = {0, t->length};
    for (std::uint32_t i = 2; i <= argc; ++i) {
        if (!thisAndArgs[i].isInt32() || thisAndArgs[i].asInt32() < 0)
            return 0;
        place[i - 2] = std::min(std::uint32_t(thisAndArgs[i].asInt32()), t->length);
    }
    const auto [from, to] = place;
    const std::size_t count = from < to ? to - from : 0;
    const std::uint32_t v = std::uint32_t(thisAndArgs[1].asInt32());
    if (size == 1)
        std::memset(t->data + from, int(v & 255), count);
    else if (size == 2)
        std::fill_n(reinterpret_cast<std::uint16_t*>(t->data) + from, count, std::uint16_t(v));
    else
        std::fill_n(reinterpret_cast<std::uint32_t*>(t->data) + from, count, v);
    return thisAndArgs[0].bits;
}

}  // namespace

NATIVE(typedIterate)
{
    const JSValue made = typedInScript(vm, reinterpret_cast<std::intptr_t>(data), self, args, argc);
    return made.isHole() ? typedIterateLoop(vm, self, args, argc, data) : made;
}

NATIVE(typedReduce)
{
    const JSValue made = typedInScript(vm, data ? 10 : 9, self, args, argc);
    return made.isHole() ? typedReduceLoop(vm, self, args, argc, data) : made;
}

std::int32_t typedSizeOf(JSValue v) noexcept
{
    const JSTypedArray* const t = typedArrayOf(v);
    return !t || typedArrayOutOfBounds(t) || t->length > 0x7FFFFFFFu ? -1 : std::int32_t(t->length);
}

JSValue typedAlike(VM& vm, JSValue v, std::uint32_t n)
{
    auto* const t = isObject(v) && asObject(v)->cls() == ObjClass::TypedArray ? static_cast<JSTypedArray*>(asObject(v)) : nullptr;
    JSObject* proto = nullptr;
    const std::uint32_t shape = t ? typedSpeciesShape(vm, t, &proto) : 0;
    JSTypedArray* const made = shape ? vm.newTypedArrayOfShape(shape, t->kind, n, false) : nullptr;
    return made ? toJSValue(made) : JSValue::undefined();
}

/// What the methods written in JavaScript call (builtins_array.cpp). A program cannot reach these functions.
NATIVE(scriptTypedSize)
{
    UNUSED();
    return JSValue::int32(typedSizeOf(args[0]));
}
NATIVE(scriptTypedAlike)
{
    UNUSED();
    return typedAlike(vm, args[0], std::uint32_t(args[1].asInt32()));
}
/// What `filter` of `args[0]` gives: the first `args[2]` elements of `args[1]`, which `scriptTypedAlike` made before the callbacks ran.
/// `args[3]`: one of them has to be made a BigInt of undefined.
NATIVE(scriptTypedShorter)
{
    UNUSED();
    auto* const t = static_cast<JSTypedArray*>(asObject(args[1]));
    const std::uint32_t n = std::uint32_t(args[2].asInt32());
    JSObject* proto = nullptr;
    if (n == t->length && !toBoolean(args[3]) && typedSpeciesShape(vm, static_cast<JSTypedArray*>(asObject(args[0])), &proto) == t->h.shape) {
        retain(args[1]);
        return args[1];
    }
    Handle out = Handle::adopt(typedAlike(vm, args[0], n));
    if (out.get().isUndefined())
        out = Handle::adopt(speciesCreate(vm, args[0], &args[2], 1));
    if (out.get().isException())
        return out.get();
    auto* const o = static_cast<JSTypedArray*>(asObject(out.get()));
    if (n)
        convertElements(t->kind, t->data, o->kind, o->data, n);
    if (toBoolean(args[3]) && !typedSet(vm, o, 0, JSValue::undefined()))
        return JSValue::exception();
    return out.take();
}
NATIVE(scriptTypedSlow)
{
    UNUSED();
    return typedIterateLoop(vm, args[1], args + 2, argc - 2, reinterpret_cast<void*>(std::intptr_t(args[0].asInt32())));
}
NATIVE(scriptTypedReduceSlow)
{
    UNUSED();
    return typedReduceLoop(vm, args[1], args + 2, argc - 2, reinterpret_cast<void*>(std::intptr_t(args[0].asInt32())));
}

void installTypedArrayMethods(VM& vm, JSObject* taProto, JSObject* taCtor)
{
    {
        Key name = vm.internKey(std::string_view("get [Symbol.species]"));
        JSFunction* getter = vm.newNativeFunction(vm.protos.function,
                                                  [](VM&, JSValue self, const JSValue*, std::uint32_t, void*) -> JSValue {
                                                      retain(self);
                                                      return self;
                                                  },
                                                  nullptr, name, 0);
        Handle keep = Handle::adopt(toJSValue(getter));
        defineAccessor(vm, taCtor, vm.atoms.symSpecies, toJSValue(getter), JSValue::undefined(), attr::kConfigurable);
        vm.typedSpecies = *taCtor->findOwn(vm, vm.atoms.symSpecies);
        retain(vm.typedSpecies);
        detail::decRef(name);
    }
    method(vm, taCtor, "from", typedFrom, 1);
    method(vm, taCtor, "of", typedOf, 0);
    static const char* const iterNames[] = {"forEach", "map", "filter", "some", "every", "find", "findIndex", "findLast", "findLastIndex"};
    for (int i = 0; i < 9; ++i)
        method(vm, taProto, iterNames[i], typedIterate, 1, reinterpret_cast<void*>(std::intptr_t(i)));
    method(vm, taProto, "reduce", typedReduce, 1, nullptr);
    method(vm, taProto, "reduceRight", typedReduce, 1, reinterpret_cast<void*>(1));
    method(vm, taProto, "fill", typedFill, 1)->rare()->direct = scriptVmTypedFill;
    method(vm, taProto, "copyWithin", typedCopyWithin, 2)->rare()->direct = typedDirect<typedCopyWithin, 0>;
    method(vm, taProto, "set", typedSet_, 1)->rare()->direct = typedSetDirect;
    method(vm, taProto, "slice", typedSlice, 2);
    method(vm, taProto, "subarray", typedSubarray, 2)->rare()->direct = scriptVmTypedSubarray;
    method(vm, taProto, "indexOf", typedSearch, 1, reinterpret_cast<void*>(0))->rare()->direct = typedDirect<typedSearch, 0>;
    method(vm, taProto, "lastIndexOf", typedSearch, 1, reinterpret_cast<void*>(1))->rare()->direct = typedDirect<typedSearch, 1>;
    method(vm, taProto, "includes", typedSearch, 1, reinterpret_cast<void*>(2))->rare()->direct = typedDirect<typedSearch, 2>;
    method(vm, taProto, "join", typedJoin, 1);
    method(vm, taProto, "reverse", typedReverse, 0);
    method(vm, taProto, "sort", typedSort, 1);
    method(vm, taProto, "at", typedAt, 1)->rare()->direct = directAt;
    method(vm, taProto, "toLocaleString", typedToLocaleString, 0);
    method(vm, taProto, "toReversed", typedToReversed, 0);
    method(vm, taProto, "toSorted", typedToSorted, 1);
    method(vm, taProto, "with", typedWith, 2);
    method(vm, taProto, "keys", typedIterator, 0, reinterpret_cast<void*>(0));
    method(vm, taProto, "entries", typedIterator, 0, reinterpret_cast<void*>(2));
    JSFunction* values = method(vm, taProto, "values", typedIterator, 0, reinterpret_cast<void*>(1));
    retain(toJSValue(values));
    taProto->putOwn(vm, vm.atoms.symIterator, toJSValue(values), attr::kWritable | attr::kConfigurable);
    vm.origTypedValues = toJSValue(values);
    // `toString` is the arrays'.
    Key k = vm.internKey(std::string_view("toString"));
    if (JSValue* f = vm.protos.array->findOwn(vm, k)) {
        retain(*f);
        taProto->putOwn(vm, k, *f, attr::kWritable | attr::kConfigurable);
    }
    detail::decRef(k);
}

}  // namespace bi

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTypedSet(std::uint64_t self, std::uint64_t source, std::uint64_t place) noexcept
{
    return bi::setBytes(JSValue::raw(self), JSValue::raw(source), JSValue::raw(place)) ? JSValue::undefined().bits : 0;
}

FastNative typedArraySetNative() noexcept
{
    return bi::typedSet_;
}
}  // namespace vm
}  // namespace internal
}  // namespace script
