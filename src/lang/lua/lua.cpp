// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Lua: the front end's registration on the dynamic engine, and the natives its runtime starts from. Source goes through
// the Lua lexer and parser into a Lua syntax tree, is lowered to the ECMAScript syntax tree (lower.cpp), and from there
// goes into the dynamic engine's compiler. The first Lua compile in a context installs `__lua`: four natives (output,
// input and C's rounding of numbers) and the runtime of prelude.cpp, written in JavaScript, which defines the helpers
// the lowered program calls and the standard library.
#include "script/internal/dyn/builtins.hpp"
#include "script/internal/dyn/compiler.hpp"
#include "script/internal/dyn/numconv.hpp"
#include "script/internal/dyn/parser.hpp"
#include "script/internal/dyn/runtime.hpp"
#include "script/internal/dyn/vm.hpp"
#include "script/internal/language.hpp"
#include "script/internal/lua/parser.hpp"
#include "script/internal/lua/prelude.hpp"

namespace script {
namespace internal {
namespace dyn {

Value runProgramUnit(ContextImpl& ctx, CompiledUnit& unit, const std::vector<Value>& args);

namespace {

/// `__lua.write(text, isError)`: print, io.write and io.stderr:write.
Value luaWrite(CallInfo& ci)
{
    Runtime& rt = rtOf(ci);
    rt.ctx.write(toStringValue(rt, ci.arg(0)), toBoolean(ci.arg(1)));
    return Value::undefined();
}

/// `__lua.input()`: the next line from the host, or null at the end of input.
Value luaInput(CallInfo& ci)
{
    Runtime& rt = rtOf(ci);
    std::string line;
    if (!rt.ctx.readLine || !rt.ctx.readLine(line))
        return Value::null();
    return rt.str(fromUtf8(line));
}

/// `__lua.fixed(x, digits)` and `__lua.exponential(x, digits)`: C's printf cuts an exact tie to the even digit, where
/// Number.prototype.toFixed takes the larger.
Value luaFixed(CallInfo& ci)
{
    Runtime& rt = rtOf(ci);
    return rt.str(numberToFixed(toNumber(rt, ci.arg(0)), int(toNumber(rt, ci.arg(1))), RoundTies::ToEven));
}

Value luaExponential(CallInfo& ci)
{
    Runtime& rt = rtOf(ci);
    return rt.str(numberToExponential(toNumber(rt, ci.arg(0)), int(toNumber(rt, ci.arg(1))), RoundTies::ToEven));
}

void installPrelude(Runtime& rt)
{
    DynObject* global = rt.globalObject.get();
    if (global->findOwn(rt.intern("__lua")))
        return;
    DynObject* lua = rt.newObject(rt.objectProto.get());
    Value luaValue = detail::Access::adopt(Type::Object, lua);
    rt.method(lua, "write", &luaWrite, 2);
    rt.method(lua, "input", &luaInput, 0);
    rt.method(lua, "fixed", &luaFixed, 2);
    rt.method(lua, "exponential", &luaExponential, 2);
    rt.constant(global, "__lua", luaValue);
    if (!global->findOwn(rt.intern("globalThis")))
        rt.constant(global, "globalThis", detail::Access::make(Type::Object, global));

    Parser parser(lua::prelude(), "<lua>", /*typescript=*/false);
    NodePtr program = parser.parseProgram();
    runProgram(rt, compileProgram(rt, *program, "<lua>"));
}

std::shared_ptr<CompiledUnit> compileLua(ContextImpl& ctx, std::string_view source, std::string_view name,
                                         std::vector<Diagnostic>&)
{
    Runtime& rt = ctx.dyn();
    rt.syncHostClasses();
    installPrelude(rt);
    NodePtr program = lua::compile(source, std::string(name));
    auto unit = std::make_shared<Program>();
    unit->language = Language::Lua;
    unit->name = std::string(name);
    unit->code = compileProgram(rt, *program, std::string(name));
    rt.adoptProgram(unit);
    return unit;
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
        l.engine = EngineKind::Dynamic;
        l.compile = &compileLua;
        l.run = &runProgramUnit;
        return l;
    }();
    return info;
}

}  // namespace dyn
}  // namespace internal
}  // namespace script
