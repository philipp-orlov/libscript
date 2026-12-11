// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The C++ binding layer seen from Lua: host functions, host classes, values crossing in both directions, errors and
// limits crossing the boundary, and both cores.

#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "lang.hpp"
#include "tests/test_util.hpp"

namespace {

struct Vec2
{
    double x = 0;
    double y = 0;

    double length() const { return std::sqrt(x * x + y * y); }
    void scale(double k)
    {
        x *= k;
        y *= k;
    }
    std::string describe(const std::string& tag) const
    {
        return tag + ":" + std::to_string(int(x)) + "," + std::to_string(int(y));
    }
    static Vec2 unit() { return Vec2{1, 0}; }
};

struct Counter
{
    int n = 0;
    void bump() { ++n; }
    int value() const { return n; }
};

}  // namespace

TEST(hostFunctionsAreCallable)
{
    lua::Context ctx;
    ctx.global().set("add", ctx.fn("add", [](int a, int b) { return a + b; }));
    ctx.global().set("greet", ctx.fn("greet", [](const std::string& n) { return "hello " + n; }));
    CHECK_EQ(ctx.eval("return add(2, 3)").toDouble(), 5.0);
    CHECK_EQ(ctx.eval("return greet('world'):upper()").toString(), std::string("HELLO WORLD"));
    CHECK_EQ(ctx.eval("local function twice(f, v) return f(f(v, 1), 1) end return twice(add, 5)").toInt(), 7);
}

TEST(hostStaticClasses)
{
    lua::Context ctx;
    ctx.hostClass("Env")
        .method("Greet", [](std::string name) { return "hello " + name; })
        .method("Sum", [](std::vector<double> xs) {
            double t = 0;
            for (double x : xs)
                t += x;
            return t;
        });
    CHECK_EQ(ctx.eval("return Env.Greet('lua')").toString(), std::string("hello lua"));
    CHECK_EQ(ctx.eval("return Env.Sum({1, 2, 3.5})").toDouble(), 6.5);
    CHECK_EQ(ctx.eval("local t = {} for i = 1, 4 do t[i] = i * i end return Env.Sum(t)").toDouble(), 30.0);
}

TEST(cppClassesAreUsableFromLua)
{
    lua::Context ctx;
    lua::Class<Vec2>(ctx, "Vec2")
        .constructor<double, double>()
        .field("x", &Vec2::x)
        .field("y", &Vec2::y)
        .method("length", &Vec2::length)
        .method("scale", &Vec2::scale)
        .method("describe", &Vec2::describe)
        .staticMethod("unit", &Vec2::unit)
        .install();
    CHECK_EQ(ctx.eval("return Vec2.new(3, 4):length()").toDouble(), 5.0);
    CHECK_EQ(ctx.eval("local v = Vec2.new(1, 2) v.x = 10 return v.x + v.y").toDouble(), 12.0);
    CHECK_EQ(ctx.eval("local v = Vec2.new(1, 2) v:scale(3) return v:describe('v')").toString(), std::string("v:3,6"));
    CHECK_EQ(ctx.eval("return Vec2.unit().x").toDouble(), 1.0);
    CHECK_EQ(ctx.eval("return type(Vec2.new(0, 0))").toString(), std::string("userdata"));
}

TEST(hostInstancesCrossTheBoundary)
{
    lua::Context ctx;
    lua::Class<Counter>(ctx, "Counter").constructor<>().method("bump", &Counter::bump).method("value", &Counter::value).install();
    Counter shared;
    ctx.global().set("shared", ctx.value(&shared));
    ctx.eval("for _ = 1, 3 do shared:bump() end");
    CHECK_EQ(shared.n, 3);
    CHECK_EQ(ctx.eval("return shared:value()").toInt(), 3);
    ctx.eval("local function bumpAll(cs) for _, c in ipairs(cs) do c:bump() end end bumpAll({shared, shared})");
    CHECK_EQ(shared.n, 5);
}

TEST(valuesConvertBothWays)
{
    lua::Context ctx;
    lua::Value list = ctx.eval("return {1, 2, 3}");
    CHECK(list.isArray());
    CHECK_EQ(ctx.as<std::vector<int>>(list).at(2), 3);
    lua::Value record = ctx.eval("return {name = 'svc', port = 8080, tags = {'a', 'b'}}");
    CHECK_EQ(record.get("name").toString(), std::string("svc"));
    CHECK_EQ(record.get("port").toInt(), 8080);
    CHECK_EQ(ctx.as<std::vector<std::string>>(record.get("tags")).at(1), std::string("b"));
    CHECK(ctx.eval("return nil").isUndefined() || ctx.eval("return nil").isNull());
    CHECK_EQ(ctx.eval("return true").toBool(), true);
    ctx.global().set("hostList", ctx.value(std::vector<int>{4, 5, 6}));
    CHECK_EQ(ctx.eval("local s = 0 for _, v in ipairs(hostList) do s = s + v end return s + #hostList + hostList[3]").toDouble(),
             24.0);
    ctx.global().set("hostMap", ctx.value(std::map<std::string, double>{{"k", 2.5}}));
    CHECK_EQ(ctx.eval("return hostMap.k * 2").toDouble(), 5.0);
    lua::Value several = ctx.eval("return 1, 'two'");
    CHECK(several.isArray());
    CHECK_EQ(several.get(1u).toString(), std::string("two"));
}

TEST(luaFunctionsAreCallableFromCpp)
{
    lua::Context ctx;
    lua::Value fn = ctx.eval("return function(v, k) local out = {} for i, x in ipairs(v) do out[i] = x * (k or 2) end return out end");
    CHECK(fn.isFunction());
    lua::Value out = fn.call({ctx.value(std::vector<int>{1, 2}), lua::Value(3)});
    CHECK_EQ(ctx.as<std::vector<int>>(out).at(1), 6);
    ctx.eval("Account = {} Account.__index = Account "
             "function Account.new(b) return setmetatable({balance = b}, Account) end "
             "function Account:deposit(v) self.balance = self.balance + v return self.balance end "
             "acct = Account.new(40)");
    lua::Value acct = ctx.global().get("acct");
    CHECK_EQ(acct.get("balance").toInt(), 40);
    CHECK_EQ(ctx.global().get("Account").get("deposit").call({acct, lua::Value(2)}).toInt(), 42);
}

TEST(errorsCrossBothWays)
{
    lua::Context ctx;
    ctx.global().set("failing", ctx.function("failing", [](lua::CallInfo& ci) -> lua::Value {
                         ci.fail(lua::ErrorCode::RangeError, "out of range");
                     }));
    CHECK_EQ(ctx.eval("local ok, e = pcall(failing) return tostring(ok) .. ' ' .. e").toString(),
             std::string("false out of range"));
    try {
        ctx.eval("error('from lua')", "script.lua");
        CHECK(false);
    } catch (const lua::Exception& e) {
        CHECK(std::string(e.what()).find("script.lua:1: from lua") != std::string::npos);
    }
    try {
        ctx.eval("x = (", "bad.lua");
        CHECK(false);
    } catch (const lua::Error& e) {
        CHECK(e.code() == lua::ErrorCode::SyntaxError);
        CHECK(std::string(e.what()).find("bad.lua:1") != std::string::npos);
    }
}

TEST(limitsApply)
{
    lua::Context::Options options;
    options.stackLimit = 100;
    lua::Context ctx(options);
    CHECK_THROWS(ctx.eval("local function down(n) return down(n + 1) + 1 end return down(0)"), lua::ErrorCode::StackOverflow);
    lua::Context ctx2;
    int calls = 0;
    ctx2.setInterruptHandler([&] { return ++calls > 3; });
    CHECK_THROWS(ctx2.eval("while true do end"), lua::ErrorCode::Interrupted);
}

TEST(bothCoresRunLua)
{
    for (auto core : {script::Context::Options::Core::Vm, script::Context::Options::Core::Dyn}) {
        if (core == script::Context::Options::Core::Vm && !(SCRIPT_VM && SCRIPT_VM_LANG_LUA))
            continue;
        lua::Context::Options options;
        options.core = core;
        CHECK_EQ(lua::output("local V = setmetatable({}, {__index = function(_, k) return k * 2 end}) "
                             "print(V[21], ('a,b'):gsub(',', ';'), string.format('%5.1f', 2.25), select('#', 1, 2))",
                             options),
                 std::string("42\ta;b\t  2.2\t2\n"));
    }
}

TEST(sharesAContextWithTheOtherLanguages)
{
    lua::Context ctx;
    if (script::supported(script::Language::JavaScript)) {
        ctx.eval("globalThis.fromJs = function (t) { return t.length + t.name.length; }", "a.js");
        CHECK_EQ(ctx.eval("return fromJs({1, 2, 3, name = 'ab'})").toInt(), 5);
        ctx.eval("function fromLua(x) return x * 2 end");
        CHECK_EQ(ctx.eval("fromLua(21)", "b.js").toInt(), 42);
    }
    if (script::supported(script::Language::Python)) {
        ctx.eval("def py_len(x):\n    return len(x)", "c.py");
        CHECK_EQ(ctx.eval("print = print return py_len({1, 2})").toInt(), 2);
        CHECK_EQ(ctx.eval("return type(print) == 'function' and select('#', print('')) or 0").toInt(), 1);
    }
}
