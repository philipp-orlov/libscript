// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Temporal. temporal/temporal.js and the files after it, text of the engine written in JavaScript, are all of it.
// Nothing is made before a program reads `Temporal` or calls Date.prototype.toTemporalInstant: then the text is run,
// once for the VM. The ISO 8601 calendar, UTC and the offset time zones need no ICU. The named time zones, the other
// calendars and toLocaleString come from Intl (builtins_intl.cpp), which Temporal loads at their first use.

#include "script/context.hpp"
#include "script/internal/context.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/image.hpp"
#include "builtins_util.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

#include "temporal_js.inc"

/// The text of the files as one function expression. (Its pieces are joined once for the process.)
std::string_view moduleText()
{
    static const std::string text = [] {
        std::string s = "function (N, module) {\n";
        for (const char* piece : kTemporalJs)
            s += piece;
        for (const char* piece : kTemporalCalendarJs)
            s += piece;
        for (const char* piece : kTemporalTypesJs)
            s += piece;
        s += "\n}";
        return s;
    }();
    return text;
}

/// intl(): what intl.js exports as `temporal`, or null with no ICU on the system.
NATIVE(temporalIntl)
{
    UNUSED();
#if SCRIPT_INTL
    const JSValue exports = intlExports(vm);
    if (exports.isException() || exports.isNull())
        return exports;
    Key k = vm.internKey(std::string_view("temporal"));
    const JSValue v = getProperty(vm, exports, k);
    detail::decRef(k);
    return v;
#else
    return JSValue::null();
#endif
}

}  // namespace

bool temporalImage(VM& vm, std::vector<std::uint8_t>& out)
{
    return builtinModuleImage(vm, moduleText(), "<temporal>", "temporal", out);
}

JSValue temporalExports(VM& vm)
{
    if (!vm.temporal.isUndefined())
        return vm.temporal;
    const Handle natives = Handle::adopt(toJSValue(newPlain(vm, vm.protos.object)));
    method(vm, asObject(natives.get()), "intl", temporalIntl, 0);
    CodeBlock* code = builtinModule(vm, BuiltinText::Temporal, moduleText(), "<temporal>", "temporal");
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
    vm.temporal = exports;
    return vm.temporal;
}

JSValue temporalCall(VM& vm, const char* name, const JSValue* args, std::uint32_t argc)
{
    const JSValue exports = temporalExports(vm);
    if (exports.isException())
        return exports;
    Key k = vm.internKey(std::string_view(name));
    const Handle fn = Handle::adopt(getProperty(vm, exports, k));
    detail::decRef(k);
    return fn.get().isException() ? fn.get() : vm.call(fn.get(), JSValue::undefined(), args, argc);
}

void installTemporal(VM& vm)
{
    static const LazyGlobal temporal = {"Temporal", [](VM& vm2) -> JSValue {
        const JSValue exports = temporalExports(vm2);
        if (exports.isException())
            return exports;
        Key k = vm2.internKey(std::string_view("Temporal"));
        const JSValue value = getProperty(vm2, exports, k);
        detail::decRef(k);
        return value;
    }};
    lazyGlobal(vm, &temporal);
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
