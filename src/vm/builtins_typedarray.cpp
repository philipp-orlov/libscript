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
    *out = d != d ? 0 : std::trunc(d);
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
    Vec<Handle> kept;
    const bool backwards = kind >= 7;
    for (double step = 0; step < len; ++step) {
        const double i = backwards ? len - 1 - step : step;
        Handle e = Handle::adopt(elementAt(vm, t, i));
        JSValue callArgs[3] = {e.get(), JSValue::boxNumber(i), self};
        JSValue r = vm.call(callback, thisArg, callArgs, 3);
        if (r.isException())
            return r;
        Handle rk = Handle::adopt(r);
        switch (kind) {
            case 1:
                if (!typedSet(vm, static_cast<JSTypedArray*>(asObject(mapped.get())), i, r))
                    return JSValue::exception();
                break;
            case 2:
                if (toBoolean(r))
                    kept.push_back(e);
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
            const JSValue countArg = JSValue::boxNumber(double(kept.size()));
            Handle out = Handle::adopt(speciesCreate(vm, self, &countArg, 1));
            if (out.get().isException())
                return out.get();
            auto* o = static_cast<JSTypedArray*>(asObject(out.get()));
            for (std::size_t i = 0; i < kept.size(); ++i)
                if (!typedSet(vm, o, double(i), kept[i].get()))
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
    for (; step < len; ++step) {
        const double i = right ? len - 1 - step : step;
        Handle e = Handle::adopt(elementAt(vm, t, i));
        JSValue callArgs[4] = {acc.get(), e.get(), JSValue::boxNumber(i), self};
        JSValue r = vm.call(callback, JSValue::undefined(), callArgs, 4);
        if (r.isException())
            return r;
        acc = Handle::adopt(r);
    }
    return acc.take();
}

/// Whether a loop in JavaScript walks `t` (`typedLoop`): its elements are numbers, and its length is its own.
bool loops(const JSTypedArray* t) noexcept { return !isBigKind(t->kind) && !t->tracking && !typedArrayOutOfBounds(t); }

NATIVE(typedIterate)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self);
    if (!t)
        return JSValue::exception();
    const int kind = int(reinterpret_cast<std::intptr_t>(data));
    // 0 forEach, 1 map, 2 filter, 3 some, 4 every, 5 find, 6 findIndex, 7 findLast, 8 findLastIndex
    if (argc && (argc < 2 || args[1].isUndefined()) && isFunction(args[0]) && loops(t) && ((kind != 1 && kind != 2) || typedSpeciesPristine(vm, t)))
        if (const JSValue r = typedLoop(vm, unsigned(kind), t->length, self, args, 1); !r.isHole())
            return r;
    return typedIterateLoop(vm, self, args, argc, data);
}

NATIVE(typedReduce)
{
    if (JSTypedArray* const t = typedArrayOf(self); t && argc && isFunction(args[0]) && loops(t) && t->length)
        if (const JSValue r = typedLoop(vm, (argc > 1 ? 9 : 11) + (data ? 1 : 0), t->length, self, args, std::min(argc, 2u)); !r.isHole())
            return r;
    return typedReduceLoop(vm, self, args, argc, data);
}
/// How many elements a typed array has that `loops`; -1 for another value.
inline JSValue typedCount(JSValue v) noexcept
{
    const JSTypedArray* const t = typedArrayOf(v);
    return JSValue::int32(t && loops(t) ? std::int32_t(t->length) : -1);
}
NATIVE(scriptTyped)
{
    UNUSED();
    return typedCount(args[0]);
}
SCRIPT_JIT_ABI std::uint64_t directTyped(VM*, const JSValue* thisAndArgs, std::uint32_t) noexcept
{
    return typedCount(thisAndArgs[1]).bits;
}

/// Room for what `map` and `filter` make of one that `loops` and has the usual species; else undefined.
NATIVE(scriptMapped)
{
    UNUSED();
    const JSTypedArray* const t = typedArrayOf(args[0]);
    if (!t || !loops(t) || !typedSpeciesPristine(vm, t))
        return JSValue::undefined();
    JSTypedArray* const made = newTypedArrayOf(vm, t->kind, t->length);
    return made ? toJSValue(made) : JSValue::exception();
}

/// What `filter` of `args[0]` gives: the first `args[2]` elements of `args[1]`.
NATIVE(scriptKept)
{
    UNUSED();
    const auto* const from = static_cast<const JSTypedArray*>(asObject(args[1]));
    const Handle out = Handle::adopt(speciesCreate(vm, args[0], args + 2, 1));
    if (out.get().isException())
        return JSValue::exception();
    auto* const o = static_cast<JSTypedArray*>(asObject(out.get()));
    const std::uint32_t n = std::min(std::uint32_t(args[2].asInt32()), o->length);
    convertElements(from->kind, from->data, o->kind, o->data, n);
    retain(out.get());
    return out.get();
}

/// Method `args[0]` for `this` in `args[1]`, as the loops above do it.
NATIVE(scriptTypedSlow)
{
    UNUSED();
    return typedIterateLoop(vm, args[1], args + 2, argc - 2, reinterpret_cast<void*>(std::intptr_t(args[0].asInt32())));
}
NATIVE(scriptTypedReduceSlow)
{
    UNUSED();
    return typedReduceLoop(vm, args[1], args + 2, argc - 2, args[0] == JSValue::boolean(true) ? reinterpret_cast<void*>(1) : nullptr);
}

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

NATIVE(typedReverse)
{
    UNUSED();
    JSTypedArray* t = validate(vm, self, true);
    if (!t)
        return JSValue::exception();
    const auto turn = [t](auto word) {
        auto* const p = reinterpret_cast<decltype(word)*>(t->data);
        std::reverse(p, p + t->length);
    };
    switch (kElemSize[std::size_t(t->kind)]) {
    case 1: turn(std::uint8_t()); break;
    case 2: turn(std::uint16_t()); break;
    case 4: turn(std::uint32_t()); break;
    default: turn(std::uint64_t());
    }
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

/// The place of `target` among the elements of type `T` from `from` up to `to`, or with `back` from `to` down; -1: none.
template <class T>
std::int64_t placeOf(const std::uint8_t* data, std::int64_t from, std::int64_t to, double target, bool back) noexcept
{
    const T want = target >= double(std::numeric_limits<T>::lowest()) && target <= double(std::numeric_limits<T>::max()) ? T(target) : T(0);
    const T* const p = reinterpret_cast<const T*>(data);
    if (double(want) != target && target - target == 0)
        return -1;  // (no element of this type has that value)
    if (back) {
        while (to > from)
            if (double(p[--to]) == target)
                return to;
        return -1;
    }
    // Sixteen at a time first, which the compiler makes a few wide comparisons.
    for (; target - target == 0 && from + 16 <= to; from += 16) {
        unsigned hit = 0;
        for (int k = 0; k < 16; ++k)
            hit |= p[from + k] == want;
        if (hit)
            break;
    }
    for (; from < to; ++from)
        if (double(p[from]) == target)
            return from;
    return -1;
}

/// `placeOf` in an array of numbers; -2 for one of another kind.
std::int64_t findNumber(const JSTypedArray* t, std::int64_t from, std::int64_t to, double target, bool back) noexcept
{
    switch (t->kind) {
    case ElemKind::Int8: return placeOf<std::int8_t>(t->data, from, to, target, back);
    case ElemKind::Uint8:
    case ElemKind::Uint8Clamped: return placeOf<std::uint8_t>(t->data, from, to, target, back);
    case ElemKind::Int16: return placeOf<std::int16_t>(t->data, from, to, target, back);
    case ElemKind::Uint16: return placeOf<std::uint16_t>(t->data, from, to, target, back);
    case ElemKind::Int32: return placeOf<std::int32_t>(t->data, from, to, target, back);
    case ElemKind::Uint32: return placeOf<std::uint32_t>(t->data, from, to, target, back);
    case ElemKind::Float32: return placeOf<float>(t->data, from, to, target, back);
    case ElemKind::Float64: return placeOf<double>(t->data, from, to, target, back);
    default: return -2;
    }
}

/// indexOf (0), lastIndexOf (1) and includes (2) of a number, with no conversion to make; the hole for another call.
JSValue searchQuick(JSValue self, const JSValue* args, std::uint32_t argc, int mode) noexcept
{
    const JSTypedArray* const t = typedArrayOf(self);
    if (!t || !argc || !args[0].isNumber() || typedArrayOutOfBounds(t))
        return JSValue::hole();
    const double target = args[0].asNumber();
    if (target != target || (argc > 1 && !args[1].isInt32()))
        return JSValue::hole();
    std::int64_t from = mode == 1 ? std::int64_t(t->length) - 1 : 0;
    if (argc > 1)
        from = args[1].asInt32() < 0 ? std::int64_t(t->length) + args[1].asInt32() : args[1].asInt32();
    const std::int64_t at = mode == 1 ? findNumber(t, 0, std::min<std::int64_t>(from + 1, t->length), target, true)
                                      : findNumber(t, std::max<std::int64_t>(from, 0), t->length, target, false);
    return at < -1 ? JSValue::hole() : mode == 2 ? JSValue::boolean(at >= 0) : JSValue::int32(std::int32_t(at));
}
template <int Mode>
SCRIPT_JIT_ABI std::uint64_t directSearch(VM*, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    const JSValue at = searchQuick(thisAndArgs[0], thisAndArgs + 1, argc, Mode);
    return at.isHole() ? 0 : at.bits;
}

NATIVE(typedSearch)
{
    UNUSED();
    if (const JSValue at = searchQuick(self, args, argc, int(reinterpret_cast<std::intptr_t>(data))); !at.isHole())
        return at;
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
    String out;
    if (!isBigKind(t->kind) && !typedArrayOutOfBounds(t) && double(t->length) >= len) {
        Char digits[kMaxNumberText];
        for (std::uint32_t i = 0; i < std::uint32_t(len); ++i) {
            if (i)
                out += sep;
            out.append(digits, formatNumberInto(loadNumber(t->kind, t->data + std::size_t(i) * kElemSize[std::size_t(t->kind)]), digits));
        }
        return makeString(vm, StringView(out));
    }
    for (double i = 0; i < len; ++i) {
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
    return makeString(vm, StringView(out));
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
    return makeString(vm, StringView(out));
}

/// The elements of `t` sorted: numerically unless `compare` says otherwise, -0 before +0 and NaN last. False with an
/// exception pending.
bool sortElements(VM& vm, Vec<Handle>& items, JSValue compare)
{
    bool failed = false;
    auto less = [&](const Handle& a, const Handle& b) -> bool {
        if (failed)
            return false;
        if (!compare.isUndefined()) {
            JSValue pair[2] = {a.get(), b.get()};
            JSValue r = vm.call(compare, JSValue::undefined(), pair, 2);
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
bool sortValues(JSTypedArray* t, bool backwards, bool compared)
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

/// `sortValues` for a sort without a comparison, or with one that subtracts.
bool sortInPlace(JSTypedArray* t, JSValue compare)
{
    const int numeric = compare.isUndefined() ? 1 : numericComparator(compare);
    if (!numeric)
        return false;
    const bool back = numeric < 0, compared = !compare.isUndefined();
    switch (t->kind) {
    case ElemKind::Int8: return sortValues<std::uint32_t, std::int8_t>(t, back, compared);
    case ElemKind::Uint8:
    case ElemKind::Uint8Clamped: return sortValues<std::uint32_t, std::uint8_t>(t, back, compared);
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
    const std::size_t size = kElemSize[std::size_t(t->kind)];
    for (std::uint32_t k = 0; k < len; ++k)
        std::memcpy(out->data + std::size_t(k) * size, t->data + std::size_t(len - k - 1) * size, size);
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
    for (double k = 0; k < len; ++k) {
        Handle e = k == actual ? Handle::retained(value.get()) : Handle::adopt(elementAt(vm, t, k));
        if (!typedSet(vm, out, k, e.get()))
            return JSValue::exception();
    }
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
    const bool script = !mapFn.isUndefined() && thisArg.isUndefined();
    if ((mapFn.isUndefined() || script) && arrayIterationIntact(vm, source) && static_cast<JSArray*>(asObject(source))->length <= 1u << 20 &&
        std::any_of(std::begin(vm.typedCtors), std::end(vm.typedCtors), [&](JSValue c) { return c.bits == self.bits; })) {
        // An array of numbers: they go straight in, or the function gets them from a copy, as it can change the array.
        auto* const from = static_cast<JSArray*>(asObject(source));
        if (allNumbers(from)) {
            const JSValue countArg = JSValue::int32(std::int32_t(from->length));
            const Handle target = Handle::adopt(createFrom(vm, self, &countArg, 1, double(from->length)));
            if (target.get().isException())
                return JSValue::exception();
            auto* const t = static_cast<JSTypedArray*>(asObject(target.get()));
            if (!script && !isBigKind(t->kind)) {
                storeNumbers(t->kind, t->data, from);
                retain(target.get());
                return target.get();
            }
            if (script) {
                JSArray* const copy = vm.newArray(vm.protos.array, 0, from->length);
                const Handle keep = Handle::adopt(toJSValue(copy));
                copy->appendRange(vm, from, 0, from->length);
                const JSValue given[4] = {target.get(), keep.get(), mapFn, countArg};
                if (const JSValue r = typedLoop(vm, 13, from->length, JSValue::undefined(), given, 4); !r.isHole())
                    return r;
            }
        }
    }
    Vec<Handle> values;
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
                JSValue r = vm.call(mapFn, thisArg, callArgs, 2);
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
    if (script && len <= 1 << 20) {
        const JSValue given[4] = {target.get(), arrayLike.get(), mapFn, JSValue::int32(std::int32_t(len))};
        if (const JSValue r = typedLoop(vm, 13, std::uint32_t(len), JSValue::undefined(), given, 4); !r.isHole())
            return r;
    }
    for (double k = 0; k < len; ++k) {
        Handle v = Handle::adopt(getIndex(vm, arrayLike.get(), std::uint32_t(k)));
        if (v.get().isException())
            return v.get();
        Handle mapped = Handle::retained(v.get());
        if (!mapFn.isUndefined()) {
            JSValue callArgs[2] = {v.get(), JSValue::boxNumber(k)};
            JSValue r = vm.call(mapFn, thisArg, callArgs, 2);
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
    Handle target = Handle::adopt(createFrom(vm, self, &countArg, 1, double(argc)));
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

/// `fill(v, from, to)` with whole numbers, where the elements are such.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmTypedFill(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    if (argc < 1 || argc > 3 || !thisAndArgs[1].isInt32() || !isObject(thisAndArgs[0]) || asObject(thisAndArgs[0])->cls() != ObjClass::TypedArray)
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
    if (!vm->deferred)
        retain(thisAndArgs[0]);
    return thisAndArgs[0].bits;
}

}  // namespace

const FastNative kTypedHelpers[5] = {scriptTyped, scriptMapped, scriptKept, scriptTypedSlow, scriptTypedReduceSlow};
const DirectNative kTypedDirect[5] = {directTyped, nullptr, nullptr, nullptr, nullptr};

int typedLoopKind(const Rare* r, unsigned argc) noexcept
{
    const int data = int(reinterpret_cast<std::intptr_t>(r->nativeData));
    return r->native == typedIterate && argc == 1                 ? data
           : r->native == typedReduce && (argc == 1 || argc == 2) ? (argc == 2 ? 9 : 11) + data
                                                                  : -1;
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
    method(vm, taProto, "copyWithin", typedCopyWithin, 2);
    method(vm, taProto, "set", typedSet_, 1);
    method(vm, taProto, "slice", typedSlice, 2);
    method(vm, taProto, "subarray", typedSubarray, 2)->rare()->direct = scriptVmTypedSubarray;
    method(vm, taProto, "indexOf", typedSearch, 1, reinterpret_cast<void*>(0))->rare()->direct = directSearch<0>;
    method(vm, taProto, "lastIndexOf", typedSearch, 1, reinterpret_cast<void*>(1))->rare()->direct = directSearch<1>;
    method(vm, taProto, "includes", typedSearch, 1, reinterpret_cast<void*>(2))->rare()->direct = directSearch<2>;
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
