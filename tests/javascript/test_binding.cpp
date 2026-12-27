// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The C++ binding layer: values in, functions out, classes both ways.

#include <cmath>
#include <memory>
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

TEST(valuesConvertBothWays)
{
    js::Context ctx;
    CHECK_EQ(ctx.value(42).toDouble(), 42.0);
    CHECK_EQ(ctx.value(std::string("hi")).toString(), std::string("hi"));
    CHECK_EQ(ctx.value("literal").toString(), std::string("literal"));
    CHECK_EQ(ctx.value(true).toBool(), true);

    js::Value list = ctx.value(std::vector<int>{1, 2, 3});
    CHECK(list.isArray());
    CHECK_EQ(list.length(), 3u);
    CHECK_EQ(ctx.as<std::vector<int>>(list).at(2), 3);

    // A host `int` is a number: it is `===` to the literal, and a key to it.
    ctx.global().set("two", ctx.fn("two", [] { return 2; }));
    CHECK(ctx.eval("two() === 2 && two() == 2 && [2].indexOf(two()) === 0").toBool());

    js::Value map = ctx.value(std::map<std::string, double>{{"a", 1.5}});
    CHECK_EQ(map.get("a").toDouble(), 1.5);
    const std::map<std::string, double> roundTrip = ctx.as<std::map<std::string, double>>(map);
    CHECK_EQ(roundTrip.at("a"), 1.5);

    CHECK(ctx.value(std::optional<int>{}).isNull());
    CHECK_EQ(ctx.value(std::optional<int>{7}).toDouble(), 7.0);
}

TEST(nativeFunctionsAreCallableFromScript)
{
    js::Context ctx;
    ctx.global().set("add", ctx.fn("add", [](int a, int b) { return a + b; }));
    ctx.global().set("greet",
                     ctx.fn("greet", [](const std::string& n) { return "hello " + n; }));
    ctx.global().set("noop", ctx.fn("noop", [] {}));

    CHECK_EQ(ctx.eval("add(2, 3)").toDouble(), 5.0);
    CHECK_EQ(ctx.eval("greet('world')").toString(), std::string("hello world"));
    CHECK(ctx.eval("noop()").isUndefined());
    CHECK_EQ(ctx.eval("[1,2,3].map(x => add(x, 10)).join(',')").toString(),
             std::string("11,12,13"));
}

TEST(aStringViewParameterSeesItsWholeText)
{
    // The view a native gets is good until it returns, for every kind of string: short, long (past the 256 bytes held
    // inline), not ASCII, a rope, and a number turned into text.
    js::Context ctx;
    ctx.global().set("echo", ctx.fn("echo", [](std::string_view s) { return std::string(s) + "|" + std::to_string(s.size()); }));
    CHECK_EQ(ctx.eval("echo('abc')").toString(), std::string("abc|3"));
    CHECK_EQ(ctx.eval("echo('x'.repeat(300)) === 'x'.repeat(300) + '|300'").toBool(), true);
    CHECK_EQ(ctx.eval("echo('h\\u00e9 \\u65e5 \\ud83d\\ude00')").toString(), std::string("h\xc3\xa9 \xe6\x97\xa5 \xf0\x9f\x98\x80|12"));
    CHECK_EQ(ctx.eval("var r = ''; for (var i = 0; i < 100; i++) r += 'ab' + i; echo(r).length").toDouble(), 390.0 + 4);
    CHECK_EQ(ctx.eval("echo(12.5)").toString(), std::string("12.5|4"));
}

TEST(rawCallInfoGivesFullControl)
{
    js::Context ctx;
    ctx.global().set("sum", ctx.function("sum", [](js::CallInfo& ci) {
                         double total = 0;
                         for (const js::Value& v : ci.args())
                             total += v.toDouble();
                         return js::Value(total);
                     }));
    CHECK_EQ(ctx.eval("sum(1, 2, 3, 4)").toDouble(), 10.0);
}

TEST(nativeFunctionsCanThrowIntoScript)
{
    js::Context ctx;
    ctx.global().set("failing", ctx.function("failing", [](js::CallInfo& ci) -> js::Value {
                         ci.fail(js::ErrorCode::RangeError, "out of range");
                     }));
    CHECK_EQ(ctx.eval("try { failing() } catch (e) { e.name + ': ' + e.message }").toString(),
             std::string("RangeError: out of range"));
}

TEST(cppClassesBecomeJavaScriptClasses)
{
    js::Context ctx;
    js::Class<Vec2>(ctx, "Vec2")
        .constructor<double, double>()
        .field("x", &Vec2::x)
        .field("y", &Vec2::y)
        .method("length", &Vec2::length)
        .method("scale", &Vec2::scale)
        .method("describe", &Vec2::describe)
        .staticMethod("unit", &Vec2::unit)
        .install();

    CHECK_EQ(ctx.eval("new Vec2(3, 4).length()").toDouble(), 5.0);
    CHECK_EQ(ctx.eval("const v = new Vec2(1, 2); v.x = 10; v.x + v.y").toDouble(), 12.0);
    CHECK_EQ(ctx.eval("const v = new Vec2(1, 2); v.scale(3); v.describe('v')").toString(),
             std::string("v:3,6"));
    CHECK_EQ(ctx.eval("Vec2.unit().x").toDouble(), 1.0);
    CHECK_EQ(ctx.eval("new Vec2(0, 0) instanceof Vec2").toString(), std::string("true"));
}

TEST(cppObjectsCanBeHandedInAndOut)
{
    js::Context ctx;
    js::Class<Counter>(ctx, "Counter").method("bump", &Counter::bump).install();

    Counter counter;
    ctx.global().set("shared", ctx.value(&counter));
    ctx.eval("shared.bump(); shared.bump(); shared.bump()");
    CHECK_EQ(counter.value(), 3);

    auto owned = std::make_shared<Counter>();
    ctx.global().set("owned", ctx.value(owned));
    ctx.eval("owned.bump()");
    CHECK_EQ(owned->value(), 1);
    CHECK_EQ(owned.use_count(), 2L);
}

TEST(scriptFunctionsAreCallableFromCpp)
{
    js::Context ctx;
    js::Value fn = ctx.eval("(a, b) => a * b");
    CHECK(fn.isFunction());
    CHECK_EQ(fn(6, 7).toDouble(), 42.0);
    CHECK_EQ(fn.call({js::Value(2), js::Value(3)}).toDouble(), 6.0);

    auto multiply = ctx.as<std::function<int(int, int)>>(fn);
    CHECK_EQ(multiply(4, 5), 20);

    js::Value object = ctx.eval("({ n: 10, add(k) { return this.n + k; } })");
    CHECK_EQ(object.invoke("add", {js::Value(5)}).toDouble(), 15.0);
}

TEST(aPrototypeSetFromCppIsSeenByWhatSitesLearned)
{
    // What a read site learned about where `x` is on the chain, and what native code compiled from it assumes, no longer
    // holds once the prototype is changed from C++; nor does what it learned about a prototype that has since gained one.
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        ctx.eval("var p = {x: 1}, q = {x: 2}, o = Object.create(p);"
                 "function read(o) { return o.x; } function readY(o) { return o.y; }"
                 "var s = 0; for (var i = 0; i < 400; i++) { s += read(o); readY(o); }", "<test>");
        js::Value o = ctx.global().get("o");
        o.setPrototype(ctx.global().get("q"));
        CHECK_EQ(ctx.eval("var t = 0; for (var i = 0; i < 400; i++) { t += read(o); readY(o); }"
                          "q.y = 5; [s, t, read(o), readY(o)].join()", "<test>").toString(),
                 std::string("400,800,2,5"));
    }
}

TEST(objectsAreBuiltAndInspectedFromCpp)
{
    js::Context ctx;
    js::Value config = ctx.object();
    config.set("name", "libjs");
    config.set("version", 1);
    config.set("tags", ctx.value(std::vector<std::string>{"small", "fast"}));

    ctx.global().set("config", config);
    CHECK_EQ(ctx.eval("config.name + config.version + config.tags[1]").toString(),
             std::string("libjs1fast"));
    CHECK_EQ(config.keys().size(), 3u);
    CHECK_EQ(config.toJson(), std::string("{\"name\":\"libjs\",\"version\":1,"
                                          "\"tags\":[\"small\",\"fast\"]}"));
    CHECK(config.hasOwn("name"));
    CHECK(config.remove("name"));
    CHECK(!config.hasOwn("name"));
}

TEST(rowsTakeTheShapeOfAModelObject)
{
    // Context::objectLike: many rows with one object's property names, each its own object.
    js::Context ctx;
    const js::Value keys[3] = {ctx.str("id"), ctx.str("name"), ctx.str("score")};
    const js::Value blank[3] = {js::Value::undefined(), js::Value::undefined(), js::Value::undefined()};
    const js::Value like = ctx.object(keys, blank, 3);
    js::Value rows = ctx.array();
    for (int i = 0; i < 20000; ++i) {
        const js::Value cells[3] = {js::Value(double(i)), ctx.text("name" + std::to_string(i)), js::Value(i * 0.5)};
        const js::Value row = ctx.objectLike(like, cells, 3);
        CHECK(!row.isUndefined());
        rows.push(row);
    }
    ctx.global().set("rows", rows);
    CHECK_EQ(ctx.eval("JSON.stringify(rows[7])").toString(), std::string("{\"id\":7,\"name\":\"name7\",\"score\":3.5}"));
    CHECK_EQ(ctx.eval("let s = 0; for (const r of rows) s += r.id + r.score + r.name.length; s").toDouble(),
             19999.0 * 20000 / 2 * 1.5 + (10 * 5 + 90 * 6 + 900 * 7 + 9000 * 8 + 10000 * 9));
    // A row is an object of its own: a change of one, or of its shape, leaves the others and the model.
    CHECK_EQ(ctx.eval("rows[1].extra = 1; delete rows[2].name; rows[3].id = 'x'; Object.keys(rows[4]).join() + Object.keys(rows[2]).join() + rows[5].id")
                 .toString(),
             std::string("id,name,scoreid,score5"));
    CHECK_EQ(like.keys().size(), 3u);
    // No such model: the caller makes the row by its names.
    CHECK(ctx.objectLike(like, blank, 2).isUndefined());
    CHECK(ctx.objectLike(ctx.object(), blank, 3).isUndefined());
    CHECK(ctx.objectLike(js::Value(1.0), blank, 3).isUndefined());
    like.get("id");
    js::Value grown = ctx.object(keys, blank, 3);
    grown.set("more", 1);
    CHECK(ctx.objectLike(grown, blank, 3).isUndefined());
}

TEST(rowsGoStraightIntoAnArray)
{
    // Context::appendRow: what push(objectLike(…)) and push(array(…)) give, with collections on the way.
    using Cell = js::Context::RowCell;
    js::Context ctx;
    const js::Value keys[4] = {ctx.str("id"), ctx.str("name"), ctx.str("none"), ctx.str("big")};
    const js::Value blank[4] = {js::Value::undefined(), js::Value::undefined(), js::Value::undefined(), js::Value::undefined()};
    const js::Value like = ctx.object(keys, blank, 4);
    js::Value objects = ctx.array(), arrays = ctx.array();
    for (int i = 0; i < 200000; ++i) {
        const std::string name = i % 3 == 0 ? std::string() : i % 3 == 1 ? "name" + std::to_string(i) : "n\xC3\xA4me" + std::to_string(i);
        const js::Value big = ctx.bigInt64(i);
        Cell cells[4];
        cells[0].kind = Cell::Number, cells[0].number = i % 2 ? i : i + 0.5;
        cells[1].kind = Cell::Text, cells[1].text = name;
        cells[3].kind = Cell::Held, cells[3].held = &big;
        CHECK(ctx.appendRow(objects, &like, cells, 4));
        CHECK(ctx.appendRow(arrays, nullptr, cells, 4));
    }
    ctx.global().set("objects", objects);
    ctx.global().set("arrays", arrays);
    CHECK_EQ(ctx.eval("let bad = 0; for (let i = 0; i < 200000; i++) { const id = i % 2 ? i : i + 0.5, name = ['', 'name' + i, 'n\\u00e4me' + i][i % 3];"
                      " for (const [a, b, c, d] of [Object.values(objects[i]), arrays[i]]) if (a !== id || b !== name || c !== null || d !== BigInt(i)) bad++; }"
                      " [bad, objects.length, arrays.length, Object.keys(objects[9]).join(), arrays[9].length].join(' ')").toString(),
             std::string("0 200000 200000 id,name,none,big 4"));
    // No such model, or too wide: nothing is pushed.
    const std::vector<Cell> wide(40);
    const js::Value other = ctx.object();
    CHECK(!ctx.appendRow(arrays, &other, wide.data(), 4));
    CHECK(!ctx.appendRow(arrays, &like, wide.data(), 3));
    CHECK(!ctx.appendRow(arrays, nullptr, wide.data(), 40));
    CHECK_EQ(ctx.eval("arrays.length").toDouble(), 200000.0);
}

TEST(accessorsBridgeToCppCallbacks)
{
    js::Context ctx;
    double backing = 3;
    js::Value target = ctx.object();
    target.defineAccessor(
        "value",
        ctx.function("get value", [&backing](js::CallInfo&) { return js::Value(backing); }),
        ctx.function("set value", [&backing](js::CallInfo& ci) {
            backing = ci.arg(0).toDouble();
            return js::Value();
        }));
    ctx.global().set("target", target);
    CHECK_EQ(ctx.eval("target.value").toDouble(), 3.0);
    ctx.eval("target.value = 9");
    CHECK_EQ(backing, 9.0);
}

TEST(hostAsyncWorkResolvesPromises)
{
    js::Context ctx;
    js::Value resolveFn;
    ctx.global().set("later", ctx.function("later", [&resolveFn](js::CallInfo& ci) {
                         resolveFn = ci.arg(0);
                         return js::Value();
                     }));
    ctx.eval("globalThis.out = ''; new Promise(r => later(r)).then(v => { out = 'got ' + v; })");
    resolveFn.call({ctx.value(7)});
    ctx.runJobs();
    CHECK_EQ(ctx.eval("out").toString(), std::string("got 7"));
}
