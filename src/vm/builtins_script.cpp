// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Built-in functions written in JavaScript: the ones whose steps await, which a native would have to spell as a chain
// of promise reactions. What the program sees is a native function (`scriptBuiltin`); the JavaScript behind it is
// compiled at its first call (`lazyBuiltin`) and reaches the engine through the helpers below, never through a global
// name or a prototype's method, which the program may have changed.

#include "script/internal/vm/compiler.hpp"
#include "builtins_util.hpp"
#include "script/internal/vm/operators.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

/// call(f, thisValue, ...args)
NATIVE(helperCall)
{
    UNUSED();
    return vm.call(arg(args, argc, 0), arg(args, argc, 1), argc > 2 ? args + 2 : nullptr, argc > 2 ? argc - 2 : 0);
}

NATIVE(helperIsConstructor)
{
    UNUSED();
    return JSValue::boolean(isConstructor(arg(args, argc, 0)));
}

/// construct(C, ...args)
NATIVE(helperConstruct)
{
    UNUSED();
    return vm.construct(arg(args, argc, 0), argc > 1 ? args + 1 : nullptr, argc > 1 ? argc - 1 : 0);
}

/// defineValue(object, key, value): CreateDataPropertyOrThrow.
NATIVE(helperDefineValue)
{
    UNUSED();
    Key key = toPropertyKey(vm, arg(args, argc, 1));
    if (!key)
        return JSValue::exception();
    PropDesc d;
    d.hasValue = d.hasWritable = d.hasEnumerable = d.hasConfigurable = true;
    d.writable = d.enumerable = d.configurable = true;
    d.value = Handle::retained(arg(args, argc, 2));
    const int r = objDefineOwnProperty(vm, asObject(args[0]), key, d);
    detail::decRef(key);
    if (r < 0)
        return JSValue::exception();
    if (r == 0)
        return typeError(vm, "Cannot define property " + describe(vm, arg(args, argc, 1)));
    return JSValue::undefined();
}

/// getMethod(value, key): GetMethod.
NATIVE(helperGetMethod)
{
    UNUSED();
    Key key = toPropertyKey(vm, arg(args, argc, 1));
    if (!key)
        return JSValue::exception();
    const JSValue f = getProperty(vm, arg(args, argc, 0), key);
    detail::decRef(key);
    if (f.isException() || isFunction(f))
        return f;
    if (f.isNullish())
        return JSValue::undefined();
    const std::string what = describe(vm, f);
    release(f);
    return typeError(vm, what + " is not a function");
}

NATIVE(helperToObject)
{
    UNUSED();
    return toObject(vm, arg(args, argc, 0));
}

/// lengthOf(object): LengthOfArrayLike.
NATIVE(helperLengthOf)
{
    UNUSED();
    Handle v = Handle::adopt(getProperty(vm, arg(args, argc, 0), vm.atoms.length));
    double d = 0;
    if (v.get().isException() || !toNumber(vm, v.get(), &d))
        return JSValue::exception();
    d = d != d ? 0 : std::trunc(d);
    return JSValue::boxNumber(d <= 0 ? 0 : std::min(d, 9007199254740991.0));
}

/// newArray(length): an empty array for that many elements (ArrayCreate; the elements come one by one).
NATIVE(helperNewArray)
{
    UNUSED();
    if (arg(args, argc, 0).asNumber() > 4294967295.0)
        return vm.throwError(ErrorCode::RangeError, "Invalid array length");
    return toJSValue(vm.newArray(vm.protos.array));
}

NATIVE(helperThrowTypeError)
{
    UNUSED();
    return typeError(vm, toUtf8(asString(args[0])->text()));
}

/// ownKeys(object): its own keys, an array.
NATIVE(helperOwnKeys)
{
    UNUSED();
    Vec<Handle> keys;
    if (!objOwnKeys(vm, asObject(args[0]), keys))
        return JSValue::exception();
    JSArray* a = vm.newArray(vm.protos.array);
    for (const Handle& k : keys) {
        retain(k.get());
        a->append(vm, k.get());
    }
    return toJSValue(a);
}

/// isEnumerableOwn(object, key): whether the object has the key as an enumerable property of its own.
NATIVE(helperIsEnumerableOwn)
{
    UNUSED();
    PropDesc d;
    const int has = objGetOwnProperty(vm, asObject(args[0]), static_cast<Key>(args[1].asCell()), &d);
    return has < 0 ? JSValue::exception() : JSValue::boolean(has == 1 && d.enumerable);
}

/// disposeTake(stack): whether an AsyncDisposableStack is to be disposed of now.
NATIVE(helperDisposeTake)
{
    UNUSED();
    return disposeAsyncStackTake(vm, arg(args, argc, 0));
}

/// disposeStep(stack, done): what to await next, or `done` when nothing is left.
NATIVE(helperDisposeStep)
{
    UNUSED();
    const JSValue r = disposeStep(vm, args[0]);
    if (!r.isHole())
        return r;
    retain(args[1]);
    return args[1];
}

NATIVE(helperDisposeFail)
{
    UNUSED();
    disposeFail(vm, args[0], arg(args, argc, 1));
    return JSValue::undefined();
}

struct ScriptBuiltin
{
    const char* holder;  ///< the global the function is a property of; null for one that `newScriptBuiltin` hands out
    const char* name;
    std::uint32_t length;
    std::uint16_t nparams;
    std::string_view text;
};

// Promise.allKeyed (settled: false) and Promise.allSettledKeyed (true): the promises of an object's own enumerable
// properties, awaited together; the result is an object with the same keys.
#define SCRIPT_PROMISE_KEYED(settled) \
    "function (promises) { const settled = " settled ";" R"JS(
    const C = this;
    let resolve, reject;
    if (!isConstructor(C))
        throwTypeError('Promise.allKeyed: this is not a constructor');
    const promise = construct(C, (a, b) => {
        if (resolve !== void 0 || reject !== void 0)
            throwTypeError('Promise executor has already been invoked');
        resolve = a;
        reject = b;
    });
    if (typeof resolve !== 'function' || typeof reject !== 'function')
        throwTypeError('Promise resolve or reject function is not callable');
    try {
        const promiseResolve = C.resolve;
        if (typeof promiseResolve !== 'function')
            throwTypeError('Promise resolve is not a function');
        if (promises === null || (typeof promises !== 'object' && typeof promises !== 'function'))
            throwTypeError('Promise.allKeyed: the promises must be an object');
        const allKeys = ownKeys(promises);
        const keys = [], values = [];
        let remaining = 1, count = 0;
        const finish = () => {
            const result = { __proto__: null };
            for (let i = 0; i < count; i++)
                defineValue(result, keys[i], values[i]);
            call(resolve, void 0, result);
        };
        for (let k = 0; k < allKeys.length; k++) {
            const key = allKeys[k];
            if (!isEnumerableOwn(promises, key))
                continue;
            const value = promises[key];
            const index = count++;
            defineValue(keys, index, key);
            defineValue(values, index, void 0);
            const nextPromise = call(promiseResolve, C, value);
            let alreadyCalled = false;
            remaining++;
            nextPromise.then((x) => {
                if (alreadyCalled)
                    return;
                alreadyCalled = true;
                defineValue(values, index, settled ? { status: 'fulfilled', value: x } : x);
                if (--remaining === 0)
                    finish();
            }, !settled ? reject : (x) => {
                if (alreadyCalled)
                    return;
                alreadyCalled = true;
                defineValue(values, index, { status: 'rejected', reason: x });
                if (--remaining === 0)
                    finish();
            });
        }
        if (--remaining === 0)
            finish();
    } catch (error) {
        call(reject, void 0, error);
    }
    return promise;
})JS"

const ScriptBuiltin kScriptBuiltins[] = {
    // Array.fromAsync(asyncItems, mapper, thisArg). The loops are `for await` over an object that hands out the
    // iterator the method found, so each is closed the way the language closes it.
    {"Array", "fromAsync", 1, 3, R"JS(function (asyncItems, mapper = void 0, thisArg = void 0) {
    const C = this;
    return (async () => {
        const mapping = mapper !== void 0;
        if (mapping && typeof mapper !== 'function')
            throwTypeError('Array.fromAsync: the mapper is not a function');
        let source;
        const asyncMethod = getMethod(asyncItems, symAsyncIterator);
        if (asyncMethod !== void 0) {
            source = { __proto__: null, [symAsyncIterator]: () => call(asyncMethod, asyncItems) };
        } else {
            const syncMethod = getMethod(asyncItems, symIterator);
            if (syncMethod !== void 0)
                source = { __proto__: null, [symIterator]: () => call(syncMethod, asyncItems) };
        }
        if (source !== void 0) {
            const A = isConstructor(C) ? construct(C) : [];
            let k = 0;
            for await (const value of source) {
                defineValue(A, k, mapping ? await call(mapper, thisArg, value, k) : value);
                k++;
            }
            A.length = k;
            return A;
        }
        const arrayLike = toObject(asyncItems);
        const len = lengthOf(arrayLike);
        const A = isConstructor(C) ? construct(C, len) : newArray(len);
        for (let k = 0; k < len; k++) {
            const value = await arrayLike[k];
            defineValue(A, k, mapping ? await call(mapper, thisArg, value, k) : value);
        }
        A.length = len;
        return A;
    })();
})JS"},
    {"Promise", "allKeyed", 1, 1, SCRIPT_PROMISE_KEYED("false")},
    {"Promise", "allSettledKeyed", 1, 1, SCRIPT_PROMISE_KEYED("true")},
    // AsyncDisposableStack.prototype.disposeAsync(): the steps are the engine's (`disposeStep`), the awaits between them
    // are here.
    {nullptr, "disposeAsync", 0, 0, R"JS(function () {
    const stack = this;
    return (async () => {
        if (!disposeTake(stack))
            return;
        const done = {};
        for (;;) {
            const awaited = disposeStep(stack, done);
            if (awaited === done)
                return;
            try {
                await awaited;
            } catch (error) {
                disposeFail(stack, error);
            }
        }
    })();
})JS"},
    // %AsyncIteratorPrototype%[Symbol.asyncDispose](): the iterator's `return`, if it has one, awaited.
    {nullptr, "[Symbol.asyncDispose]", 0, 0, R"JS(function () {
    const iterator = this;
    return (async () => {
        const method = getMethod(iterator, 'return');
        if (method !== void 0)
            await call(method, iterator);
    })();
})JS"},
};

static_assert(std::size(kScriptBuiltins) <= sizeof(VM::scriptBuiltins) / sizeof(JSValue), "room for each in the VM");

/// Function `index` of `kScriptBuiltins`, made at its first use with a box for each helper its text names.
JSValue scriptFunction(VM& vm, std::size_t index)
{
    JSValue& made = vm.scriptBuiltins[index];
    if (!made.isUndefined())
        return made;
    const struct
    {
        const char16_t* name;
        FastNative native;  ///< null: a symbol
        Key symbol;
    } helpers[] = {
        {u"call", helperCall, nullptr},
        {u"isConstructor", helperIsConstructor, nullptr},
        {u"construct", helperConstruct, nullptr},
        {u"defineValue", helperDefineValue, nullptr},
        {u"getMethod", helperGetMethod, nullptr},
        {u"toObject", helperToObject, nullptr},
        {u"lengthOf", helperLengthOf, nullptr},
        {u"newArray", helperNewArray, nullptr},
        {u"throwTypeError", helperThrowTypeError, nullptr},
        {u"ownKeys", helperOwnKeys, nullptr},
        {u"isEnumerableOwn", helperIsEnumerableOwn, nullptr},
        {u"disposeTake", helperDisposeTake, nullptr},
        {u"disposeStep", helperDisposeStep, nullptr},
        {u"disposeFail", helperDisposeFail, nullptr},
        {u"symIterator", nullptr, vm.atoms.symIterator},
        {u"symAsyncIterator", nullptr, vm.atoms.symAsyncIterator},
    };
    const ScriptBuiltin& b = kScriptBuiltins[index];
    std::vector<std::u16string> names;
    std::vector<Box*> boxes;
    for (const auto& h : helpers) {
        const std::string name = toUtf8(StringView(h.name));
        // (A helper whose name is the start of another's is listed too: a box more, and no harm.)
        if (b.text.find(name) == std::string_view::npos)
            continue;
        names.emplace_back(h.name);
        if (h.native) {
            boxes.push_back(vm.newBox(toJSValue(vm.newNativeFunction(vm.protos.function, h.native, nullptr, nullptr, 0))));
        } else {
            retain(JSValue::cell(h.symbol));
            boxes.push_back(vm.newBox(JSValue::cell(h.symbol)));
        }
    }
    CodeBlock* code = lazyBuiltin(vm, b.text, std::make_shared<const String>(u"<builtin>"), b.name, b.length, b.nparams, names);
    made = toJSValue(vm.newFunction(vm.protos.function, code, boxes.data(), std::uint32_t(boxes.size())));
    vm.releaseCode(code);  // the function has its own count
    for (Box* box : boxes)
        detail::decRef(reinterpret_cast<CellPtr>(box));
    return made;
}

/// What the program calls: the function in JavaScript does the work.
NATIVE(scriptBuiltin)
{
    return vm.call(scriptFunction(vm, std::size_t(reinterpret_cast<std::intptr_t>(data))), self, args, argc);
}

}  // namespace

JSFunction* newScriptBuiltin(VM& vm, const char* name)
{
    std::size_t i = 0;
    while (std::string_view(kScriptBuiltins[i].name) != name)
        ++i;
    Key key = vm.internKey(std::string_view(name));
    JSFunction* f = vm.newNativeFunction(vm.protos.function, scriptBuiltin, reinterpret_cast<void*>(std::intptr_t(i)), key, kScriptBuiltins[i].length);
    detail::decRef(key);
    return f;
}

void installScriptBuiltins(VM& vm)
{
    for (std::size_t i = 0; i < std::size(kScriptBuiltins); ++i) {
        const ScriptBuiltin& b = kScriptBuiltins[i];
        if (!b.holder)
            continue;
        Key k = vm.internKey(std::string_view(b.holder));
        JSValue* slot = vm.global->findOwn(vm, k);
        detail::decRef(k);
        if (slot && isObject(*slot))
            method(vm, asObject(*slot), b.name, scriptBuiltin, b.length, reinterpret_cast<void*>(std::intptr_t(i)));
    }
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
