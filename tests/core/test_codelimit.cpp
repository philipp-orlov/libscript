// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// `JitOptions::codeCacheLimit` holds for every compiler: the baseline code, the optimized code, the matchers of regular
// expressions. A function that finds no room runs in the interpreter, correctly, and is tried again later. (A test binary of
// its own: the code region is the process's.)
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

#endif
