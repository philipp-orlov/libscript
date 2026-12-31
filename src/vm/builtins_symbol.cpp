// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Symbol, the iterator protocol's prototypes, array and string iterators, and the generator prototype.
#include <cmath>
#include <utility>

#include "base/utf16.hpp"

#include "script/internal/ecmascript/object.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/typed.hpp"
#include "builtins_util.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

JSValue iterResult(VM& vm, JSValue value, bool done)
{
    if (vm.iterResultShape) {
        // The same two properties in the same order: the shape they made before (no root shape to look up).
        auto* o = static_cast<JSObject*>(vm.allocCell(JSObject::bytesFor(2), Kind::Object, ObjClass::Plain, 2));
        o->h.shape = vm.iterResultShape;
        o->slots = nullptr;
        o->inl()[0] = value;
        o->inl()[1] = JSValue::boolean(done);
        return toJSValue(o);
    }
    JSObject* o = vm.newObject(vm.protos.object, 2);
    Handle keep = Handle::adopt(toJSValue(o));
    o->putOwn(vm, vm.atoms.value, value, attr::kDefault);
    o->putOwn(vm, vm.atoms.done, JSValue::boolean(done), attr::kDefault);
    if (!o->slots && !o->isDictionary(vm))
        vm.iterResultShape = o->h.shape;
    return keep.take();
}

int iteratorStep(VM& vm, JSValue iterator, JSValue next, JSValue* out)
{
    JSValue res;
    if (isObject(iterator) && asObject(iterator)->cls() == ObjClass::Generator) {
        // A generator's own `next`: resumed without the result object that would be made and read at once.
        if (next.bits == vm.origGeneratorNext.bits) {
            JSValue value, raw = JSValue::undefined();
            bool done = false;
            if (!vm.resumeRaw(iterator, 0, JSValue::undefined(), &value, &done, &raw))
                return -1;
            if (!isObject(raw)) {
                if (done) {
                    release(value);
                    return 0;
                }
                *out = value;
                return 1;
            }
            res = raw;  // a `yield*` hands out what the inner iterator gave
        } else {
            res = vm.call(next, iterator, nullptr, 0);
        }
    } else if (isObject(iterator) && asObject(iterator)->cls() == ObjClass::Iterator) {
        // A built-in iterator's own `next`: it steps without the result object that would be made and read at once.
        if (IteratorState* state = iteratorStateOf(asObject(iterator))) {
            if (state->family > 0 && state->family < 8 && next.bits == vm.origNativeNext[state->family].bits) {
                *out = JSValue::undefined();
                return state->step(vm, out);
            }
        }
        res = vm.call(next, iterator, nullptr, 0);
    } else {
        res = vm.call(next, iterator, nullptr, 0);
    }
    if (res.isException())
        return -1;
    Handle keep = Handle::adopt(res);
    return iterResultStep(vm, res, out);
}

int iterResultStep(VM& vm, JSValue res, JSValue* out)
{
    if (!isObject(res)) {
        vm.throwError(ErrorCode::TypeError, "Iterator result " + describe(vm, res) + " is not an object");
        return -1;
    }
    JSValue d = getProperty(vm, res, vm.atoms.done);
    if (d.isException())
        return -1;
    const bool done = toBoolean(d);
    release(d);
    if (done)
        return 0;
    JSValue v = getProperty(vm, res, vm.atoms.value);
    if (v.isException())
        return -1;
    *out = v;
    return 1;
}

bool getIterator(VM& vm, JSValue src, Handle* iterator, Handle* next, const JSValue* given)
{
    if (src.isNullish()) {
        vm.throwError(ErrorCode::TypeError, describe(vm, src) + " is not iterable");
        return false;
    }
    Handle methodKeep = given ? Handle::retained(*given) : Handle::adopt(getProperty(vm, src, vm.atoms.symIterator));
    const JSValue method = methodKeep.get();
    if (method.isException())
        return false;
    if (!isFunction(method)) {
        vm.throwError(ErrorCode::TypeError, describe(vm, src) + " is not iterable");
        return false;
    }
    JSValue it = vm.call(method, src, nullptr, 0);
    if (it.isException())
        return false;
    *iterator = Handle::adopt(it);
    if (!isObject(it)) {
        vm.throwError(ErrorCode::TypeError, "Result of the Symbol.iterator method is not an object");
        return false;
    }
    JSValue n = getProperty(vm, it, vm.atoms.next);
    if (n.isException())
        return false;
    *next = Handle::adopt(n);
    return true;
}

namespace {

NATIVE(iteratorNext)
{
    UNUSED();
    if (isObject(self) && asObject(self)->cls() == ObjClass::Iterator) {
        if (IteratorState* state = iteratorStateOf(asObject(self))) {
            if (state->family != int(reinterpret_cast<std::intptr_t>(data)))
                return typeError(vm, "next method called on an incompatible receiver");
            JSValue out = JSValue::undefined();
            const int step = state->step(vm, &out);
            if (step < 0)
                return JSValue::exception();
            if (step == 0)
                return iterResult(vm, JSValue::undefined(), true);
            return iterResult(vm, out, false);
        }
    }
    return typeError(vm, "next method called on an incompatible receiver");
}

NATIVE(returnThis)
{
    UNUSED();
    retain(self);
    return self;
}

struct ArrayIter : IteratorState
{
    JSValue target;
    std::uint32_t index = 0;
    int kind;  // 0 keys, 1 values, 2 entries
    bool finished = false;

    ArrayIter(JSValue t, int k) : target(t), kind(k)
    {
        retain(target);
        how = kind == 2 ? kArrayPairs : kind == 1 ? kArrayValues : kArrayKeys;
    }
    ~ArrayIter() override { release(target); }
    std::size_t cellBytes() const override { return sizeof *this; }
    void values(Vec<JSValue>& out) const override { out.push_back(target); }
    void clear(VM&) noexcept override
    {
        release(target);
        target = JSValue::undefined();
    }
    bool tame() const override
    {
        if (finished)
            return true;
        if (const JSTypedArray* const ta = typedArrayOf(target))
            return !typedArrayOutOfBounds(ta);
        return isArray(target) && (index >= static_cast<JSArray*>(asObject(target))->length || !static_cast<JSArray*>(asObject(target))->holeAt(index));
    }
    int step(VM& vm, JSValue* out) override
    {
        if (finished)
            return 0;
        // The index is read before the length, as the language has it: reading the length can run script that steps this.
        const std::uint32_t i = index;
        std::uint32_t length;
        JSTypedArray* const ta = typedArrayOf(target);
        if (ta) {
            if (typedArrayOutOfBounds(ta)) {
                vm.throwError(ErrorCode::TypeError, "the typed array's buffer is detached or too short for it");
                return -1;
            }
            length = ta->length;
        } else if (isArray(target)) {
            length = static_cast<JSArray*>(asObject(target))->length;
        } else if (isString(target)) {
            length = asString(target)->length;
        } else {
            JSValue len = getProperty(vm, target, vm.atoms.length);
            if (len.isException())
                return -1;
            double d = 0;
            const bool ok = toNumber(vm, len, &d);
            release(len);
            if (!ok)
                return -1;
            length = d > 0 ? std::uint32_t(std::min(d, 4294967295.0)) : 0;
        }
        if (i >= length) {
            finished = true;
            return 0;
        }
        index = i + 1;
        if (kind == 0) {
            *out = JSValue::boxNumber(double(i));
            return 1;
        }
        const JSValue element = getIndex(vm, target, i);
        if (element.isException())
            return -1;
        if (kind == 1) {
            *out = element;
            return 1;
        }
        JSArray* pair = vm.newArray(vm.protos.array);
        Handle keep = Handle::adopt(toJSValue(pair));
        pair->append(vm, JSValue::boxNumber(double(i)));
        pair->append(vm, element);
        *out = keep.take();
        return 1;
    }
    int stepPair(VM& vm, JSValue* first, JSValue* second) override
    {
        // The element as the values' step gives it, with the index it is at.
        const std::uint32_t i = index;
        struct Kind
        {
            int& k;
            ~Kind() { k = 2; }
        } back{kind};
        kind = 1;
        const int r = step(vm, second);
        if (r == 1)
            *first = JSValue::boxNumber(double(i));
        return r;
    }
};

}  // namespace

ArrayIterLayout arrayIterLayout() noexcept
{
    const ArrayIter t(JSValue::undefined(), 1);
    const char* const base = reinterpret_cast<const char*>(static_cast<const NativeState*>(&t));
    auto at = [&](const auto& field) { return std::int32_t(reinterpret_cast<const char*>(&field) - base); };
    return ArrayIterLayout{at(t.target), at(t.index), at(t.finished), IteratorState::kArrayValues, IteratorState::kArrayPairs, IteratorState::kArrayKeys};
}

std::uint8_t arrayWalkOf(const IteratorState* it) noexcept
{
    if ((it->how != IteratorState::kArrayValues && it->how != IteratorState::kArrayKeys) || !isArray(static_cast<const ArrayIter*>(it)->target))
        return elemprof::kNativeIter;
    return it->how == IteratorState::kArrayValues ? elemprof::kArrayEntries : elemprof::kArrayEntries | elemprof::kNativeIter;
}

bool appendArrayWalk(VM& vm, JSArray* to, IteratorState* walk)
{
    auto* const it = static_cast<ArrayIter*>(walk);
    if (it->finished)
        return true;
    if (!isArray(it->target) || asObject(it->target) == to)
        return false;
    auto* const a = static_cast<JSArray*>(asObject(it->target));
    const std::uint32_t length = a->length, first = it->index < length ? it->index : length;
    if (length > 0x7FFFFFFFu)
        return false;
    if (it->kind != 0)
        for (std::uint32_t i = first; i < length; ++i)
            if (a->at(i).isHole())
                return false;  // (a prototype may have it)
    to->reserve(vm, to->length + (length - first));
    for (std::uint32_t i = first; i < length; ++i) {
        const JSValue n = JSValue::int32(std::int32_t(i));
        if (it->kind == 0) {
            to->append(vm, n);
            continue;
        }
        const JSValue v = a->at(i);
        retain(v);
        if (it->kind == 1) {
            to->append(vm, v);
            continue;
        }
        Handle element = Handle::adopt(v);
        JSArray* const pair = vm.newArray(vm.protos.array, 0, 2);
        Handle keep = Handle::adopt(toJSValue(pair));
        pair->append(vm, n);
        pair->append(vm, element.take());
        to->append(vm, keep.take());
    }
    it->index = length;
    it->finished = true;
    return true;
}

JSArray* arrayWalked(VM& vm, JSValue iterator, JSValue next, std::uint32_t** index)
{
    if (!isObject(iterator) || asObject(iterator)->cls() != ObjClass::Iterator || next.bits != vm.origNativeNext[kArrayIterator].bits)
        return nullptr;
    IteratorState* const state = iteratorStateOf(asObject(iterator));
    if (!state || state->family != kArrayIterator || state->how != IteratorState::kArrayValues)
        return nullptr;
    auto* const walk = static_cast<ArrayIter*>(state);
    if (walk->finished || !isArray(walk->target))
        return nullptr;
    *index = &walk->index;
    return static_cast<JSArray*>(asObject(walk->target));
}

namespace {

struct StringIter : IteratorState
{
    JSValue text;
    std::uint32_t index = 0;

    explicit StringIter(JSValue t) : text(t) { retain(text); }
    ~StringIter() override { release(text); }
    std::size_t cellBytes() const override { return sizeof *this; }
    void values(Vec<JSValue>& out) const override { out.push_back(text); }
    void clear(VM&) noexcept override
    {
        release(text);
        text = JSValue::undefined();
    }
    bool tame() const override { return true; }
    int step(VM& vm, JSValue* out) override
    {
        if (!isString(text))
            return 0;
        StringCell* s = asString(text);
        if (index >= s->length)
            return 0;
        const StringView v = s->text();
        std::size_t n = 1;
        if (base::isHighSurrogate(v[index]) && index + 1 < s->length && base::isLowSurrogate(v[index + 1]))
            n = 2;
        *out = makeString(vm, v.substr(index, n));
        index += std::uint32_t(n);
        return 1;
    }
};

NATIVE(arrayIterator)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "Array.prototype iterator called on null or undefined");
    return newNativeIterator<ArrayIter>(vm, kArrayIterator, self, int(reinterpret_cast<std::intptr_t>(data)));
}

}  // namespace

SCRIPT_JIT_ABI std::uint64_t iteratorStepTame(VM* vm, std::uint64_t o, std::int64_t family) noexcept
{
    const JSValue it = JSValue::raw(o);
    IteratorState* const state = isObject(it) && asObject(it)->cls() == ObjClass::Iterator ? iteratorStateOf(asObject(it)) : nullptr;
    if (!state || state->family != family || family < kArrayIterator || family > kSetIterator)
        return 0;
    if (family == kArrayIterator) {
        const auto& along = *static_cast<const ArrayIter*>(state);
        if (!along.finished) {
            if (!isArray(along.target))
                return 0;
            if (auto* const a = static_cast<JSArray*>(asObject(along.target)); along.index < a->length && a->at(along.index).isHole())
                return 0;
        }
    }
    try {
        JSValue out = JSValue::hole();
        return state->step(*vm, &out) == 1 ? out.bits : JSValue::hole().bits;
    } catch (...) {
        return 0;
    }
}
FastNative arrayIteratorNative() noexcept { return arrayIterator; }
SCRIPT_JIT_ABI std::uint64_t newArrayIterator(VM* vm, std::uint64_t self, std::int64_t kind) noexcept
{
    try {
        return newNativeIterator<ArrayIter>(*vm, kArrayIterator, JSValue::raw(self), int(kind)).bits;
    } catch (...) {
        return 0;
    }
}
std::uint64_t arrayIteratorAt(VM* vm, std::uint64_t self, std::int64_t kind, std::uint32_t at) noexcept
{
    const std::uint64_t it = newArrayIterator(vm, self, kind);
    if (it)
        static_cast<ArrayIter*>(iteratorStateOf(asObject(JSValue::raw(it))))->index = at;
    return it;
}

namespace {

NATIVE(stringIterator)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "String.prototype[Symbol.iterator] called on null or undefined");
    JSValue text = toStringValue(vm, self);
    if (text.isException())
        return text;
    Handle keep = Handle::adopt(text);
    return newNativeIterator<StringIter>(vm, kStringIterator, text);
}

NATIVE(generatorResume)
{
    UNUSED();
    if (asyncGenRequestsOf(self))
        return typeError(vm, "next method called on an incompatible receiver");
    return vm.resumeGenerator(self, int(reinterpret_cast<std::intptr_t>(data)), arg(args, argc, 0));
}

// ------------------------------------------------------------------- Symbol ---

ecmascript::SymbolCell* thisSymbol(VM& vm, JSValue self)
{
    self = unwrapped(self, ObjClass::Symbol);
    if (isSymbol(self))
        return static_cast<ecmascript::SymbolCell*>(self.asCell());
    typeError(vm, "Symbol.prototype method called on an incompatible receiver");
    return nullptr;
}

NATIVE(symbolCtor)
{
    UNUSED();
    if (!vm.newTarget.isUndefined())
        return typeError(vm, "Symbol is not a constructor");
    const JSValue d = arg(args, argc, 0);
    if (d.isUndefined())
        return vm.newSymbol(StringView(), false);
    JSValue text = toStringValue(vm, d);
    if (text.isException())
        return text;
    Handle keep = Handle::adopt(text);
    return vm.newSymbol(asString(text)->text(), true);
}

NATIVE(symbolToString)
{
    UNUSED();
    ecmascript::SymbolCell* s = thisSymbol(vm, self);
    if (!s)
        return JSValue::exception();
    return makeString(vm, StringView(String(u"Symbol(") + s->description + u")"));
}

NATIVE(symbolValueOf)
{
    UNUSED();
    if (!thisSymbol(vm, self))
        return JSValue::exception();
    self = unwrapped(self, ObjClass::Symbol);
    retain(self);
    return self;
}

NATIVE(symbolDescription)
{
    UNUSED();
    ecmascript::SymbolCell* s = thisSymbol(vm, self);
    if (!s)
        return JSValue::exception();
    if (!s->hasDescription)
        return JSValue::undefined();
    return makeString(vm, StringView(s->description));
}

NATIVE(symbolFor)
{
    UNUSED();
    JSValue text = toStringValue(vm, arg(args, argc, 0));
    if (text.isException())
        return text;
    Handle keep = Handle::adopt(text);
    const StringView name = asString(text)->text();
    if (Key found = vm.registeredSymbol(name)) {
        retain(JSValue::cell(found));
        return JSValue::cell(found);
    }
    JSValue made = vm.newSymbol(name, true);
    static_cast<ecmascript::SymbolCell*>(made.asCell())->registered = true;
    vm.registerSymbol(static_cast<Key>(made.asCell()));
    return made;
}

NATIVE(symbolKeyFor)
{
    UNUSED();
    const JSValue s = arg(args, argc, 0);
    if (!isSymbol(s))
        return typeError(vm, "Symbol.keyFor: not a symbol");
    auto* cell = static_cast<ecmascript::SymbolCell*>(s.asCell());
    return cell->registered ? makeString(vm, StringView(cell->description)) : JSValue::undefined();
}

}  // namespace

JSValue makeArrayIterator(VM& vm, JSValue target, int kind)
{
    return newNativeIterator<ArrayIter>(vm, kArrayIterator, target, kind);
}

JSObject* newIteratorCell(VM& vm, int family, std::size_t bytes)
{
    JSObject* proto = vm.protos.iteratorFamilies[family] ? vm.protos.iteratorFamilies[family] : vm.protos.nativeIterator;
    const std::uint32_t shape = vm.rootShapeIdFor(proto, vm.iteratorShapes_[family]);
    auto* o = static_cast<JSObject*>(vm.allocCell(JSObject::bytesFor(0) + bytes, Kind::Object, ObjClass::Iterator, 0));
    o->h.shape = shape;
    o->slots = nullptr;
    return o;
}

void installSymbolAndIterators(VM& vm)
{
    JSObject* objectProto = vm.protos.object;

    // %IteratorPrototype%, and what array, map and set iterators inherit.
    JSObject* iteratorProto = vm.newObject(objectProto);
    vm.setIntrinsic(&vm.protos.iterator, iteratorProto);
    release(toJSValue(iteratorProto));
    symbolMethod(vm, vm.protos.iterator, vm.atoms.symIterator, "[Symbol.iterator]", returnThis, 0);
    JSObject* nativeProto = vm.newObject(vm.protos.iterator);
    vm.setIntrinsic(&vm.protos.nativeIterator, nativeProto);
    release(toJSValue(nativeProto));
    method(vm, nativeProto, "next", iteratorNext, 0);
    nativeProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("Iterator")), attr::kConfigurable);
    {
        const char* const tags[] = {nullptr, "Array Iterator", "String Iterator", "Map Iterator", "Set Iterator", "RegExp String Iterator"};
        for (int family = 1; family < kIteratorFamilies; ++family) {
            JSObject* proto = vm.newObject(vm.protos.iterator);
            vm.setIntrinsic(&vm.protos.iteratorFamilies[family], proto);
            release(toJSValue(proto));
            method(vm, proto, "next", iteratorNext, 0, reinterpret_cast<void*>(std::intptr_t(family)));
            if (JSValue* own = proto->findOwn(vm, vm.atoms.next))
                vm.origNativeNext[family] = *own;
            proto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view(tags[family])), attr::kConfigurable);
        }
    }

    // Generators.
    JSObject* generatorProto = vm.newObject(vm.protos.iterator);
    vm.setIntrinsic(&vm.protos.generator, generatorProto);
    release(toJSValue(generatorProto));
    method(vm, generatorProto, "next", generatorResume, 1, reinterpret_cast<void*>(0));
    if (JSValue* genNext = generatorProto->findOwn(vm, vm.atoms.next))
        vm.origGeneratorNext = *genNext;
    if (JSValue* self = vm.protos.iterator->findOwn(vm, vm.atoms.symIterator))
        vm.origIteratorSelf = *self;
    method(vm, generatorProto, "throw", generatorResume, 1, reinterpret_cast<void*>(1));
    method(vm, generatorProto, "return", generatorResume, 1, reinterpret_cast<void*>(2));
    if (JSValue* genReturn = generatorProto->findOwn(vm, vm.atoms.return_))
        vm.origGeneratorReturn = *genReturn;
    generatorProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("Generator")), attr::kConfigurable);

    // Arrays and strings.
    JSObject* ap = vm.protos.array;
    JSFunction* values = method(vm, ap, "values", arrayIterator, 0, reinterpret_cast<void*>(1));
    method(vm, ap, "keys", arrayIterator, 0, reinterpret_cast<void*>(0));
    method(vm, ap, "entries", arrayIterator, 0, reinterpret_cast<void*>(2));
    retain(toJSValue(values));
    ap->putOwn(vm, vm.atoms.symIterator, toJSValue(values), attr::kWritable | attr::kConfigurable);
    vm.origArrayValues = toJSValue(values);
    vm.origIteratorNext = vm.origNativeNext[kArrayIterator];
    {
        JSObject* argumentsProto = vm.newObject(vm.protos.object);
        vm.setIntrinsic(&vm.protos.arguments, argumentsProto);
        release(toJSValue(argumentsProto));
        retain(toJSValue(values));
        argumentsProto->putOwn(vm, vm.atoms.symIterator, toJSValue(values), attr::kWritable | attr::kConfigurable);
    }
    symbolMethod(vm, vm.protos.string, vm.atoms.symIterator, "[Symbol.iterator]", stringIterator, 0);
    vm.origStringIterator = *vm.protos.string->findOwn(vm, vm.atoms.symIterator);
    retain(vm.origStringIterator);

    // Symbol.
    JSObject* sp = vm.newObject(objectProto);
    vm.setIntrinsic(&vm.protos.symbol, sp);
    release(toJSValue(sp));
    JSFunction* ctor = constructor(vm, "Symbol", symbolCtor, 0, sp);
    struct Well
    {
        const char* name;
        Key key;
    };
    for (const Well& w : {Well{"iterator", vm.atoms.symIterator}, Well{"asyncIterator", vm.atoms.symAsyncIterator},
                          Well{"toPrimitive", vm.atoms.symToPrimitive}, Well{"toStringTag", vm.atoms.symToStringTag},
                          Well{"hasInstance", vm.atoms.symHasInstance}, Well{"species", vm.atoms.symSpecies},
                          Well{"match", vm.atoms.symMatch}, Well{"matchAll", vm.atoms.symMatchAll},
                          Well{"replace", vm.atoms.symReplace}, Well{"search", vm.atoms.symSearch},
                          Well{"split", vm.atoms.symSplit}, Well{"isConcatSpreadable", vm.atoms.symIsConcatSpreadable},
                          Well{"unscopables", vm.atoms.symUnscopables}, Well{"dispose", vm.atoms.symDispose},
                          Well{"asyncDispose", vm.atoms.symAsyncDispose},
                          Well{"metadata", vm.atoms.symMetadata}}) {
        retain(JSValue::cell(w.key));
        value(vm, ctor, w.name, JSValue::cell(w.key), 0);
    }
    method(vm, ctor, "for", symbolFor, 1);
    method(vm, ctor, "keyFor", symbolKeyFor, 1);
    method(vm, sp, "toString", symbolToString, 0);
    method(vm, sp, "valueOf", symbolValueOf, 0);
    symbolMethod(vm, sp, vm.atoms.symToPrimitive, "[Symbol.toPrimitive]", symbolValueOf, 1);
    sp->setAttrs(vm, vm.atoms.symToPrimitive, attr::kConfigurable);
    {
        Key key = vm.internKey(std::string_view("description"));
        Key fnName = vm.internKey(std::string_view("description"));
        JSFunction* getter = vm.newNativeFunction(vm.protos.function, symbolDescription, nullptr, fnName, 0);
        Handle keep = Handle::adopt(toJSValue(getter));
        defineAccessor(vm, sp, key, toJSValue(getter), JSValue::undefined(), attr::kConfigurable);
        detail::decRef(key);
        detail::decRef(fnName);
    }
    sp->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("Symbol")), attr::kConfigurable);
}

}  // namespace bi

Key VM::registeredSymbol(StringView name) const noexcept
{
    if (!symbolsRegistered)
        return nullptr;
    const std::size_t mask = symbolRegistry.size() - 1;
    for (std::size_t i = hashString(name) & mask;; i = (i + 1) & mask) {
        Key k = symbolRegistry[i];
        if (!k)
            return nullptr;
        if (StringView(static_cast<ecmascript::SymbolCell*>(k)->description) == name)
            return k;
    }
}

namespace {

void placeSymbol(internal::Vec<Key>& table, Key symbol) noexcept
{
    const std::size_t mask = table.size() - 1;
    std::size_t i = hashString(StringView(static_cast<ecmascript::SymbolCell*>(symbol)->description)) & mask;
    while (table[i])
        i = (i + 1) & mask;
    table[i] = symbol;
}

/// `table` again at `slots` slots (a power of two), with the same symbols.
void rehashSymbols(internal::Vec<Key>& table, std::size_t slots)
{
    internal::Vec<Key> fresh(slots, nullptr);
    for (Key k : table)
        if (k)
            placeSymbol(fresh, k);
    table.swap(fresh);
}

}  // namespace

void VM::registerSymbol(Key symbol)
{
    // At most half full.
    if (std::size_t(symbolsRegistered + 1) * 2 > symbolRegistry.size())
        rehashSymbols(symbolRegistry, symbolRegistry.empty() ? 16 : symbolRegistry.size() * 2);
    placeSymbol(symbolRegistry, symbol);
    ++symbolsRegistered;
}

void VM::sweepSymbolRegistry() noexcept
{
    if (!symbolsRegistered)
        return;
    std::uint32_t dropped = 0;
    for (Key& k : symbolRegistry) {
        if (k && !ContextImpl::markedCell(k)) {
            k = nullptr;
            ++dropped;
        }
    }
    if (!dropped)
        return;
    symbolsRegistered -= dropped;
    // The holes break the probe chains: place the rest again, in a table a quarter to a half full (16 slots at least).
    std::size_t slots = 16;
    while (slots < std::size_t(symbolsRegistered) * 4)
        slots *= 2;
    try {
        rehashSymbols(symbolRegistry, slots);
    } catch (...) {
        // No memory for a new table: place them again in this one, from the front.
        std::size_t n = 0;
        for (Key& k : symbolRegistry)
            if (k)
                symbolRegistry[n++] = std::exchange(k, nullptr);
        for (std::size_t i = 0; i < n; ++i) {
            Key k = std::exchange(symbolRegistry[i], nullptr);
            placeSymbol(symbolRegistry, k);
        }
    }
}

}  // namespace vm
}  // namespace internal
}  // namespace script
