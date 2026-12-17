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

/// defineMethod(target, key, value, which): DefineMethodProperty of a decorated method (which 0), getter (1) or setter (2).
NATIVE(helperDefineMethod)
{
    UNUSED();
    Key key = toPropertyKey(vm, args[1]);
    if (!key)
        return JSValue::exception();
    const double which = args[3].asNumber();
    PropDesc d;
    d.hasEnumerable = d.hasConfigurable = d.configurable = true;
    if (which == 0) {
        d.hasValue = d.hasWritable = d.writable = true;
        d.value = Handle::retained(args[2]);
    } else if (which == 1) {
        d.hasGet = true;
        d.get = Handle::retained(args[2]);
    } else {
        d.hasSet = true;
        d.set = Handle::retained(args[2]);
    }
    const int r = objDefineOwnProperty(vm, asObject(args[0]), key, d);
    detail::decRef(key);
    if (r < 0)
        return JSValue::exception();
    if (r == 0)
        return typeError(vm, "Cannot define property " + describe(vm, args[1]));
    return JSValue::undefined();
}

/// defineMetadata(class, metadata): the class's Symbol.metadata property.
NATIVE(helperDefineMetadata)
{
    UNUSED();
    PropDesc d;
    d.hasValue = d.hasWritable = d.hasEnumerable = d.hasConfigurable = d.configurable = true;
    d.value = Handle::retained(args[1]);
    const int r = objDefineOwnProperty(vm, asObject(args[0]), vm.atoms.symMetadata, d);
    if (r < 0)
        return JSValue::exception();
    if (r == 0)
        return typeError(vm, "Cannot define property Symbol(Symbol.metadata)");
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
constexpr char kPromiseKeyedBody[] = R"JS(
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
})JS";

/// `head` and `body` as one text, made when the program is compiled: a raw string cannot span the lines of a macro (the
/// oldest compiler supported, GCC 9, ends the macro at the first line of it), so the two functions share `body` here.
template <std::size_t H, std::size_t B>
struct JoinedText
{
    char data[H + B - 1] = {};
    constexpr JoinedText(const char (&head)[H], const char (&body)[B])
    {
        std::size_t n = 0;
        for (std::size_t i = 0; i + 1 < H; ++i)
            data[n++] = head[i];
        for (std::size_t i = 0; i < B; ++i)  // (with the terminating null)
            data[n++] = body[i];
    }
    constexpr operator std::string_view() const noexcept { return {data, sizeof data - 1}; }
};
template <std::size_t H, std::size_t B>
constexpr JoinedText<H, B> joinText(const char (&head)[H], const char (&body)[B]) noexcept
{
    return JoinedText<H, B>(head, body);
}
constexpr auto kPromiseAllKeyed = joinText("function (promises) { const settled = false;", kPromiseKeyedBody);
constexpr auto kPromiseAllSettledKeyed = joinText("function (promises) { const settled = true;", kPromiseKeyedBody);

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
    {"Promise", "allKeyed", 1, 1, kPromiseAllKeyed},
    {"Promise", "allSettledKeyed", 1, 1, kPromiseAllSettledKeyed},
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
    // The three functions of `Op::Decorator`, in the order of its operand b.
    // 0: the decorators of a class or of a class element are applied. `decorators` is a list of pairs, a decorator and
    // the `this` of its call, in the order they are written; the last is applied first. `key` is the property key, or the
    // private name. A method, a getter or a setter gives its new function, defined on `target` when there is one. An
    // accessor has `value` as a pair of its getter and its setter, which are replaced there. A field and an accessor give
    // the list of their initializers, the first applied first. A class gives the new class, with its metadata.
    {nullptr, "decorate", 0, 10, R"JS(function (kind, decorators, name, key, isStatic, isPrivate, metadata, extra, value, target) {
    const initializers = [];
    for (let i = decorators.length - 2; i >= 0; i -= 2) {
        let finished = false;
        const addInitializer = (initializer) => {
            if (finished)
                throwTypeError('addInitializer cannot be called after the decorator has returned');
            if (typeof initializer !== 'function')
                throwTypeError('An initializer must be a function');
            defineValue(extra, extra.length, initializer);
        };
        let context;
        if (kind === 'class') {
            context = { kind, name, addInitializer, metadata };
        } else {
            const get = (object) => object[key];
            const set = (object, value) => {
                object[key] = value;
            };
            const has = (object) => key in object;
            const access = kind === 'setter' ? { set, has } : kind === 'field' || kind === 'accessor' ? { get, set, has } : { get, has };
            context = { kind, access, static: isStatic, private: isPrivate, name, addInitializer, metadata };
        }
        const current = kind === 'field' ? void 0 : kind === 'accessor' ? { get: value[0], set: value[1] } : value;
        const result = call(decorators[i], decorators[i + 1], current, context);
        finished = true;
        if (result === void 0)
            continue;
        if (kind === 'accessor') {
            if (result === null || (typeof result !== 'object' && typeof result !== 'function'))
                throwTypeError('An accessor decorator must return an object or undefined');
            const newGet = result.get;
            if (typeof newGet === 'function')
                defineValue(value, 0, newGet);
            else if (newGet !== void 0)
                throwTypeError('The get of an accessor decorator\'s result must be a function or undefined');
            const newSet = result.set;
            if (typeof newSet === 'function')
                defineValue(value, 1, newSet);
            else if (newSet !== void 0)
                throwTypeError('The set of an accessor decorator\'s result must be a function or undefined');
            const init = result.init;
            if (typeof init === 'function')
                defineValue(initializers, initializers.length, init);
            else if (init !== void 0)
                throwTypeError('The init of an accessor decorator\'s result must be a function or undefined');
        } else if (typeof result !== 'function') {
            throwTypeError(kind === 'field' ? 'A field decorator must return a function or undefined'
                                            : 'A decorator must return a function or undefined');
        } else if (kind === 'field') {
            defineValue(initializers, initializers.length, result);
        } else {
            value = result;
        }
    }
    if (kind === 'class') {
        defineMetadata(value, metadata);
        return value;
    }
    if (kind === 'field' || kind === 'accessor') {
        if (target !== void 0) {
            defineMethod(target, key, value[0], 1);
            defineMethod(target, key, value[1], 2);
        }
        return initializers;
    }
    if (target !== void 0)
        defineMethod(target, key, value, kind === 'method' ? 0 : kind === 'getter' ? 1 : 2);
    return value;
})JS"},
    // 1: the initializers that the decorators of a field gave make its value, the last applied first; then the
    // initializers that decorators added with addInitializer run, in the order they were added.
    {nullptr, "runInitializers", 0, 4, R"JS(function (receiver, initializers, value, extra) {
    if (initializers !== void 0)
        for (let i = initializers.length - 1; i >= 0; i--)
            value = call(initializers[i], receiver, value);
    if (extra !== void 0)
        for (let i = 0; i < extra.length; i++)
            call(extra[i], receiver);
    return value;
})JS"},
    // 2: the metadata object of a class, which inherits from the metadata of the class it extends.
    {nullptr, "classMetadata", 0, 1, R"JS(function (parent) {
    const inherited = parent === void 0 || parent === null ? null : parent[symMetadata];
    return { __proto__: typeof inherited === 'object' || typeof inherited === 'function' ? inherited : null };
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
        {u"defineMethod", helperDefineMethod, nullptr},
        {u"defineMetadata", helperDefineMetadata, nullptr},
        {u"symMetadata", nullptr, vm.atoms.symMetadata},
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

JSValue decoratorFunction(VM& vm, std::uint32_t which)
{
    static const char* const names[] = {"decorate", "runInitializers", "classMetadata"};
    std::size_t i = 0;
    while (std::string_view(kScriptBuiltins[i].name) != names[which])
        ++i;
    return scriptFunction(vm, i);
}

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
