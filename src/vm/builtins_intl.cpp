// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Intl, on the system's ICU. The natives (intl/natives.cpp) call ICU; intl/intl.js, text of the engine written in
// JavaScript, does the rest of ECMA-402 on them. Nothing of it is made before a program reads `Intl` or calls a locale
// method (`toLocaleString`, `localeCompare`, ...): then ICU is loaded and the text is run, once for the VM. With no ICU
// on the system `Intl` is undefined and the locale methods give the engine's plain text.

#include "script/context.hpp"
#include "script/internal/context.hpp"
#include "script/internal/helpers.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/image.hpp"
#include "builtins_util.hpp"
#include "intl/icu.hpp"

namespace script {
namespace internal {

Value intlNatives(script::Context& ctx);

namespace vm {
namespace bi {

void installRelativeNatives(VM& vm, JSObject* natives);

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

/// temporal(): the function `describe` of temporal.js, or undefined when the program has not used Temporal yet. (No
/// Temporal object is there then.)
NATIVE(intlTemporal)
{
    UNUSED();
#if SCRIPT_TEMPORAL
    if (!vm.temporal.isUndefined()) {
        Key k = vm.internKey(std::string_view("describe"));
        const JSValue v = getProperty(vm, vm.temporal, k);
        detail::decRef(k);
        return v;
    }
#endif
    return JSValue::undefined();
}

/// order(a, b): what `localeCompare` says of two strings with no collator, or undefined where one has to say.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmIntlOrder(VM*, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    int order;
    const bool known = argc == 2 && isString(thisAndArgs[1]) && isString(thisAndArgs[2]) && compareLetters(thisAndArgs[1], thisAndArgs[2], &order);
    return (known ? JSValue::int32(order) : JSValue::undefined()).bits;
}
NATIVE(intlOrder)
{
    UNUSED();
    const JSValue all[] = {self, arg(args, argc, 0), arg(args, argc, 1)};
    return JSValue::raw(scriptVmIntlOrder(&vm, all, 2));
}

}  // namespace

/// `dates`: a formatter of dates is about to be made.
JSValue intlExports(VM& vm, bool dates)
{
    if (!vm.intl.isUndefined())
        return vm.intl;
    if (!icu::api().loaded) {
        vm.intl = JSValue::null();
        return vm.intl;
    }
    // The first formatter of dates or relative times makes ICU build its tables of likely subtags, some 2 ms: a helper has
    // them made while this thread runs what comes before that. (The names that a program has are interned.)
    if (vm.ctx.options.helperThreads && (dates || vm.ctx.findInterned(u"DateTimeFormat") || vm.ctx.findInterned(u"RelativeTimeFormat")))
        giveHelper([](void*) {
            char out[16];
            icu::UErrorCode status = 0;
            icu::api().uloc_minimizeSubtags("en_US", out, sizeof out, &status);
        }, nullptr);
    Handle natives;
    try {
        const Value n = intlNatives(*vm.ctx.owner);
        natives = Handle::retained(fromValue(vm, n));
    } catch (const std::exception& e) {
        return vm.throwError(ErrorCode::InternalError, e.what());
    }
    method(vm, asObject(natives.get()), "temporal", intlTemporal, 0);
    method(vm, asObject(natives.get()), "order", intlOrder, 2)->rare()->direct = scriptVmIntlOrder;
    installRelativeNatives(vm, asObject(natives.get()));
    CodeBlock* code = builtinModule(vm, BuiltinText::Intl, moduleText(), "<intl>", "intl");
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

bool intlImage(VM& vm, std::vector<std::uint8_t>& out)
{
    return builtinModuleImage(vm, moduleText(), "<intl>", "intl", out);
}

bool intlLoaded() noexcept { return icu::api().loaded; }

bool intlCall(VM& vm, const char* name, const JSValue* args, std::uint32_t argc, JSValue* out)
{
    const JSValue exports = intlExports(vm, std::string_view(name) == "dateToLocaleString");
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

void installIntl(VM& vm)
{
    static const LazyGlobal intl = {"Intl", [](VM& vm2) -> JSValue {
        const JSValue exports = intlExports(vm2);
        if (exports.isException() || exports.isNull())
            return exports.isNull() ? JSValue::undefined() : exports;
        Key k = vm2.internKey(std::string_view("Intl"));
        const JSValue value = getProperty(vm2, exports, k);
        detail::decRef(k);
        return value;
    }};
    lazyGlobal(vm, &intl);
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
