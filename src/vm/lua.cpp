// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Lua on the vm core: the Lua front end lowers a program to the ECMAScript syntax tree, the vm compiler turns it into
// bytecode, and the natives the runtime starts from (`__lua`: output, input, C's rounding of numbers) are here. The
// runtime itself, with the standard library, is the JavaScript of prelude.cpp.
#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/lua/parser.hpp"
#include "script/internal/lua/prelude.hpp"
#include "script/internal/vm/image.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/host.hpp"
#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/vm.hpp"
#include "builtins_util.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

using bi::arg;

/// `__lua.write(text, isError)`: print, io.write and io.stderr:write.
JSValue luaWrite(VM& vm, JSValue, const JSValue* args, std::uint32_t argc, void*)
{
    JSValue text = toStringValue(vm, arg(args, argc, 0));
    if (text.isException())
        return text;
    vm.ctx.write(asString(text)->text(), toBoolean(arg(args, argc, 1)));
    release(text);
    return JSValue::undefined();
}

/// `__lua.input()`: the next line from the host, or null at the end of input.
JSValue luaInput(VM& vm, JSValue, const JSValue*, std::uint32_t, void*)
{
    std::string line;
    if (!vm.ctx.readLine || !vm.ctx.readLine(line))
        return JSValue::null();
    return makeString(vm, std::string_view(line));
}

/// `__lua.fixed(x, digits)` and `__lua.exponential(x, digits)`: C's printf cuts an exact tie to the even digit, where
/// Number.prototype.toFixed takes the larger.
JSValue luaFormat(VM& vm, JSValue, const JSValue* args, std::uint32_t argc, void* data)
{
    double x = 0, digits = 0;
    if (!toNumber(vm, arg(args, argc, 0), &x) || !toNumber(vm, arg(args, argc, 1), &digits))
        return JSValue::exception();
    const String text = data ? ecmascript::numberToExponential(x, int(digits), ecmascript::RoundTies::ToEven)
                             : ecmascript::numberToFixed(x, int(digits), ecmascript::RoundTies::ToEven);
    return makeString(vm, StringView(text));
}

void installPrelude(VM& vm)
{
    Key marker = vm.internKey(std::string_view("__lua"));
    const bool installed = vm.global->findOwn(vm, marker) != nullptr;
    if (installed) {
        detail::decRef(marker);
        return;
    }
    JSObject* lua = vm.newObject(vm.protos.object);
    Handle keep = Handle::adopt(toJSValue(lua));
    bi::method(vm, lua, "write", luaWrite, 2);
    bi::method(vm, lua, "input", luaInput, 0);
    bi::method(vm, lua, "fixed", luaFormat, 2, nullptr);
    bi::method(vm, lua, "exponential", luaFormat, 2, reinterpret_cast<void*>(1));
    retain(keep.get());
    vm.global->putOwn(vm, marker, keep.get(), 0);
    detail::decRef(marker);
    CodeBlock* code = builtinProgram(vm, BuiltinText::Lua, lua::prelude(), "<lua>");
    JSFunction* main = vm.newFunction(vm.protos.function, code, nullptr, 0);
    vm.releaseCode(code);
    const Handle mainKeep = Handle::adopt(toJSValue(main));
    JSValue r = vm.call(mainKeep.get(), toJSValue(vm.global), nullptr, 0);
    if (r.isException())
        host::raisePending(vm);
    release(r);
}

struct Program : CompiledUnit
{
    CodeBlock* code = nullptr;
    VM* vm = nullptr;

    ~Program() override
    {
        if (!vm || alive.expired())
            return;
        vm->removeCodeRoot(&code);
        if (code)
            vm->releaseCode(code);
    }
    std::size_t imageSize() const noexcept override { return code ? code->code.size() * sizeof(Ins) : 0; }
};

std::shared_ptr<CompiledUnit> compileLua(ContextImpl& ctx, std::string_view source, std::string_view name,
                                         std::vector<Diagnostic>&)
{
    VM& vm = ctx.vm();
    host::syncHostClasses(ctx);
    installPrelude(vm);
    ecmascript::TreeMemory memory;
    memory.column = 1;  // (these trees know lines only)
    ecmascript::NodePtr tree = lua::compile(source, std::string(name));
    auto unit = std::make_shared<Program>();
    unit->language = Language::Lua;
    unit->name = std::string(name);
    unit->context = &ctx;
    unit->alive = ctx.alive;
    unit->vm = &vm;
    unit->code = compileProgram(vm, *tree, name, ownSource(source));
    vm.addCodeRoot(&unit->code);
    return unit;
}

Value runLua(ContextImpl& ctx, CompiledUnit& unit, const std::vector<Value>&)
{
    VM& vm = ctx.vm();
    auto& program = static_cast<Program&>(unit);
    if (!program.code)
        throw Error(ErrorCode::InvalidOperation, "the program's context has ended");
    ContextImpl::ActiveEngine active(ctx, EngineKind::Vm);
    host::syncHostClasses(ctx);
    JSFunction* main = vm.newFunction(vm.protos.function, program.code, nullptr, 0);
    Handle keep = Handle::adopt(toJSValue(main));
    JSValue result = vm.call(keep.get(), toJSValue(vm.global), nullptr, 0);
    if (result.isException())
        host::raisePending(vm);
    Value out = toValue(vm, result);
    release(result);
    return out;
}

}  // namespace

const LanguageInfo& luaLanguage() noexcept
{
    static const char* const extensions[] = {".lua", nullptr};
    static const LanguageInfo info = [] {
        LanguageInfo l;
        l.id = Language::Lua;
        l.name = "lua";
        l.extensions = extensions;
        l.engine = EngineKind::Vm;
        l.compile = &compileLua;
        l.run = &runLua;
        return l;
    }();
    return info;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
