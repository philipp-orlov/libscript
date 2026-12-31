// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// More of the standard library: the rest of Object, Reflect, and further Array, String, Number and Math functions.
#include <algorithm>
#include <cmath>
#include <limits>

#include "base/utf16.hpp"

#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/ecmascript/object.hpp"
#include "script/internal/ecmascript/unicode.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/typed.hpp"
#include "builtins_util.hpp"
#include "parts.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

bool ownKeys(VM& vm, JSObject* o, bool strings, bool symbols, bool onlyEnumerable, Vec<Handle>& out)
{
    if (proxyOf(o))
        return objOwnKeysFiltered(vm, o, strings, symbols, onlyEnumerable, out);
    o->materialize(vm);
    if (o->cls() == ObjClass::Arguments)
        ownArgumentsProps(vm, o);
    if (const Dictionary* const table = strings ? o->numbered(vm) : nullptr) {
        const Dictionary& d = *table;
        out.reserve(out.size() + d.live);
        d.eachInt([&](std::uint32_t slot) { out.push_back(Handle::retained(JSValue::cell(d.entries[slot].key))); });
        return true;
    }
    Vec<std::pair<std::uint32_t, Key>> indexed;
    Vec<Key> named, syms;
    if (strings && o->cls() == ObjClass::TypedArray)
        for (std::uint32_t i = 0; i < static_cast<JSTypedArray*>(o)->length; ++i)
            indexed.push_back({i, nullptr});
    if (strings && hasElems(o)) {
        auto* a = static_cast<JSArray*>(o);
        for (std::uint32_t i = 0; i < a->length; ++i)
            if (!a->holeAt(i))
                indexed.push_back({i, nullptr});
    }
    if (strings && o->cls() == ObjClass::String) {
        JSValue text = unwrapped(toJSValue(o), ObjClass::String);
        if (isString(text))
            for (std::uint32_t i = 0; i < asString(text)->length; ++i)
                indexed.push_back({i, nullptr});
    }
    o->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue) {
        if (onlyEnumerable && !(attrs & attr::kEnumerable))
            return;
        if (cellKind(k) == detail::CellKind::Symbol) {
            if (symbols && !static_cast<ecmascript::SymbolCell*>(k)->isPrivate)
                syms.push_back(k);
            return;
        }
        if (!strings)
            return;
        std::uint32_t index;
        if (arrayIndexOf(k, &index))
            indexed.push_back({index, k});
        else if (!(k == vm.atoms.length && o->cls() == ObjClass::SparseArray))  // (comes first, as an array's)
            named.push_back(k);
    });
    mergeSort(indexed.data(), indexed.data() + indexed.size(), [](const auto& x, const auto& y) { return x.first < y.first; });
    for (auto& [index, key] : indexed) {
        if (key) {
            out.push_back(Handle::retained(JSValue::cell(key)));
        } else {
            Key made = toPropertyKey(vm, JSValue::boxNumber(double(index)));
            out.push_back(Handle::adopt(JSValue::cell(made)));
        }
    }
    if (strings && !onlyEnumerable && (hasElems(o) || o->cls() == ObjClass::SparseArray || (o->cls() == ObjClass::String && isString(unwrapped(toJSValue(o), ObjClass::String)))))
        out.push_back(Handle::retained(JSValue::cell(vm.atoms.length)));
    for (Key k : named)
        out.push_back(Handle::retained(JSValue::cell(k)));
    for (Key k : syms)
        out.push_back(Handle::retained(JSValue::cell(k)));
    return true;
}

JSValue getIndex(VM& vm, JSValue base, std::uint32_t i)
{
    if (isArray(base)) {
        const JSValue e = static_cast<JSArray*>(asObject(base))->at(i);
        if (!e.isHole()) {
            retain(e);
            return e;
        }
    }
    if (isObject(base)) {
        if (asObject(base)->cls() == ObjClass::TypedArray) {
            const auto* const t = static_cast<const JSTypedArray*>(asObject(base));
            return i < t->length ? typedGet(vm, t, i) : JSValue::undefined();
        }
        JSValue v;
        if (readAbsentIndex(vm, asObject(base), i, &v))
            return v;
    }
    Key k = toPropertyKey(vm, JSValue::boxNumber(double(i)));
    if (!k)
        return JSValue::exception();
    JSValue v = getProperty(vm, base, k);
    detail::decRef(k);
    return v;
}

namespace {

/// The own property `key` of `o`, if there is one. Value, getter and setter are owned.
struct OwnDesc
{
    std::uint8_t attrs = 0;
    Handle value, getter, setter;
    bool accessor = false;
};

bool ownDescriptor(VM& vm, JSObject* o, Key key, OwnDesc& out)
{
    o->materialize(vm);
    if (key == vm.atoms.stack)
        vm.finishStack(o);
    if (argumentsKeyIsInherited(vm, o, key))
        ownArgumentsProps(vm, o);
    const bool frozen = (o->h.flags & cellflags::kFrozen) != 0;
    if (o->cls() == ObjClass::TypedArray) {
        auto* t = static_cast<JSTypedArray*>(o);
        std::uint32_t index;
        if (arrayIndexOf(key, &index)) {
            if (index >= t->length)
                return false;
            out.attrs = immutableView(o) ? attr::kEnumerable : attr::kDefault;
            out.value = Handle::adopt(typedGet(vm, t, index));
            return true;
        }
    }
    if (o->cls() == ObjClass::String) {
        JSValue text = unwrapped(toJSValue(o), ObjClass::String);
        std::uint32_t index;
        if (isString(text)) {
            if (key == vm.atoms.length) {
                out.attrs = 0;
                out.value = Handle::adopt(JSValue::boxNumber(double(asString(text)->length)));
                return true;
            }
            if (arrayIndexOf(key, &index) && index < asString(text)->length) {
                out.attrs = attr::kEnumerable;
                out.value = Handle::adopt(makeString(vm, asString(text)->text().substr(index, 1)));
                return true;
            }
        }
    }
    if (hasElems(o)) {
        auto* a = static_cast<JSArray*>(o);
        if (key == vm.atoms.length) {
            // An arguments object's `length` is an ordinary data property (`slowArguments` once it is written).
            out.attrs = frozen ? 0 : o->cls() == ObjClass::Arguments ? attr::kWritable | attr::kConfigurable : attr::kWritable;
            out.value = Handle::adopt(JSValue::boxNumber(double(a->length)));
            return true;
        }
        std::uint32_t index;
        if (arrayIndexOf(key, &index)) {
            const JSValue e = a->at(index);
            if (!e.isHole()) {
                out.attrs = elementsFrozen(o) ? attr::kEnumerable : attr::kDefault;
                out.value = Handle::retained(e);
                return true;
            }
            // A hole may stand for an index property with attributes of its own, kept by name.
        }
    }
    std::uint8_t attrs = 0;
    JSValue* slot = o->findOwn(vm, key, &attrs);
    if (!slot)
        return false;
    out.attrs = attrs;
    if (attrs & attr::kAccessor) {
        auto* gs = reinterpret_cast<GetterSetter*>(slot->asCell());
        out.accessor = true;
        out.getter = Handle::retained(gs->getter);
        out.setter = Handle::retained(gs->setter);
    } else {
        out.value = Handle::retained(*slot);
    }
    return true;
}

JSValue descriptorObjectOf(VM& vm, JSObject* o, Key key)
{
    OwnDesc d;
    if (!ownDescriptor(vm, o, key, d))
        return JSValue::undefined();
    JSObject* r = vm.newObject(vm.protos.object);
    Handle keep = Handle::adopt(toJSValue(r));
    auto put = [&](Key k, JSValue v) {
        retain(v);
        r->putOwn(vm, k, v, attr::kDefault);
    };
    if (d.accessor) {
        put(vm.atoms.get, d.getter.get());
        put(vm.atoms.set, d.setter.get());
    } else {
        put(vm.atoms.value, d.value.get());
        put(vm.atoms.writable, JSValue::boolean((d.attrs & attr::kWritable) != 0));
    }
    put(vm.atoms.enumerable, JSValue::boolean((d.attrs & attr::kEnumerable) != 0));
    put(vm.atoms.configurable, JSValue::boolean((d.attrs & attr::kConfigurable) != 0));
    return keep.take();
}

JSValue descriptorObject(VM& vm, JSObject* o, Key key)
{
    return objOwnDescriptorObject(vm, o, key);
}

JSObject* objectArg(VM& vm, JSValue v, const char* who)
{
    if (isObject(v))
        return asObject(v);
    typeError(vm, std::string(who) + " called on non-object");
    return nullptr;
}

/// A key from any value (an owned count), converting objects first.
Key keyArg(VM& vm, JSValue v)
{
    if (v.isCell() && (isSymbol(v) || (isString(v) && asString(v)->interned))) {  // (its own key)
        retain(v);
        return static_cast<Key>(v.asCell());
    }
    JSValue prim = toPrimitive(vm, v, true);
    if (prim.isException())
        return nullptr;
    Key k = toPropertyKey(vm, prim);
    release(prim);
    return k;
}

JSValue keysArray(VM& vm, Vec<Handle>& keys)
{
    JSArray* out = vm.newArray(vm.protos.array, 0, std::uint32_t(keys.size()));
    Handle keep = Handle::adopt(toJSValue(out));
    for (Handle& k : keys)
        out->append(vm, k.get()), retain(k.get());
    return keep.take();
}

bool sameValue(JSValue a, JSValue b)
{
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        if (x != x && y != y)
            return true;
        return x == y && std::signbit(x) == std::signbit(y);
    }
    return strictEquals(a, b);
}

/// The own names of a plain object as its shape lists them, none of them an index: the strings in their order, then the symbols
/// (`withSymbols`). Undefined where the shape does not tell.
JSValue namesOfShape(VM& vm, JSObject* o, bool withSymbols)
{
    if (o->cls() == ObjClass::Plain && !(o->shapeOf(vm)->flags & (Shape::kDictionary | Shape::kIndexNames))) {
        // As many names as `Object.keys` keeps for the shape: none is a symbol or hidden.
        const std::uint32_t id = o->h.shape, listed = o->shapeOf(vm)->count;
        if (const VM::ShapeKeys& k = vm.shapeKeys[id % std::size(vm.shapeKeys)]; k.shape != id || k.names->length == listed) {
            const JSValue window[2] = {JSValue::undefined(), toJSValue(o)};
            if (const JSValue names = JSValue::raw(scriptVmObjectKeys(&vm, window, 1)); names.bits) {
                Handle keep = Handle::adopt(names);
                if (static_cast<JSArray*>(asObject(names))->length == listed)
                    return keep.take();
            }
        }
        // The names its shape lists, none of them an index: the strings in their order, then the symbols (as `objectKeys`).
        Key order[64];
        std::uint32_t count = 0, symbols = 0;
        const Shape* const shape = o->shapeOf(vm);
        if (shape->count <= 64) {
            for (const Shape* s = shape; s->count != 0; s = s->parent) {
                if (cellKind(s->key) == detail::CellKind::Symbol) {
                    if (!withSymbols || static_cast<ecmascript::SymbolCell*>(s->key)->isPrivate)
                        continue;
                    ++symbols;
                }
                order[count++] = s->key;
            }
            JSArray* out = vm.newArray(vm.protos.array, 0, count);
            std::uint32_t name = 0, symbol = count - symbols;
            for (std::uint32_t k = count; k-- > 0;) {
                detail::incRef(order[k]);
                out->store[cellKind(order[k]) == detail::CellKind::Symbol ? symbol++ : name++] = JSValue::cell(order[k]);
            }
            out->length = count;
            out->repack(0);
            return toJSValue(out);
        }
    }
    return JSValue::undefined();
}

NATIVE(objectGetOwnPropertyNames)
{
    UNUSED();
    const JSValue v = arg(args, argc, 0);
    Handle obj = Handle::adopt(toObject(vm, v));
    if (obj.get().isException())
        return obj.get();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 names, 1 symbols
    if (mode == 0)
        if (const JSValue names = namesOfShape(vm, asObject(obj.get()), false); !names.isUndefined())
            return names;
    Vec<Handle> keys;
    if (!objOwnKeysFiltered(vm, asObject(obj.get()), mode == 0, mode == 1, false, keys))
        return JSValue::exception();
    return keysArray(vm, keys);
}

NATIVE(objectGetOwnPropertyDescriptor)
{
    UNUSED();
    Handle obj = Handle::adopt(toObject(vm, arg(args, argc, 0)));
    if (obj.get().isException())
        return obj.get();
    Key k = keyArg(vm, arg(args, argc, 1));
    if (!k)
        return JSValue::exception();
    JSValue d = descriptorObject(vm, asObject(obj.get()), k);
    detail::decRef(k);
    return d;
}

NATIVE(objectGetOwnPropertyDescriptors)
{
    UNUSED();
    Handle obj = Handle::adopt(toObject(vm, arg(args, argc, 0)));
    if (obj.get().isException())
        return obj.get();
    JSObject* o = asObject(obj.get());
    Vec<Handle> keys;
    if (!objOwnKeys(vm, o, keys))
        return JSValue::exception();
    JSObject* out = vm.newObject(vm.protos.object);
    Handle keep = Handle::adopt(toJSValue(out));
    for (Handle& k : keys) {
        Key key = static_cast<Key>(k.get().asCell());
        JSValue d = descriptorObject(vm, o, key);
        if (d.isException())
            return d;
        if (!d.isUndefined()) {
            PropDesc fresh;
            fresh.hasValue = fresh.hasWritable = fresh.hasEnumerable = fresh.hasConfigurable = true;
            fresh.writable = fresh.enumerable = fresh.configurable = true;
            fresh.value = Handle::adopt(d);
            if (objDefineOwnProperty(vm, out, key, fresh) < 0)
                return JSValue::exception();
        }
    }
    return keep.take();
}

NATIVE(objectDefineProperties)
{
    UNUSED();
    JSObject* o = objectArg(vm, arg(args, argc, 0), "Object.defineProperties");
    if (!o)
        return JSValue::exception();
    Handle props = Handle::adopt(toObject(vm, arg(args, argc, 1)));
    if (props.get().isException())
        return props.get();
    JSObject* source = asObject(props.get());
    Vec<Handle> keys;
    if (!objOwnKeys(vm, source, keys))
        return JSValue::exception();
    struct Pending
    {
        Key key;
        PropDesc desc;
    };
    Vec<Pending> pending;
    for (Handle& k : keys) {
        Key key = static_cast<Key>(k.get().asCell());
        PropDesc own;
        const int has = objGetOwnProperty(vm, source, key, &own);
        if (has < 0)
            return JSValue::exception();
        if (!has || !own.enumerable)
            continue;
        Handle d = Handle::adopt(getProperty(vm, props.get(), key));
        if (d.get().isException())
            return d.get();
        if (!isObject(d.get()))
            return typeError(vm, "Property description must be an object");
        Pending item;
        item.key = key;
        if (!readPropertyDescriptor(vm, asObject(d.get()), &item.desc))
            return JSValue::exception();
        pending.push_back(std::move(item));
    }
    for (Pending& item : pending) {
        const int ok = objDefineOwnProperty(vm, o, item.key, item.desc);
        if (ok < 0)
            return JSValue::exception();
        if (!ok)
            return typeError(vm, "Cannot redefine property");
    }
    retain(arg(args, argc, 0));
    return arg(args, argc, 0);
}

NATIVE(objectFromEntries)
{
    UNUSED();
    JSObject* out = vm.newObject(vm.protos.object);
    Handle keep = Handle::adopt(toJSValue(out));
    std::uint32_t byTable = 32;  // (the first names, which other objects had too, perhaps)
    const bool ok = forEachIterated(vm, arg(args, argc, 0), [&](JSValue entry) {
        if (!isObject(entry)) {
            typeError(vm, "Iterator value " + describe(vm, entry) + " is not an entry object");
            return Step::Fail;
        }
        JSValue k = getIndex(vm, entry, 0);
        if (k.isException())
            return Step::Fail;
        Handle kk = Handle::adopt(k);
        JSValue v = getIndex(vm, entry, 1);
        if (v.isException())
            return Step::Fail;
        Key key = keyArg(vm, k);
        if (!key) {
            release(v);
            return Step::Fail;
        }
        if (byTable && byTable-- && !out->isDictionary(vm) && megaPut(vm, out, key, v))
            release(v);
        else
            out->putOwn(vm, key, v, attr::kDefault);
        detail::decRef(key);
        return Step::Continue;
    });
    if (!ok)
        return JSValue::exception();
    return keep.take();
}

NATIVE(objectIs)
{
    UNUSED();
    return JSValue::boolean(sameValue(arg(args, argc, 0), arg(args, argc, 1)));
}

NATIVE(objectExtensibility)
{
    UNUSED();
    // 0 isExtensible, 1 preventExtensions, 2 seal, 3 isSealed, 4 Reflect.isExtensible, 5 Reflect.preventExtensions
    const int mode = int(reinterpret_cast<std::intptr_t>(data));
    const JSValue v = arg(args, argc, 0);
    if (mode >= 4 && !isObject(v))
        return typeError(vm, std::string("Reflect.") + (mode == 4 ? "isExtensible" : "preventExtensions") + " called on non-object");
    if (!isObject(v))
        return mode == 0 ? JSValue::boolean(false) : mode == 3 ? JSValue::boolean(true) : (retain(v), v);
    JSObject* o = asObject(v);
    if (mode == 0 || mode == 4) {
        const int r = objIsExtensible(vm, o);
        return r < 0 ? JSValue::exception() : JSValue::boolean(r == 1);
    }
    if (mode == 1 || mode == 5) {
        const int r = objPreventExtensions(vm, o);
        if (r < 0)
            return JSValue::exception();
        if (mode == 5)
            return JSValue::boolean(r == 1);
        if (!r)
            return typeError(vm, "Cannot prevent extensions");
        retain(v);
        return v;
    }
    if (mode == 3) {
        const int r = testIntegrity(vm, o, false);
        return r < 0 ? JSValue::exception() : JSValue::boolean(r == 1);
    }
    vm.finishStack(o);
    if (proxyOf(o) || o->cls() == ObjClass::TypedArray || hasElems(o)) {
        // (An array's elements become properties with attributes of their own.)
        const int r = setIntegrity(vm, o, false);
        if (r < 0)
            return JSValue::exception();
        if (!r)
            return typeError(vm, "Cannot seal");
        retain(v);
        return v;
    }
    o->materialize(vm);
    if (o->harden(vm, false)) {
        o->h.flags |= cellflags::kNotExtensible;
        retain(v);
        return v;
    }
    Vec<Key> keys;
    o->forEachOwn(vm, [&](Key k, std::uint8_t, JSValue) { keys.push_back(k); });
    if (hasElems(o))
        static_cast<JSArray*>(o)->vals();
    o->h.flags |= cellflags::kNotExtensible;
    for (Key k : keys) {
        std::uint8_t attrs = 0;
        o->findOwn(vm, k, &attrs);
        o->setAttrs(vm, k, std::uint8_t(attrs & ~attr::kConfigurable));
    }
    retain(v);
    return v;
}

NATIVE(objectHasOwn)
{
    UNUSED();
    Handle obj = Handle::adopt(toObject(vm, arg(args, argc, 0)));
    if (obj.get().isException())
        return obj.get();
    Key k = keyArg(vm, arg(args, argc, 1));
    if (!k)
        return JSValue::exception();
    PropDesc d;
    // (A `stack` that nobody has read is there; to ask for that does not read it, as in compiled code.)
    const int has = k == vm.atoms.stack && vm.stackIsLazy(asObject(obj.get())) ? 1 : objGetOwnProperty(vm, asObject(obj.get()), k, &d);
    detail::decRef(k);
    return has < 0 ? JSValue::exception() : JSValue::boolean(has == 1);
}

NATIVE(objectPropertyIsEnumerable)
{
    UNUSED();
    Key k = keyArg(vm, arg(args, argc, 0));
    if (!k)
        return JSValue::exception();
    Handle obj = Handle::adopt(toObject(vm, self));
    if (obj.get().isException()) {
        detail::decRef(k);
        return obj.get();
    }
    PropDesc d;
    const int has = objGetOwnProperty(vm, asObject(obj.get()), k, &d);
    detail::decRef(k);
    return has < 0 ? JSValue::exception() : JSValue::boolean(has == 1 && d.enumerable);
}

NATIVE(objectToLocaleString)
{
    UNUSED();
    Key k = vm.internKey(std::string_view("toString"));
    JSValue f = getProperty(vm, self, k);
    detail::decRef(k);
    if (f.isException())
        return f;
    Handle keep = Handle::adopt(f);
    return vm.call(f, self, nullptr, 0);
}

/// `__defineGetter__` and `__defineSetter__` (data 0 or 1).
NATIVE(objectDefineAccessorLegacy)
{
    UNUSED();
    const bool setter = data != nullptr;
    Handle obj = Handle::adopt(toObject(vm, self));
    if (obj.get().isException())
        return obj.get();
    const JSValue fn = arg(args, argc, 1);
    if (!isFunction(fn))
        return typeError(vm, "Object.prototype.__define" + std::string(setter ? "Setter" : "Getter") + "__: Expecting function");
    Key k = keyArg(vm, arg(args, argc, 0));
    if (!k)
        return JSValue::exception();
    PropDesc desc;
    desc.hasEnumerable = desc.hasConfigurable = true;
    desc.enumerable = desc.configurable = true;
    (setter ? desc.hasSet : desc.hasGet) = true;
    (setter ? desc.set : desc.get) = Handle::retained(fn);
    const int r = objDefineOwnProperty(vm, asObject(obj.get()), k, desc);
    detail::decRef(k);
    if (r < 0)
        return JSValue::exception();
    if (!r)
        return typeError(vm, "Cannot redefine property");
    return JSValue::undefined();
}

/// `__lookupGetter__` and `__lookupSetter__` (data 0 or 1).
NATIVE(objectLookupAccessorLegacy)
{
    UNUSED();
    const bool setter = data != nullptr;
    Handle cur = Handle::adopt(toObject(vm, self));
    if (cur.get().isException())
        return cur.get();
    Key k = keyArg(vm, arg(args, argc, 0));
    if (!k)
        return JSValue::exception();
    JSValue result = JSValue::undefined();
    for (;;) {
        PropDesc d;
        const int has = objGetOwnProperty(vm, asObject(cur.get()), k, &d);
        if (has < 0) {
            result = JSValue::exception();
            break;
        }
        if (has) {
            if (d.isAccessor()) {
                result = (setter ? d.set : d.get).get();
                retain(result);
            }
            break;
        }
        Handle next;
        if (objGetPrototypeOf(vm, asObject(cur.get()), &next) < 0) {
            result = JSValue::exception();
            break;
        }
        if (!isObject(next.get()))
            break;
        cur = std::move(next);
    }
    detail::decRef(k);
    return result;
}

NATIVE(protoGetter)
{
    UNUSED();
    Handle obj = Handle::adopt(toObject(vm, self));
    if (obj.get().isException())
        return obj.get();
    Handle p;
    if (objGetPrototypeOf(vm, asObject(obj.get()), &p) < 0)
        return JSValue::exception();
    return p.take();
}

NATIVE(protoSetter)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "Object.prototype.__proto__ called on null or undefined");
    const JSValue p = arg(args, argc, 0);
    if (!isObject(self) || !(isObject(p) || p.isNull()))
        return JSValue::undefined();
    const int r = objSetPrototypeOf(vm, asObject(self), p);
    if (r < 0)
        return JSValue::exception();
    if (!r)
        return typeError(vm, prototypeRefusal(vm, asObject(self)));
    return JSValue::undefined();
}

// ------------------------------------------------------------------ Reflect ---

}  // namespace
}  // namespace bi

FastNative objectHasOwnNative() noexcept { return bi::objectHasOwn; }

namespace bi {

namespace {

/// Makes global `name` of `o` the data property it is to the program.
bool redefineGlobal(VM& vm, JSObject* o, const char* name, JSValue v)
{
    PropDesc d;
    d.hasValue = d.hasWritable = d.hasEnumerable = d.hasConfigurable = true;
    d.writable = d.configurable = true;
    d.enumerable = o != vm.global;
    d.value = Handle::retained(v);
    Key k = vm.internKey(std::string_view(name));
    const int r = objDefineOwnProperty(vm, o, k, d);
    detail::decRef(k);
    return r >= 0;
}

/// The first read of a lazy global: makes its value and the data property.
NATIVE(lazyGlobalGet)
{
    UNUSED();
    (void)self;
    (void)args;
    (void)argc;
    const auto* g = static_cast<const LazyGlobal*>(data);
    const Handle value = Handle::adopt(g->make(vm));
    if (value.get().isException() || !redefineGlobal(vm, vm.global, g->name, value.get()))
        return JSValue::exception();
    retain(value.get());
    return value.get();
}

NATIVE(lazyGlobalSet)
{
    UNUSED();
    // (An object that inherits from the global gets a property of its own.)
    JSObject* const o = isObject(self) ? asObject(self) : vm.global;
    return redefineGlobal(vm, o, static_cast<const LazyGlobal*>(data)->name, arg(args, argc, 0)) ? JSValue::undefined() : JSValue::exception();
}

bool isLazyGlobalGetter(JSValue getter)
{
    if (!isFunction(getter) || !(static_cast<JSFunction*>(asObject(getter))->flags & JSFunction::kNative))
        return false;
    const Rare* r = asObject(getter)->rare();
    return r && r->native == lazyGlobalGet;
}

}  // namespace

void lazyGlobal(VM& vm, const LazyGlobal* g)
{
    void* data = const_cast<LazyGlobal*>(g);
    JSFunction* get = vm.newNativeFunction(vm.protos.function, lazyGlobalGet, data, nullptr, 0);
    JSFunction* set = vm.newNativeFunction(vm.protos.function, lazyGlobalSet, data, nullptr, 1);
    Key k = vm.internKey(std::string_view(g->name));
    defineAccessor(vm, vm.global, k, toJSValue(get), toJSValue(set), attr::kConfigurable);
    detail::decRef(k);
    detail::decRef(reinterpret_cast<CellPtr>(get));
    detail::decRef(reinterpret_cast<CellPtr>(set));
}

int ordinaryOwnProperty(VM& vm, JSObject* o, Key key, PropDesc* out)
{
    OwnDesc d;
    if (!ownDescriptor(vm, o, key, d))
        return 0;
    out->hasEnumerable = out->hasConfigurable = true;
    out->enumerable = (d.attrs & attr::kEnumerable) != 0;
    out->configurable = (d.attrs & attr::kConfigurable) != 0;
    if (d.accessor && o == vm.global && isLazyGlobalGetter(d.getter.get())) {
        // A global that is made at its first read (`lazyGlobal`): a data property to the program. The getter makes it one.
        const JSValue made = vm.call(d.getter.get(), toJSValue(o), nullptr, 0);
        if (made.isException())
            return -1;
        release(made);
        OwnDesc now;
        if (!ownDescriptor(vm, o, key, now) || now.accessor)
            return 0;
        out->hasValue = out->hasWritable = true;
        out->writable = (now.attrs & attr::kWritable) != 0;
        out->value = now.value;
        return 1;
    }
    if (d.accessor) {
        out->hasGet = out->hasSet = true;
        out->get = d.getter;
        out->set = d.setter;
    } else {
        out->hasValue = out->hasWritable = true;
        out->writable = (d.attrs & attr::kWritable) != 0;
        out->value = d.value;
    }
    return 1;
}

bool listFromArrayLike(VM& vm, JSValue list, Vec<Handle>& out)
{
    if (!isObject(list)) {
        typeError(vm, "CreateListFromArrayLike called on non-object");
        return false;
    }
    if (hasElems(list)) {
        auto* a = static_cast<JSArray*>(asObject(list));
        const std::uint32_t n = a->length;  // (read once: a getter met below may change it)
        for (std::uint32_t i = 0; i < n; ++i) {
            const JSValue e = a->at(i);
            if (!e.isHole()) {
                out.push_back(Handle::retained(e));
                continue;
            }
            JSValue v = getIndex(vm, list, i);  // through the prototypes, as `Get` does
            if (v.isException())
                return false;
            out.push_back(Handle::adopt(v));
        }
        return true;
    }
    JSValue len = getProperty(vm, list, vm.atoms.length);
    if (len.isException())
        return false;
    double d = 0;
    const bool ok = toNumber(vm, len, &d);
    release(len);
    if (!ok)
        return false;
    for (std::uint32_t i = 0; i < std::uint32_t(std::max(0.0, d)); ++i) {
        JSValue e = getIndex(vm, list, i);
        if (e.isException())
            return false;
        out.push_back(Handle::adopt(e));
    }
    return true;
}

namespace {

Vec<JSValue> raw(const Vec<Handle>& hs)
{
    Vec<JSValue> v;
    for (const Handle& h : hs)
        v.push_back(h.get());
    return v;
}

NATIVE(reflectApply)
{
    UNUSED();
    if (!isFunction(arg(args, argc, 0)))
        return typeError(vm, describe(vm, arg(args, argc, 0)) + " is not a function");
    if (argc > 2 && isObject(args[2]))
        return vm.functionApplyNative(vm, args[0], args + 1, 2, nullptr);  // (which does without the vectors, mostly)
    Vec<Handle> list;
    if (!listFromArrayLike(vm, arg(args, argc, 2), list))
        return JSValue::exception();
    Vec<JSValue> values = raw(list);
    return vm.call(arg(args, argc, 0), arg(args, argc, 1), values.data(), std::uint32_t(values.size()));
}

NATIVE(reflectConstruct)
{
    UNUSED();
    const JSValue target = argc > 2 ? args[2] : JSValue::undefined();
    auto constructible = [&](JSValue f) {
        if (!isFunction(f))
            return false;
        auto* fn = static_cast<JSFunction*>(asObject(f));
        if (fn->flags & JSFunction::kNative)
            return (fn->flags & JSFunction::kConstructor) != 0;
        return fn->code->constructor;
    };
    if (!constructible(arg(args, argc, 0)))
        return typeError(vm, describe(vm, arg(args, argc, 0)) + " is not a constructor");
    if (argc > 2 && !constructible(target))
        return typeError(vm, describe(vm, target) + " is not a constructor");
    Vec<Handle> list;
    if (!listFromArrayLike(vm, arg(args, argc, 1), list))
        return JSValue::exception();
    Vec<JSValue> values = raw(list);
    return vm.construct(arg(args, argc, 0), values.data(), std::uint32_t(values.size()), target);
}

NATIVE(reflectOp)
{
    UNUSED();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));
    // 0 get, 1 set, 2 has, 3 deleteProperty, 4 defineProperty, 5 getOwnPropertyDescriptor
    JSObject* o = objectArg(vm, arg(args, argc, 0), "Reflect operation");
    if (!o)
        return JSValue::exception();
    Key k = keyArg(vm, arg(args, argc, 1));
    if (!k)
        return JSValue::exception();
    JSValue result;
    int status = 0;
    switch (mode) {
        case 0:
            // (A data property the caches may know: whoever the receiver is.)
            if (!megaByGetter(vm, o, k) && megaGet(vm, o, k, &result)) {
                retain(result);
                break;
            }
            result = getPropertyFrom(vm, o, argc > 2 ? args[2] : args[0], k);
            if (!result.isException() && o->cls() == ObjClass::Plain)
                megaLearnRead(vm, o, k);
            break;
        case 1:
            status = setThrough(vm, o, k, arg(args, argc, 2), argc > 3 ? args[3] : args[0])
                         ? 1
                         : objSet(vm, o, k, arg(args, argc, 2), argc > 3 ? args[3] : args[0]);
            result = status < 0 ? JSValue::exception() : JSValue::boolean(status == 1);
            break;
        case 2:
            if (o->cls() == ObjClass::Plain && o->findOwn(vm, k)) {
                result = JSValue::boolean(true);
                break;
            }
            status = objHasProperty(vm, o, k);
            result = status < 0 ? JSValue::exception() : JSValue::boolean(status == 1);
            break;
        case 3:
            status = objDelete(vm, o, k);
            result = status < 0 ? JSValue::exception() : JSValue::boolean(status == 1);
            break;
        case 4: {
            PropDesc desc;
            if (!isObject(arg(args, argc, 2))) {
                result = typeError(vm, "Property description must be an object");
                break;
            }
            if (!readPropertyDescriptor(vm, asObject(args[2]), &desc)) {
                result = JSValue::exception();
                break;
            }
            status = objDefineOwnProperty(vm, o, k, desc);
            result = status < 0 ? JSValue::exception() : JSValue::boolean(status == 1);
            break;
        }
        default: result = descriptorObject(vm, o, k); break;
    }
    detail::decRef(k);
    return result;
}

/// `arrayIndexOf`, with the names of one digit done here.
[[gnu::always_inline]] static inline bool indexNameOf(const StringCell* name, std::uint32_t* at) noexcept
{
    if (name->length != 1 || (name->bits & StringCell::kLatin1))
        return arrayIndexOf(asCell(const_cast<StringCell*>(name)), at);
    *at = std::uint32_t(name->text()[0]) - u'0';
    return *at < 10;
}

/// What `Reflect.get` (`how` 0, whoever the receiver is), `Reflect.has` (2) and `Reflect.getPrototypeOf` (16) answer of a data
/// property, borrowed; 0 where code of the program would run, or an error is thrown.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmReflect(VM* vm, std::uint64_t target, std::uint64_t key, std::uint32_t how) noexcept
{
    const JSValue t = JSValue::raw(target), k = JSValue::raw(key);
    if (!isObject(t) || asObject(t)->cls() == ObjClass::Proxy)
        return 0;
    JSObject* const o = asObject(t);
    if (o->cls() == ObjClass::Function && (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps))
        return 0;
    if (how == 16) {
        JSObject* p = o->proto(*vm);
        if (p && o->cls() == ObjClass::Arguments && vm->isIntrinsic(p, &Intrinsics::arguments))
            p = p->proto(*vm);  // (as `objGetPrototypeOf`)
        return p ? toJSValue(p).bits : JSValue::null().bits;
    }
    if (hasElems(o)) {
        const auto* const a = static_cast<const JSArray*>(o);
        if (o->cls() == ObjClass::Array && k.bits == JSValue::cell(vm->atoms.length).bits)
            return how ? JSValue::boolean(true).bits : JSValue::boxNumber(double(a->length)).bits;
        std::uint32_t at = k.isInt32() ? std::uint32_t(k.asInt32()) : ~0u;
        if (k.isInt32() || (isString(k) && asString(k)->interned && indexNameOf(asString(k), &at)))
            return at >= a->length || a->holeAt(at) ? 0 : how ? JSValue::boolean(true).bits : a->get(at).bits;
    }
    if (!isSymbol(k) && !isString(k))
        return 0;
    if (isString(k) && !asString(k)->interned)
        try {
            return scriptVmReflect(vm, target, JSValue::cell(vm->ctx.intern(asString(k)->text())).bits, how);
        } catch (...) {
            return 0;
        }
    if (knownAccessor(*vm, o, k.asCell()))
        return how ? JSValue::boolean(true).bits : 0;
    try {
        JSValue found;
        if (!megaGet(*vm, o, k.asCell(), &found)) {
            if (how && o->cls() == ObjClass::Plain && o->findOwn(*vm, k.asCell())) {
                (void)vm->megaTable();
                megaLearnAgain(*vm, o, k.asCell());  // (compiled code looks there first)
                return JSValue::boolean(true).bits;
            }
            if (accessorOf(*vm, o, k.asCell()))
                return how ? JSValue::boolean(true).bits : 0;
            (void)vm->megaTable();
            megaLearnRead(*vm, o, k.asCell());
            if (!megaGet(*vm, o, k.asCell(), &found))
                return 0;
        }
        if (!how && megaByGetter(*vm, o, k.asCell()))  // (the getter answers for the receiver)
            return 0;
        return how ? JSValue::boolean(vm->megaOf(o->h.shape, k.asCell())->index != VM::kMegaAbsent).bits : found.bits;
    } catch (...) {
        return 0;
    }
}
/// `Reflect.set(target, key, value, receiver)`: true where `setThrough` stored it, else 0.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmReflectSet(VM* vm, std::uint64_t target, std::uint64_t key, std::uint64_t value,
                                                           std::uint64_t receiver) noexcept
{
    const JSValue t = JSValue::raw(target), k = JSValue::raw(key);
    return isObject(t) && (isSymbol(k) || (isString(k) && asString(k)->interned)) &&
                   setThrough(*vm, asObject(t), k.asCell(), JSValue::raw(value), JSValue::raw(receiver))
               ? JSValue::boolean(true).bits
               : 0;
}
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmReflectGetDirect(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    return argc < 2 ? 0 : scriptVmReflect(vm, thisAndArgs[1].bits, thisAndArgs[2].bits, 0);
}
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmReflectHasDirect(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    return argc < 2 ? 0 : scriptVmReflect(vm, thisAndArgs[1].bits, thisAndArgs[2].bits, 2);
}
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmReflectSetDirect(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    return argc < 3 ? 0 : scriptVmReflectSet(vm, thisAndArgs[1].bits, thisAndArgs[2].bits, thisAndArgs[3].bits, thisAndArgs[argc > 3 ? 4 : 1].bits);
}

NATIVE(reflectOwnKeys)
{
    UNUSED();
    JSObject* o = objectArg(vm, arg(args, argc, 0), "Reflect.ownKeys");
    if (!o)
        return JSValue::exception();
    if (const JSValue names = namesOfShape(vm, o, true); !names.isUndefined())
        return names;
    Vec<Handle> keys;
    if (!objOwnKeys(vm, o, keys))
        return JSValue::exception();
    return keysArray(vm, keys);
}

NATIVE(reflectProto)
{
    UNUSED();
    JSObject* o = objectArg(vm, arg(args, argc, 0), data ? "Reflect.setPrototypeOf" : "Reflect.getPrototypeOf");
    if (!o)
        return JSValue::exception();
    if (!data) {
        Handle p;
        if (objGetPrototypeOf(vm, o, &p) < 0)
            return JSValue::exception();
        return p.take();
    }
    const JSValue p = arg(args, argc, 1);
    if (!(isObject(p) || p.isNull()))
        return typeError(vm, "Object prototype may only be an Object or null");
    const int r = objSetPrototypeOf(vm, o, p);
    return r < 0 ? JSValue::exception() : JSValue::boolean(r == 1);
}

// -------------------------------------------------------------------- Array ---

}  // namespace

double toIntegerOr(VM& vm, JSValue v, double fallback, bool* ok)
{
    *ok = true;
    if (v.isUndefined())
        return fallback;
    double d;
    if (!toNumber(vm, v, &d)) {
        *ok = false;
        return 0;
    }
    return d != d ? 0 : std::trunc(d);
}

namespace {

// ------------------------------------------------------------------- String ---

NATIVE(stringAt)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "String.prototype.at called on null or undefined");
    Handle text = Handle::adopt(toStringValue(vm, self));
    if (text.get().isException())
        return JSValue::exception();
    bool ok;
    double i = toIntegerOr(vm, arg(args, argc, 0), 0, &ok);
    if (!ok)
        return JSValue::exception();
    const StringView v = asString(text.get())->text();
    if (i < 0)
        i += double(v.size());
    if (i < 0 || i >= double(v.size()))
        return JSValue::undefined();
    return makeString(vm, v.substr(std::size_t(i), 1));
}

NATIVE(stringCodePointAt)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "String.prototype.codePointAt called on null or undefined");
    Handle text = Handle::adopt(toStringValue(vm, self));
    if (text.get().isException())
        return JSValue::exception();
    bool ok;
    const double i = toIntegerOr(vm, arg(args, argc, 0), 0, &ok);
    if (!ok)
        return JSValue::exception();
    const StringView v = asString(text.get())->text();
    if (i < 0 || i >= double(v.size()))
        return JSValue::undefined();
    const std::size_t at = std::size_t(i);
    std::uint32_t c = v[at];
    if (base::isHighSurrogate(c) && at + 1 < v.size() && base::isLowSurrogate(v[at + 1]))
        c = base::joinSurrogates(c, v[at + 1]);
    return JSValue::int32(std::int32_t(c));
}

NATIVE(stringFromCodePoint)
{
    UNUSED();
    String out;
    for (std::uint32_t i = 0; i < argc; ++i) {
        double d;
        if (!toNumber(vm, args[i], &d))
            return JSValue::exception();
        if (d != std::trunc(d) || d < 0 || d > 0x10ffff)
            return vm.throwError(ErrorCode::RangeError, "Invalid code point " + toUtf8(StringView(script::internal::numberToString(d))));
        const std::uint32_t c = std::uint32_t(d);
        base::appendCodePointUtf16(out, c);
    }
    return makeBuilt(vm, out);
}

/// `normalize(form)`: the text in the form asked for, NFC when none is. (A build without the Unicode tables gives the text
/// as it is.)
NATIVE(stringNormalize)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "String.prototype.normalize called on null or undefined");
    JSValue t = toStringValue(vm, self);
    if (t.isException())
        return t;
    Handle keep = Handle::adopt(t);
    const JSValue form = arg(args, argc, 0);
    bool compose = true, compatibility = false;
    if (!form.isUndefined()) {
        JSValue f = toStringValue(vm, form);
        if (f.isException())
            return f;
        Handle fk = Handle::adopt(f);
        const StringView name = asString(f)->text();
        if (name != StringView(u"NFC") && name != StringView(u"NFD") && name != StringView(u"NFKC") && name != StringView(u"NFKD"))
            return vm.throwError(ErrorCode::RangeError, "The normalization form should be one of NFC, NFD, NFKC, NFKD.");
        compose = name.back() == u'C';
        compatibility = name.size() == 4;
    }
    const StringView text = asString(t)->text();
    if (ecmascript::unicode::isNormal(text, compose, compatibility))
        return keep.take();
    const std::u16string normal = ecmascript::unicode::normalize(text, compose, compatibility, ContextImpl::kMaxStringLength);
    return makeBuilt(vm, normal);
}

// ------------------------------------------------------------------- Number ---

NATIVE(numberFormat)
{
    UNUSED();
    self = unwrapped(self, ObjClass::Number);
    if (!self.isNumber())
        return typeError(vm, "Number.prototype method requires that 'this' be a Number");
    const double d = self.asNumber();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 toPrecision, 1 toExponential
    const JSValue a = arg(args, argc, 0);
    if (mode == 0 && a.isUndefined())
        return makeString(vm, StringView(script::internal::numberToString(d)));
    bool ok;
    const double digits = toIntegerOr(vm, a, 0, &ok);
    if (!ok)
        return JSValue::exception();
    if (!std::isfinite(d))
        return makeString(vm, StringView(script::internal::numberToString(d)));
    if (mode == 0) {
        if (digits < 1 || digits > 100)
            return vm.throwError(ErrorCode::RangeError, "toPrecision() argument must be between 1 and 100");
        return textOnce(vm, StringView(ecmascript::numberToPrecision(d, int(digits))));
    }
    if (digits < 0 || digits > 100)
        return vm.throwError(ErrorCode::RangeError, "toExponential() argument must be between 0 and 100");
    if (a.isUndefined()) {
        // As many digits as it takes for the text to read back as the same number.
        for (int n = 0; n <= 20; ++n) {
            const String text = ecmascript::numberToExponential(d, n);
            if (ecmascript::stringToNumber(StringView(text)) == d || n == 20)
                return makeString(vm, StringView(text));
        }
    }
    return textOnce(vm, StringView(ecmascript::numberToExponential(d, int(digits))));
}

// --------------------------------------------------------------------- Math ---

// ------------------------------------------------------------------- BigInt ---

NATIVE(bigintCtor)
{
    UNUSED();
    if (!vm.newTarget.isUndefined())
        return typeError(vm, "BigInt is not a constructor");
    JSValue prim = toPrimitive(vm, arg(args, argc, 0), false);
    if (prim.isException())
        return prim;
    Handle keep = Handle::adopt(prim);
    if (isBigInt(prim)) {
        retain(prim);
        return prim;
    }
    if (prim.isNumber()) {
        const double d = prim.asNumber();
        if (!std::isfinite(d) || d != std::trunc(d))
            return vm.throwError(ErrorCode::RangeError, "The number " + toUtf8(StringView(script::internal::numberToString(d))) +
                                                              " cannot be converted to a BigInt because it is not an integer");
        return bigintFromDouble(vm, d);
    }
    if (prim.isBool())
        return bigintFromDouble(vm, prim == JSValue::boolean(true) ? 1 : 0);
    if (isString(prim)) {
        bool ok;
        JSValue r = bigintFromText(vm, asString(prim)->text(), &ok);
        if (!ok) {
            if (r.isException())
                return r;
            return vm.throwError(ErrorCode::SyntaxError, "Cannot convert " + toUtf8(asString(prim)->text()) + " to a BigInt");
        }
        return r;
    }
    return typeError(vm, "Cannot convert " + describe(vm, prim) + " to a BigInt");
}

NATIVE(bigintAsNFn)
{
    UNUSED();
    const bool isSigned = data == nullptr;
    bool ok;
    const double bits = toIntegerOr(vm, arg(args, argc, 0), 0, &ok);
    if (!ok)
        return JSValue::exception();
    if (bits < 0 || bits > 9007199254740991.0)
        return vm.throwError(ErrorCode::RangeError, "Invalid value: not (convertible to) a safe integer");
    // ToBigInt: a BigInt, or a boolean or string that makes one, after ToPrimitive.
    Handle big;
    {
        JSValue prim = toPrimitive(vm, arg(args, argc, 1), false);
        if (prim.isException())
            return prim;
        Handle keep = Handle::adopt(prim);
        if (isBigInt(prim)) {
            big = Handle::retained(prim);
        } else if (prim.isBool()) {
            big = Handle::adopt(bigintFromDouble(vm, prim == JSValue::boolean(true) ? 1 : 0));
        } else if (isString(prim)) {
            bool bigOk;
            JSValue r = bigintFromText(vm, asString(prim)->text(), &bigOk);
            if (!bigOk) {
                if (r.isException())
                    return r;
                return vm.throwError(ErrorCode::SyntaxError, "Cannot convert " + toUtf8(asString(prim)->text()) + " to a BigInt");
            }
            big = Handle::adopt(r);
        } else {
            return typeError(vm, "Cannot convert " + describe(vm, prim) + " to a BigInt");
        }
    }
    return bigintAsN(vm, std::uint64_t(bits), big.get(), isSigned);
}

NATIVE(bigintToStringFn)
{
    UNUSED();
    self = unwrapped(self, ObjClass::BigInt);
    if (!isBigInt(self))
        return typeError(vm, "BigInt.prototype.toString requires that 'this' be a BigInt");
    bool ok;
    const double radix = toIntegerOr(vm, arg(args, argc, 0), 10, &ok);
    if (!ok)
        return JSValue::exception();
    if (radix < 2 || radix > 36)
        return vm.throwError(ErrorCode::RangeError, "toString() radix must be between 2 and 36");
    return bigintToString(vm, self, int(radix));
}

/// BigInt.prototype.toLocaleString: the decimal text; a locale is not a radix.
NATIVE(bigintToLocaleStringFn)
{
    const JSValue text = bigintToStringFn(vm, self, nullptr, 0, data);
    if (text.isException())
        return text;
    // Intl takes the number as its decimal text.
    const Handle keep = Handle::adopt(text);
    const JSValue forIntl[] = {text, arg(args, argc, 0), arg(args, argc, 1)};
    if (JSValue out; intlCall(vm, "numberToLocaleString", forIntl, 3, &out))
        return out;
    retain(text);
    return text;
}

NATIVE(bigintValueOfFn)
{
    UNUSED();
    self = unwrapped(self, ObjClass::BigInt);
    if (!isBigInt(self))
        return typeError(vm, "BigInt.prototype.valueOf requires that 'this' be a BigInt");
    retain(self);
    return self;
}

}  // namespace

JSValue ownDescriptorObject(VM& vm, JSObject* o, Key key) { return descriptorObjectOf(vm, o, key); }

void installMore(VM& vm)
{
    JSObject* objectProto = vm.protos.object;
    Key objectKey = vm.internKey(std::string_view("Object"));
    JSValue* objectSlot = vm.global->findOwn(vm, objectKey);
    detail::decRef(objectKey);
    auto* objectCtorFn = static_cast<JSFunction*>(asObject(*objectSlot));

    method(vm, objectCtorFn, "getOwnPropertyNames", objectGetOwnPropertyNames, 1, reinterpret_cast<void*>(0));
    method(vm, objectCtorFn, "getOwnPropertySymbols", objectGetOwnPropertyNames, 1, reinterpret_cast<void*>(1));
    method(vm, objectCtorFn, "getOwnPropertyDescriptor", objectGetOwnPropertyDescriptor, 2);
    method(vm, objectCtorFn, "getOwnPropertyDescriptors", objectGetOwnPropertyDescriptors, 1);
    method(vm, objectCtorFn, "defineProperties", objectDefineProperties, 2);
    method(vm, objectCtorFn, "fromEntries", objectFromEntries, 1);
    method(vm, objectCtorFn, "is", objectIs, 2)->flags |= JSFunction::kLeaf;  // (`sameValue` is noexcept)
    method(vm, objectCtorFn, "hasOwn", objectHasOwn, 2);
    method(vm, objectCtorFn, "isExtensible", objectExtensibility, 1, reinterpret_cast<void*>(0));
    method(vm, objectCtorFn, "preventExtensions", objectExtensibility, 1, reinterpret_cast<void*>(1));
    method(vm, objectCtorFn, "seal", objectExtensibility, 1, reinterpret_cast<void*>(2));
    method(vm, objectCtorFn, "isSealed", objectExtensibility, 1, reinterpret_cast<void*>(3));
    method(vm, objectProto, "propertyIsEnumerable", objectPropertyIsEnumerable, 1);
    method(vm, objectProto, "toLocaleString", objectToLocaleString, 0);
    method(vm, objectProto, "__defineGetter__", objectDefineAccessorLegacy, 2, nullptr);
    method(vm, objectProto, "__defineSetter__", objectDefineAccessorLegacy, 2, reinterpret_cast<void*>(1));
    method(vm, objectProto, "__lookupGetter__", objectLookupAccessorLegacy, 1, nullptr);
    method(vm, objectProto, "__lookupSetter__", objectLookupAccessorLegacy, 1, reinterpret_cast<void*>(1));
    {
        Key key = vm.internKey(std::string_view("__proto__"));
        Key gname = vm.internKey(std::string_view("get __proto__"));
        Key sname = vm.internKey(std::string_view("set __proto__"));
        JSFunction* g = vm.newNativeFunction(vm.protos.function, protoGetter, nullptr, gname, 0);
        Handle gk = Handle::adopt(toJSValue(g));
        JSFunction* st = vm.newNativeFunction(vm.protos.function, protoSetter, nullptr, sname, 1);
        Handle sk = Handle::adopt(toJSValue(st));
        defineAccessor(vm, objectProto, key, toJSValue(g), toJSValue(st), attr::kConfigurable);
        detail::decRef(key);
        detail::decRef(gname);
        detail::decRef(sname);
    }

    // Reflect.
    JSObject* reflect = vm.newObject(objectProto);
    defineGlobal(vm, "Reflect", toJSValue(reflect));
    method(vm, reflect, "apply", reflectApply, 3);
    method(vm, reflect, "construct", reflectConstruct, 2);
    method(vm, reflect, "get", reflectOp, 2, reinterpret_cast<void*>(0))->rare()->direct = scriptVmReflectGetDirect;
    method(vm, reflect, "set", reflectOp, 3, reinterpret_cast<void*>(1))->rare()->direct = scriptVmReflectSetDirect;
    method(vm, reflect, "has", reflectOp, 2, reinterpret_cast<void*>(2))->rare()->direct = scriptVmReflectHasDirect;
    method(vm, reflect, "deleteProperty", reflectOp, 2, reinterpret_cast<void*>(3));
    method(vm, reflect, "defineProperty", reflectOp, 3, reinterpret_cast<void*>(4));
    method(vm, reflect, "getOwnPropertyDescriptor", reflectOp, 2, reinterpret_cast<void*>(5));
    method(vm, reflect, "ownKeys", reflectOwnKeys, 1);
    method(vm, reflect, "getPrototypeOf", reflectProto, 1, nullptr);
    method(vm, reflect, "setPrototypeOf", reflectProto, 2, reinterpret_cast<void*>(1));
    method(vm, reflect, "isExtensible", objectExtensibility, 1, reinterpret_cast<void*>(4));
    method(vm, reflect, "preventExtensions", objectExtensibility, 1, reinterpret_cast<void*>(5));

    // String.
    Key stringKey = vm.internKey(std::string_view("String"));
    auto* stringCtorFn = static_cast<JSFunction*>(asObject(*vm.global->findOwn(vm, stringKey)));
    detail::decRef(stringKey);
    method(vm, stringCtorFn, "fromCodePoint", stringFromCodePoint, 1);
    JSObject* sp = vm.protos.string;
    {   // String.prototype is itself a String object around "" (and Number's and Boolean's around 0 and false, below).
        JSValue empty = makeString(vm, StringView(u""));
        wrapPrimitive(vm, sp, ObjClass::String, empty);
        release(empty);
    }
    method(vm, sp, "at", stringAt, 1)->flags |= JSFunction::kTame;
    method(vm, sp, "codePointAt", stringCodePointAt, 1)->flags |= JSFunction::kTame;
    method(vm, sp, "normalize", stringNormalize, 0);
    method(vm, sp, "toLocaleLowerCase", [](VM& vm2, JSValue self, const JSValue* args, std::uint32_t argc, void*) -> JSValue {
        if (self.isNullish())
            return typeError(vm2, "String.prototype.toLocaleLowerCase called on null or undefined");
        JSValue t = toStringValue(vm2, self);
        if (t.isException())
            return t;
        Handle keep = Handle::adopt(t);
        // With a locale, Intl's rules for its language (Turkish, Lithuanian, ...); with none, the plain ones.
        if (!arg(args, argc, 0).isUndefined()) {
            const JSValue forIntl[] = {t, args[0], JSValue::boolean(false)};
            if (JSValue out; intlCall(vm2, "toLocaleCase", forIntl, 3, &out))
                return out;
        }
        Key k = vm2.internKey(std::string_view("toLowerCase"));
        JSValue f = getProperty(vm2, t, k);
        detail::decRef(k);
        Handle fk = Handle::adopt(f);
        return vm2.call(f, t, nullptr, 0);
    }, 0);
    method(vm, sp, "toLocaleUpperCase", [](VM& vm2, JSValue self, const JSValue* args, std::uint32_t argc, void*) -> JSValue {
        if (self.isNullish())
            return typeError(vm2, "String.prototype.toLocaleUpperCase called on null or undefined");
        JSValue t = toStringValue(vm2, self);
        if (t.isException())
            return t;
        Handle keep = Handle::adopt(t);
        // With a locale, Intl's rules for its language (Turkish, Lithuanian, ...); with none, the plain ones.
        if (!arg(args, argc, 0).isUndefined()) {
            const JSValue forIntl[] = {t, args[0], JSValue::boolean(true)};
            if (JSValue out; intlCall(vm2, "toLocaleCase", forIntl, 3, &out))
                return out;
        }
        Key k = vm2.internKey(std::string_view("toUpperCase"));
        JSValue f = getProperty(vm2, t, k);
        detail::decRef(k);
        Handle fk = Handle::adopt(f);
        return vm2.call(f, t, nullptr, 0);
    }, 0);
    for (const auto& alias : {std::pair<const char*, const char*>{"trimLeft", "trimStart"}, {"trimRight", "trimEnd"}}) {
        Key from = vm.internKey(std::string_view(alias.second));
        Key to = vm.internKey(std::string_view(alias.first));
        if (JSValue* f = sp->findOwn(vm, from)) {
            retain(*f);
            sp->putOwn(vm, to, *f, attr::kWritable | attr::kConfigurable);
        }
        detail::decRef(from);
        detail::decRef(to);
    }

    // Number.
    JSObject* np = vm.protos.number;
    wrapPrimitive(vm, np, ObjClass::Number, JSValue::int32(0));
    wrapPrimitive(vm, vm.protos.boolean, ObjClass::Boolean, JSValue::boolean(false));
    method(vm, np, "toPrecision", numberFormat, 1, reinterpret_cast<void*>(0));
    method(vm, np, "toExponential", numberFormat, 1, reinterpret_cast<void*>(1));

    // BigInt.
    {
        JSObject* bp = vm.newObject(objectProto);
        vm.setIntrinsic(&vm.protos.bigint, bp);
        release(toJSValue(bp));
        JSFunction* bigCtor = constructor(vm, "BigInt", bigintCtor, 1, bp);
        bigCtor->flags |= JSFunction::kTame;
        method(vm, bigCtor, "asIntN", bigintAsNFn, 2, nullptr);
        method(vm, bigCtor, "asUintN", bigintAsNFn, 2, reinterpret_cast<void*>(1));
        method(vm, bp, "toString", bigintToStringFn, 0);
        method(vm, bp, "toLocaleString", bigintToLocaleStringFn, 0);
        method(vm, bp, "valueOf", bigintValueOfFn, 0);
        bp->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("BigInt")), attr::kConfigurable);
    }
    // Math.
    Key mathKey = vm.internKey(std::string_view("Math"));
    JSObject* math = asObject(*vm.global->findOwn(vm, mathKey));
    detail::decRef(mathKey);
    struct Unary
    {
        const char* name;
        double (SCRIPT_JIT_ABI* fn)(double);  // compiled code calls these too
    };
    for (Unary u : {Unary{"asin", [](double x) SCRIPT_JIT_ABI { return std::asin(x); }}, Unary{"acos", [](double x) SCRIPT_JIT_ABI { return std::acos(x); }},
                    Unary{"sinh", [](double x) SCRIPT_JIT_ABI { return std::sinh(x); }}, Unary{"cosh", [](double x) SCRIPT_JIT_ABI { return std::cosh(x); }},
                    Unary{"tanh", [](double x) SCRIPT_JIT_ABI { return std::tanh(x); }}, Unary{"asinh", [](double x) SCRIPT_JIT_ABI { return std::asinh(x); }},
                    Unary{"acosh", [](double x) SCRIPT_JIT_ABI { return std::acosh(x); }}, Unary{"atanh", [](double x) SCRIPT_JIT_ABI { return std::atanh(x); }},
                    Unary{"expm1", [](double x) SCRIPT_JIT_ABI { return std::expm1(x); }}, Unary{"log1p", [](double x) SCRIPT_JIT_ABI { return std::log1p(x); }},
                    Unary{"fround", bi::mathFround}, Unary{"clz32", bi::mathClz32}})
        method(vm, math, u.name, mathUnaryNative(), 1, reinterpret_cast<void*>(u.fn));
    value(vm, math, "LOG2E", JSValue::boxDouble(1.4426950408889634), 0);
    value(vm, math, "LOG10E", JSValue::boxDouble(0.4342944819032518), 0);
    value(vm, math, "SQRT1_2", JSValue::boxDouble(0.7071067811865476), 0);
    math->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("Math")), attr::kConfigurable);
}

}  // namespace bi

FastNative stringCodePointNative() noexcept
{
    return bi::stringCodePointAt;
}
FastNative ownNamesNative() noexcept { return bi::objectGetOwnPropertyNames; }
FastNative reflectOpNative() noexcept { return bi::reflectOp; }
FastNative stringFromCodePointNative() noexcept { return bi::stringFromCodePoint; }
FastNative reflectProtoNative() noexcept { return bi::reflectProto; }

FastNative objectIsNative() noexcept
{
    return bi::objectIs;
}
}  // namespace vm
}  // namespace internal
}  // namespace script
