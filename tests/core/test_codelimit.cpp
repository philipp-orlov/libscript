// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// `JitOptions::codeCacheLimit` holds for every compiler: the baseline code, the optimized code, the matchers of regular
// expressions. A function that finds no room runs in the interpreter, correctly, and is tried again later. (A test binary of
// its own: the code region is the process's.)
#include <algorithm>
#include <cstdio>

#include "script/script.hpp"
#include "tests/test_util.hpp"

#if SCRIPT_LANG_JAVASCRIPT && SCRIPT_VM

namespace {

script::Context::Options limited(std::size_t bytes)
{
    script::Context::Options o;
    o.language = script::Language::JavaScript;
    o.core = script::Context::Options::Core::Vm;
    o.runtimeCode = true;
    o.jit.codeCacheLimit = bytes;
    return o;
}

}  // namespace

TEST(manyHotFunctionsStayUnderTheLimit)
{
    script::Context ctx(limited(1u << 20));
    script::Value run = ctx.eval(
        "(function (n) { var total = 0;"
        " for (var k = 0; k < n; k++) {"
        "   var f = new Function('a', 'var s = 0; for (var i = 0; i < 400; i++) s += (a ^ i) + ' + k + '; return s;');"
        "   var re = new RegExp('x' + k + '(y|z)+w');"
        "   for (var j = 0; j < 60; j++) { total += f(j); if (re.test('ax' + k + 'yzyzw')) total += 1; }"
        "   globalThis['keep' + (k % 512)] = f; }"
        " return total; })",
        "<limit>", script::Language::JavaScript);
    // The same sum the interpreter makes: sum over k, j, i of ((j ^ i) + k), plus one per regular expression test.
    double want = 0;
    const int n = 5000;
    for (int k = 0; k < n; ++k)
        for (int j = 0; j < 60; ++j) {
            for (int i = 0; i < 400; ++i)
                want += double((j ^ i) + k);
            want += 1;
        }
    const script::Value got = run.call({script::Value(double(n))});
    CHECK_EQ(got.toDouble(), want);
    std::printf("  native code %zu bytes\n", std::size_t(ctx.stats().nativeCodeBytes));
    CHECK(ctx.stats().nativeCodeBytes <= (1u << 20) + (64u << 10));
}

// A server whose hot set moves on: the compiled code of functions nobody calls any more goes (`VM::dropColdCode`), so the
// new hot set is compiled within the limit, and the old functions still run (in the interpreter, or compiled again).
TEST(coldCodeMakesRoomForTheNewHotSet)
{
    script::Context ctx(limited(1u << 20));
    script::Value make = ctx.eval(
        "(function (k, n) { var all = globalThis.all || (globalThis.all = []); var made = [];"
        " for (var i = 0; i < n; i++) {"
        "   var f = new Function('a', 'var s = 0; for (var i = 0; i < 400; i++) s += (a ^ i) + ' + (k * 1000 + i) + '; return s;');"
        "   all.push(f); made.push(f); }"
        " return made; })",
        "<limit>", script::Language::JavaScript);
    script::Value run = ctx.eval(
        "(function (set, rounds) { var t = 0; for (var r = 0; r < rounds; r++) for (var i = 0; i < set.length; i++) t += set[i](r);"
        " return t; })",
        "<limit>", script::Language::JavaScript);
    const auto want = [](int k, int n, int rounds) {
        double t = 0;
        for (int r = 0; r < rounds; ++r)
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < 400; ++j)
                    t += double((r ^ j) + k * 1000 + i);
        return t;
    };
    const int n = 400, rounds = 40;
    script::Value first;
    std::size_t mostCode = 0;  // (none with the compilers off: then nothing is dropped either)
    for (int k = 0; k < 6; ++k) {
        const script::Value set = make.call({script::Value(double(k)), script::Value(double(n))});
        if (k == 0)
            first = set;
        CHECK_EQ(run.call({set, script::Value(double(rounds))}).toDouble(), want(k, n, rounds));
        for (int c = 0; c < 10; ++c)
            ctx.collectGarbage();
        std::printf("  set %d: native code %zu bytes, dropped %zu in all\n", k, std::size_t(ctx.stats().nativeCodeBytes),
                    std::size_t(ctx.stats().codeDroppedBytes));
        CHECK(ctx.stats().nativeCodeBytes <= (1u << 20) + (64u << 10));
        mostCode = std::max<std::size_t>(mostCode, ctx.stats().nativeCodeBytes);
    }
    if (mostCode > (512u << 10))
        CHECK(ctx.stats().codeDroppedBytes > (256u << 10));
    // The first set again: its code went, and it runs as before.
    CHECK_EQ(run.call({first, script::Value(double(rounds))}).toDouble(), want(0, n, rounds));
}

#endif
