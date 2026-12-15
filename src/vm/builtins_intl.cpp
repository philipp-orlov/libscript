// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Intl, on the system's ICU. The natives (intl/natives.cpp) call ICU; intl/intl.js, text of the engine written in
// JavaScript, does the rest of ECMA-402 on them. Nothing of it is made before a program reads `Intl` or calls a locale
// method (`toLocaleString`, `localeCompare`, ...): then ICU is loaded and the text is run, once for the VM. With no ICU
// on the system `Intl` is undefined and the locale methods give the engine's plain text.

#include "script/context.hpp"
#include "script/internal/context.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/convert.hpp"
#include "builtins_util.hpp"
#include "intl/icu.hpp"

namespace script {
namespace internal {

Value intlNatives(script::Context& ctx);

namespace vm {
namespace bi {

namespace {

#include "intl_js.inc"

/// The text of intl.js as one function expression. (Its pieces are joined once for the process.)
std::string_view moduleText()
{
    static const std::string text = [] {
        std::string s = "function (N, module) {\n";
        for (const char* piece : kIntlJs)
            s += piece;
        s += "\n}";
        return s;
    }();
    return text;
}

}  // namespace

JSValue intlExports(VM& vm)
{
    if (!vm.intl.isUndefined())
        return vm.intl;
    if (!icu::api().loaded) {
        vm.intl = JSValue::null();
        return vm.intl;
    }
    Handle natives;
    try {
        const Value n = intlNatives(*vm.ctx.owner);
        natives = Handle::retained(fromValue(vm, n));
    } catch (const std::exception& e) {
        return vm.throwError(ErrorCode::InternalError, e.what());
    }
    CodeBlock* code = lazyBuiltin(vm, moduleText(), std::make_shared<const String>(u"<intl>"), "intl", 2, 2, {});
    const Handle fn = Handle::adopt(toJSValue(vm.newFunction(vm.protos.function, code, nullptr, 0)));
    vm.releaseCode(code);
    const Handle module = Handle::adopt(toJSValue(newPlain(vm, vm.protos.object)));
    const JSValue args[] = {natives.get(), module.get()};
    const JSValue r = vm.call(fn.get(), JSValue::undefined(), args, 2);
    if (r.isException())
        return r;
    release(r);
    Key k = vm.internKey(std::string_view("exports"));
    const JSValue exports = getProperty(vm, module.get(), k);
    detail::decRef(k);
    if (exports.isException())
        return exports;
    vm.intl = exports;
    return vm.intl;
}

bool intlCall(VM& vm, const char* name, const JSValue* args, std::uint32_t argc, JSValue* out)
{
    const JSValue exports = intlExports(vm);
    if (exports.isNull())
        return false;
    *out = exports;
    if (exports.isException())
        return true;
    Key k = vm.internKey(std::string_view(name));
    const Handle fn = Handle::adopt(getProperty(vm, exports, k));
    detail::decRef(k);
    *out = fn.get().isException() ? fn.get() : vm.call(fn.get(), JSValue::undefined(), args, argc);
    return true;
}

namespace {

/// Makes `Intl` of the global object the data property it is to the program.
bool defineIntl(VM& vm, JSValue v)
{
    PropDesc d;
    d.hasValue = d.hasWritable = d.hasEnumerable = d.hasConfigurable = true;
    d.writable = d.configurable = true;
    d.value = Handle::retained(v);
    Key k = vm.internKey(std::string_view("Intl"));
    const int r = objDefineOwnProperty(vm, vm.global, k, d);
    detail::decRef(k);
    return r >= 0;
}

/// The first read of the global `Intl`: makes it.
NATIVE(intlGlobalGet)
{
    UNUSED();
    (void)self;
    (void)args;
    (void)argc;
    const JSValue exports = intlExports(vm);
    if (exports.isException())
        return exports;
    Handle value = Handle::adopt(JSValue::undefined());
    if (!exports.isNull()) {
        Key k = vm.internKey(std::string_view("Intl"));
        value = Handle::adopt(getProperty(vm, exports, k));
        detail::decRef(k);
        if (value.get().isException())
            return JSValue::exception();
    }
    if (!defineIntl(vm, value.get()))
        return JSValue::exception();
    retain(value.get());
    return value.get();
}

NATIVE(intlGlobalSet)
{
    UNUSED();
    (void)self;
    return defineIntl(vm, arg(args, argc, 0)) ? JSValue::undefined() : JSValue::exception();
}

}  // namespace

void installIntl(VM& vm)
{
    JSFunction* get = vm.newNativeFunction(vm.protos.function, intlGlobalGet, nullptr, nullptr, 0);
    JSFunction* set = vm.newNativeFunction(vm.protos.function, intlGlobalSet, nullptr, nullptr, 1);
    Key k = vm.internKey(std::string_view("Intl"));
    defineAccessor(vm, vm.global, k, toJSValue(get), toJSValue(set), attr::kConfigurable);
    detail::decRef(k);
    vm.intlGetter = toJSValue(get);  // (keeps the creation count: `ordinaryOwnProperty` knows the property by it)
    detail::decRef(reinterpret_cast<CellPtr>(set));
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
