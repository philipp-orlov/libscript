// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Explicit resource management: Symbol.dispose and Symbol.asyncDispose, SuppressedError, DisposableStack and
// AsyncDisposableStack, and the list of resources a block with `using` declarations keeps (the `Dispose*` instructions).
// A stack and a block keep the same list (`DisposeState`) and are emptied by the same steps (`disposeStep`).

#include "builtins_util.hpp"
#include "script/internal/vm/operators.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

struct DisposeState final : NativeState
{
    enum Kind : std::uint8_t { kBlock, kStack, kAsyncStack };
    enum Mode : std::uint8_t
    {
        kMethod,        ///< method.call(value)
        kAdopt,         ///< method(value): `adopt`
        kSyncFallback,  ///< `await using` of a value with only Symbol.dispose: method.call(value), and what it returns is not awaited
    };
    struct Resource
    {
        JSValue value;
        JSValue method;  ///< undefined: `await using x = null`
        Mode mode;
        bool async;
    };
    Vec<Resource> list;
    JSObject* owner = nullptr;
    JSValue error = JSValue::undefined();
    Kind kind = kBlock;
    bool disposed = false;
    bool hasError = false;
    bool needsAwait = false;
    bool hasAwaited = false;

    ~DisposeState() override { drop(); }
    void clear(VM&) noexcept override { drop(); }
    void values(Vec<JSValue>& out) const override
    {
        for (const Resource& r : list) {
            out.push_back(r.value);
            out.push_back(r.method);
        }
        out.push_back(error);
    }
    void drop() noexcept
    {
        list.clear();
        error = JSValue::undefined();
    }
};

DisposeState* stateOf(JSValue v)
{
    if (isObject(v))
        if (Rare* r = asObject(v)->rare())
            return dynamic_cast<DisposeState*>(r->ext);
    return nullptr;
}

/// GetMethod(value, key): owned; undefined for none; the exception sentinel.
JSValue methodOf(VM& vm, JSValue value, Key key, const char* what)
{
    const JSValue f = getProperty(vm, value, key);
    if (f.isException() || isFunction(f))
        return f;
    if (f.isNullish())
        return JSValue::undefined();
    release(f);
    return bi::typeError(vm, std::string(what) + " is not a function");
}

/// AddDisposableResource with no method given: `using x = value` and `use(value)`.
bool addValue(VM& vm, DisposeState* s, JSValue value, bool async)
{
    if (value.isNullish()) {
        if (async)
            s->list.push_back({JSValue::undefined(), JSValue::undefined(), DisposeState::kMethod, true});
        return true;
    }
    if (!isObject(value))
        return bi::typeError(vm, "The value of a 'using' declaration must be an object, null or undefined"), false;
    DisposeState::Mode mode = DisposeState::kMethod;
    JSValue method = JSValue::undefined();
    if (async) {
        method = methodOf(vm, value, vm.atoms.symAsyncDispose, "[Symbol.asyncDispose]");
        if (method.isException())
            return false;
        if (method.isUndefined())
            mode = DisposeState::kSyncFallback;
    }
    if (method.isUndefined()) {
        method = methodOf(vm, value, vm.atoms.symDispose, "[Symbol.dispose]");
        if (method.isException())
            return false;
    }
    if (method.isUndefined())
        return bi::typeError(vm, async ? "The value has no [Symbol.asyncDispose] or [Symbol.dispose] method" : "The value has no [Symbol.dispose] method"), false;
    retain(value);
    if (s->owner)
        vm.writeBarrier(s->owner);
    s->list.push_back({value, method, mode, async});
    return true;
}

void fail(VM& vm, DisposeState* s, JSValue error)
{
    if (s->owner)
        vm.writeBarrier(s->owner);
    retain(error);
    if (!s->hasError) {
        s->hasError = true;
        s->error = error;
        return;
    }
    // A SuppressedError: the later error with the earlier one as its `suppressed`.
    JSObject* o = vm.newObject(vm.protos.suppressedError);
    o->h.cls = std::uint8_t(ObjClass::Error);
    bi::value(vm, o, "error", error);
    bi::value(vm, o, "suppressed", s->error);
    vm.attachStack(o);
    s->error = toJSValue(o);
}

/// The steps of DisposeResources up to the next await: what to await (owned), a hole when every resource is disposed
/// of, or the exception sentinel at the end when a disposer threw or the block did.
JSValue step(VM& vm, JSValue holder)
{
    Handle keep = Handle::retained(holder);  // a disposer may drop the last other reference to a stack
    DisposeState* s = stateOf(holder);
    while (!s->list.empty()) {
        if (!s->list.back().async && s->needsAwait && !s->hasAwaited) {
            s->needsAwait = false;
            return JSValue::undefined();
        }
        const DisposeState::Resource r = s->list.back();
        s->list.pop_back();
        if (r.method.isUndefined()) {
            s->needsAwait = true;
            continue;
        }
        const JSValue result = r.mode == DisposeState::kAdopt ? vm.call(r.method, JSValue::undefined(), &r.value, 1) : vm.call(r.method, r.value, nullptr, 0);
        release(r.value);
        release(r.method);
        if (result.isException()) {
            Handle error = Handle::adopt(std::exchange(vm.exception, JSValue::undefined()));
            vm.exceptionCode = ErrorCode::Ok;
            fail(vm, s, error.get());
            if (r.mode != DisposeState::kSyncFallback)
                continue;
        } else if (r.async && r.mode != DisposeState::kSyncFallback) {
            s->hasAwaited = true;
            return result;
        } else {
            release(result);
        }
        if (r.mode == DisposeState::kSyncFallback) {
            // The promise the language makes of a synchronous disposer is awaited; its error, if any, is noted already.
            s->hasAwaited = true;
            return JSValue::undefined();
        }
    }
    if (s->needsAwait && !s->hasAwaited) {
        s->needsAwait = false;
        return JSValue::undefined();
    }
    s->needsAwait = s->hasAwaited = false;
    if (s->hasError) {
        s->hasError = false;
        vm.clearException();
        vm.exception = std::exchange(s->error, JSValue::undefined());
        vm.exceptionCode = ErrorCode::Exception;
        return JSValue::exception();
    }
    return JSValue::hole();
}

using bi::arg;

DisposeState* thisStack(VM& vm, JSValue self, void* data, const char* method, bool pending)
{
    const bool async = data != nullptr;
    DisposeState* s = stateOf(self);
    if (!s || s->kind != (async ? DisposeState::kAsyncStack : DisposeState::kStack)) {
        bi::typeError(vm, std::string(async ? "AsyncDisposableStack" : "DisposableStack") + ".prototype." + method + " called on incompatible receiver");
        return nullptr;
    }
    if (pending && s->disposed) {
        vm.throwError(ErrorCode::ReferenceError, std::string(async ? "AsyncDisposableStack" : "DisposableStack") + ".prototype." + method + ": the stack is disposed");
        return nullptr;
    }
    return s;
}

/// Both constructors; `data` of every native here is null for DisposableStack and not for AsyncDisposableStack.
JSValue stackCtor(VM& vm, JSValue self, bool async)
{
    if (vm.newTarget.isUndefined() || !isObject(self))
        return bi::typeError(vm, async ? "Constructor AsyncDisposableStack requires 'new'" : "Constructor DisposableStack requires 'new'");
    auto* s = new DisposeState();
    s->owner = asObject(self);
    s->kind = async ? DisposeState::kAsyncStack : DisposeState::kStack;
    Rare& rare = asObject(self)->rareOf(vm);
    delete rare.ext;
    rare.ext = s;
    retain(self);
    return self;
}
NATIVE(disposableStackCtor)
{
    (void)args; (void)argc; (void)data;
    return stackCtor(vm, self, false);
}
NATIVE(asyncDisposableStackCtor)
{
    (void)args; (void)argc; (void)data;
    return stackCtor(vm, self, true);
}

NATIVE(stackUse)
{
    DisposeState* s = thisStack(vm, self, data, "use", true);
    if (!s || !addValue(vm, s, arg(args, argc, 0), data != nullptr))
        return JSValue::exception();
    retain(arg(args, argc, 0));
    return arg(args, argc, 0);
}

NATIVE(stackAdopt)
{
    DisposeState* s = thisStack(vm, self, data, "adopt", true);
    if (!s)
        return JSValue::exception();
    const JSValue value = arg(args, argc, 0), onDispose = arg(args, argc, 1);
    if (!isFunction(onDispose))
        return bi::typeError(vm, "The second argument of adopt must be a function");
    retain(value);
    retain(onDispose);
    if (s->owner)
        vm.writeBarrier(s->owner);
    s->list.push_back({value, onDispose, DisposeState::kAdopt, data != nullptr});
    retain(value);
    return value;
}

NATIVE(stackDefer)
{
    DisposeState* s = thisStack(vm, self, data, "defer", true);
    if (!s)
        return JSValue::exception();
    const JSValue onDispose = arg(args, argc, 0);
    if (!isFunction(onDispose))
        return bi::typeError(vm, "The argument of defer must be a function");
    retain(onDispose);
    if (s->owner)
        vm.writeBarrier(s->owner);
    s->list.push_back({JSValue::undefined(), onDispose, DisposeState::kMethod, data != nullptr});
    return JSValue::undefined();
}

NATIVE(stackMove)
{
    (void)args; (void)argc;
    DisposeState* s = thisStack(vm, self, data, "move", true);
    if (!s)
        return JSValue::exception();
    JSObject* o = vm.newObject(data ? vm.protos.asyncDisposableStack : vm.protos.disposableStack);
    auto* to = new DisposeState();
    to->owner = o;
    to->kind = s->kind;
    to->list.swap(s->list);
    o->rareOf(vm).ext = to;
    s->disposed = true;
    return toJSValue(o);
}

NATIVE(stackDisposed)
{
    (void)args; (void)argc;
    DisposeState* s = thisStack(vm, self, data, "disposed", false);
    return s ? JSValue::boolean(s->disposed) : JSValue::exception();
}

NATIVE(stackDispose)
{
    (void)args; (void)argc;
    DisposeState* s = thisStack(vm, self, data, "dispose", false);
    if (!s)
        return JSValue::exception();
    if (s->disposed)
        return JSValue::undefined();
    s->disposed = true;
    const JSValue r = step(vm, self);  // nothing of a DisposableStack is awaited: one call does it all
    return r.isException() ? r : JSValue::undefined();
}

NATIVE(suppressedErrorCtor)
{
    const JSValue target = vm.newTarget;  // (now: reading the message may run code)
    JSObject* made;
    if (!vm.newTarget.isUndefined() && isObject(self)) {
        made = asObject(self);
        retain(self);
    } else {
        made = vm.newObject(reinterpret_cast<JSObject*>(data));
    }
    Handle keep = Handle::adopt(toJSValue(made));
    made->h.cls = std::uint8_t(ObjClass::Error);
    const JSValue message = arg(args, argc, 2);
    if (!message.isUndefined()) {
        const JSValue text = toStringValue(vm, message);
        if (text.isException())
            return text;
        bi::value(vm, made, "message", text);
    }
    retain(arg(args, argc, 0));
    bi::value(vm, made, "error", arg(args, argc, 0));
    retain(arg(args, argc, 1));
    bi::value(vm, made, "suppressed", arg(args, argc, 1));
    vm.attachStack(made, target);
    return keep.take();
}

/// `Iterator.prototype[Symbol.dispose]()`: the iterator's `return`, if it has one.
NATIVE(iteratorDispose)
{
    (void)args; (void)argc; (void)data;
    Handle f = Handle::adopt(methodOf(vm, self, vm.atoms.return_, "return"));
    if (f.get().isException())
        return JSValue::exception();
    if (!f.get().isUndefined()) {
        const JSValue r = vm.call(f.get(), self, nullptr, 0);
        if (r.isException())
            return r;
        release(r);
    }
    return JSValue::undefined();
}

}  // namespace

JSValue newDisposeScope(VM& vm)
{
    JSObject* o = vm.newObject(static_cast<JSObject*>(nullptr));
    auto* s = new DisposeState();
    s->owner = o;
    o->rareOf(vm).ext = s;
    return toJSValue(o);
}

bool disposeAdd(VM& vm, JSValue scope, JSValue value, bool async)
{
    return addValue(vm, stateOf(scope), value, async);
}

void disposeFail(VM& vm, JSValue scope, JSValue error)
{
    fail(vm, stateOf(scope), error);
}

JSValue disposeStep(VM& vm, JSValue scope)
{
    return step(vm, scope);
}

JSValue disposeAsyncStackTake(VM& vm, JSValue stack)
{
    DisposeState* s = stateOf(stack);
    if (!s || s->kind != DisposeState::kAsyncStack)
        return bi::typeError(vm, "AsyncDisposableStack.prototype.disposeAsync called on incompatible receiver");
    if (s->disposed)
        return JSValue::boolean(false);
    s->disposed = true;
    return JSValue::boolean(true);
}

namespace bi {

void installDisposables(VM& vm)
{
    // SuppressedError: a class of its own that inherits from Error.
    {
        Key errorKey = vm.internKey(std::string_view("Error"));
        JSValue* base = vm.global->findOwn(vm, errorKey);
        detail::decRef(errorKey);
        JSFunction* error = base && isFunction(*base) ? static_cast<JSFunction*>(asObject(*base)) : nullptr;
        JSValue* errorProto = error ? error->findOwn(vm, vm.atoms.prototype) : nullptr;
        JSObject* p = vm.newObject(errorProto && isObject(*errorProto) ? asObject(*errorProto) : vm.protos.object);
        vm.setIntrinsic(&vm.protos.suppressedError, p);
        release(toJSValue(p));
        value(vm, p, "name", makeString(vm, std::string_view("SuppressedError")));
        value(vm, p, "message", makeString(vm, std::string_view("")));
        JSFunction* f = constructor(vm, "SuppressedError", suppressedErrorCtor, 3, p);
        f->rareOf(vm).nativeData = p;
        if (error)
            f->setProto(vm, error);
    }
    for (const bool async : {false, true}) {
        void* data = async ? reinterpret_cast<void*>(std::intptr_t(1)) : nullptr;
        JSObject* p = vm.newObject(vm.protos.object);
        vm.setIntrinsic(async ? &vm.protos.asyncDisposableStack : &vm.protos.disposableStack, p);
        release(toJSValue(p));
        constructor(vm, async ? "AsyncDisposableStack" : "DisposableStack", async ? asyncDisposableStackCtor : disposableStackCtor, 0, p);
        method(vm, p, "adopt", stackAdopt, 2, data);
        method(vm, p, "defer", stackDefer, 1, data);
        method(vm, p, "move", stackMove, 0, data);
        method(vm, p, "use", stackUse, 1, data);
        // `dispose` and the method under the symbol are one function.
        Key name = vm.internKey(std::string_view(async ? "disposeAsync" : "dispose"));
        JSFunction* dispose = async ? newScriptBuiltin(vm, "disposeAsync") : vm.newNativeFunction(vm.protos.function, stackDispose, nullptr, name, 0);
        retain(toJSValue(dispose));
        p->putOwn(vm, name, toJSValue(dispose), attr::kWritable | attr::kConfigurable);
        p->putOwn(vm, async ? vm.atoms.symAsyncDispose : vm.atoms.symDispose, toJSValue(dispose), attr::kWritable | attr::kConfigurable);
        detail::decRef(name);
        {
            Key key = vm.internKey(std::string_view("disposed"));
            Key fnName = vm.internKey(std::string_view("get disposed"));
            JSFunction* getter = vm.newNativeFunction(vm.protos.function, stackDisposed, data, fnName, 0);
            Handle keep = Handle::adopt(toJSValue(getter));
            defineAccessor(vm, p, key, toJSValue(getter), JSValue::undefined(), attr::kConfigurable);
            detail::decRef(key);
            detail::decRef(fnName);
        }
        p->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view(async ? "AsyncDisposableStack" : "DisposableStack")), attr::kConfigurable);
    }
    symbolMethod(vm, vm.protos.iterator, vm.atoms.symDispose, "[Symbol.dispose]", iteratorDispose, 0);
    // %AsyncIteratorPrototype%: what the prototype of async generators inherits from.
    if (JSObject* asyncIterator = vm.protos.asyncGenerator ? vm.protos.asyncGenerator->proto(vm) : nullptr)
        asyncIterator->putOwn(vm, vm.atoms.symAsyncDispose, toJSValue(newScriptBuiltin(vm, "[Symbol.asyncDispose]")), attr::kWritable | attr::kConfigurable);
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
