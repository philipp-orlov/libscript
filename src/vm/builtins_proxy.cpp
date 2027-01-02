// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Proxy: an object whose property operations go to its handler's traps, and to its target where there is no trap.
#include "builtins_util.hpp"
#include "script/internal/ecmascript/object.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

}  // namespace bi

using namespace bi;

ProxyState* proxyOfRare(JSObject* o) noexcept
{
    Rare* r = o->rare();
    if (r && r->ext)
        return &typeid(*r->ext) == &typeid(FunctionProxy) ? &static_cast<FunctionProxy*>(r->ext)->state : nullptr;
    return nullptr;
}

namespace bi {

namespace {

/// What a callable proxy runs when called or constructed.
NATIVE(proxyCall)
{
    UNUSED();
    auto* me = static_cast<JSFunction*>(data);
    ProxyState* ps = proxyOf(me);
    const bool construct = !vm.newTarget.isUndefined();
    JSValue trap = proxyTrap(vm, ps, construct ? "construct" : "apply");
    if (trap.isException())
        return trap;
    Handle trapKeep = Handle::adopt(trap);
    if (trap.isUndefined()) {
        if (construct) {
            return vm.construct(ps->target, args, argc, vm.newTarget);
        }
        return vm.call(ps->target, self, args, argc);
    }
    JSArray* list = vm.newArray(vm.protos.array, 0, argc);
    Handle listKeep = Handle::adopt(toJSValue(list));
    for (std::uint32_t i = 0; i < argc; ++i) {
        retain(args[i]);
        list->append(vm, args[i]);
    }
    if (construct) {
        JSValue callArgs[3] = {ps->target, listKeep.get(), vm.newTarget};
        JSValue r = vm.call(trap, ps->handler, callArgs, 3);
        if (r.isException())
            return r;
        if (!isObject(r)) {
            release(r);
            return typeError(vm, "proxy [[Construct]] must return an object");
        }
        return r;
    }
    JSValue callArgs[3] = {ps->target, self, listKeep.get()};
    return vm.call(trap, ps->handler, callArgs, 3);
}

/// The shared header and `Rare` of proxies, made once (freed in `VM::~VM`).
void makeProxyShared(VM& vm)
{
    void* block = ::operator new(sizeof(SlotsHeader) + sizeof(Rare));
    auto* header = static_cast<SlotsHeader*>(block);
    auto* r = ::new (static_cast<char*>(block) + sizeof(SlotsHeader)) Rare();
    header->rare = r;
    header->capacity = 0;
    header->pad = 1;
    r->dict = new Dictionary();
    vm.proxyShared = block;
}

}  // namespace
}  // namespace bi
JSValue makeProxy(VM& vm, JSValue target, JSValue handler)
{
    using namespace bi;
    if (!isObject(target) || !isObject(handler))
        return typeError(vm, "Cannot create proxy with a non-object as target or handler");
    const ProxyState state{target, handler, vm.trapSetFor(asObject(handler)->h.shape, !asObject(handler)->isDictionary(vm))};
    // In dictionary mode no inline cache can match its shape, so every read and write of a proxy reaches its traps. What it inherits from is
    // the business of its traps as well, so all have one shape.
    if (!isFunction(target)) {
        if (BASE_UNLIKELY(!vm.proxyShared))
            makeProxyShared(vm);
        const std::uint32_t shape = vm.sharedDictShape(vm.protos.object, 0)->id;
        auto* p = static_cast<JSProxy*>(vm.allocCell(sizeof(JSProxy), Kind::Object, ObjClass::Proxy));
        p->h.shape = shape;
        p->h.flags |= cellflags::kHasRare;
        p->slots = reinterpret_cast<JSValue*>(static_cast<SlotsHeader*>(vm.proxyShared) + 1);
        p->state = state;
        return toJSValue(p);
    }
    auto* f = vm.newNativeFunction(vm.protos.function, proxyCall, nullptr, nullptr, 0);
    f->rareOf(vm).nativeData = f;
    if (static_cast<JSFunction*>(asObject(target))->flags & JSFunction::kNative
            ? (static_cast<JSFunction*>(asObject(target))->flags & JSFunction::kConstructor) != 0
            : static_cast<JSFunction*>(asObject(target))->code->constructor)
        f->flags |= JSFunction::kConstructor;
    f->flags &= ~JSFunction::kLazyProps;
    Handle keep = Handle::adopt(toJSValue(f));
    auto* ext = new FunctionProxy();
    ext->state = state;
    f->rareOf(vm).ext = ext;
    f->toDictionary(vm);
    return keep.take();
}
namespace bi {
namespace {

NATIVE(proxyCtor)
{
    UNUSED();
    if (vm.newTarget.isUndefined())
        return typeError(vm, "Constructor Proxy requires 'new'");
    return makeProxy(vm, arg(args, argc, 0), arg(args, argc, 1));
}

NATIVE(proxyRevoke)
{
    UNUSED();
    // (The proxy is kept as `boundThis`: a native with a function as `boundTarget` is a bound function to a call.)
    Rare& r = *static_cast<JSFunction*>(data)->rare();
    if (isObject(r.boundThis)) {
        if (ProxyState* ps = proxyOf(asObject(r.boundThis))) {
            release(ps->handler);
            ps->handler = JSValue::null();
            ps->traps = nullptr;
        }
        release(r.boundThis);
        r.boundThis = JSValue::undefined();
    }
    return JSValue::undefined();
}

NATIVE(proxyRevocable)
{
    UNUSED();
    JSValue proxy = makeProxy(vm, arg(args, argc, 0), arg(args, argc, 1));
    if (proxy.isException())
        return proxy;
    Handle proxyKeep = Handle::adopt(proxy);
    JSFunction* revoke = vm.newNativeFunction(vm.protos.function, proxyRevoke, nullptr, nullptr, 0);
    Handle revokeKeep = Handle::adopt(toJSValue(revoke));
    revoke->rareOf(vm).nativeData = revoke;
    retain(proxy);
    revoke->rareOf(vm).boundThis = proxy;
    JSObject* result = vm.newObject(vm.protos.object);
    Handle resultKeep = Handle::adopt(toJSValue(result));
    Key pk = vm.internKey(std::string_view("proxy")), rk = vm.internKey(std::string_view("revoke"));
    retain(proxy);
    result->putOwn(vm, pk, proxy, attr::kDefault);
    retain(revokeKeep.get());
    result->putOwn(vm, rk, revokeKeep.get(), attr::kDefault);
    detail::decRef(pk);
    detail::decRef(rk);
    return resultKeep.take();
}

}  // namespace
}  // namespace bi
FastNative proxyCtorNative() noexcept { return bi::proxyCtor; }
namespace bi {

void installProxy(VM& vm)
{
    JSObject* proto = vm.newObject(vm.protos.object);
    JSFunction* ctor = constructor(vm, "Proxy", proxyCtor, 2, proto);
    // `Proxy` has no `prototype`.
    {
        ctor->materialize(vm);
        ctor->setAttrs(vm, vm.atoms.prototype, attr::kConfigurable);
        ctor->deleteOwn(vm, vm.atoms.prototype);
    }
    method(vm, ctor, "revocable", proxyRevocable, 2);
    release(toJSValue(proto));
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
