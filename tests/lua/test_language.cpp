// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Language semantics: values, scoping, functions and their results, tables and metatables, control flow, and the places
// where Lua and the engine's JavaScript disagree.

#include "lang.hpp"
#include "tests/test_util.hpp"

using lua::num;
using lua::output;
using lua::text;

TEST(truthIsLuaTruth)
{
    CHECK_EQ(text("return 0 and 'y' or 'n'"), std::string("y"));
    CHECK_EQ(text("return '' and 'y' or 'n'"), std::string("y"));
    CHECK_EQ(text("return nil and 'y' or 'n'"), std::string("n"));
    CHECK_EQ(text("return false or 'n'"), std::string("n"));
    CHECK_EQ(num("return nil or 0"), 0.0);
    CHECK_EQ(num("local x = 0 if x then return 1 else return 2 end"), 1.0);
    CHECK_EQ(text("return tostring(not 0)"), std::string("false"));
    CHECK_EQ(num("local t = {} return t and 5"), 5.0);
}

TEST(arithmetic)
{
    CHECK_EQ(num("return 7 // 2"), 3.0);
    CHECK_EQ(num("return -7 // 2"), -4.0);
    CHECK_EQ(num("return -7 % 3"), 2.0);
    CHECK_EQ(num("return 7 % -3"), -2.0);
    CHECK_EQ(num("return 5.5 % 2"), 1.5);
    CHECK_EQ(num("return 7 / 2"), 3.5);
    CHECK_EQ(num("return 2 ^ 10"), 1024.0);
    CHECK_EQ(num("return '10' + 5"), 15.0);
    CHECK_EQ(num("return '0x10' * 2"), 32.0);
    CHECK_EQ(num("return 3 & 5 | 8 ~ 1"), 9.0);
    CHECK_EQ(num("return ~0"), -1.0);
    CHECK_EQ(num("return 1 << 40"), 1099511627776.0);
    CHECK_EQ(num("return -1 >> 60"), 15.0);
    CHECK_EQ(text("return tostring(1 / 0)"), std::string("inf"));
    CHECK_THROWS(lua::run("return 1 // 0"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("return {} + 1"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("return 'abc' + 1"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("return 1.5 | 0"), lua::ErrorCode::Exception);
}

TEST(numbersPrintAsLuaPrintsThem)
{
    CHECK_EQ(output("print(1, 2.5, 1/3, 100, 1e100, -0.5, 2^63, 0/0 ~= 0/0)"),
             std::string("1\t2.5\t0.33333333333333\t100\t1e+100\t-0.5\t9.2233720368548e+18\ttrue\n"));
    CHECK_EQ(text("return 1 .. ''"), std::string("1"));
    CHECK_EQ(text("return 0.1 .. ''"), std::string("0.1"));
    CHECK_EQ(text("return math.huge .. ' ' .. -math.huge"), std::string("inf -inf"));
}

TEST(comparisonAndEquality)
{
    CHECK_EQ(text("return tostring('a' < 'b')"), std::string("true"));
    CHECK_EQ(text("return tostring(1 == '1')"), std::string("false"));
    CHECK_EQ(text("local a, b = {}, {} return tostring(a == b)"), std::string("false"));
    CHECK_EQ(text("local a = {} local b = a return tostring(a == b)"), std::string("true"));
    CHECK_THROWS(lua::run("return 1 < 'x'"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("return {} < {}"), lua::ErrorCode::Exception);
}

TEST(scoping)
{
    CHECK_EQ(num("local x = 1 do local x = 2 end return x"), 1.0);
    CHECK_EQ(num("x = 5 local x = x + 1 return x"), 6.0);
    CHECK_EQ(num("local x = 1 local x = x + 1 return x"), 2.0);
    CHECK_EQ(num("g = 10 local function f() return g end g = 20 return f()"), 20.0);
    CHECK_EQ(num("local fs = {} for i = 1, 3 do fs[i] = function() return i end end return fs[1]() + fs[3]()"), 4.0);
    CHECK_EQ(num("local function counter() local n = 0 return function() n = n + 1 return n end end "
                 "local c = counter() c() c() return c()"),
             3.0);
    CHECK_EQ(num("local class, new, this, undefined = 1, 2, 3, 4 return class + new + this + undefined"), 10.0);
    CHECK_EQ(num("local i = 100 for i = 1, 2 do end return i"), 100.0);
    CHECK_EQ(num("repeat local done = true until done return 1"), 1.0);
}

// A source that starts with a name is a chunk or a list of expressions; the parser tells which without a second try.
TEST(expressionsAndChunksThatStartWithAName)
{
    script::Context ctx;
    const auto run = [&](const char* source) { return ctx.eval(source, "<lua>", script::Language::Lua).toString(); };
    ctx.eval("x = 2; function f() return 7 end", "<lua>", script::Language::Lua);
    CHECK_EQ(run("x"), std::string("2"));
    CHECK_EQ(run("x + 1"), std::string("3"));
    CHECK_EQ(run("(x + 1) * 2"), std::string("6"));
    CHECK_EQ(run("f()"), std::string("7"));
    CHECK_EQ(run("f() + 1"), std::string("8"));
    CHECK_EQ(run("x = 5 return x"), std::string("5"));
    CHECK_EQ(run("x, y = 1, 2 return x + y"), std::string("3"));
    CHECK_EQ(run("f(); f() return x"), std::string("1"));
    CHECK_THROWS(ctx.eval("x y", "<lua>", script::Language::Lua), script::ErrorCode::SyntaxError);
}

TEST(severalResults)
{
    CHECK_EQ(output("local function f() return 1, 2, 3 end print(f()) print(f(), 'x') print((f())) print(({f()})[4] == nil)"),
             std::string("1\t2\t3\n1\tx\n1\ntrue\n"));
    CHECK_EQ(num("local function f() return 1, 2 end local a, b, c = f() return a + b + (c or 10)"), 13.0);
    CHECK_EQ(num("local function f() return 1, 2 end local a, b, c = 0, f() return a + b + c"), 3.0);
    CHECK_EQ(num("local function f() return 1, 2 end return #{f(), f()}"), 3.0);
    CHECK_EQ(num("local function f(...) return select('#', ...) end return f(nil, nil, nil)"), 3.0);
    CHECK_EQ(num("local function f(...) local a, b = ... return b end return f(1, 2)"), 2.0);
    CHECK_EQ(num("local function f(...) return ... end local function g() return f(4, 5) end local a, b = g() return b"), 5.0);
    CHECK_EQ(num("local a, b = 1 return b == nil and 1 or 0"), 1.0);
    CHECK_EQ(num("local a, b = 1, 2 a, b = b, a return a * 10 + b"), 21.0);
    CHECK_EQ(num("local t = {1, 2} local i = 1 i, t[i] = i + 1, 20 return t[1] * 10 + i"), 202.0);
    CHECK_EQ(output("print(table.unpack({1, 2, 3}))"), std::string("1\t2\t3\n"));
}

TEST(tables)
{
    CHECK_EQ(num("local t = {10, 20, 30} return t[1] + t[3]"), 40.0);
    CHECK_EQ(num("local t = {} t[1] = 'a' t[2] = 'b' t[4] = 'd' return #t"), 2.0);
    CHECK_EQ(num("local t = {} t[3] = 'c' t[2] = 'b' t[1] = 'a' return #t"), 3.0);
    CHECK_EQ(num("local t = {1, 2, 3} t[#t] = nil return #t"), 2.0);
    CHECK_EQ(text("local t = {} t['1'] = 'str' t[1] = 'num' return t['1'] .. t[1]"), std::string("strnum"));
    CHECK_EQ(text("local t = {length = 'L'} return t.length .. #t"), std::string("L0"));
    CHECK_EQ(text("local k = {} local t = {[k] = 'obj', [true] = 'yes', [1.5] = 'f'} return t[k] .. t[true] .. t[1.5]"),
             std::string("objyesf"));
    CHECK_EQ(text("local t = {x = 1} t.x = nil return tostring(t.x) .. tostring(next(t))"), std::string("nilnil"));
    CHECK_EQ(text("local t = {} return tostring(t.push) .. tostring(t.map) .. tostring(t.constructor)"),
             std::string("nilnilnil"));
    CHECK_EQ(num("local t = {a = 1, b = 2, 3, 4} local n = 0 for k, v in pairs(t) do n = n + v end return n"), 10.0);
    CHECK_EQ(num("local n = 0 for i, v in ipairs({1, 2, nil, 4}) do n = n + v end return n"), 3.0);
    CHECK_THROWS(lua::run("local t = {} t[nil] = 1"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("local t = nil return t.x"), lua::ErrorCode::Exception);
}

TEST(metatables)
{
    CHECK_EQ(num("local Base = {} Base.__index = Base function Base.new(x) return setmetatable({x = x}, Base) end "
                 "function Base:get() return self.x end "
                 "local Derived = setmetatable({}, {__index = Base}) Derived.__index = Derived "
                 "function Derived.new(x) local o = Base.new(x) return setmetatable(o, Derived) end "
                 "function Derived:twice() return self:get() * 2 end "
                 "return Derived.new(21):twice()"),
             42.0);
    CHECK_EQ(text("local V = {} V.__index = V V.__add = function(a, b) return setmetatable({n = a.n + b.n}, V) end "
                  "V.__tostring = function(v) return 'V' .. v.n end V.__eq = function(a, b) return a.n == b.n end "
                  "V.__lt = function(a, b) return a.n < b.n end V.__le = function(a, b) return a.n <= b.n end "
                  "V.__len = function(v) return v.n end V.__concat = function(a, b) return 'cat' end "
                  "V.__unm = function(a) return setmetatable({n = -a.n}, V) end V.__call = function(self, k) return self.n * k end "
                  "local a, b = setmetatable({n = 1}, V), setmetatable({n = 2}, V) "
                  "return tostring(a + b) .. tostring(a == setmetatable({n = 1}, V)) .. tostring(a < b) .. tostring(b <= a) "
                  ".. #b .. (a .. 'x') .. tostring(-a) .. a(5)"),
             std::string("V3truetruefalse2catV-15"));
    CHECK_EQ(num("local t = setmetatable({}, {__index = function(t, k) return k * 2 end}) return t[21]"), 42.0);
    CHECK_EQ(num("local log = {} local t = setmetatable({}, {__newindex = function(t, k, v) rawset(t, k, v * 2) end}) "
                 "t.a = 5 return t.a"),
             10.0);
    CHECK_EQ(num("local t = setmetatable({}, {__index = {deep = 7}}) return rawget(t, 'deep') == nil and t.deep or 0"), 7.0);
    CHECK_EQ(text("local t = setmetatable({}, {__metatable = 'locked'}) return getmetatable(t)"), std::string("locked"));
    CHECK_THROWS(lua::run("local t = setmetatable({}, {__metatable = 1}) setmetatable(t, {})"), lua::ErrorCode::Exception);
    CHECK_EQ(text("return getmetatable('').__index == string and 'yes' or 'no'"), std::string("yes"));
}

TEST(controlFlow)
{
    CHECK_EQ(num("local n = 0 for i = 1, 10 do if i > 5 then break end n = n + i end return n"), 15.0);
    CHECK_EQ(num("local n = 0 for i = 1, 3, 0.5 do n = n + 1 end return n"), 5.0);
    CHECK_EQ(num("local n = 0 for i = 3, 1 do n = n + 1 end return n"), 0.0);
    CHECK_EQ(num("local n, i = 0, 0 while i < 5 do i = i + 1 n = n + i end return n"), 15.0);
    CHECK_EQ(num("local i = 0 repeat i = i + 1 until i >= 3 return i"), 3.0);
    CHECK_EQ(num("local s = 0 for i = 1, 10 do if i % 2 == 0 then goto continue end s = s + i ::continue:: end return s"),
             25.0);
    CHECK_EQ(num("local n = 0 ::top:: n = n + 1 if n < 5 then goto top end return n"), 5.0);
    CHECK_EQ(num("local found for i = 1, 3 do for j = 1, 3 do if i * j == 6 then found = i * 10 + j goto done end end end "
                 "::done:: return found"),
             23.0);
    CHECK_EQ(num("local n = 0 for i = 1, 3 do ::again:: n = n + 1 if n == 2 then goto again end if n > 4 then break end end "
                 "return n"),
             4.0);
    CHECK_EQ(text("local x = 5 if x < 3 then return 'a' elseif x < 6 then return 'b' else return 'c' end"),
             std::string("b"));
    CHECK_THROWS(lua::run("for i = 1, 'x' do end"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("for i = 1, 2, 0 do end"), lua::ErrorCode::Exception);
}

TEST(errorsAndProtectedCalls)
{
    CHECK_EQ(output("print(pcall(error, 'plain'))"), std::string("false\tplain\n"));
    CHECK_EQ(output("print(pcall(function() error('where') end))"), std::string("false\t<test>:1: where\n"));
    CHECK_EQ(output("print(pcall(function() error('none', 0) end))"), std::string("false\tnone\n"));
    CHECK_EQ(output("local ok, e = pcall(function() error({code = 7}) end) print(ok, e.code)"), std::string("false\t7\n"));
    CHECK_EQ(output("print(pcall(function() return 1, 2 end))"), std::string("true\t1\t2\n"));
    CHECK_EQ(output("local ok, e = pcall(function()\n local t = nil\n return t.x\n end) print(e)"),
             std::string("<test>:3: attempt to index a nil value (field 'x')\n"));
    CHECK_EQ(output("local ok, e = pcall(function() undefinedFunction() end) print(e)"),
             std::string("<test>:1: attempt to call a nil value (global 'undefinedFunction')\n"));
    CHECK_EQ(output("print(xpcall(function() error('x', 0) end, function(m) return 'handled ' .. m end))"),
             std::string("false\thandled x\n"));
    CHECK_EQ(output("print(select(2, pcall(assert, false, 'msg')), select(2, pcall(assert, nil)))"),
             std::string("msg\tassertion failed!\n"));
    CHECK_EQ(output("local function f() return f() + 1 end print(select(2, pcall(f)))"), std::string("stack overflow\n"));
    try {
        lua::run("error('uncaught')");
        CHECK(false);
    } catch (const lua::Exception& e) {
        CHECK(std::string(e.what()).find("<test>:1: uncaught") != std::string::npos);
    }
}

TEST(toBeClosedVariables)
{
    CHECK_EQ(output("do local x <close> = setmetatable({}, {__close = function() print('closed') end}) print('body') end"),
             std::string("body\nclosed\n"));
    CHECK_EQ(output("pcall(function() local x <close> = setmetatable({}, {__close = function() print('closed') end}) "
                    "error('e') end)"),
             std::string("closed\n"));
    CHECK_THROWS(lua::run("local x <close> = {}"), lua::ErrorCode::Exception);
}

TEST(globalsAreTheHostsGlobals)
{
    lua::Context ctx;
    ctx.eval("counter = 41 function bump() counter = counter + 1 return counter end");
    CHECK_EQ(ctx.global().get("counter").toInt(), 41);
    CHECK_EQ(ctx.global().get("bump").call({}).toInt(), 42);
    // The standard library stays Lua's own, and Lua does not overwrite what was there before it.
    ctx.eval("Map = 'mine' print = print");
    CHECK(ctx.global().get("Map").isFunction());
    CHECK_EQ(ctx.eval("return Map").toString(), std::string("mine"));
    CHECK_EQ(ctx.eval("_G.viaG = 5 return viaG").toInt(), 5);
    CHECK_EQ(ctx.global().get("viaG").toInt(), 5);
}
