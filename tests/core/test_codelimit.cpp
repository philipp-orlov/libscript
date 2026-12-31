// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// `JitOptions::codeCacheLimit` holds for every compiler: the baseline code, the optimized code, the matchers of regular
// expressions. A function that finds no room runs in the interpreter, correctly, and is tried again later. (A test binary of
// its own: the code region is the process's.)
#include <algorithm>
#include <cstdio>

#include "script/internal/code_region.hpp"
#include "script/script.hpp"
#include "tests/test_util.hpp"

#include <vector>

#if SCRIPT_LANG_JAVASCRIPT && SCRIPT_VM

namespace {

script::Context::Options limited(std::size_t bytes)
{
    script::Context::Options o;
    o.language = script::Language::JavaScript;
    o.runtimeCode = true;
    o.jit.codeCacheLimit = bytes;
    return o;
}

}  // namespace

// However many free ranges there are between pieces of code in use, each is kept and joined to its neighbors. (First:
// the region has no code of a context yet.)
TEST(freeRangesAreNeverForgotten)
{
    namespace jit = script::internal::jit;
    std::vector<jit::CodeSpan> spans(10000);
    for (jit::CodeSpan& span : spans)
        span = jit::allocateCode(64);
    if (!spans[0])
        return;  // (a host with no code region)
    for (std::size_t i = 1; i < spans.size(); i += 2)
        jit::releaseCode(spans[i]);
    jit::CodeRegionStats stats = jit::codeRegionStats();
    CHECK_EQ(stats.lost, std::size_t(0));
    CHECK_EQ(stats.used, std::size_t(5000 * 64));
    for (std::size_t i = 0; i < spans.size(); i += 2)
        jit::releaseCode(spans[i]);
    stats = jit::codeRegionStats();
    CHECK_EQ(stats.used, std::size_t(0));
    CHECK_EQ(stats.lost, std::size_t(0));
    // All one range again: given back at the end, or kept whole while the region takes new addresses first.
    CHECK(stats.highWater == 0 || (stats.holes == stats.highWater && stats.holes == 10000 * 64));
}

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

// The code of a context goes with it, also that of a block made with calls in place out of one that nothing counted any more: that
// copy had the mark of a block in the list of those to free, was not in it, and stayed.
TEST(aContextThatEndsLeavesNoCode)
{
    const auto left = [](const char* source) {
        std::size_t used[2] = {};
        for (std::size_t& after : used) {
            for (int i = 0; i < 4; ++i) {
                script::Context::Options o = limited(32u << 20);
                o.jit.mode = script::JitOptions::Mode::Eager;
                script::Context ctx(o);
                ctx.eval(source, "<ends>", script::Language::JavaScript);
            }
            script::Context asks(limited(32u << 20));
            asks.eval("1", "<ends>", script::Language::JavaScript);  // (one that ran nothing has no numbers)
            after = std::size_t(asks.stats().nativeCodeBytes);
        }
        std::printf("  native code %zu bytes, then %zu\n", used[0], used[1]);
        return used[1] - used[0];
    };
    CHECK_EQ(left("var A = { m: function (x) { return x + 1; } }, B = { m: function (x) { return x * 2; } }; var s = 0;"
                  "for (var i = 0; i < 20000; i++) { s += A.m(i) & 7; } var o = A;"
                  "for (var i = 0; i < 20000; i++) { if (i == 10000) o = B; s += o.m(i) & 7; } s"),
             std::size_t(0));
    CHECK_EQ(left("var out = []; function p(a, b) { return a + b; } var q = p.bind(null, 1, 2), bad = 0;"
                  "for (var i = 0; i < 20000; i++) { var x = q(5, 6), y = q(); if (x !== 3 || y !== 3) bad++; } bad"),
             std::size_t(0));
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
