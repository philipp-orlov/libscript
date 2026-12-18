// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// ShadowRealm: a realm of its own (`VM::createRealm`) that a program makes and runs source text in. No object crosses the
// boundary between the two realms: a primitive value goes as it is, a function goes as a wrapped function of the other
// side, which wraps its arguments and its result likewise, and any other object is a TypeError.
#include <cmath>

#include "builtins_util.hpp"
#include "script/internal/vm/host.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

/// One hold of a shadow realm by a ShadowRealm object or a wrapped function of realm `holder` (see
/// `VM::releaseIdleShadowRealms`).
struct RealmHold
{
    VM* vm = nullptr;
    std::uint32_t realm = 0, stamp = 0, holder = 0;

    void take(VM& v, std::uint32_t target, std::uint32_t by)
    {
        if (target >= v.realms_.size() || !v.realms_[target].shadow || target == by)
            return;
        VM::RealmSlot& slot = v.realms_[target];
        if (slot.heldBy.size() <= by)
            slot.heldBy.resize(by + 1);
        ++slot.heldBy[by];
        vm = &v;
        realm = target;
        stamp = slot.stamp;
        holder = by;
    }
    void drop() noexcept
    {
        // (At the end of the context the realms go before the objects do.)
        if (vm && realm < vm->realms_.size()) {
            VM::RealmSlot& slot = vm->realms_[realm];
            if (slot.stamp == stamp && holder < slot.heldBy.size() && slot.heldBy[holder]) {
                --slot.heldBy[holder];
                vm->shadowDropped_ = true;
            }
        }
        vm = nullptr;
    }
};

/// The [[ShadowRealm]] of a ShadowRealm object.
struct ShadowRealmState final : NativeState
{
    std::uint32_t realm = 0;
    RealmHold hold;
    ~ShadowRealmState() override { hold.drop(); }
};

/// The [[WrappedTargetFunction]] of a wrapped function.
struct WrappedState final : NativeState
{
    JSValue target = JSValue::undefined();
    RealmHold hold;
    ~WrappedState() override
    {
        release(target);
        hold.drop();
    }
    void clear(VM&) noexcept override
    {
        release(std::exchange(target, JSValue::undefined()));
        hold.drop();
    }
    void values(Vec<JSValue>& out) const override { out.push_back(target); }
};

ShadowRealmState* shadowRealmOf(JSValue v)
{
    if (isObject(v))
        if (Rare* r = asObject(v)->rare())
            return dynamic_cast<ShadowRealmState*>(r->ext);
    return nullptr;
}

std::uint32_t realmOf(const VM& vm) noexcept
{
    return vm.realmBits >> JSFunction::kRealmShift;
}

/// While it lives, realm `id` runs. `ok` is false, with a TypeError pending, when that realm is gone.
struct InRealm
{
    VM& vm;
    const std::uint32_t from;
    bool entered = false, ok = true;
    InRealm(VM& v, std::uint32_t id) : vm(v), from(realmOf(v))
    {
        if (id != from)
            ok = entered = vm.enterRealm(id);
    }
    ~InRealm()
    {
        if (entered)
            vm.leaveRealm(from);
    }
    InRealm(const InRealm&) = delete;
    InRealm& operator=(const InRealm&) = delete;
};

/// GetFunctionRealm: the number of the realm of the function `fn`; false with a TypeError pending for a revoked proxy.
bool functionRealmOf(VM& vm, JSValue fn, std::uint32_t* out)
{
    while (isFunction(fn)) {
        JSObject* o = asObject(fn);
        if (ProxyState* ps = proxyOf(o)) {
            if (!isObject(ps->handler))
                return typeError(vm, "ShadowRealm: the wrapped function is a proxy that has been revoked"), false;
            fn = ps->target;
        } else if (Rare* r = o->rare(); r && isFunction(r->boundTarget)) {
            fn = r->boundTarget;
        } else {
            *out = static_cast<JSFunction*>(o)->flags >> JSFunction::kRealmShift;
            return true;
        }
    }
    *out = realmOf(vm);
    return true;
}

NATIVE(wrappedCall);

/// GetWrappedValue(realm, v): a primitive value as it is, a function as a new wrapped function of realm `realm`.
/// False with a TypeError of the realm that runs pending.
bool wrapValue(VM& vm, JSValue v, std::uint32_t realm, Handle* out)
{
    if (!isObject(v)) {
        *out = Handle::retained(v);
        return true;
    }
    if (!isFunction(v))
        return typeError(vm, "ShadowRealm: an object that is not a function cannot cross the boundary of the realm"), false;
    // CopyNameAndLength.
    double length = 0;
    Handle name;
    PropDesc own;
    const int hasLength = objGetOwnProperty(vm, asObject(v), vm.atoms.length, &own);
    bool ok = hasLength >= 0;
    if (ok && hasLength) {
        Handle len = Handle::adopt(getProperty(vm, v, vm.atoms.length));
        ok = !len.get().isException();
        if (ok && len.get().isNumber()) {
            const double d = len.get().asNumber();
            length = d > 0 ? std::trunc(d) : 0;
        }
    }
    if (ok) {
        name = Handle::adopt(getProperty(vm, v, vm.atoms.name));
        ok = !name.get().isException();
    }
    if (!ok) {
        vm.clearException();
        return typeError(vm, "ShadowRealm: the name or the length of the function cannot be read"), false;
    }
    Key nameKey = isString(name.get()) ? vm.internKey(asString(name.get())->text()) : vm.internKey(std::string_view(""));
    const std::uint32_t targetRealm = static_cast<JSFunction*>(asObject(v))->flags >> JSFunction::kRealmShift;
    InRealm in(vm, realm);
    if (!in.ok) {
        detail::decRef(nameKey);
        return false;
    }
    JSFunction* f = vm.newNativeFunction(vm.protos.function, wrappedCall, nullptr, nameKey,
                                         length > 4294967295.0 ? 4294967295u : std::uint32_t(length));
    detail::decRef(nameKey);
    Handle keep = Handle::adopt(toJSValue(f));
    if (length > 2147483647.0) {
        f->materialize(vm);
        f->putOwn(vm, vm.atoms.length, JSValue::boxNumber(length), attr::kConfigurable);
    }
    auto* state = new WrappedState();
    Rare& r = f->rareOf(vm);
    r.nativeData = f;
    r.ext = state;
    retain(v);
    state->target = v;
    state->hold.take(vm, targetRealm, realm);
    *out = std::move(keep);
    return true;
}

/// The [[Call]] of a wrapped function: `data` is the function itself. The realm that runs is its own.
NATIVE(wrappedCall)
{
    auto* state = static_cast<WrappedState*>(static_cast<JSFunction*>(data)->rare()->ext);
    if (!isFunction(state->target))
        return typeError(vm, "ShadowRealm: the wrapped function is gone");
    Handle target = Handle::retained(state->target);
    std::uint32_t targetRealm;
    if (!functionRealmOf(vm, target.get(), &targetRealm))
        return JSValue::exception();
    Vec<Handle> wrapped(argc + 1);
    if (!wrapValue(vm, self, targetRealm, &wrapped[0]))
        return JSValue::exception();
    Vec<JSValue> values(argc);
    for (std::uint32_t i = 0; i < argc; ++i) {
        if (!wrapValue(vm, args[i], targetRealm, &wrapped[i + 1]))
            return JSValue::exception();
        values[i] = wrapped[i + 1].get();
    }
    Handle result = Handle::adopt(vm.call(target.get(), wrapped[0].get(), values.data(), argc));
    if (result.get().isException()) {
        vm.clearException();
        return typeError(vm, "ShadowRealm: the wrapped function threw");
    }
    Handle out;
    if (!wrapValue(vm, result.get(), realmOf(vm), &out))
        return JSValue::exception();
    return out.take();
}

NATIVE(shadowRealmCtor)
{
    UNUSED();
    if (vm.newTarget.isUndefined() || !isObject(self))
        return typeError(vm, "Constructor ShadowRealm requires 'new'");
    std::uint32_t id = vm.createRealm();
    // No number is free: the realms that nothing holds have left functions that only a collection finds. A realm that
    // another one of those held goes one collection later.
    for (int round = 0; !id && round < 4; ++round) {
        vm.ctx.collectCycles();
        id = vm.createRealm();
    }
    if (!id)
        return vm.throwError(ErrorCode::RangeError, "ShadowRealm: the context has no room for one more realm");
    vm.realms_[id].shadow = true;
    auto* state = new ShadowRealmState();
    Rare& rare = asObject(self)->rareOf(vm);
    delete rare.ext;
    rare.ext = state;
    state->realm = id;
    state->hold.take(vm, id, realmOf(vm));
    {
        InRealm in(vm, id);
        if (!in.ok || !host::shadowRealmMade(vm, id))
            return JSValue::exception();
    }
    retain(self);
    return self;
}

/// `ShadowRealm.prototype.evaluate(sourceText)`: the source runs in the realm as the code of an indirect `eval`.
NATIVE(shadowRealmEvaluate)
{
    UNUSED();
    ShadowRealmState* state = shadowRealmOf(self);
    if (!state)
        return typeError(vm, "ShadowRealm.prototype.evaluate called on incompatible receiver " + describe(vm, self));
    const JSValue source = arg(args, argc, 0);
    if (!isString(source))
        return typeError(vm, "ShadowRealm.prototype.evaluate: the source text is not a string");
    if (!vm.ctx.options.runtimeCode)
        return vm.throwError(ErrorCode::EvalError,
                             "ShadowRealm.prototype.evaluate is disabled: the engine runs only the source its host gives it");
    const std::string text = toUtf8(asString(source)->text());
    bool compiled = false;
    Handle result;
    ErrorCode code = ErrorCode::Ok;
    std::string message;
    {
        InRealm in(vm, state->realm);
        if (!in.ok)
            return JSValue::exception();
        result = Handle::adopt(vm.evalIndirect(text, &compiled));
        if (result.get().isException() && !compiled) {
            // The SyntaxError is of the realm of the source: the caller gets one of its own with the same message.
            code = vm.exceptionCode;
            Key key = vm.internKey(std::string_view("message"));
            Handle m = Handle::adopt(getProperty(vm, vm.exception, key));
            detail::decRef(key);
            if (isString(m.get()))
                message = toUtf8(asString(m.get())->text());
        }
    }
    if (result.get().isException()) {
        vm.clearException();
        if (!compiled)
            return vm.throwError(code == ErrorCode::Ok ? ErrorCode::SyntaxError : code, message);
        return typeError(vm, "ShadowRealm.prototype.evaluate: the source text threw");
    }
    Handle out;
    if (!wrapValue(vm, result.get(), realmOf(vm), &out))
        return JSValue::exception();
    return out.take();
}

/// What `importValue` does with the namespace object of the module: the value of the export whose name the function
/// keeps as its `boundThis`, wrapped for the realm of the caller.
NATIVE(exportGetter)
{
    UNUSED();
    const JSValue exports = arg(args, argc, 0);
    if (!isObject(exports))
        return typeError(vm, "ShadowRealm.prototype.importValue: the host gave no module namespace object");
    Key key = vm.internKey(asString(static_cast<JSFunction*>(data)->rare()->boundThis)->text());
    PropDesc own;
    const int has = objGetOwnProperty(vm, asObject(exports), key, &own);
    if (has <= 0) {
        detail::decRef(key);
        return has < 0 ? JSValue::exception() : typeError(vm, "ShadowRealm.prototype.importValue: the module has no export of that name");
    }
    Handle value = Handle::adopt(getProperty(vm, exports, key));
    detail::decRef(key);
    Handle out;
    if (value.get().isException() || !wrapValue(vm, value.get(), realmOf(vm), &out))
        return JSValue::exception();
    return out.take();
}

NATIVE(importFailed)
{
    UNUSED();
    return typeError(vm, "ShadowRealm.prototype.importValue: the module could not be imported");
}

/// `ShadowRealm.prototype.importValue(specifier, exportName)`: the realm's `%module.import(specifier)`, which its
/// host gave it, loads the module.
NATIVE(shadowRealmImportValue)
{
    UNUSED();
    ShadowRealmState* state = shadowRealmOf(self);
    if (!state)
        return typeError(vm, "ShadowRealm.prototype.importValue called on incompatible receiver " + describe(vm, self));
    Handle specifier = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (specifier.get().isException())
        return JSValue::exception();
    const JSValue exportName = arg(args, argc, 1);
    if (!isString(exportName))
        return typeError(vm, "ShadowRealm.prototype.importValue: the export name is not a string");
    Handle inner = Handle::adopt(hostNewPromise(vm));
    Handle loaded;
    {
        InRealm in(vm, state->realm);
        if (!in.ok)
            return JSValue::exception();
        Key moduleKey = vm.internKey(std::string_view("%module")), importKey = vm.internKey(std::string_view("import"));
        Handle module = Handle::adopt(getProperty(vm, toJSValue(vm.global), moduleKey));
        Handle import = Handle::adopt(isObject(module.get()) ? getProperty(vm, module.get(), importKey) : JSValue::undefined());
        detail::decRef(moduleKey);
        detail::decRef(importKey);
        if (module.get().isException() || import.get().isException()) {
            loaded = Handle::adopt(JSValue::exception());
        } else if (!isFunction(import.get())) {
            typeError(vm, "ShadowRealm.prototype.importValue: the host of the realm loads no modules");
            loaded = Handle::adopt(JSValue::exception());
        } else {
            const JSValue s = specifier.get();
            loaded = Handle::adopt(vm.call(import.get(), module.get(), &s, 1));
        }
        // (In the realm of the module: the job that goes on from the host's promise is that realm's.)
        if (loaded.get().isException()) {
            Handle thrown = Handle::adopt(std::exchange(vm.exception, JSValue::undefined()));
            vm.exceptionCode = ErrorCode::Ok;
            hostSettlePromise(vm, inner.get(), true, thrown.get());
        } else {
            hostSettlePromise(vm, inner.get(), false, loaded.get());
        }
    }
    JSFunction* getter = vm.newNativeFunction(vm.protos.function, exportGetter, nullptr, nullptr, 1);
    Handle getterKeep = Handle::adopt(toJSValue(getter));
    getter->rareOf(vm).nativeData = getter;
    retain(exportName);
    getter->rareOf(vm).boundThis = exportName;
    JSFunction* failed = vm.newNativeFunction(vm.protos.function, importFailed, nullptr, nullptr, 0);
    Handle failedKeep = Handle::adopt(toJSValue(failed));
    return promiseThenInPlace(vm, inner.get(), getterKeep.get(), failedKeep.get());
}

}  // namespace

void installShadowRealm(VM& vm)
{
    JSObject* proto = vm.newObject(vm.protos.object);
    constructor(vm, "ShadowRealm", shadowRealmCtor, 0, proto);
    method(vm, proto, "evaluate", shadowRealmEvaluate, 1);
    method(vm, proto, "importValue", shadowRealmImportValue, 2);
    proto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("ShadowRealm")), attr::kConfigurable);
    release(toJSValue(proto));
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
