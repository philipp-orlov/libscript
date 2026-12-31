// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Array.prototype methods that call back into the program, over any array-like: each element is asked for as the
// language asks, so what a callback or a getter changes along the way is seen. Dense arrays are read directly.
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <emmintrin.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>

#include "script/internal/stack_guard.hpp"
#include "builtins_util.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/typed.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

/// A name for a property, interned for as long as this holds it.
struct Name
{
    Key key;
    Name(VM& vm, const char* text) : key(vm.internKey(std::string_view(text))) {}
    Name(const Name&) = delete;
    Name& operator=(const Name&) = delete;
    ~Name() { detail::decRef(key); }
};

/// `ToLength(O.length)`; false with an exception pending.
bool lengthOf(VM& vm, JSValue o, double* out)
{
    if (hasElems(o)) {
        *out = static_cast<JSArray*>(asObject(o))->length;
        return true;
    }
    Handle v = Handle::adopt(getProperty(vm, o, vm.atoms.length));
    if (v.get().isException())
        return false;
    double d = 0;
    if (!toNumber(vm, v.get(), &d))
        return false;
    d = d != d ? 0 : std::trunc(d);
    *out = d <= 0 ? 0 : std::min(d, 9007199254740991.0);
    return true;
}

/// `O[i]` when `O` has it (`mustHave`) or always: 1 with `*out` owned, 0 for absent, -1 on an exception.
int readIndex(VM& vm, JSValue o, double i, Handle* out, bool mustHave)
{
    if (hasElems(o)) {
        auto* a = static_cast<JSArray*>(asObject(o));
        if (i < double(a->length) && !a->at(std::uint32_t(i)).isHole()) {
            *out = Handle::retained(a->at(std::uint32_t(i)));
            return 1;
        }
    }
    if (isObject(o) && i < 4294967295.0) {
        JSValue v;
        bool found;
        if (readAbsentIndex(vm, asObject(o), std::uint32_t(i), &v, &found)) {
            if (v.isException())
                return -1;
            *out = Handle::adopt(v);
            return found || !mustHave ? 1 : 0;
        }
    }
    Key k = toPropertyKey(vm, JSValue::boxNumber(i));
    if (!k)
        return -1;
    if (mustHave && !hasProperty(vm, o, k)) {
        detail::decRef(k);
        return vm.exception.isUndefined() ? 0 : -1;
    }
    JSValue v = getProperty(vm, o, k);
    detail::decRef(k);
    if (v.isException())
        return -1;
    *out = Handle::adopt(v);
    return 1;
}

/// `CreateDataPropertyOrThrow(A, i, v)`; the caller keeps its count of `v`.
bool createData(VM& vm, JSValue a, double i, JSValue v)
{
    if (isArray(a) && !(asObject(a)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible))) {
        auto* arr = static_cast<JSArray*>(asObject(a));
        if (BASE_LIKELY(i == double(arr->length) && i < 2147483647.0)) {
            retain(v);
            arr->append(vm, v);
            return true;
        }
        // Appending, or replacing an element that is there: nothing kept by name can be in the way.
        const bool plain = arr->proto(vm) == vm.protos.array && !arr->isDictionary(vm) && arr->shapeOf(vm)->count == 0 &&
                           vm.protos.array->proto(vm) == vm.protos.object;
        if (i < double(arr->length) ? (plain || !arr->at(std::uint32_t(i)).isHole()) : i == double(arr->length)) {
            retain(v);
            if (arr->setAt(vm, std::uint32_t(i), v))
                return true;
            return vm.throwError(ErrorCode::TypeError, "Cannot add property to array"), false;
        }
    }
    // The language's own steps (a proxy's trap, a property that may not change, an object closed to growth).
    Key k = toPropertyKey(vm, JSValue::boxNumber(i));
    if (!k)
        return false;
    PropDesc d;
    d.hasValue = d.hasWritable = d.hasEnumerable = d.hasConfigurable = true;
    d.writable = d.enumerable = d.configurable = true;
    d.value = Handle::retained(v);
    const int r = isObject(a) ? objDefineOwnProperty(vm, asObject(a), k, d) : 0;
    detail::decRef(k);
    if (r < 0)
        return false;
    if (r == 0)
        return vm.throwError(ErrorCode::TypeError, "Cannot define property " + std::to_string(std::uint64_t(i))), false;
    return true;
}

/// ArrayCreate(length) with the RangeErrors the language has.
JSValue arrayCreate(VM& vm, double length)
{
    if (length > 4294967295.0)
        return vm.throwError(ErrorCode::RangeError, "Invalid array length");
    JSArray* a = vm.newArray(vm.protos.array);
    Handle keep = Handle::adopt(toJSValue(a));
    if (length > double(JSArray::kMaxDenseGap)) {
        makeSparse(vm, a);
        setSparseLength(vm, a, std::uint32_t(length), false);
    } else if (length > 0) {
        a->resize(vm, std::uint32_t(length));
    }
    return keep.take();
}

}  // namespace

/// Whether `a` is a plain array whose `constructor` is Array, with the species as made: what it makes is a plain array.
static bool arraySpeciesPristine(VM& vm, JSValue v)
{
    JSObject* a = asObject(v);
    JSObject* ap = vm.protos.array;
    if (vm.arraySpeciesEpoch == vm.globalEpoch && (a->h.shape == vm.arraySpeciesShape || a->h.shape == vm.arraySpeciesNamed) &&
        a->cls() == ObjClass::Array)
        return true;  // (the usual one: an array with no names of its own, the species as made and checked)
    if (a->cls() != ObjClass::Array || !ap)
        return false;
    if (a->h.shape != vm.rootShapeFor(ap, 0)->id && a->h.shape != vm.arraySpeciesNamed) {
        // (Names of its own, as a match's `index`: none of them `constructor`. A shape's names do not change: the last
        // one found so is kept.)
        if (a->proto(vm) != ap || a->isDictionary(vm) || a->findOwn(vm, vm.atoms.constructor))
            return false;
        vm.arraySpeciesNamed = a->h.shape;
    }
    if (vm.arraySpeciesEpoch == vm.globalEpoch)
        return true;
    std::uint8_t attrs = 0;
    const JSValue* slot = ap->findOwn(vm, vm.atoms.constructor, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.arrayConstructor.bits)
        return false;
    JSObject* ctor = asObject(vm.arrayConstructor);
    slot = ctor->findOwn(vm, vm.atoms.symSpecies, &attrs);
    if (!slot || slot->bits != vm.arraySpecies.bits)
        return false;
    if (vm.watchMethod(ap, ap) && vm.watchMethod(ctor, ctor)) {
        vm.arraySpeciesEpoch = vm.globalEpoch;
        vm.arraySpeciesShape = vm.rootShapeFor(ap, 0)->id;
    }
    return true;
}

bool arraySpeciesPlainSlow(VM& vm, JSValue v)
{
    return isObject(v) && arraySpeciesPristine(vm, v);
}

JSValue arrayFromConstructor(VM& vm, JSValue constructor, double length);

JSValue arraySpeciesCreate(VM& vm, JSValue original, double length)
{
    if (isObject(original) && arraySpeciesPristine(vm, original))
        return arrayCreate(vm, length);
    JSValue probe = original;
    while (isObject(probe) && proxyOf(asObject(probe))) {
        ProxyState* ps = proxyOf(asObject(probe));
        if (!isObject(ps->handler))
            return vm.throwError(ErrorCode::TypeError, "Cannot perform 'IsArray' on a proxy that has been revoked");
        probe = ps->target;
    }
    if (!isArrayExotic(probe))
        return arrayCreate(vm, length);
    const JSValue ctor = getProperty(vm, original, vm.atoms.constructor);
    return ctor.isException() ? ctor : arrayFromConstructor(vm, ctor, length);
}

/// The rest of ArraySpeciesCreate for an array with the `constructor` given.
JSValue arrayFromConstructor(VM& vm, JSValue constructor, double length)
{
    Handle ctor = Handle::adopt(constructor);
    if (vm.arrayConstructorElsewhere(ctor.get()))
        return arrayCreate(vm, length);  // (the Array of another realm: an array of this one)
    if (isObject(ctor.get())) {
        ctor = Handle::adopt(getProperty(vm, ctor.get(), vm.atoms.symSpecies));
        if (ctor.get().isException())
            return ctor.get();
        if (ctor.get().isNull())
            ctor = Handle();
    }
    if (ctor.get().isUndefined() || ctor.get().bits == vm.arrayConstructor.bits)
        return arrayCreate(vm, length);
    if (!isConstructor(ctor.get()))
        return vm.throwError(ErrorCode::TypeError, "object.constructor[Symbol.species] is not a constructor");
    const JSValue lengthArg = JSValue::boxNumber(length);
    return vm.construct(ctor.get(), &lengthArg, 1);
}

namespace {

/// forEach, map, filter, some, every, find, findIndex, findLast, findLastIndex: the kind is in `data`.
NATIVE(arrayIterateLoop)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "Array.prototype method called on null or undefined");
    Handle o = Handle::adopt(toObject(vm, self));
    if (o.get().isException())
        return o.get();
    const int kind = int(reinterpret_cast<std::intptr_t>(data));
    double len = 0;
    if (!lengthOf(vm, o.get(), &len))
        return JSValue::exception();
    const JSValue callback = arg(args, argc, 0), thisArg = arg(args, argc, 1);
    if (!isFunction(callback))
        return typeError(vm, describe(vm, callback) + " is not a function");
    Handle out;
    if (kind == 1 || kind == 2) {
        out = Handle::adopt(arraySpeciesCreate(vm, o.get(), kind == 1 ? len : 0));
        if (out.get().isException())
            return out.get();
    }
    const bool finder = kind >= 5;
    const bool backwards = kind >= 7;
    double kept = 0;
    // The result array as made: a plain array of the realm's prototype, whose chain has no index properties. While its shape,
    // its flags and that chain stay as they are, an element goes straight in.
    JSArray* plainOut = nullptr;
    std::uint32_t plainShape = 0;
    ValidityCell* chain = nullptr;
    if (out.get().isCell() && isArray(out.get()) && vm.protos.array && vm.protos.object) {
        auto* a = static_cast<JSArray*>(asObject(out.get()));
        if (a->cls() == ObjClass::Array && a->proto(vm) == vm.protos.array && !a->isDictionary(vm) &&
            a->shapeOf(vm)->count == 0 && vm.protos.array->proto(vm) == vm.protos.object &&
            !(a->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible))) {
            plainOut = a;
            plainShape = a->h.shape;
            chain = vm.validityOf(vm.protos.array);
            vm.retainValidity(chain);
        }
    }
    struct Release
    {
        VM& vm;
        ValidityCell* cell;
        ~Release()
        {
            if (cell)
                vm.releaseValidity(cell);
        }
    } releaseChain{vm, chain};
    auto store = [&](double at, JSValue v) {
        if (plainOut && plainOut->h.shape == plainShape && chain->valid &&
            !(plainOut->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) && at <= double(plainOut->length)) {
            const std::uint32_t k = std::uint32_t(at);
            retain(v);
            if (k < plainOut->length) {
                plainOut->put(vm, k, v);
            } else {
                plainOut->append(vm, v);
            }
            return true;
        }
        return createData(vm, out.get(), at, v);
    };
    JSArray* const source = isArray(o.get()) && asObject(o.get())->cls() == ObjClass::Array
                                ? static_cast<JSArray*>(asObject(o.get()))
                                : nullptr;
    const VM::RepeatedCall call_ = vm.prepareCall(callback, thisArg);
    for (double n = 0; n < len; ++n) {
        const double i = backwards ? len - 1 - n : n;
        Handle e;
        // An element there in a plain array is read in place; anything else as the spec says.
        if (source && i < double(source->length) && !source->holeAt(std::uint32_t(i))) {
            e = Handle::retained(source->get(std::uint32_t(i)));
        } else {
            const int found = readIndex(vm, o.get(), i, &e, !finder);
            if (found < 0)
                return JSValue::exception();
            if (!found)
                continue;
        }
        const JSValue index = i < 2147483648.0 ? JSValue::int32(std::int32_t(i)) : JSValue::boxNumber(i);
        JSValue call[3] = {e.get(), index, o.get()};
        JSValue r = vm.callRepeated(call_, call, 3);
        if (r.isException())
            return r;
        Handle result = Handle::adopt(r);
        switch (kind) {
            case 0: break;
            case 1:
                if (!store(i, r))
                    return JSValue::exception();
                break;
            case 2:
                if (toBoolean(r) && !store(kept++, e.get()))
                    return JSValue::exception();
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
                    return e.take();
                break;
            default:
                if (toBoolean(r))
                    return JSValue::boxNumber(i);
                break;
        }
    }
    switch (kind) {
        case 1:
        case 2: return out.take();
        case 3: return JSValue::boolean(false);
        case 4: return JSValue::boolean(true);
        case 6:
        case 8: return JSValue::int32(-1);
        default: return JSValue::undefined();
    }
}

NATIVE(arrayReduceLoop)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "Array.prototype method called on null or undefined");
    Handle o = Handle::adopt(toObject(vm, self));
    if (o.get().isException())
        return o.get();
    const bool right = data != nullptr;
    double len = 0;
    if (!lengthOf(vm, o.get(), &len))
        return JSValue::exception();
    const JSValue callback = arg(args, argc, 0);
    if (!isFunction(callback))
        return typeError(vm, describe(vm, callback) + " is not a function");
    double n = 0;
    Handle acc;
    if (argc >= 2) {
        acc = Handle::retained(args[1]);
    } else {
        bool found = false;
        for (; n < len && !found; ++n) {
            const int r = readIndex(vm, o.get(), right ? len - 1 - n : n, &acc, true);
            if (r < 0)
                return JSValue::exception();
            found = r > 0;
        }
        if (!found)
            return typeError(vm, "Reduce of empty array with no initial value");
    }
    const VM::RepeatedCall call_ = vm.prepareCall(callback, JSValue::undefined());
    for (; n < len; ++n) {
        const double i = right ? len - 1 - n : n;
        Handle e;
        const int found = readIndex(vm, o.get(), i, &e, true);
        if (found < 0)
            return JSValue::exception();
        if (!found)
            continue;
        JSValue call[4] = {acc.get(), e.get(), JSValue::boxNumber(i), o.get()};
        JSValue r = vm.callRepeated(call_, call, 4);
        if (r.isException())
            return r;
        acc = Handle::adopt(r);
    }
    return acc.take();
}


/// ToIntegerOrInfinity.
bool integerOf(VM& vm, JSValue v, double* out)
{
    double d = 0;
    if (!toNumber(vm, v, &d))
        return false;
    *out = d != d ? 0 : std::trunc(d);
    return true;
}

/// A relative index (`start`, `end`) as the methods clamp it into [0, len].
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

bool setIndex(VM& vm, JSValue o, double i, JSValue v)
{
    Key k = toPropertyKey(vm, JSValue::boxNumber(i));
    if (!k)
        return false;
    const bool ok = setProperty(vm, o, k, v, true);
    detail::decRef(k);
    return ok;
}

bool deleteIndex(VM& vm, JSValue o, double i)
{
    Key k = toPropertyKey(vm, JSValue::boxNumber(i));
    if (!k)
        return false;
    const bool ok = deleteProperty(vm, o, k, true);
    detail::decRef(k);
    return ok;
}

/// `ToObject(this)` and its length.
bool thisAndLength(VM& vm, JSValue self, Handle* o, double* len)
{
    if (self.isNullish()) {
        vm.throwError(ErrorCode::TypeError, "Array.prototype method called on null or undefined");
        return false;
    }
    *o = Handle::adopt(toObject(vm, self));
    if (o->get().isException())
        return false;
    return lengthOf(vm, o->get(), len);
}

/// `Array.from` and `Array.of`: the result is made by `this` when that is a constructor other than Array.
bool generic(VM& vm, JSValue self)
{
    return isConstructor(self) && self.bits != vm.arrayConstructor.bits;
}

/// Set `A.length` after the elements went in, as the generic path must.
bool finishLength(VM& vm, JSValue a, double n)
{
    return setProperty(vm, a, vm.atoms.length, JSValue::boxNumber(n), true);
}

/// Where in `kArrayCallbacks` the loops of a proxy, of `Array.from`, of typed arrays and of tables begin, and where those of `sort` are.
constexpr std::size_t kFromLike = 11, kOfProxy = 12, kFromIterable = 20, kSort = 22, kMerge = 23, kReduceRight = 24, kAt = 26, kFlatMap = 27, kOfTyped = 28, kTypedReduce = kOfTyped + 9, kOfTable = kTypedReduce + 4, kTypedFrom = kOfTable + 2;
JSValue scriptCallback(VM& vm, std::size_t index);
void countRounds(VM& vm, std::uint32_t rounds) noexcept;

/// The length of `items` for `Array.from` with the `this` value `self`, when it is a plain object that is not iterable and has a
/// whole number up to 2^20 for its own `length` (`{ length: n }`), and a plain array is made; else -1. Runs no script.
std::int32_t plainLike(VM& vm, JSValue self, JSValue items) noexcept
{
    if (self.bits != vm.arrayConstructor.bits || !isObject(items))
        return -1;
    std::uint8_t attrs = 0;
    const JSValue* const length = asObject(items)->cls() == ObjClass::Plain ? asObject(items)->findOwn(vm, vm.atoms.length, &attrs) : nullptr;
    if (!length || (attrs & attr::kAccessor) || !length->isInt32() || length->asInt32() < 0 || length->asInt32() > 1 << 20)
        return -1;
    for (JSObject* o = asObject(items); o; o = o->proto(vm))
        if (o->cls() != ObjClass::Plain || o->findOwn(vm, vm.atoms.symIterator))
            return -1;
    return length->asInt32();
}

/// `v[key]`, owned: of an object by the table of reads first.
JSValue readKnown(VM& vm, JSValue v, Key key)
{
    JSValue found;
    if (!isObject(v) || !megaReadPlain(vm, asObject(v), key, &found))
        return getProperty(vm, v, key);
    retain(found);
    return found;
}

NATIVE(arrayFrom)
{
    UNUSED();
    JSValue items = arg(args, argc, 0);
    const JSValue mapFn = arg(args, argc, 1), thisArg = arg(args, argc, 2);
    if (!mapFn.isUndefined() && !isFunction(mapFn))
        return typeError(vm, describe(vm, mapFn) + " is not a function");
    const bool viaCtor = generic(vm, self);
    Handle out;
    double index = 0;
    auto put = [&](JSValue v) -> Step {
        if ((std::uint64_t(index) & 1023) == 1023 && vm.ctx.interruptAsked()) {
            vm.throwError(ErrorCode::Interrupted, "execution was interrupted");
            return Step::Fail;
        }
        Handle mapped;
        if (!mapFn.isUndefined()) {
            JSValue callArgs[2] = {v, JSValue::boxNumber(index)};
            mapped = Handle::adopt(vm.call(mapFn, thisArg, callArgs, 2));
            if (mapped.get().isException())
                return Step::Fail;
            v = mapped.get();
        }
        if (!createData(vm, out.get(), index, v))
            return Step::Fail;
        ++index;
        return Step::Continue;
    };
    if (items.isNullish())
        return typeError(vm, describe(vm, items) + " is not iterable");
    if (mapFn.isUndefined() && !viaCtor && arrayIterationIntact(vm, items)) {
        // An array that iterates as arrays do, and nothing to call: its elements in one step, a hole as `undefined`.
        auto* a = static_cast<JSArray*>(asObject(items));
        JSArray* made = vm.newArray(vm.protos.array, 0, a->length);
        out = Handle::adopt(toJSValue(made));
        made->appendRange(vm, a, 0, a->length);
        if (!made->boxed())  // (one of int32s or doubles, as its source: a hole there makes it one of values)
            for (std::uint32_t i = 0; i < made->length; ++i)
                if (made->holeAt(i)) {
                    made->toValues();
                    break;
                }
        for (std::uint32_t i = made->firstCell(); i < made->length; ++i)
            if (made->store[i].isHole()) {
                // `undefined`, or what the prototypes have there (a getter may change `a`, never `made`)
                const JSValue v = readHole(vm, a, i);
                if (v.isException())
                    return v;
                made->store[i] = v;
            }
        return out.take();
    }
    if (mapFn.isUndefined() && !viaCtor && typedIterationIntact(vm, items)) {
        auto* const t = static_cast<JSTypedArray*>(asObject(items));
        const std::uint32_t length = t->length;
        JSArray* const made = vm.newArray(vm.protos.array, 0, length);
        out = Handle::adopt(toJSValue(made));
        JSValue some[256];
        for (std::uint32_t i = 0; i < length && !isBigKind(t->kind);) {
            const std::uint32_t n = std::min<std::uint32_t>(length - i, 256);
            typedValues(t, i, n, some);
            made->appendAll(vm, some, n);
            i += n;
        }
        for (std::uint32_t i = made->length; i < length; ++i) {
            const JSValue v = typedGet(vm, t, i);
            if (v.isException())
                return v;
            made->append(vm, v);
        }
        return out.take();
    }
    if (mapFn.isUndefined() && !viaCtor && isObject(items) &&
        (asObject(items)->cls() == ObjClass::Set || asObject(items)->cls() == ObjClass::Map || asObject(items)->cls() == ObjClass::Iterator))
        if (JSArray* const made = arrayOfTable(vm, items))
            return toJSValue(made);
    if (mapFn.isUndefined() && !viaCtor && typedIterationIntact(vm, items) && !isBigKind(static_cast<JSTypedArray*>(asObject(items))->kind))
        return toJSValue(numbersOf(vm, static_cast<JSTypedArray*>(asObject(items))));
    const bool plain = !viaCtor && thisArg.isUndefined() && worthScript(vm, 8);
    Handle characters;
    if (!viaCtor && (plain || mapFn.isUndefined()) && stringIterationIntact(vm, items) && asString(items)->length <= 1 << 20) {
        // A text does not change: its characters first, then as of an array.
        JSArray* const list = vm.newArray(vm.protos.array);
        characters = Handle::adopt(toJSValue(list));
        const bool made = scriptVmSpreadArray(&vm, characters.get().bits, items.bits) != 0;
        if (made && mapFn.isUndefined())
            return characters.take();
        if (made && arrayIterationIntact(vm, characters.get()))
            items = characters.get();
    }
    if (JSValue state; plain && !mapFn.isUndefined() && (arrayIterationIntact(vm, items) || tableWalk(vm, items, &state) || typedIterationIntact(vm, items))) {
        const JSObject* const list = asObject(items);
        const std::uint32_t size = hasElems(items)                          ? static_cast<const JSArray*>(list)->length
                                   : list->cls() == ObjClass::TypedArray ? static_cast<const JSTypedArray*>(list)->length
                                                                            : tableSizeOf(asObject(items));
        if (size <= 1 << 20) {
            const JSValue given[3] = {items, mapFn, JSValue::int32(std::int32_t(size))};
            return vm.call(scriptCallback(vm, kFromIterable), JSValue::undefined(), given, 3);
        }
    }
    Handle method = Handle::adopt(readKnown(vm, items, vm.atoms.symIterator));
    if (method.get().isException())
        return method.get();
    if (!method.get().isNullish()) {
        if (!isFunction(method.get()))
            return typeError(vm, "Symbol.iterator is not a function");
        if (plain) {
            JSValue given[3] = {vm.call(method.get(), items, nullptr, 0), JSValue::undefined(), mapFn};
            if (given[0].isException())
                return given[0];
            if (!isObject(given[0]))
                return typeError(vm, "Result of the Symbol.iterator method is not an object");
            given[1] = readKnown(vm, given[0], vm.atoms.next);
            if (given[1].isException())
                return given[1];
            if (!isFunction(given[1]))
                return typeError(vm, "iterator.next is not a function");
            return vm.call(scriptCallback(vm, kFromIterable + 1), JSValue::undefined(), given, 3);
        }
        out = Handle::adopt(viaCtor ? vm.construct(self, nullptr, 0) : toJSValue(vm.newArray(vm.protos.array)));
        if (out.get().isException())
            return out.get();
        const JSValue m = method.get();
        if (!forEachIterated(vm, items, put, &m))
            return JSValue::exception();
        if (!finishLength(vm, out.get(), index))
            return JSValue::exception();
        return out.take();
    }
    Handle arrayLike = Handle::adopt(toObject(vm, items));
    if (arrayLike.get().isException())
        return arrayLike.get();
    double len = 0;
    if (!lengthOf(vm, arrayLike.get(), &len))
        return JSValue::exception();
    if (thisArg.isUndefined() && !mapFn.isUndefined() && plainLike(vm, self, items) >= 0 && worthScript(vm, len > 1 ? std::max(len, 8.0) : 0)) {
        countRounds(vm, std::uint32_t(len));
        return vm.call(scriptCallback(vm, kFromLike), self, args, 2);
    }
    if (viaCtor) {
        JSValue n = JSValue::boxNumber(len);
        out = Handle::adopt(vm.construct(self, &n, 1));
    } else {
        // Grown element by element, so the memory limit and the interrupt handler see a huge length coming.
        out = Handle::adopt(len > 4294967295.0 ? arrayCreate(vm, len) : toJSValue(vm.newArray(vm.protos.array)));
    }
    if (out.get().isException())
        return out.get();
    for (double k = 0; k < len; ++k) {
        Handle value;
        if (readIndex(vm, arrayLike.get(), k, &value, false) < 0)
            return JSValue::exception();
        if (put(value.get()) == Step::Fail)
            return JSValue::exception();
    }
    if (!finishLength(vm, out.get(), len))
        return JSValue::exception();
    return out.take();
}

NATIVE(arrayOf)
{
    UNUSED();
    Handle out;
    if (generic(vm, self)) {
        JSValue n = JSValue::int32(std::int32_t(argc));
        out = Handle::adopt(vm.construct(self, &n, 1));
    } else {
        out = Handle::adopt(arrayCreate(vm, double(argc)));
    }
    if (out.get().isException())
        return out.get();
    for (std::uint32_t i = 0; i < argc; ++i)
        if (!createData(vm, out.get(), double(i), args[i]))
            return JSValue::exception();
    if (!finishLength(vm, out.get(), double(argc)))
        return JSValue::exception();
    return out.take();
}

NATIVE(arrayAtGeneric)
{
    UNUSED();
    Handle o;
    double len = 0, rel = 0;
    if (!thisAndLength(vm, self, &o, &len) || !integerOf(vm, arg(args, argc, 0), &rel))
        return JSValue::exception();
    const double k = rel >= 0 ? rel : len + rel;
    if (k < 0 || k >= len)
        return JSValue::undefined();
    Handle e;
    if (readIndex(vm, o.get(), k, &e, false) < 0)
        return JSValue::exception();
    return e.take();
}

NATIVE(arrayToReversedGeneric)
{
    UNUSED();
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    Handle out = Handle::adopt(arrayCreate(vm, len));
    if (out.get().isException())
        return out.get();
    for (double k = 0; k < len; ++k) {
        Handle e;
        if (readIndex(vm, o.get(), len - k - 1, &e, false) < 0 || !createData(vm, out.get(), k, e.get()))
            return JSValue::exception();
    }
    return out.take();
}

NATIVE(arrayWithGeneric)
{
    UNUSED();
    Handle o;
    double len = 0, rel = 0;
    if (!thisAndLength(vm, self, &o, &len) || !integerOf(vm, arg(args, argc, 0), &rel))
        return JSValue::exception();
    const double actual = rel >= 0 ? rel : len + rel;
    if (actual >= len || actual < 0)
        return vm.throwError(ErrorCode::RangeError, "Invalid index : " + describe(vm, arg(args, argc, 0)));
    Handle out = Handle::adopt(arrayCreate(vm, len));
    if (out.get().isException())
        return out.get();
    for (double k = 0; k < len; ++k) {
        Handle e;
        if (k == actual)
            e = Handle::retained(arg(args, argc, 1));
        else if (readIndex(vm, o.get(), k, &e, false) < 0)
            return JSValue::exception();
        if (!createData(vm, out.get(), k, e.get()))
            return JSValue::exception();
    }
    return out.take();
}

NATIVE(arrayToSplicedGeneric)
{
    UNUSED();
    Handle o;
    double len = 0, start = 0;
    if (!thisAndLength(vm, self, &o, &len) || !relativeTo(vm, arg(args, argc, 0), len, 0, &start))
        return JSValue::exception();
    const std::uint32_t inserts = argc > 2 ? argc - 2 : 0;
    double skip = 0;
    if (argc == 1) {
        skip = len - start;
    } else if (argc > 1) {
        double d = 0;
        if (!integerOf(vm, args[1], &d))
            return JSValue::exception();
        skip = std::max(0.0, std::min(d, len - start));
    }
    const double newLen = len + inserts - skip;
    if (newLen > 9007199254740991.0)
        return typeError(vm, "Invalid array length");
    if (hasElems(o.get()) && newLen < 1e8 && static_cast<const JSArray*>(asObject(o.get()))->length == len) {
        const auto* const from = static_cast<const JSArray*>(asObject(o.get()));
        std::uint32_t i = from->boxed() ? from->packed : 0;
        while (i < from->length && !from->at(i).isHole())
            ++i;
        if (i == from->length) {
            JSArray* const to = vm.newArray(vm.protos.array, 0, std::uint32_t(newLen));
            const Handle keep = Handle::adopt(toJSValue(to));
            to->appendRange(vm, from, 0, std::uint32_t(start));
            for (std::uint32_t n = 0; n < inserts; ++n) {
                retain(args[2 + n]);
                to->append(vm, args[2 + n]);
            }
            const auto rest = std::uint32_t(start + skip);
            to->appendRange(vm, from, rest, from->length - rest);
            return toJSValue(to);
        }
    }
    Handle out = Handle::adopt(arrayCreate(vm, newLen));
    if (out.get().isException())
        return out.get();
    double i = 0;
    for (; i < start; ++i) {
        Handle e;
        if (readIndex(vm, o.get(), i, &e, false) < 0 || !createData(vm, out.get(), i, e.get()))
            return JSValue::exception();
    }
    for (std::uint32_t n = 0; n < inserts; ++n, ++i)
        if (!createData(vm, out.get(), i, args[2 + n]))
            return JSValue::exception();
    for (double r = start + skip; i < newLen; ++i, ++r) {
        Handle e;
        if (readIndex(vm, o.get(), r, &e, false) < 0 || !createData(vm, out.get(), i, e.get()))
            return JSValue::exception();
    }
    return out.take();
}

/// The elements of `inner` at the end of `target`, both of them arrays: false, with nothing done, when a hole or anything
/// else of either asks for the language's own steps.
bool appendFlat(VM& vm, JSValue target, JSValue inner, double* targetIndex)
{
    if (!hasElems(inner) || !isArray(target) || (asObject(target)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)))
        return false;
    auto* const from = static_cast<const JSArray*>(asObject(inner));
    auto* const to = static_cast<JSArray*>(asObject(target));
    const std::uint32_t n = from->length;
    if (from == to || *targetIndex != double(to->length) || std::uint64_t(to->length) + n > 0x7FFFFFFFu)
        return false;
    for (std::uint32_t i = from->boxed() ? from->packed : 0; i < n; ++i)
        if (from->at(i).isHole())
            return false;
    to->appendRange(vm, from, 0, n);
    *targetIndex += n;
    return true;
}

NATIVE(arrayToSortedGeneric)
{
    UNUSED();
    const JSValue compare = arg(args, argc, 0);
    if (!compare.isUndefined() && !isFunction(compare))
        return typeError(vm, "The comparison function must be either a function or undefined");
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    const bool dense = hasElems(o.get());
    Handle out = Handle::adopt(arrayCreate(vm, dense ? 0 : len));
    if (out.get().isException())
        return out.get();
    auto* a = static_cast<JSArray*>(asObject(out.get()));
    double copied = 0;
    if (dense && appendFlat(vm, out.get(), o.get(), &copied))
        len = 0;
    else if (dense)
        a->resize(vm, std::uint32_t(len));
    for (double k = 0; k < len; ++k) {
        Handle e;
        if (readIndex(vm, o.get(), k, &e, false) < 0)
            return JSValue::exception();
        retain(e.get());
        a->setAt(vm, std::uint32_t(k), e.get());
    }
    JSValue r = sortDenseArray(vm, out.get(), compare);
    if (r.isException())
        return r;
    release(r);
    return out.take();
}

/// FlattenIntoArray; false with an exception pending. `mapper`: null for none.
bool flatten(VM& vm, JSValue target, JSValue source, double sourceLen, double* targetIndex, double depth, const VM::RepeatedCall* mapper)
{
    if (nativeStackLow()) {
        vm.throwError(ErrorCode::StackOverflow, "Maximum call stack size exceeded");
        return false;
    }
    for (double i = 0; i < sourceLen; ++i) {
        Handle element;
        const int found = readIndex(vm, source, i, &element, true);
        if (found < 0)
            return false;
        if (!found)
            continue;
        if (mapper) {
            JSValue call[3] = {element.get(), JSValue::boxNumber(i), source};
            JSValue r = vm.callRepeated(*mapper, call, 3);
            if (r.isException())
                return false;
            element = Handle::adopt(r);
        }
        bool flat = false;
        if (depth > 0) {
            JSValue probe = element.get();
            while (isObject(probe) && proxyOf(asObject(probe))) {
                ProxyState* ps = proxyOf(asObject(probe));
                if (!isObject(ps->handler)) {
                    vm.throwError(ErrorCode::TypeError, "Cannot perform 'IsArray' on a proxy that has been revoked");
                    return false;
                }
                probe = ps->target;
            }
            flat = isArrayExotic(probe);
        }
        if (flat) {
            if (depth == 1 && appendFlat(vm, target, element.get(), targetIndex))
                continue;
            double inner = 0;
            if (!lengthOf(vm, element.get(), &inner) || !flatten(vm, target, element.get(), inner, targetIndex, depth - 1, nullptr))
                return false;
        } else {
            if (*targetIndex >= 9007199254740991.0) {
                vm.throwError(ErrorCode::TypeError, "Invalid array length");
                return false;
            }
            if (!createData(vm, target, *targetIndex, element.get()))
                return false;
            ++*targetIndex;
        }
    }
    return true;
}

/// `v` at the end of the array `out`, or its elements when it is one: false, with nothing done, when that asks for more.
bool flatAdd(VM& vm, JSValue out, JSValue v)
{
    auto* const to = static_cast<JSArray*>(asObject(out));
    if (isArray(v)) {
        double at = to->length;
        return appendFlat(vm, out, v, &at);
    }
    if (isObject(v) && (proxyOf(asObject(v)) || isArrayExotic(v)))
        return false;
    retain(v);
    to->append(vm, v);
    return true;
}

/// flat (data null) and flatMap.
NATIVE(flatMapLoop)
{
    UNUSED();
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    const bool map = data != nullptr;
    JSValue mapper = JSValue::undefined();
    double depth = 1;
    if (map) {
        mapper = arg(args, argc, 0);
        if (!isFunction(mapper))
            return typeError(vm, describe(vm, mapper) + " is not a function");
    } else if (!arg(args, argc, 0).isUndefined()) {
        if (!integerOf(vm, args[0], &depth))
            return JSValue::exception();
        depth = std::max(depth, 0.0);
    }
    Handle out = Handle::adopt(arraySpeciesCreate(vm, o.get(), 0));
    if (out.get().isException())
        return out.get();
    double at = 0;
    const VM::RepeatedCall call = vm.prepareCall(mapper, arg(args, argc, 1));
    if (!flatten(vm, out.get(), o.get(), len, &at, depth, map ? &call : nullptr))
        return JSValue::exception();
    return out.take();
}

/// Array.prototype.toLocaleString, and the typed arrays' (data non-null): each element's own `toLocaleString`.
NATIVE(arrayToLocaleString)
{
    UNUSED();
    const JoinOf joining(vm, self);
    if (joining.inner)
        return makeString(vm, StringView());
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    Name toLocale(vm, "toLocaleString");
    const JSValue forElement[] = {arg(args, argc, 0), arg(args, argc, 1)};
    String out;
    for (double k = 0; k < len; ++k) {
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        if (k > 0)
            out.push_back(u',');
        Handle e;
        if (readIndex(vm, o.get(), k, &e, false) < 0)
            return JSValue::exception();
        if (e.get().isNullish())
            continue;
        Handle f = Handle::adopt(getProperty(vm, e.get(), toLocale.key));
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

/// The first of `p[from..end)` that is one of the `N` words `x`, else `end`: eight a step.
template<std::size_t N>
std::uint32_t findWord(const std::uint64_t* p, std::uint32_t from, std::uint32_t end, const std::uint64_t (&x)[N]) noexcept
{
    std::uint32_t i = from;
#if defined(__x86_64__)
    // (Two 32-bit halves equal is a 64-bit word equal: SSE2 has no 64-bit compare.)
    auto pair = [&](std::uint32_t at) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + at));
        __m128i hit = _mm_setzero_si128();
        for (std::uint64_t w : x) {
            const __m128i e = _mm_cmpeq_epi32(a, _mm_set1_epi64x(std::int64_t(w)));
            hit = _mm_or_si128(hit, _mm_and_si128(e, _mm_shuffle_epi32(e, 0xB1)));
        }
        return hit;
    };
    for (; i + 8 <= end; i += 8)
        if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(pair(i), pair(i + 2)), _mm_or_si128(pair(i + 4), pair(i + 6)))))
            break;
#elif defined(__aarch64__)
    uint64x2_t wide[N];
    for (std::size_t k = 0; k < N; ++k)
        wide[k] = vdupq_n_u64(x[k]);
    // (By a pointer: with a number each load has its address made anew.)
    const std::uint64_t* q = p + i;
    // (Sealed: the compiler makes one chain of all the sums, each of which waits for the one before.)
    const auto either = [](uint64x2_t a, uint64x2_t b) {
        uint64x2_t r = vorrq_u64(a, b);
        __asm__("" : "+w"(r));
        return r;
    };
    const auto pair = [&](std::size_t at) {
        const uint64x2_t a = vld1q_u64(q + at);
        uint64x2_t hit = vceqq_u64(a, wide[0]);
        for (std::size_t k = 1; k < N; ++k)
            hit = either(hit, vceqq_u64(a, wide[k]));
        return hit;
    };
    const auto eight = [&](std::size_t at) { return either(either(pair(at), pair(at + 2)), either(pair(at + 4), pair(at + 6))); };
    const auto any = [](uint64x2_t hit) { return vgetq_lane_u64(vreinterpretq_u64_u32(vpmaxq_u32(vreinterpretq_u32_u64(hit), vreinterpretq_u32_u64(hit))), 0) != 0; };
    // (Sixteen a step while none is one: as fast as the memory gives them.)
    std::uint32_t left = i < end ? end - i : 0;
    for (; left >= 16; left -= 16, q += 16)
        if (any(either(eight(0), eight(8))))
            break;
    // (Which of the eight at `q` it is: a byte for each.)
    const auto first = [&] {
        const uint32x4_t a = vuzp1q_u32(vreinterpretq_u32_u64(pair(0)), vreinterpretq_u32_u64(pair(2)));
        const uint32x4_t b = vuzp1q_u32(vreinterpretq_u32_u64(pair(4)), vreinterpretq_u32_u64(pair(6)));
        const uint16x8_t c = vuzp1q_u16(vreinterpretq_u16_u32(a), vreinterpretq_u16_u32(b));
        const std::uint64_t bytes = vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(c)), 0);
        return bytes ? std::uint32_t(__builtin_ctzll(bytes)) >> 3 : 8u;
    };
    for (; left >= 8; left -= 8, q += 8)
        if (const std::uint32_t k = first(); k < 8)
            return std::uint32_t(q - p) + k;
    if (left && end - from >= 8) {  // (the last eight: those looked at already are none)
        q = p + (end - 8);
        return end - 8 + first();
    }
    i = std::uint32_t(q - p);
#endif
    for (; i < end; ++i)
        for (std::uint64_t w : x)
            if (p[i] == w)
                return i;
    return end;
}
/// The first element of `a` from `at` on (below its length) that is equal to `needle`, which is no string, BigInt or symbol,
/// or a hole, unless `past` holes (and it is not undefined); else the length. `-0` is `0`; a NaN is found only with `nan`.
std::uint32_t findPlain(const JSArray* a, std::uint32_t at, JSValue needle, bool nan, bool past = false) noexcept
{
    const auto* p = reinterpret_cast<const std::uint64_t*>(a->store);
    const std::uint32_t n = a->length;
    const std::uint64_t hole = a->nums() ? JSArray::kNumHole : kHole;
    // One of the words `x`, or a hole.
    const auto look = [&](auto... x) {
        if (past) {
            const std::uint64_t words[] = {x...};
            return findWord(p, at, n, words);
        }
        const std::uint64_t words[] = {x..., hole};
        return findWord(p, at, n, words);
    };
    if (needle.isInt32() && a->ints())
        return look(needle.bits);
    if (!needle.isNumber())
        return look(a->boxed() ? needle.bits : hole);
    const double d = needle.asNumber();
    const bool whole = d >= -2147483648.0 && d <= 2147483647.0 && double(std::int32_t(d)) == d;
    if (a->ints() || (d != d && !nan))
        return look(whole ? JSValue::int32(std::int32_t(d)).bits : hole);
    if (d != d && a->boxed()) {
        while (at < n && p[at] != hole && !(a->store[at].isDouble() && std::isnan(a->store[at].asNumber())))
            ++at;
        return at;
    }
    // A double has one form, a whole number among values two, and zero one more.
    auto form = [&](double v) { return a->nums() ? JSArray::rawOf(JSValue::boxDouble(v)).bits : JSValue::boxDouble(v).bits; };
    if (d == 0)
        return look(form(0.0), form(-0.0), JSValue::int32(0).bits);
    if (whole && a->boxed())
        return look(form(d), JSValue::int32(std::int32_t(d)).bits);
    return look(form(d));
}

/// includes, indexOf and lastIndexOf (data 0, 1, 2) over anything with a length.
NATIVE(arrayIndexOfGeneric)
{
    UNUSED();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));
    if (JSValue quick; mode != 2 && arraySearchQuick(vm, self, arg(args, argc, 0), arg(args, argc, 1), mode == 0, &quick))
        return quick;
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    if (len == 0)
        return mode == 0 ? JSValue::boolean(false) : JSValue::int32(-1);
    const JSValue needle = arg(args, argc, 0);
    double n = 0;
    if (mode == 2) {
        if (argc > 1) {
            if (!integerOf(vm, args[1], &n))
                return JSValue::exception();
        } else {
            n = len - 1;
        }
        double k = (n >= 0 ? std::min(n, len - 1) : len + n) + 0.0;
        const JSArray* const dense = hasElems(o.get()) ? static_cast<JSArray*>(asObject(o.get())) : nullptr;
        for (; k >= 0; --k) {
            if (dense && k < double(dense->length))
                if (const JSValue e = dense->get(std::uint32_t(k)); !e.isHole()) {
                    if (!(e.isInt32() && needle.isInt32()) ? strictEquals(e, needle) : e.bits == needle.bits)
                        return JSValue::boxNumber(k);
                    continue;
                }
            Handle e;
            const int found = readIndex(vm, o.get(), k, &e, true);
            if (found < 0)
                return JSValue::exception();
            if (found && strictEquals(e.get(), needle))
                return JSValue::boxNumber(k);
        }
        return JSValue::int32(-1);
    }
    if (!integerOf(vm, arg(args, argc, 1), &n))
        return JSValue::exception();
    double k = (n >= 0 ? n : std::max(len + n, 0.0)) + 0.0;
    JSArray* dense = hasElems(o.get()) ? static_cast<JSArray*>(asObject(o.get())) : nullptr;
    if (dense && k < double(dense->length) && !(needle.isCell() && !isObject(needle))) {
        // Compared as words, up to the first match or hole (which the loop below reads through the prototype).
        const std::uint32_t at = findPlain(dense, std::uint32_t(k), needle, mode == 0);
        if (double(at) < len && at < dense->length && !dense->holeAt(at))
            return mode == 0 ? JSValue::boolean(true) : JSValue::boxNumber(double(at));
        k = double(at);
    }
    for (; k < len; ++k) {
        if (dense && k < double(dense->length) && !dense->at(std::uint32_t(k)).isHole()) {
            const JSValue e = dense->at(std::uint32_t(k));
            if (mode == 0 ? sameValueZero(e, needle) : strictEquals(e, needle))
                return mode == 0 ? JSValue::boolean(true) : JSValue::boxNumber(k);
            continue;
        }
        Handle e;
        const int found = readIndex(vm, o.get(), k, &e, mode == 1);
        if (found < 0)
            return JSValue::exception();
        if (found && (mode == 0 ? sameValueZero(e.get(), needle) : strictEquals(e.get(), needle)))
            return mode == 0 ? JSValue::boolean(true) : JSValue::boxNumber(k);
    }
    return mode == 0 ? JSValue::boolean(false) : JSValue::int32(-1);
}

}  // namespace


JSValue arrayFillGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    Handle o;
    double len = 0, start = 0, end = 0;
    if (!thisAndLength(vm, self, &o, &len) || !relativeTo(vm, arg(args, argc, 1), len, 0, &start) ||
        !relativeTo(vm, arg(args, argc, 2), len, len, &end))
        return JSValue::exception();
    for (double k = start; k < end; ++k)
        if (!setIndex(vm, o.get(), k, arg(args, argc, 0)))
            return JSValue::exception();
    return o.take();
}

JSValue arrayCopyWithinGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    Handle o;
    double len = 0, to = 0, from = 0, final = 0;
    if (!thisAndLength(vm, self, &o, &len) || !relativeTo(vm, arg(args, argc, 0), len, 0, &to) ||
        !relativeTo(vm, arg(args, argc, 1), len, 0, &from) || !relativeTo(vm, arg(args, argc, 2), len, len, &final))
        return JSValue::exception();
    double count = std::min(final - from, len - to);
    double direction = 1;
    if (from < to && to < from + count) {
        direction = -1;
        from += count - 1;
        to += count - 1;
    }
    for (; count > 0; --count, from += direction, to += direction) {
        Handle e;
        const int found = readIndex(vm, o.get(), from, &e, true);
        if (found < 0)
            return JSValue::exception();
        if (found ? !setIndex(vm, o.get(), to, e.get()) : !deleteIndex(vm, o.get(), to))
            return JSValue::exception();
    }
    return o.take();
}

JSValue arrayReverseGeneric(VM& vm, JSValue self)
{
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    const double middle = std::floor(len / 2);
    for (double lower = 0; lower != middle; ++lower) {
        const double upper = len - lower - 1;
        Handle lowerValue, upperValue;
        const int hasLower = readIndex(vm, o.get(), lower, &lowerValue, true);
        if (hasLower < 0)
            return JSValue::exception();
        const int hasUpper = readIndex(vm, o.get(), upper, &upperValue, true);
        if (hasUpper < 0)
            return JSValue::exception();
        bool ok = true;
        if (hasLower && hasUpper)
            ok = setIndex(vm, o.get(), lower, upperValue.get()) && setIndex(vm, o.get(), upper, lowerValue.get());
        else if (hasUpper)
            ok = setIndex(vm, o.get(), lower, upperValue.get()) && deleteIndex(vm, o.get(), upper);
        else if (hasLower)
            ok = deleteIndex(vm, o.get(), lower) && setIndex(vm, o.get(), upper, lowerValue.get());
        if (!ok)
            return JSValue::exception();
    }
    return o.take();
}

static bool setLengthOf(VM& vm, JSValue o, double len)
{
    return setProperty(vm, o, vm.atoms.length, JSValue::boxNumber(len), true);
}

JSValue arrayPopGeneric(VM& vm, JSValue self)
{
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    if (len == 0)
        return setLengthOf(vm, o.get(), 0) ? JSValue::undefined() : JSValue::exception();
    Handle e;
    if (readIndex(vm, o.get(), len - 1, &e, false) < 0 || !deleteIndex(vm, o.get(), len - 1) || !setLengthOf(vm, o.get(), len - 1))
        return JSValue::exception();
    return e.take();
}

JSValue arrayShiftGeneric(VM& vm, JSValue self)
{
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    if (len == 0)
        return setLengthOf(vm, o.get(), 0) ? JSValue::undefined() : JSValue::exception();
    Handle first;
    if (readIndex(vm, o.get(), 0, &first, false) < 0)
        return JSValue::exception();
    for (double k = 1; k < len; ++k) {
        Handle e;
        const int found = readIndex(vm, o.get(), k, &e, true);
        if (found < 0)
            return JSValue::exception();
        if (found ? !setIndex(vm, o.get(), k - 1, e.get()) : !deleteIndex(vm, o.get(), k - 1))
            return JSValue::exception();
    }
    if (!deleteIndex(vm, o.get(), len - 1) || !setLengthOf(vm, o.get(), len - 1))
        return JSValue::exception();
    return first.take();
}

JSValue arrayUnshiftGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    if (argc) {
        if (len + argc > 9007199254740991.0)
            return typeError(vm, "Invalid array length");
        for (double k = len; k > 0; --k) {
            Handle e;
            const int found = readIndex(vm, o.get(), k - 1, &e, true);
            if (found < 0)
                return JSValue::exception();
            if (found ? !setIndex(vm, o.get(), k - 1 + argc, e.get()) : !deleteIndex(vm, o.get(), k - 1 + argc))
                return JSValue::exception();
        }
        for (std::uint32_t j = 0; j < argc; ++j)
            if (!setIndex(vm, o.get(), j, args[j]))
                return JSValue::exception();
    }
    if (!setLengthOf(vm, o.get(), len + argc))
        return JSValue::exception();
    return JSValue::boxNumber(len + argc);
}

static constexpr double kMaxLength = 9007199254740991.0;  // 2^53 - 1

JSValue arrayPushGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    if (len + argc > kMaxLength)
        return typeError(vm, "Pushing " + std::to_string(argc) + " elements on an array-like of length " +
                                 std::to_string(std::uint64_t(len)) + " is disallowed, as the total surpasses 2**53-1");
    for (std::uint32_t j = 0; j < argc; ++j)
        if (!setIndex(vm, o.get(), len + j, args[j]))
            return JSValue::exception();
    if (!setLengthOf(vm, o.get(), len + argc))
        return JSValue::exception();
    return JSValue::boxNumber(len + argc);
}

JSValue arraySliceGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    Handle o;
    double len = 0, k = 0, end = 0;
    if (!thisAndLength(vm, self, &o, &len) || !relativeTo(vm, arg(args, argc, 0), len, 0, &k) ||
        !relativeTo(vm, arg(args, argc, 1), len, len, &end))
        return JSValue::exception();
    Handle a = Handle::adopt(arraySpeciesCreate(vm, o.get(), end > k ? end - k : 0.0));  // (never -0)
    if (a.get().isException())
        return JSValue::exception();
    double n = 0;
    for (; k < end; ++k, ++n) {
        Handle e;
        const int found = readIndex(vm, o.get(), k, &e, true);
        if (found < 0 || (found && !createData(vm, a.get(), n, e.get())))
            return JSValue::exception();
    }
    if (!finishLength(vm, a.get(), n))
        return JSValue::exception();
    return a.take();
}

JSValue arraySpliceGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    Handle o;
    double len = 0, start = 0, deleteCount = 0;
    if (!thisAndLength(vm, self, &o, &len) || !relativeTo(vm, arg(args, argc, 0), len, 0, &start))
        return JSValue::exception();
    if (argc == 1) {
        deleteCount = len - start;
    } else if (argc >= 2) {
        if (!integerOf(vm, args[1], &deleteCount))
            return JSValue::exception();
        deleteCount = deleteCount > 0 ? std::min(deleteCount, len - start) : 0.0;  // (never -0)
    }
    const std::uint32_t items = argc > 2 ? argc - 2 : 0;
    if (len + items - deleteCount > kMaxLength)
        return typeError(vm, "Splicing would make the array-like longer than 2**53-1");
    Handle a = Handle::adopt(arraySpeciesCreate(vm, o.get(), deleteCount));
    if (a.get().isException())
        return JSValue::exception();
    for (double k = 0; k < deleteCount; ++k) {
        Handle e;
        const int found = readIndex(vm, o.get(), start + k, &e, true);
        if (found < 0 || (found && !createData(vm, a.get(), k, e.get())))
            return JSValue::exception();
    }
    if (!finishLength(vm, a.get(), deleteCount))
        return JSValue::exception();
    auto move = [&](double from, double to) {
        Handle e;
        const int found = readIndex(vm, o.get(), from, &e, true);
        return found >= 0 && (found ? setIndex(vm, o.get(), to, e.get()) : deleteIndex(vm, o.get(), to));
    };
    if (items < deleteCount) {
        for (double k = start; k < len - deleteCount; ++k)
            if (!move(k + deleteCount, k + items))
                return JSValue::exception();
        for (double k = len; k > len - deleteCount + items; --k)
            if (!deleteIndex(vm, o.get(), k - 1))
                return JSValue::exception();
    } else if (items > deleteCount) {
        for (double k = len - deleteCount; k > start; --k)
            if (!move(k + deleteCount - 1, k + items - 1))
                return JSValue::exception();
    }
    for (std::uint32_t j = 0; j < items; ++j)
        if (!setIndex(vm, o.get(), start + j, args[2 + j]))
            return JSValue::exception();
    if (!setLengthOf(vm, o.get(), len - deleteCount + items))
        return JSValue::exception();
    return a.take();
}

/// `IsConcatSpreadable(e)`: 1, 0, or -1 with an exception pending.
static int concatSpreadable(VM& vm, JSValue e)
{
    if (!isObject(e))
        return 0;
    Handle flag = Handle::adopt(getProperty(vm, e, vm.atoms.symIsConcatSpreadable));
    if (flag.get().isException())
        return -1;
    if (!flag.get().isUndefined())
        return toBoolean(flag.get()) ? 1 : 0;
    JSValue probe = e;
    while (isObject(probe) && proxyOf(asObject(probe))) {
        ProxyState* ps = proxyOf(asObject(probe));
        if (!isObject(ps->handler))
            return vm.throwError(ErrorCode::TypeError, "Cannot perform 'IsArray' on a proxy that has been revoked"), -1;
        probe = ps->target;
    }
    return isArrayExotic(probe) ? 1 : 0;
}

JSValue arrayConcatGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    if (self.isNullish())
        return typeError(vm, "Array.prototype.concat called on null or undefined");
    Handle o = Handle::adopt(toObject(vm, self));
    if (o.get().isException())
        return JSValue::exception();
    Handle a = Handle::adopt(arraySpeciesCreate(vm, o.get(), 0));
    if (a.get().isException())
        return JSValue::exception();
    double n = 0;
    for (std::uint32_t i = 0; i <= argc; ++i) {
        const JSValue e = i == 0 ? o.get() : args[i - 1];
        const int spread = concatSpreadable(vm, e);
        if (spread < 0)
            return JSValue::exception();
        if (!spread) {
            if (n >= kMaxLength)
                return typeError(vm, "Invalid array length");
            if (!createData(vm, a.get(), n, e))
                return JSValue::exception();
            ++n;
            continue;
        }
        double len = 0;
        if (!lengthOf(vm, e, &len))
            return JSValue::exception();
        if (n + len > kMaxLength)
            return typeError(vm, "Invalid array length");
        for (double k = 0; k < len; ++k, ++n) {
            Handle v;
            const int found = readIndex(vm, e, k, &v, true);
            if (found < 0 || (found && !createData(vm, a.get(), n, v.get())))
                return JSValue::exception();
        }
    }
    if (!finishLength(vm, a.get(), n))
        return JSValue::exception();
    return a.take();
}

JSValue arraySortGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    const JSValue compare = arg(args, argc, 0);
    if (!compare.isUndefined() && !isFunction(compare))
        return typeError(vm, "The comparison function must be either a function or undefined");
    Handle o;
    double len = 0;
    if (!thisAndLength(vm, self, &o, &len))
        return JSValue::exception();
    JSArray* temp = vm.newArray(vm.protos.array);
    Handle tempKeep = Handle::adopt(toJSValue(temp));
    for (double k = 0; k < len; ++k) {
        Handle e;
        const int found = readIndex(vm, o.get(), k, &e, true);
        if (found < 0)
            return JSValue::exception();
        if (found)
            temp->append(vm, e.take());
    }
    const std::uint32_t count = temp->length;
    JSValue r = sortDenseArray(vm, tempKeep.get(), compare);
    if (r.isException())
        return r;
    release(r);
    for (std::uint32_t j = 0; j < count; ++j) {
        if (!setIndex(vm, o.get(), double(j), temp->at(j)))
            return JSValue::exception();
    }
    for (double j = count; j < len; ++j)
        if (!deleteIndex(vm, o.get(), j))
            return JSValue::exception();
    return o.take();
}

namespace {

// What the methods written in JavaScript below call. A program cannot reach these functions.

/// Whether the value is an array (no proxy, no `arguments`): a loop over its indexes reads it as the method must.
NATIVE(scriptOwnElements)
{
    UNUSED();
    return JSValue::boolean(argc > 0 && isArray(args[0]));
}

JSValue zeros(VM& vm, std::uint32_t n)
{
    JSArray* out = n <= JSArray::kMostSmall ? smallArray(vm, n) : vm.newArray(vm.protos.array, 0, n);
    std::fill_n(out->store, n, JSValue::int32(0));
    out->length = n;
    out->packed = n;
    return toJSValue(out);
}

/// A new array of as many zeros as the array `args[0]` has elements, when `map` or `filter` of it makes a plain
/// array; else undefined. Every place is there, so a store to one is a store to an own element.
NATIVE(scriptFilledLike)
{
    UNUSED();
    if (argc == 0 || !isArray(args[0]) || !arraySpeciesPristine(vm, args[0]))
        return JSValue::undefined();
    return zeros(vm, static_cast<JSArray*>(asObject(args[0]))->length);
}

/// The same for compiled code (`Rare::direct`).
SCRIPT_JIT_ABI std::uint64_t directOwnElements(VM*, const JSValue* thisAndArgs, std::uint32_t) noexcept
{
    return JSValue::boolean(isArray(thisAndArgs[1])).bits;
}
SCRIPT_JIT_ABI std::uint64_t directFilledLike(VM* vm, const JSValue* thisAndArgs, std::uint32_t) noexcept
{
    const JSValue a = thisAndArgs[1];
    try {
        return isArray(a) && arraySpeciesPristine(*vm, a) ? zeros(*vm, static_cast<JSArray*>(asObject(a))->length).bits : JSValue::undefined().bits;
    } catch (...) {
        return 0;
    }
}

/// A new array of `args[0]` zeros.
NATIVE(scriptZeros)
{
    UNUSED();
    return zeros(vm, std::uint32_t(args[0].asInt32()));
}

/// `plainLike` of `args[1]` and `args[0]`.
NATIVE(scriptLike)
{
    UNUSED();
    return JSValue::int32(plainLike(vm, args[1], args[0]));
}

/// The array `args[0]` that `scriptFilledLike` made, cut to `args[1]` elements.
NATIVE(scriptCutTo)
{
    UNUSED();
    auto* a = static_cast<JSArray*>(asObject(args[0]));
    a->cutTo(vm, std::uint32_t(args[1].asInt32()));
    retain(args[0]);
    return args[0];
}

/// `flatMap` of `args[0]` with the arguments after it.
NATIVE(scriptFlatMapSlow)
{
    UNUSED();
    return flatMapLoop(vm, args[0], args + 1, argc - 1, reinterpret_cast<void*>(1));
}

/// What `flatMap` does with a value of the callback, `args[1]`: at the end of `args[0]`, or its elements when it is an array.
NATIVE(scriptFlat)
{
    UNUSED();
    if (flatAdd(vm, args[0], args[1]))
        return JSValue::undefined();
    JSArray* const one = vm.newArray(vm.protos.array, 0, 1);
    const Handle keep = Handle::adopt(toJSValue(one));
    retain(args[1]);
    one->append(vm, args[1]);
    double at = static_cast<JSArray*>(asObject(args[0]))->length;
    return flatten(vm, args[0], keep.get(), 1, &at, 1, nullptr) ? JSValue::undefined() : JSValue::exception();
}

/// Place `args[1]` of the array `args[0]` that `scriptFilledLike` made becomes a hole (`map` had no element for it).
NATIVE(scriptHole)
{
    UNUSED();
    auto* a = static_cast<JSArray*>(asObject(args[0]));
    const std::uint32_t k = std::uint32_t(args[1].asInt32());
    if (k < a->length) {
        const JSValue old = a->vals()[k];
        a->store[k] = JSValue::hole();
        if (k < a->packed)
            a->packed = k;
        release(old);
    }
    return JSValue::undefined();
}

}  // namespace
}  // namespace bi

SCRIPT_JIT_ABI JSArray* arrayOfZeros(VM* vm, std::uint32_t n) noexcept
{
    try {
        // (A few have a cell of the size that compiled code takes: this fills the room from which the next ones come.)
        if (n > JSArray::kSmall)
            return static_cast<JSArray*>(asObject(bi::zeros(*vm, n)));
        JSArray* const out = smallArray(*vm, n, JSArray::kSmall);
        std::fill_n(out->store, n, JSValue::int32(0));
        out->packed = n;
        return out;
    } catch (...) {
        return nullptr;
    }
}

const ArrayHelper* arrayHelperOf(FastNative native) noexcept
{
    using namespace bi;
    using W = std::uint64_t;
    static constexpr ArrayHelper own = {[](VM*, W a, W) SCRIPT_JIT_ABI noexcept -> W { return JSValue::boolean(isArray(JSValue::raw(a))).bits; }, 1, true, false, false};
    static constexpr ArrayHelper filled = {[](VM* vm, W a, W) SCRIPT_JIT_ABI noexcept -> W {
        const JSValue v = JSValue::raw(a);
        try {
            // (The usual array first, with nothing to call.)
            if (BASE_LIKELY(isObject(v) && vm->arraySpeciesEpoch == vm->globalEpoch && asObject(v)->h.shape == vm->arraySpeciesShape && asObject(v)->cls() == ObjClass::Array))
                return zeros(*vm, static_cast<JSArray*>(asObject(v))->length).bits;
        } catch (...) {
            return 0;
        }
        const JSValue all[2] = {JSValue::undefined(), v};
        return directFilledLike(vm, all, 1);
    }, 1, false, false, true, 2};
    static constexpr ArrayHelper zeroed = {[](VM* vm, W n, W) SCRIPT_JIT_ABI noexcept -> W {
        try {
            return zeros(*vm, std::uint32_t(JSValue::raw(n).asInt32())).bits;
        } catch (...) {
            return 0;
        }
    }, 1, false, false, true, 1};
    static constexpr ArrayHelper like = {[](VM* vm, W a, W ctor) SCRIPT_JIT_ABI noexcept -> W {
        return JSValue::int32(plainLike(*vm, JSValue::raw(ctor), JSValue::raw(a))).bits;
    }, 2, false, false, false};
    static constexpr ArrayHelper cut = {[](VM* vm, W a, W n) SCRIPT_JIT_ABI noexcept -> W {
        try {
            auto* const out = static_cast<JSArray*>(asObject(JSValue::raw(a)));
            const std::uint32_t to = std::uint32_t(JSValue::raw(n).asInt32());
            if (!out->ownsElems()) {
                // (In its cell, where the rest of the places stay.)
                out->length = to;
                out->packed = std::min(out->packed, to);
                return a;
            }
            out->cutTo(*vm, to);
            return a;
        } catch (...) {
            return 0;
        }
    }, 2, false, true, false};
    static constexpr ArrayHelper flat = {[](VM* vm, W out, W v) SCRIPT_JIT_ABI noexcept -> W {
        try {
            return flatAdd(*vm, JSValue::raw(out), JSValue::raw(v)) ? JSValue::undefined().bits : 0;
        } catch (...) {
            return 0;
        }
    }, 2, false, true, false};
    static constexpr ArrayHelper sized = {[](VM*, W a, W) SCRIPT_JIT_ABI noexcept -> W { return JSValue::int32(typedSizeOf(JSValue::raw(a))).bits; }, 1, false, false, false};
    static constexpr ArrayHelper alike = {[](VM* vm, W a, W n) SCRIPT_JIT_ABI noexcept -> W {
        try {
            return typedAlike(*vm, JSValue::raw(a), std::uint32_t(JSValue::raw(n).asInt32())).bits;
        } catch (...) {
            return 0;
        }
    }, 2, false, false, true};
    if (native == scriptTypedSize || native == scriptTypedAlike)
        return native == scriptTypedSize ? &sized : &alike;
    return native == scriptFlat ? &flat : native == scriptOwnElements ? &own : native == scriptFilledLike ? &filled : native == scriptCutTo ? &cut
         : native == scriptZeros ? &zeroed : native == scriptLike ? &like : nullptr;
}

namespace bi {
namespace {

/// The method of kind `args[0]` as `arrayIterateLoop` does it, for `this` in `args[1]` and the arguments after it.
NATIVE(scriptIterateSlow)
{
    UNUSED();
    return arrayIterateLoop(vm, args[1], args + 2, argc - 2, reinterpret_cast<void*>(std::intptr_t(args[0].asInt32())));
}

/// `reduce` as `arrayReduceLoop` does it, for `this` in `args[0]` and the arguments after it.
NATIVE(scriptReduceSlow)
{
    UNUSED();
    return arrayReduceLoop(vm, args[0], args + 1, argc - 1, nullptr);
}

NATIVE(scriptReduceRightSlow)
{
    UNUSED();
    return arrayReduceLoop(vm, args[0], args + 1, argc - 1, reinterpret_cast<void*>(1));
}

/// The most elements an array that JavaScript sorts has: with more, the sort looks for a way without the calls
/// (`sortByParts`), and with more than a run of `mergeSort` it merges.
constexpr std::uint32_t kScriptSort = 11;

/// Whether the elements of `v` are all there and none is undefined: an array of two to `kScriptSort` that may be changed.
bool sortsShort(JSValue v) noexcept
{
    if (!isArray(v) || (asObject(v)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)))
        return false;
    const auto* a = static_cast<const JSArray*>(asObject(v));
    if (a->length < 2 || a->length > kScriptSort)
        return false;
    for (std::uint32_t i = 0; i < a->length; ++i)
        if (const JSValue e = a->get(i); e.isHole() || e.isUndefined())
            return false;
    return true;
}

/// A new array of the elements of `args[0]`, when JavaScript may sort it (`sortsShort`); else undefined.
JSValue sortTaken(VM& vm, JSValue v)
{
    if (!sortsShort(v))
        return JSValue::undefined();
    const auto* const from = static_cast<const JSArray*>(asObject(v));
    const std::uint32_t n = from->length;
    JSArray* const out = n <= JSArray::kMostSmall ? smallArray(vm, n) : vm.newArray(vm.protos.array, 0, n);
    for (std::uint32_t i = 0; i < n; ++i)
        out->store[i] = from->get(i);
    out->length = n;
    out->repack();
    return toJSValue(out);
}
NATIVE(scriptTaken)
{
    UNUSED();
    return sortTaken(vm, args[0]);
}
SCRIPT_JIT_ABI std::uint64_t directTaken(VM* vm, const JSValue* thisAndArgs, std::uint32_t) noexcept
{
    try {
        return sortTaken(*vm, thisAndArgs[1]).bits;
    } catch (...) {
        return 0;
    }
}

/// The array `args[0]` with the elements of `args[1]`, which `sortTaken` made of it: the end of `sort`.
JSValue sortPut(VM& vm, JSValue self, JSValue sorted)
{
    auto* const to = static_cast<JSArray*>(asObject(self));
    const auto* const from = static_cast<const JSArray*>(asObject(sorted));
    if (BASE_LIKELY(isArray(self) && to->boxed() && to->length == from->length && !(to->h.flags & cellflags::kFrozen))) {
        std::copy_n(from->store, from->length, to->store);
        to->packed = from->packed;
        return self;
    }
    return sortedBack(vm, self, Vec<JSValue>(from->store, from->store + from->length), 0, 0);
}
NATIVE(scriptWrite)
{
    UNUSED();
    return sortPut(vm, args[0], args[1]);
}
SCRIPT_JIT_ABI std::uint64_t directWrite(VM* vm, const JSValue* thisAndArgs, std::uint32_t) noexcept
{
    try {
        return sortPut(*vm, thisAndArgs[1], thisAndArgs[2]).bits;
    } catch (...) {
        return 0;
    }
}

/// Whether the value is a proxy.
NATIVE(scriptIsProxy)
{
    UNUSED();
    return JSValue::boolean(isObject(args[0]) && asObject(args[0])->cls() == ObjClass::Proxy);
}

/// IsArray, which throws for a revoked proxy.
NATIVE(scriptIsList)
{
    UNUSED();
    JSValue v = args[0];
    while (const ProxyState* const ps = isObject(v) ? proxyOf(asObject(v)) : nullptr) {
        if (!isObject(ps->handler))
            return vm.throwError(ErrorCode::TypeError, "Cannot perform 'IsArray' on a proxy that has been revoked");
        v = ps->target;
    }
    return JSValue::boolean(isArrayExotic(v));
}

/// ToLength of what is no int32 from 0 on.
NATIVE(scriptToLength)
{
    UNUSED();
    double d = 0;
    if (!toNumber(vm, args[0], &d))
        return JSValue::exception();
    d = d != d ? 0 : std::trunc(d);
    return JSValue::boxNumber(d <= 0 ? 0 : std::min(d, 9007199254740991.0));
}

/// ArraySpeciesCreate(O, `args[1]`) for an `O` with the constructor `args[0]`; of an `O` that is no array, undefined.
NATIVE(scriptMade)
{
    UNUSED();
    retain(args[0]);
    return arrayFromConstructor(vm, args[0], args[1].asNumber());
}

/// CreateDataPropertyOrThrow(`args[0]`, `args[1]`, `args[2]`).
NATIVE(scriptPut)
{
    UNUSED();
    return createData(vm, args[0], args[1].asNumber(), args[2]) ? JSValue::undefined() : JSValue::exception();
}
/// The same for compiled code, of the next element of an array or one it has a place for.
SCRIPT_JIT_ABI std::uint64_t directPut(VM* vm, const JSValue* thisAndArgs, std::uint32_t) noexcept
{
    const JSValue a = thisAndArgs[1], i = thisAndArgs[2];
    if (!i.isInt32() || !isArray(a) || asObject(a)->h.shape != vm->arraySpeciesShape || (asObject(a)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)))
        return 0;
    auto* const arr = static_cast<JSArray*>(asObject(a));
    const std::uint32_t k = std::uint32_t(i.asInt32());
    try {
        if (k == arr->length)
            arr->append(*vm, thisAndArgs[3]);
        else if (k < arr->length)
            arr->put(*vm, k, thisAndArgs[3]);
        else
            return 0;
        return JSValue::undefined().bits;
    } catch (...) {
        return 0;
    }
}

/// `sort` as `arraySortLoop` does it, for `this` in `args[0]` and the comparison after it.
NATIVE(scriptSortSlow)
{
    UNUSED();
    return arraySortLoop(vm, args[0], args + 1, argc - 1, nullptr);
}

/// `Array.from` with `this` in `args[0]` and its two arguments after it.
NATIVE(scriptFromSlow)
{
    UNUSED();
    return arrayFrom(vm, args[0], args + 1, 2, nullptr);
}

/// `at` of `args[0]` with the index `args[1]`.
NATIVE(scriptAtSlow)
{
    UNUSED();
    return arrayAtGeneric(vm, args[0], args + 1, 1, nullptr);
}

/// The methods that call back for each element, in JavaScript, for an array that is worth it (`takesScript`):
/// compiled code runs the loop and the call of the callback, with no native frame between them (the native loop
/// pays about 355 instructions for each element). A program never sees these functions: the native methods are what
/// the array prototype has, and they hand a call on. Each does what the language says for an array and a callback
/// without a `this` of its own; anything else goes back to the native loop. An element is read before it is asked
/// for (`v !== void 0 || k in this`): for an object that is no proxy that is the same, but for a getter that
/// takes its own element away and gives undefined. `map` and `filter` write to
/// places that are there (zeros), so no setter of a prototype is asked; a place `map` has no element for is made
/// a hole. The names `own`, `filled`, `cut`, `slow`, `slowReduce`, `hole` and `flat` are the natives above. `reduce` is there
/// twice: with a start value (two arguments), and without one. (No `delete` and no `arguments`: the
/// loops are run in place in their callers, merge_inline.cpp.)
/// Those of a proxy ask it for all the language asks for, in its order, so compiled code calls the traps. `proxy`, `list`,
/// `size`, `made` and `put` are natives above too.
const struct
{
    const char* name;
    std::uint32_t helpers;  ///< a bit for each of `kHelpers` that the text names
    std::string_view text;
} kArrayCallbacks[] = {
    {"forEach", 9, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !own(this))
        return slow(0, this, callback, thisArg);
    const len = this.length;
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if (v !== void 0 || k in this)
            callback(v, k, this);
    }
})JS"},
    {"map", 42, R"JS(function (callback, thisArg = void 0) {
    let out;
    if (thisArg !== void 0 || typeof callback !== 'function' || (out = filled(this)) === void 0)
        return slow(1, this, callback, thisArg);
    const len = this.length;
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if (v !== void 0 || k in this)
            out[k] = callback(v, k, this);
        else
            hole(out, k);
    }
    return out;
})JS"},
    {"filter", 14, R"JS(function (callback, thisArg = void 0) {
    let out;
    if (thisArg !== void 0 || typeof callback !== 'function' || (out = filled(this)) === void 0)
        return slow(2, this, callback, thisArg);
    const len = this.length;
    let to = 0;
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if ((v !== void 0 || k in this) && callback(v, k, this))
            out[to++] = v;
    }
    return cut(out, to);
})JS"},
    {"some", 9, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !own(this))
        return slow(3, this, callback, thisArg);
    const len = this.length;
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if ((v !== void 0 || k in this) && callback(v, k, this))
            return true;
    }
    return false;
})JS"},
    {"every", 9, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !own(this))
        return slow(4, this, callback, thisArg);
    const len = this.length;
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if ((v !== void 0 || k in this) && !callback(v, k, this))
            return false;
    }
    return true;
})JS"},
    {"find", 9, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !own(this))
        return slow(5, this, callback, thisArg);
    const len = this.length;
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if (callback(v, k, this))
            return v;
    }
})JS"},
    {"findIndex", 9, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !own(this))
        return slow(6, this, callback, thisArg);
    const len = this.length;
    for (let k = 0; k < len; k++) {
        if (callback(this[k], k, this))
            return k;
    }
    return -1;
})JS"},
    {"findLast", 9, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !own(this))
        return slow(7, this, callback, thisArg);
    for (let k = this.length - 1; k >= 0; k--) {
        const v = this[k];
        if (callback(v, k, this))
            return v;
    }
})JS"},
    {"findLastIndex", 9, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !own(this))
        return slow(8, this, callback, thisArg);
    for (let k = this.length - 1; k >= 0; k--) {
        if (callback(this[k], k, this))
            return k;
    }
    return -1;
})JS"},
    {"reduce", 17, R"JS(function (callback, initial) {
    if (typeof callback !== 'function' || !own(this))
        return slowReduce(this, callback, initial);
    const len = this.length;
    let acc = initial;
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if (v !== void 0 || k in this)
            acc = callback(acc, v, k, this);
    }
    return acc;
})JS"},
    // (With no start value: the first element is it. An array that has none goes to the native loop.)
    {"reduce", 17, R"JS(function (callback) {
    if (typeof callback !== 'function' || !own(this) || this.length === 0)
        return slowReduce(this, callback);
    const len = this.length;
    let acc = this[0];
    if (acc === void 0)
        return slowReduce(this, callback);
    for (let k = 1; k < len; k++) {
        const v = this[k];
        if (v !== void 0 || k in this)
            acc = callback(acc, v, k, this);
    }
    return acc;
})JS"},
    // `Array.from` of an object that is not iterable, with a function (`Array.from({ length: n }, f)`).
    {"from", 98368, R"JS(function (items, callback) {
    let len;
    if (typeof callback !== 'function' || (len = like(items, this)) < 0)
        return slowFrom(this, items, callback);
    const out = zeros(len);
    for (let k = 0; k < len; k++)
        out[k] = callback(items[k], k);
    return out;
})JS"},
    // (From here on: of a proxy, from `kOfProxy`. The bits: 8 slow, 16 slowReduce, 128 proxy, 256 list, 512 size, 1024 made, 2048 put.)
    {"forEach", 648, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !proxy(this))
        return slow(0, this, callback, thisArg);
    let len = this.length;
    if (typeof len !== 'number' || len !== (len | 0) || len < 0)
        len = size(len);
    for (let k = 0; k < len; k++) {
        if (k in this)
            callback(this[k], k, this);
    }
})JS"},
    {"map", 3976, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !proxy(this))
        return slow(1, this, callback, thisArg);
    let len = this.length;
    if (typeof len !== 'number' || len !== (len | 0) || len < 0)
        len = size(len);
    const out = made(list(this) ? this.constructor : void 0, len);
    for (let k = 0; k < len; k++) {
        if (k in this)
            put(out, k, callback(this[k], k, this));
    }
    return out;
})JS"},
    {"filter", 3976, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !proxy(this))
        return slow(2, this, callback, thisArg);
    let len = this.length;
    if (typeof len !== 'number' || len !== (len | 0) || len < 0)
        len = size(len);
    const out = made(list(this) ? this.constructor : void 0, 0);
    let to = 0;
    for (let k = 0; k < len; k++) {
        if (k in this) {
            const v = this[k];
            if (callback(v, k, this))
                put(out, to++, v);
        }
    }
    return out;
})JS"},
    {"some", 648, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !proxy(this))
        return slow(3, this, callback, thisArg);
    let len = this.length;
    if (typeof len !== 'number' || len !== (len | 0) || len < 0)
        len = size(len);
    for (let k = 0; k < len; k++) {
        if (k in this && callback(this[k], k, this))
            return true;
    }
    return false;
})JS"},
    {"every", 648, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !proxy(this))
        return slow(4, this, callback, thisArg);
    let len = this.length;
    if (typeof len !== 'number' || len !== (len | 0) || len < 0)
        len = size(len);
    for (let k = 0; k < len; k++) {
        if (k in this && !callback(this[k], k, this))
            return false;
    }
    return true;
})JS"},
    {"find", 648, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !proxy(this))
        return slow(5, this, callback, thisArg);
    let len = this.length;
    if (typeof len !== 'number' || len !== (len | 0) || len < 0)
        len = size(len);
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if (callback(v, k, this))
            return v;
    }
})JS"},
    {"findIndex", 648, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !proxy(this))
        return slow(6, this, callback, thisArg);
    let len = this.length;
    if (typeof len !== 'number' || len !== (len | 0) || len < 0)
        len = size(len);
    for (let k = 0; k < len; k++) {
        if (callback(this[k], k, this))
            return k;
    }
    return -1;
})JS"},
    {"reduce", 656, R"JS(function (callback, initial) {
    if (typeof callback !== 'function' || !proxy(this))
        return slowReduce(this, callback, initial);
    let len = this.length;
    if (typeof len !== 'number' || len !== (len | 0) || len < 0)
        len = size(len);
    let acc = initial;
    for (let k = 0; k < len; k++) {
        if (k in this)
            acc = callback(acc, this[k], k, this);
    }
    return acc;
})JS"},
    // Of `Array.from`: of what iterates as made, and of an iterator with its `next`.
    // (`len`: what `items` has as it begins. The callback can add to it and take from it.)
    {"from", 2116, R"JS(function (items, callback, len) {
    const out = zeros(len);
    let k = 0;
    for (const v of items) {
        const made = callback(v, k);
        if (k < len)
            out[k] = made;
        else
            put(out, k, made);
        k++;
    }
    return k < len ? cut(out, k) : out;
})JS"},
    {"from", 2048, R"JS(function (iterator, next, callback) {
    const out = [];
    let k = 0;
    for (const v of given(iterator, next)) {
        put(out, k, callback === void 0 ? v : callback(v, k));
        k++;
    }
    return out;
})JS"},
    // (`mergeSort` for one run, comparison for comparison: what the first calls sort in C++ and the later ones here is
    // the same for a comparison that contradicts itself too. In a copy: what it does to the array is lost.)
    {"sort", 28672, R"JS(function (compare) {
    let a;
    if (typeof compare !== 'function' || (a = taken(this)) === void 0)
        return slowSort(this, compare);
    const len = a.length;
    let end = 1;
    if (+compare(a[1], a[0]) < 0) {
        while (++end < len && +compare(a[end], a[end - 1]) < 0);
        for (let i = 0, k = end - 1; i < k; i++, k--) {
            const v = a[i];
            a[i] = a[k];
            a[k] = v;
        }
    } else {
        while (++end < len && !(+compare(a[end], a[end - 1]) < 0));
    }
    for (; end < len; end++) {
        const v = a[end];
        let low = 0, high = end;
        while (low < high) {
            const half = low + high >> 1;
            if (+compare(v, a[half]) < 0)
                high = half;
            else
                low = half + 1;
        }
        for (let k = end; k > low; k--)
            a[k] = a[k - 1];
        a[low] = v;
    }
    return write(this, a);
})JS"},
    // (`mergeSort` with `mergeRuns`, comparison for comparison as well, over an array nobody else has: `mergeInScript`. What the
    // functions share they are given: optimized code knows the arguments of a call, but not what a captured variable holds.)
    {"sort", 0, R"JS(function (a, compare) {
    const n = a.length, starts = [], sizes = [], powers = [], scratch = [];
    function front(compare, t, lo, hi, v, below) {
        for (let step = 1; lo < hi; step *= 2) {
            const at = lo + (step < hi - lo ? step : hi - lo) - 1;
            if (below ? !(+compare(t[at], v) < 0) : +compare(v, t[at]) < 0) {
                hi = at;
                break;
            }
            lo = at + 1;
        }
        while (lo < hi) {
            const half = lo + (hi - lo >> 1);
            if (below ? +compare(t[half], v) < 0 : !(+compare(v, t[half]) < 0))
                lo = half + 1;
            else
                hi = half;
        }
        return lo;
    }
    function back(compare, t, lo, hi, v, above) {
        for (let step = 1; lo < hi; step *= 2) {
            const at = hi - (step < hi - lo ? step : hi - lo);
            if (above ? !(+compare(v, t[at]) < 0) : +compare(t[at], v) < 0) {
                lo = at + 1;
                break;
            }
            hi = at;
        }
        while (lo < hi) {
            const half = lo + (hi - lo >> 1);
            if (above ? +compare(v, t[half]) < 0 : !(+compare(t[half], v) < 0))
                hi = half;
            else
                lo = half + 1;
        }
        return lo;
    }
    function merge(compare, a, scratch, first, mid, last) {
        first = front(compare, a, first, mid, a[mid], false);
        if (first === mid)
            return;
        last = back(compare, a, mid, last, a[mid - 1], false);
        const left = mid - first, right = last - mid;
        let many = 0, was = false;
        if (left <= right) {
            for (let i = 0; i < left; i++)
                scratch[i] = a[first + i];
            let i = 0, k = mid, to = first;
            while (i < left && k < last) {
                const second = +compare(a[k], scratch[i]) < 0;
                a[to++] = second ? a[k++] : scratch[i++];
                many = second === was ? many + 1 : 1;
                was = second;
                if (many < 7)
                    continue;
                many = 0;
                if (second && k < last) {
                    const end = front(compare, a, k, last, scratch[i], true);
                    while (k < end)
                        a[to++] = a[k++];
                } else if (!second && i < left) {
                    const end = front(compare, scratch, i, left, a[k], false);
                    while (i < end)
                        a[to++] = scratch[i++];
                }
            }
            while (i < left)
                a[to++] = scratch[i++];
        } else {
            for (let i = 0; i < right; i++)
                scratch[i] = a[mid + i];
            let i = mid, k = right, to = last;
            while (i > first && k > 0) {
                const before = +compare(scratch[k - 1], a[i - 1]) < 0;
                a[--to] = before ? a[--i] : scratch[--k];
                many = before === was ? many + 1 : 1;
                was = before;
                if (many < 7)
                    continue;
                many = 0;
                if (before && i > first) {
                    const from = back(compare, a, first, i, scratch[k - 1], true);
                    while (i > from)
                        a[--to] = a[--i];
                } else if (!before && k > 0) {
                    const from = back(compare, scratch, 0, k, a[i - 1], false);
                    while (k > from)
                        a[--to] = scratch[--k];
                }
            }
            while (k > 0)
                a[--to] = scratch[--k];
        }
    }
    function mergeLast(compare, a, scratch, starts, sizes, powers) {
        const start = starts.pop(), size = sizes.pop(), under = starts.length - 1;
        powers.pop();
        merge(compare, a, scratch, starts[under], start, start + size);
        sizes[under] += size;
    }
    for (let at = 0; at < n;) {
        let end = at + 1;
        if (end < n) {
            if (+compare(a[end], a[at]) < 0) {
                while (++end < n && +compare(a[end], a[end - 1]) < 0);
                for (let i = at, k = end - 1; i < k; i++, k--) {
                    const v = a[i];
                    a[i] = a[k];
                    a[k] = v;
                }
            } else {
                while (++end < n && !(+compare(a[end], a[end - 1]) < 0));
            }
        }
        for (const to = n - at < 24 ? n : at + 24; end < to; end++) {
            const v = a[end];
            let low = at, high = end;
            while (low < high) {
                const half = low + (high - low >> 1);
                if (+compare(v, a[half]) < 0)
                    high = half;
                else
                    low = half + 1;
            }
            for (let k = end; k > low; k--)
                a[k] = a[k - 1];
            a[low] = v;
        }
        const size = end - at;
        let last = starts.length - 1;
        if (last >= 0) {
            let power = 0, x = 2 * starts[last] + sizes[last], y = x + sizes[last] + size;
            for (;;) {
                ++power;
                if (x >= n) {
                    x -= n;
                    y -= n;
                } else if (y >= n) {
                    break;
                }
                x *= 2;
                y *= 2;
            }
            while (last > 0 && powers[last - 1] > power) {
                mergeLast(compare, a, scratch, starts, sizes, powers);
                last--;
            }
            powers[last] = power;
        }
        starts.push(at);
        sizes.push(size);
        powers.push(0);
        at = end;
    }
    while (starts.length > 1)
        mergeLast(compare, a, scratch, starts, sizes, powers);
})JS"},
    // (As `reduce`, twice. The bits: 1 own, 131072 slowReduceRight.)
    {"reduceRight", 131073, R"JS(function (callback, initial) {
    if (typeof callback !== 'function' || !own(this))
        return slowReduceRight(this, callback, initial);
    let acc = initial;
    for (let k = this.length - 1; k >= 0; k--) {
        const v = this[k];
        if (v !== void 0 || k in this)
            acc = callback(acc, v, k, this);
    }
    return acc;
})JS"},
    {"reduceRight", 131073, R"JS(function (callback) {
    if (typeof callback !== 'function' || !own(this) || this.length === 0)
        return slowReduceRight(this, callback);
    let k = this.length - 1, acc = this[k];
    if (acc === void 0)
        return slowReduceRight(this, callback);
    while (--k >= 0) {
        const v = this[k];
        if (v !== void 0 || k in this)
            acc = callback(acc, v, k, this);
    }
    return acc;
})JS"},
    // (Only run in place in its caller. The bits: 1 own, 262144 slowAt.)
    {"at", 262145, R"JS(function (index) {
    if (typeof index !== 'number' || index !== (index | 0) || !own(this))
        return slowAt(this, index);
    const len = this.length;
    const k = index < 0 ? len + index : index;
    if (k >= 0 && k < len)
        return this[k];
})JS"},
    // (The bits: 2 filled, 4 cut, 524288 slowFlatMap, 1048576 flat.)
    {"flatMap", 1572870, R"JS(function (callback, thisArg = void 0) {
    let out;
    if (thisArg !== void 0 || typeof callback !== 'function' || (out = filled(this)) === void 0)
        return slowFlatMap(this, callback, thisArg);
    const len = this.length;
    cut(out, 0);
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if (v !== void 0 || k in this)
            flat(out, callback(v, k, this));
    }
    return out;
})JS"},
    // (From here on: of a typed array. The bits: 2097152 sized, 4194304 alike, 8388608 shorter, 16777216 slowTyped, 33554432 slowTypedReduce.)
    {"forEach", 18874368, R"JS(function (callback, thisArg = void 0) {
    let len;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTyped(0, this, callback, thisArg);
    for (let k = 0; k < len; k++) {
        callback(this[k], k, this);
    }
})JS"},
    {"map", 23068672, R"JS(function (callback, thisArg = void 0) {
    let len, out;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0 || (out = alike(this, len)) === void 0)
        return slowTyped(1, this, callback, thisArg);
    for (let k = 0; k < len; k++) {
        out[k] = callback(this[k], k, this);
    }
    return out;
})JS"},
    {"filter", 31457280, R"JS(function (callback, thisArg = void 0) {
    let len, out;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0 || (out = alike(this, len)) === void 0)
        return slowTyped(2, this, callback, thisArg);
    let n = 0, lost = false;  // (`lost`: a callback made the array shorter, and what was there is no BigInt)
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if (callback(v, k, this)) {
            if (v === void 0 && typeof out[0] === 'bigint')
                lost = true;
            else
                out[n] = v;
            n++;
        }
    }
    return shorter(this, out, n, lost);
})JS"},
    {"some", 18874368, R"JS(function (callback, thisArg = void 0) {
    let len;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTyped(3, this, callback, thisArg);
    for (let k = 0; k < len; k++) {
        if (callback(this[k], k, this))
            return true;
    }
    return false;
})JS"},
    {"every", 18874368, R"JS(function (callback, thisArg = void 0) {
    let len;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTyped(4, this, callback, thisArg);
    for (let k = 0; k < len; k++) {
        if (!callback(this[k], k, this))
            return false;
    }
    return true;
})JS"},
    {"find", 18874368, R"JS(function (callback, thisArg = void 0) {
    let len;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTyped(5, this, callback, thisArg);
    for (let k = 0; k < len; k++) {
        const v = this[k];
        if (callback(v, k, this))
            return v;
    }
})JS"},
    {"findIndex", 18874368, R"JS(function (callback, thisArg = void 0) {
    let len;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTyped(6, this, callback, thisArg);
    for (let k = 0; k < len; k++) {
        if (callback(this[k], k, this))
            return k;
    }
    return -1;
})JS"},
    {"findLast", 18874368, R"JS(function (callback, thisArg = void 0) {
    let len;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTyped(7, this, callback, thisArg);
    for (let k = len - 1; k >= 0; k--) {
        const v = this[k];
        if (callback(v, k, this))
            return v;
    }
})JS"},
    {"findLastIndex", 18874368, R"JS(function (callback, thisArg = void 0) {
    let len;
    if (thisArg !== void 0 || typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTyped(8, this, callback, thisArg);
    for (let k = len - 1; k >= 0; k--) {
        if (callback(this[k], k, this))
            return k;
    }
    return -1;
})JS"},
    {"reduce", 35651584, R"JS(function (callback, initial) {
    let len;
    if (typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTypedReduce(0, this, callback, initial);
    let acc = initial;
    for (let k = 0; k < len; k++)
        acc = callback(acc, this[k], k, this);
    return acc;
})JS"},
    {"reduce", 35651584, R"JS(function (callback) {
    let len;
    if (typeof callback !== 'function' || (len = sized(this)) < 1)
        return slowTypedReduce(0, this, callback);
    let acc = this[0];
    for (let k = 1; k < len; k++)
        acc = callback(acc, this[k], k, this);
    return acc;
})JS"},
    {"reduceRight", 35651584, R"JS(function (callback, initial) {
    let len;
    if (typeof callback !== 'function' || (len = sized(this)) < 0)
        return slowTypedReduce(1, this, callback, initial);
    let acc = initial;
    for (let k = len - 1; k >= 0; k--)
        acc = callback(acc, this[k], k, this);
    return acc;
})JS"},
    {"reduceRight", 35651584, R"JS(function (callback) {
    let len;
    if (typeof callback !== 'function' || (len = sized(this)) < 1)
        return slowTypedReduce(1, this, callback);
    let acc = this[len - 1];
    for (let k = len - 2; k >= 0; k--)
        acc = callback(acc, this[k], k, this);
    return acc;
})JS"},
    // (From here on: of a Set and a Map. The bits: 67108864 walks, which says that the loop goes along the table itself, 134217728 slowEach.)
    {"forEach", 201326592, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !walks(false, this))
        return slowEach(false, this, callback, thisArg);
    for (const v of this)
        callback(v, v, this);
})JS"},
    {"forEach", 201326592, R"JS(function (callback, thisArg = void 0) {
    if (thisArg !== void 0 || typeof callback !== 'function' || !walks(true, this))
        return slowEach(true, this, callback, thisArg);
    for (const v of this)
        callback(v[1], v[0], this);
})JS"},
    // (`from` of a typed array, `out`, with a function.)
    {"from", 0, R"JS(function (out, items, callback, len) {
    for (let k = 0; k < len; k++)
        out[k] = callback(items[k], k);
    return out;
})JS"},
};
static_assert(std::size(kArrayCallbacks) == std::extent_v<decltype(VM::scriptCallbacks)>);

/// Method `index` of `kArrayCallbacks` as a function the VM keeps, made at its first use as a stub: nothing is parsed
/// until the stub is called (`lazyBuiltin`).
JSValue scriptCallback(VM& vm, std::size_t index)
{
    if (vm.scriptCallbacks[index].isUndefined()) {
        static constexpr const char16_t* kNames[] = {u"own",  u"filled", u"cut",  u"slow", u"slowReduce", u"hole",  u"zeros",   u"proxy",
                                                     u"list", u"size",   u"made", u"put",  u"taken",      u"write", u"slowSort", u"like", u"slowFrom", u"slowReduceRight",
                                                     u"slowAt", u"slowFlatMap", u"flat", u"sized", u"alike", u"shorter", u"slowTyped", u"slowTypedReduce", u"walks", u"slowEach"};
        constexpr int kHelpers = int(std::size(kNames));
        const FastNative natives[kHelpers] = {scriptOwnElements, scriptFilledLike, scriptCutTo, scriptIterateSlow, scriptReduceSlow,
                                              scriptHole,        scriptZeros,      scriptIsProxy, scriptIsList,    scriptToLength,
                                              scriptMade,        scriptPut,        scriptTaken, scriptWrite,       scriptSortSlow,
                                              scriptLike,        scriptFromSlow,   scriptReduceRightSlow, scriptAtSlow, scriptFlatMapSlow, scriptFlat,
                                              scriptTypedSize,   scriptTypedAlike, scriptTypedShorter, scriptTypedSlow,  scriptTypedReduceSlow,
                                              kTableHelpers[0],  kTableHelpers[1]};
        static_assert(kHelpers == int(std::extent_v<decltype(VM::scriptHelpers)>));
        Vec<String> names;
        Box* given[kHelpers];
        std::uint32_t n = 0;
        for (int i = 0; i < kHelpers; ++i) {
            if (!(kArrayCallbacks[index].helpers & (1 << i)))
                continue;
            if (vm.scriptHelpers[i].isUndefined()) {
                JSFunction* const f = vm.newNativeFunction(vm.protos.function, natives[i], nullptr, nullptr, 0);
                f->rare()->direct = i == 0    ? directOwnElements
                                    : i == 1  ? directFilledLike
                                    : i == 11 ? directPut
                                    : i == 12 ? directTaken
                                    : i == 13 ? directWrite
                                              : nullptr;
                vm.scriptHelpers[i] = toJSValue(f);
            }
            names.emplace_back(kNames[i]);
            given[n++] = vm.newBox(vm.scriptHelpers[i]);
        }
        const auto file = std::make_shared<const String>(u"<array>");
        const std::size_t m = index;
        const std::uint16_t params = m == 10 || m == kSort || m == kReduceRight + 1 || m == kAt || m == kTypedReduce + 1 || m == kTypedReduce + 3 ? 1 : m == kFromIterable || m == kFromIterable + 1 ? 3 : m == kTypedFrom ? 4 : 2;
        CodeBlock* code = lazyBuiltin(vm, kArrayCallbacks[m].text, file, kArrayCallbacks[m].name, 1, params, names);
        vm.scriptCallbacks[m] = toJSValue(vm.newFunction(vm.protos.function, code, given, n));
        vm.releaseCode(code);  // the function has its own count
        for (std::uint32_t i = 0; i < n; ++i)
            detail::decRef(reinterpret_cast<CellPtr>(given[i]));
    }
    return vm.scriptCallbacks[index];
}

/// 1 as the engine runs; in a build with the environment switches, SCRIPT_VM_SCRIPTCB=0 leaves every call to the native
/// loops and 2 gives every call the JavaScript loop can do to it, whatever the length and from the first call.
int scriptLoopMode()
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const int mode = [] {
        const char* e = std::getenv("SCRIPT_VM_SCRIPTCB");
        return e ? e[0] - '0' : 1;
    }();
    return mode;
#else
    return 1;
#endif
}

}  // namespace

bool worthScript(VM& vm, double length)
{
    constexpr std::uint32_t kScriptFrom = 8, kScriptAfter = 4096;
    if (scriptLoopMode() != 1)
        return scriptLoopMode() == 2;
    if (vm.callbackElements < kScriptAfter) {
        vm.callbackElements += length < kScriptAfter ? std::uint32_t(length) : kScriptAfter;
        return false;
    }
    return length >= kScriptFrom;
}

namespace {

/// Whether the JavaScript loop takes a call: `self` is an array of `kScriptFrom` elements or more, `args[0]` is a
/// function, and the native loops of this VM have done `kScriptAfter` elements before (`worthScript`: a program that
/// does little compiles nothing). `plainResult`: `map` and `filter`, which the JavaScript loop does when the result is a plain array.
bool takesScript(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc, bool plainResult)
{
    if (argc == 0 || !isArray(self) || !isFunction(args[0]))
        return false;
    if (scriptLoopMode() == 0)
        return false;
    if (scriptLoopMode() == 2)
        return !plainResult || arraySpeciesPristine(vm, self);
    return worthScript(vm, static_cast<JSArray*>(asObject(self))->length) && (!plainResult || arraySpeciesPristine(vm, self));
}

/// Whether the JavaScript loop for a proxy takes a call. (How long it is only its trap can say.)
bool takesProxy(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc)
{
    return argc && isObject(self) && asObject(self)->cls() == ObjClass::Proxy && isFunction(args[0]) && worthScript(vm, 8);
}

/// The rounds of a loop that stands for a method count for its caller too, whose optimized code runs the loop in place.
void countRounds(VM& vm, std::uint32_t rounds) noexcept
{
    if (vm.frameTop == vm.frameBase)
        return;
    CodeBlock* const caller = vm.frameTop[-1].code;
    if (caller->tier1 && !caller->tier2)
        caller->tier2Counter -= std::min<std::int32_t>(std::max(caller->tier2Counter - 1, 0), std::int32_t(rounds));
}

/// forEach, map, filter, some, every, find, findIndex, findLast, findLastIndex: the kind is in `data`.
NATIVE(arrayIterate)
{
    const std::intptr_t kind = reinterpret_cast<std::intptr_t>(data);
    if (kind <= 6 && (argc < 2 || args[1].isUndefined()) && takesProxy(vm, self, args, argc))
        return vm.call(scriptCallback(vm, kOfProxy + std::size_t(kind)), self, args, 1);
    if (argc && isArray(self) && asObject(self)->cls() == ObjClass::Array && !static_cast<JSArray*>(asObject(self))->length && isFunction(args[0]) &&
        ((kind != 1 && kind != 2) || arraySpeciesPristine(vm, self))) {  // (no elements: often the list of what is seldom there)
        const JSValue none[9] = {JSValue::undefined(), JSValue::undefined(), JSValue::undefined(), JSValue::boolean(false), JSValue::boolean(true),
                                 JSValue::undefined(), JSValue::int32(-1),   JSValue::undefined(), JSValue::int32(-1)};
        return kind == 1 || kind == 2 ? zeros(vm, 0) : none[kind];
    }
    if ((argc < 2 || args[1].isUndefined()) && takesScript(vm, self, args, argc, kind == 1 || kind == 2)) {
        countRounds(vm, static_cast<JSArray*>(asObject(self))->length);
        return vm.call(scriptCallback(vm, std::size_t(kind)), self, args, 1);
    }
    return arrayIterateLoop(vm, self, args, argc, data);
}

/// reduce, and with `data` reduceRight.
NATIVE(arrayReduce)
{
    if (!data && argc >= 2 && takesProxy(vm, self, args, argc))
        return vm.call(scriptCallback(vm, kOfProxy + 7), self, args, 2);
    if (!data && takesScript(vm, self, args, argc, false)) {
        countRounds(vm, static_cast<JSArray*>(asObject(self))->length);
        return argc >= 2 ? vm.call(scriptCallback(vm, 9), self, args, 2) : vm.call(scriptCallback(vm, 10), self, args, 1);
    }
    if (data && takesScript(vm, self, args, argc, false)) {
        countRounds(vm, static_cast<JSArray*>(asObject(self))->length);
        return argc >= 2 ? vm.call(scriptCallback(vm, kReduceRight), self, args, 2) : vm.call(scriptCallback(vm, kReduceRight + 1), self, args, 1);
    }
    return arrayReduceLoop(vm, self, args, argc, data);
}

NATIVE(arrayFlatGeneric)
{
    if (data && (argc < 2 || args[1].isUndefined()) && takesScript(vm, self, args, argc, true)) {
        countRounds(vm, static_cast<JSArray*>(asObject(self))->length);
        return vm.call(scriptCallback(vm, kFlatMap), self, args, 1);
    }
    return flatMapLoop(vm, self, args, argc, data);
}

}  // namespace

JSValue typedFromInScript(VM& vm, JSValue out, JSValue items, JSValue callback, JSValue length)
{
    countRounds(vm, std::uint32_t(length.asInt32()));
    const JSValue given[4] = {out, items, callback, length};
    return vm.call(scriptCallback(vm, kTypedFrom), JSValue::undefined(), given, 4);
}

JSValue tableInScript(VM& vm, bool isMap, std::uint32_t entries, JSValue self, const JSValue* args)
{
    if (!worthScript(vm, entries))
        return JSValue::hole();
    countRounds(vm, entries);
    return vm.call(scriptCallback(vm, kOfTable + isMap), self, args, 1);
}

JSValue typedInScript(VM& vm, std::intptr_t kind, JSValue self, const JSValue* args, std::uint32_t argc)
{
    // (`kind`: as in `arrayIterate`; 9 reduce, 10 reduceRight.)
    const JSTypedArray* const t = argc && isFunction(args[0]) ? typedArrayOf(self) : nullptr;
    if (!t || (kind < 9 && argc > 1 && !args[1].isUndefined()) || scriptLoopMode() == 0 || !worthScript(vm, t->length))
        return JSValue::hole();
    countRounds(vm, t->length);
    if (kind < 9)
        return vm.call(scriptCallback(vm, kOfTyped + std::size_t(kind)), self, args, 1);
    const std::uint32_t given = argc > 1 ? 2 : 1;
    return vm.call(scriptCallback(vm, kTypedReduce + std::size_t(kind - 9) * 2 + (given == 1)), self, args, given);
}

int mergeInScript(VM& vm, Vec<JSValue>& items, JSValue compare)
{
    const std::uint32_t n = std::uint32_t(items.size());
    const auto* const f = static_cast<const JSFunction*>(asObject(compare));
    if (n <= kScriptSort || n > 1u << 26 || (f->flags & JSFunction::kNative) || !worthScript(vm, 8.0 * n))
        return 0;
    // (Of the first comparison only, which then runs in place, `mergeOnce`: a call is no faster than the one from C++.)
    if (!vm.mergedCompare)
        vm.mergedCompare = f->code->rootUid;
    if (vm.mergedCompare != f->code->rootUid)
        return 0;
    JSArray* const list = vm.newArray(vm.protos.array, 0, n);
    const Handle keep = Handle::adopt(toJSValue(list));
    for (std::uint32_t i = 0; i < n; ++i)
        retain(list->store[i] = items[i]);
    list->length = n;
    list->repack();
    const JSValue args[2] = {keep.get(), compare};
    if (vm.call(scriptCallback(vm, kMerge), JSValue::undefined(), args, 2).isException())
        return -1;
    // (The same values in another order: `items` keeps its counts.)
    for (std::uint32_t i = 0; i < n; ++i)
        items[i] = list->get(i);
    return 1;
}

NATIVE(arraySort)
{
    if (argc && isFunction(args[0]) && scriptLoopMode() && sortsShort(self) && !numericComparator(args[0]) &&
        worthScript(vm, 8 * static_cast<JSArray*>(asObject(self))->length))
        return vm.call(scriptCallback(vm, kSort), self, args, 1);
    return arraySortLoop(vm, self, args, argc, data);
}

void installArrayCallbacks(VM& vm)
{
    JSObject* ap = vm.protos.array;
    struct Entry
    {
        const char* name;
        std::intptr_t kind;
    };
    for (const Entry& e : {Entry{"forEach", 0}, Entry{"map", 1}, Entry{"filter", 2}, Entry{"some", 3}, Entry{"every", 4},
                           Entry{"find", 5}, Entry{"findIndex", 6}, Entry{"findLast", 7}, Entry{"findLastIndex", 8}})
        method(vm, ap, e.name, arrayIterate, 1, reinterpret_cast<void*>(e.kind));
    if (JSObject* ctor = isObject(vm.arrayConstructor) ? asObject(vm.arrayConstructor) : nullptr) {
        method(vm, static_cast<JSFunction*>(ctor), "from", arrayFrom, 1);
        method(vm, static_cast<JSFunction*>(ctor), "of", arrayOf, 0);
    }
    method(vm, ap, "at", arrayAtGeneric, 1);
    method(vm, ap, "toReversed", arrayToReversedGeneric, 0);
    method(vm, ap, "with", arrayWithGeneric, 2);
    method(vm, ap, "toSpliced", arrayToSplicedGeneric, 2);
    method(vm, ap, "toSorted", arrayToSortedGeneric, 1);
    method(vm, ap, "flat", arrayFlatGeneric, 0, nullptr);
    method(vm, ap, "flatMap", arrayFlatGeneric, 1, reinterpret_cast<void*>(1));
    method(vm, ap, "includes", arrayIndexOfGeneric, 1, reinterpret_cast<void*>(0));
    method(vm, ap, "indexOf", arrayIndexOfGeneric, 1, reinterpret_cast<void*>(1));
    method(vm, ap, "lastIndexOf", arrayIndexOfGeneric, 1, reinterpret_cast<void*>(2));
    method(vm, ap, "toLocaleString", arrayToLocaleString, 0);
    method(vm, ap, "reduce", arrayReduce, 1, nullptr);
    method(vm, ap, "reduceRight", arrayReduce, 1, reinterpret_cast<void*>(1));
}

}  // namespace bi

FastNative arrayIndexOfNative() noexcept { return bi::arrayIndexOfGeneric; }

bool arraySearchQuick(VM& vm, JSValue self, JSValue needle, JSValue from, bool includes, JSValue* out)
{
    if (!isObject(self) || !(from.isUndefined() || from.isInt32()))
        return false;
    const ObjClass cls = asObject(self)->cls();
    if (cls != ObjClass::Array && cls != ObjClass::IntArray && cls != ObjClass::NumArray)
        return false;
    const auto* a = static_cast<const JSArray*>(asObject(self));
    const std::int64_t n = a->length, given = from.isInt32() ? from.asInt32() : 0;
    std::int64_t at = given < 0 ? std::max<std::int64_t>(n + given, 0) : given;
    if (n - at <= 16 && a->boxed() && (isObject(needle) || (isString(needle) && asString(needle)->interned))) {
        // A few values, of which one is it or none, as long as none is a string that is no name.
        const bool text = !isObject(needle);
        for (; at < n && a->store[at] != needle; ++at)
            if (const JSValue v = a->store[at]; v.isHole() || (text && isString(v) && !asString(v)->interned))
                break;
        if (at >= n || a->store[at] == needle) {
            *out = includes ? JSValue::boolean(at < n) : JSValue::int32(at < n ? std::int32_t(at) : -1);
            return true;
        }
    }
    if (n - at <= 16 && needle.isInt32() && !a->nums()) {
        // The same of a whole number, which an element may hold as a double.
        const double d = needle.asInt32();
        std::int64_t k = at;
        for (; k < n && a->store[k] != needle && !a->store[k].isHole(); ++k)
            if (a->store[k].isDouble() && a->store[k].asNumber() == d)
                break;
        if (k >= n || !a->store[k].isHole()) {
            *out = includes ? JSValue::boolean(k < n) : JSValue::int32(k < n ? std::int32_t(k) : -1);
            return true;
        }
    }
    if (at < n && isString(needle) && a->boxed()) {
        // (Two interned strings are equal as the same cell only, and those of a program's text all are: one with other
        // characters is seldom looked into.)
        const StringCell* const s = asString(needle);
        const JSValue* const p = a->store;
        for (; at < n; ++at) {
            const JSValue v = p[at];
            if (v.bits == needle.bits)
                break;
            if (v.isHole())
                return false;
            if (!isString(v))
                continue;
            const StringCell* const t = asString(v);
            if (t->length == s->length && !(s->interned && t->interned) && sameChars(t->text().data(), s->text().data(), s->length))
                break;
        }
    } else if (at < n && needle.isCell() && !isObject(needle)) {
        // A BigInt or a symbol, or no element is a string: compared by what it holds.
        for (; at < n; ++at) {
            const JSValue v = a->get(std::uint32_t(at));
            if (v.isHole())
                return false;
            if (strictEquals(v, needle))
                break;
        }
    } else if (at < n) {
        // (Holes that nothing on the prototypes fills are no match but of undefined.)
        if (!vm.arrayRootShape)
            vm.arrayRootShape = vm.rootShapeFor(vm.protos.array, 0)->id;
        const bool past = !needle.isUndefined() && a->h.shape == vm.arrayRootShape &&
                          (vm.holeCellPlain() ? !static_cast<const JSArray*>(vm.protos.array)->length : vm.plainHoleStores());
        at = bi::findPlain(a, std::uint32_t(at), needle, includes, past);
        if (at < n && a->holeAt(std::uint32_t(at)))
            return false;
    }
    *out = includes ? JSValue::boolean(at < n) : JSValue::int32(at < n ? std::int32_t(at) : -1);
    return true;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmArraySearch(VM* vm, std::uint64_t self, std::uint64_t needle, std::uint64_t from,
                                                            std::uint64_t includes) noexcept
{
    try {
        JSValue out;
        return arraySearchQuick(*vm, JSValue::raw(self), JSValue::raw(needle), JSValue::raw(from), includes != 0, &out) ? out.bits : 0;
    } catch (...) {
        return 0;
    }
}

JSFunction* arrayScriptLoop(VM& vm, JSValue method, unsigned argc)
{
    if (!isFunction(method) || bi::scriptLoopMode() == 0)
        return nullptr;
    auto* f = static_cast<JSFunction*>(asObject(method));
    Rare* r = (f->flags & JSFunction::kNative) ? f->rare() : nullptr;
    if (!r || !r->boundTarget.isUndefined())
        return nullptr;
    // (One argument, the callback: with a `thisArg` the loop would only go back to the native one.)
    std::size_t index = std::size(bi::kArrayCallbacks);
    if (r->native == bi::arrayIterate && argc == 1)
        index = std::size_t(reinterpret_cast<std::intptr_t>(r->nativeData));
    else if (r->native == bi::arrayReduce && (argc == 1 || argc == 2))
        index = (r->nativeData ? bi::kReduceRight : 9) + (argc == 1);
    else if (r->native == bi::arraySort && argc == 1)
        index = bi::kSort;
    else if (r->native == bi::arrayFrom && argc == 2)
        index = bi::kFromLike;
    else if (r->native == bi::arrayAtGeneric && argc == 1)
        index = bi::kAt;
    else if (r->native == bi::arrayFlatGeneric && r->nativeData && argc == 1)
        index = bi::kFlatMap;
    else if (r->native == bi::typedIterate && argc == 1)
        index = bi::kOfTyped + std::size_t(reinterpret_cast<std::intptr_t>(r->nativeData));
    else if (r->native == bi::typedReduce && (argc == 1 || argc == 2))
        index = bi::kTypedReduce + (r->nativeData ? 2 : 0) + (argc == 1);
    else if (const int kind = argc == 1 ? bi::tableLoopKind(r) : -1; kind >= 0)
        index = bi::kOfTable + std::size_t(kind);
    return index < std::size(bi::kArrayCallbacks) ? static_cast<JSFunction*>(asObject(bi::scriptCallback(vm, index))) : nullptr;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
