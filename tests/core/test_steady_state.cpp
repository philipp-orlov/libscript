// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The contract that keeps the process heap from shredding over months: once a workload has warmed up, running it again
// makes no call to the general allocator at all, in any language. Cells come from the context's heap and buffers from
// the payload pool, and neither of those is malloc.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "bench/alloc_budget.hpp"
#include "script/script.hpp"
#include "tests/test_util.hpp"

namespace {

using script::Context;
using script::Language;
using script::Value;

constexpr int kWarmup = 64;
constexpr int kRounds = 64;

template <class Round>
void expectNoHeapCalls(Context& ctx, Round round, int warmup = kWarmup)
{
    for (int i = 0; i < warmup; ++i)
        round();
    ctx.collectGarbage();
    // (Hot loops are compiled in the background, some of them only after many rounds: warm once they are.)
    unsigned long long calls = 0;
    for (int tries = 0; tries < 12; ++tries) {
        for (int i = 0; i < kWarmup; ++i)
            round();
        bench::AllocScope scope;
        for (int i = 0; i < kRounds; ++i)
            round();
        calls = scope.calls();
        if (calls == 0)
            return;
    }
    ::tst::fail(__FILE__, __LINE__, "heap calls per round: " + std::to_string(double(calls) / kRounds));
}

const char* kDynamicBody = R"(
    var total = 0;
    var list = [];
    for (var i = 0; i < 100; i++) {
        var node = { value: seed + i, name: "a node with a long name " + (seed + i), next: list[i - 1] };
        list.push(node);
    }
    list[0].next = list[99];
    var index = new Map();
    for (var j = 0; j < 100; j++) index.set("key " + j, list[j]);
    for (var k = 0; k < 100; k++) total += index.get("key " + k).value;
    var add = function (x) { return function (y) { return x + y; }; };
    for (var m = 0; m < 100; m++) total = add(total)(m) % 1000003;
    var text = "";
    for (var n = 0; n < 50; n++) text += String(n * 0.5) + ",";
    var words = text.split(",");
    words.sort();
    return total + words.join("|").length + JSON.stringify({ a: [1, 2, 3], b: "x" }).length;
)";

}  // namespace

#if SCRIPT_LANG_JAVASCRIPT
TEST(javascriptMakesNoHeapCalls)
{
    Context ctx;
    Value fn = ctx.eval("(function (seed) {" + std::string(kDynamicBody) + "})", "<test>", Language::JavaScript);
    const std::vector<Value> args{Value(7.0)};
    expectNoHeapCalls(ctx, [&] { (void)fn.call(args); });
}
#endif

#if SCRIPT_LANG_TYPESCRIPT
TEST(typescriptMakesNoHeapCalls)
{
    Context ctx;
    Value fn = ctx.eval("(function (seed: number): number {" + std::string(kDynamicBody) + "})", "<test>",
                        Language::TypeScript);
    const std::vector<Value> args{Value(7.0)};
    expectNoHeapCalls(ctx, [&] { (void)fn.call(args); });
}
#endif

#if SCRIPT_LANG_PYTHON
TEST(pythonMakesNoHeapCalls)
{
    Context ctx;
    Value fn = ctx.eval(R"(
def round_(seed):
    total = 0
    items = []
    for i in range(100):
        items.append({"value": seed + i, "name": "a node with a long name " + str(seed + i)})
    index = {}
    for j in range(100):
        index["key " + str(j)] = items[j]
    for k in range(100):
        total += index["key " + str(k)]["value"]
    add = lambda x: (lambda y: x + y)
    for m in range(100):
        total = add(total)(m) % 1000003
    return total
round_
)", "<test>", Language::Python);
    const std::vector<Value> args{Value(7.0)};
    expectNoHeapCalls(ctx, [&] { (void)fn.call(args); });
}
#endif

#if SCRIPT_LANG_CSHARP
namespace {
const char* kCSharp = R"(
    using System.Collections.Generic;
    using System.Text;
    class Node {
        public int Value; public string Name; public Node Next; public Node Peer;
        public Node(int v) { Value = v; Name = "a node with a long name " + v; }
    }
    static class Work {
        static int Square(int x) { return x * x; }
        public static int Round(int seed) {
            var list = new List<Node>();
            for (int i = 0; i < 100; i++) {
                var n = new Node(seed + i);
                if (i > 0) { n.Next = list[i - 1]; list[i - 1].Peer = n; }
                list.Add(n);
            }
            var index = new Dictionary<string, int>();
            for (int i = 0; i < 100; i++) index["key " + i] = i;
            int total = 0;
            for (int i = 0; i < 100; i++) total += index["key " + i] + list[i].Value;
            foreach (var entry in index) total += entry.Value;
            foreach (var (key, value) in index) total += key.Length + value;
            var sb = new StringBuilder();
            for (int i = 0; i < 50; i++) sb.Append(i * 0.5).Append(',');
            var data = new int[64];
            for (int i = 0; i < data.Length; i++) data[i] = i * seed;
            System.Func<int, int> twice = x => x * 2 + seed;
            for (int i = 0; i < 100; i++) total = (twice(total) + Square(i)) % 1000003;
            return total + sb.ToString().Length + data[seed & 63];
        }
    }
)";
}  // namespace

TEST(csharpMakesNoHeapCalls)
{
    Context ctx;
    script::Assembly assembly = ctx.compile(kCSharp, "<test>.cs", Language::CSharp);
    const std::vector<Value> args{Value(7)};
    expectNoHeapCalls(ctx, [&] { (void)ctx.call(assembly, "Work.Round", args); });
}

TEST(jittedCsharpMakesNoHeapCalls)
{
    Context::Options options;
    options.jit.mode = script::JitOptions::Mode::Tiered;
    options.jit.threshold = 10;  // compiling allocates, and only once: have it done within the warm-up
    Context ctx(options);
    script::Assembly assembly = ctx.compile(kCSharp, "<test>.cs", Language::CSharp);
    const std::vector<Value> args{Value(7)};
    expectNoHeapCalls(ctx, [&] { (void)ctx.call(assembly, "Work.Round", args); });
    CHECK(ctx.stats().methodsCompiled > 0 || std::string(ctx.jitBackend()) == "interpreter");
}
#endif

TEST(hostStringsStayOutOfTheHeapToo)
{
    Context ctx;
    expectNoHeapCalls(ctx, [&] {
        for (int i = 0; i < 100; ++i)
            (void)ctx.str("a host string long enough to be heap allocated by a std::string or two");
    });
}

#if SCRIPT_LANG_JAVASCRIPT && SCRIPT_VM
TEST(hostCallsWithTwelveArgumentsMakeNothing)
{
    // More than the eight an argument list holds inline: the VM's buffer for the nesting level is kept between calls.
    Context::Options o;
    o.language = Language::JavaScript;
    Context ctx(o);
    Value fn = ctx.eval("(function (a, b, c, d, e, f, g, h, i, j, k, l) { return a + b + c + d + e + f + g + h + i + j + k + l; })",
                        "<twelve>", Language::JavaScript);
    std::vector<Value> args;
    for (int i = 0; i < 12; ++i)
        args.emplace_back(double(i));
    double total = 0;
    expectNoHeapCalls(ctx, [&] {
        for (int i = 0; i < 1000; ++i)
            total += fn.call(args).toDouble();
    });
    CHECK(total > 0);
}

TEST(hostBoundaryMakesNothing)
{
    Context::Options o;
    o.language = Language::JavaScript;
    Context ctx(o);
    ctx.global().set("twelve", ctx.fn("twelve", [](int a, int b, int c, int d, int e, int f, int g, int h, int i, int j, int k, int l) {
        return a + b + c + d + e + f + g + h + i + j + k + l;
    }));
    ctx.global().set("pair", ctx.fn("pair", [](std::u16string_view text, Value::Bytes bytes) { return int(text.size() + bytes.size); }));
    Value fn = ctx.eval("(function (a, b, c) { return twelve(a, b, c, 4, 5, 6, 7, 8, 9, 10, 11, 12) + pair('text', bytes); })",
                        "<boundary>", Language::JavaScript);
    ctx.eval("var bytes = new Uint8Array(8);", "<bytes>", Language::JavaScript);
    double total = 0;
    expectNoHeapCalls(ctx, [&] {
        for (int i = 0; i < 100; ++i) {
            total += fn(1, 2, 3).toDouble();
            total += Value(42).as<int>() + Value(3.5).as<double>();
        }
    });
    CHECK_EQ(fn(1, 2, 3).as<int>(), 78 + 12);
}

TEST(stringMethodsWithNothingToDoMakeNothing)
{
    // trim, replace without a match, a case change that changes nothing (ASCII or not), padding to a shorter length and
    // concat of nothing: the receiver itself, no cell made.
    Context::Options o;
    o.language = Language::JavaScript;
    Context ctx(o);
    const char* calls[] = {"s.trim()", "s.trimStart()", "s.replace('#', 'x')", "s.toLowerCase()", "a.toUpperCase()",
                           "s.padStart(5)", "s.padEnd(10, '-')", "s.concat()"};
    for (const char* call : calls) {
        Value fn = ctx.eval(std::string("(function (n) { var s = 'already trimmed, all lower case: \u00e4 \u00f6 and more text',"
                                        " a = 'UPPER CASE ASCII TEXT OF SOME LENGTH', t = s, k = 0;"
                                        " for (var i = 0; i < n; i++) { t = ") + call + "; k += t.length; } return k; })",
                            "<noop>", Language::JavaScript);
        for (int warm = 0; warm < 3; ++warm)
            (void)fn.call({Value(10000.0)});  // (until the loop's code is optimized)
        const std::uint64_t before = ctx.stats().totalAllocated;
        (void)fn.call({Value(10000.0)});
        const std::uint64_t made = ctx.stats().totalAllocated - before;
        if (made > 256)
            ::tst::fail(__FILE__, __LINE__, std::string(call) + ": bytes of cells made: " + std::to_string(made));
    }
}
#endif

#if SCRIPT_LANG_JAVASCRIPT && SCRIPT_VM
TEST(runTimePathsMakeNoHeapCalls)
{
    // One script per path of task L10: after warm-up, none calls the general allocator. A path not fixed yet names its
    // sub-item and runs only with SCRIPT_STEADY_ALL=1.
    struct Path
    {
        const char* name;
        const char* body;
        const char* openUntil;  // null when fixed
    };
    const Path paths[] = {
        {"bound call", "var f = function (a, b, c) { return a + b + c; }.bind(null, 1, 2); for (var i = 0; i < 200; i++) k += f(i);", nullptr},
        {"rope flattening", "var s = ''; for (var i = 0; i < 200; i++) s += 'ab'; var t = ''; for (var i = 0; i < 100; i++) t = 'cd' + t;"
                            " k += s.charCodeAt(5) + t.charCodeAt(7);", nullptr},
        {"new RegExp", "for (var i = 0; i < 50; i++) k += new RegExp('a' + (i & 7) + 'b?').test('xa3b') ? 1 : 0;", nullptr},
        {"Symbol.for", "for (var i = 0; i < 50; i++) k += Symbol.for('s' + (i & 7)) === Symbol.for('s' + (i & 7)) ? 1 : 0;", nullptr},
        {"errors with stacks", "function e(d) { return d ? e(d - 1) : new Error('x'); } for (var i = 0; i < 20; i++) k += e(i & 3).stack.length;", nullptr},
        {"apply with more than 8", "var a = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]; for (var i = 0; i < 50; i++) k += Math.max.apply(null, a);", nullptr},
        {"default sort", "for (var i = 0; i < 20; i++) k += [5, 3, 'x', 1, 2, 'b', 9, 4, {}, 'q', 7.5].sort().length;", nullptr},
        {"for-in", "var o = globalThis.O || (globalThis.O = {a: 1, b: 2, c: 3}); for (var i = 0; i < 50; i++) { var x = {u: 1, v: 2, w: 3, __proto__: o}; x['z' + (i & 3)] = 1; for (var p in x) k += p.length; }", nullptr},
        {"a slice as a key", "var t = globalThis.T || (globalThis.T = 'k'.repeat(40) + 'x'.repeat(80) + 'y'.repeat(70));"
                             " var o = globalThis.KO || (globalThis.KO = {}); o[t.slice(120, 190)] = 1; o[t.slice(10, 20)] = 2;"
                             " for (var i = 0; i < 50; i++) k += o[t.slice(120, 190)] + o[t.slice(10, 20)];", nullptr},
        {"promise with two reactions", "for (var i = 0; i < 20; i++) { var r; var p = new Promise(function (f) { r = f; }); p.then(function () {}); p.then(function () {}); r(i); }", nullptr},
    };
    Context::Options o;
    o.language = Language::JavaScript;
    for (const Path& path : paths) {
        if (path.openUntil && !std::getenv("SCRIPT_STEADY_ALL")) {
            std::printf("  (%s: open until %s)\n", path.name, path.openUntil);
            continue;
        }
        Context ctx(o);
        Value fn = ctx.eval(std::string("(function () { var k = 0; ") + path.body + " return k; })", "<path>", Language::JavaScript);
        std::printf("  %s\n", path.name);  // (a failure ends the test: this names the path it was in)
        // (A longer warm-up: the optimizing tier leaves the code of some paths a few times
        // before it settles, at about 128 calls, and compiles again; what is measured is the runtime's path.)
        expectNoHeapCalls(
            ctx,
            [&] {
                (void)fn.call({});
                ctx.runJobs();
            },
            256);
    }
}
#endif

namespace {

/// A compile makes a few objects that outlive it, and no call of malloc for each token, node or name of the source.
[[maybe_unused]] void expectFewCallsPerCompile(Language language, const std::string& function, const std::string& end = "")
{
    std::string source;
    for (int i = 0; i < 60; ++i) {
        std::string one = function;
        for (std::size_t at; (at = one.find('#')) != std::string::npos;)
            one.replace(at, 1, std::to_string(i));
        source += one;
    }
    source += end;
    Context::Options o;
    o.language = language;
    Context ctx(o);
    for (const script::Diagnostic& d : ctx.diagnose(source))
        ::tst::fail(__FILE__, __LINE__, d.message);
    unsigned long long calls = 0;
    for (int tries = 0; tries < 12; ++tries) {
        for (int i = 0; i < 4; ++i)
            (void)ctx.diagnose(source);
        bench::AllocScope scope;
        for (int i = 0; i < 4; ++i)
            (void)ctx.diagnose(source);
        calls = scope.calls();
        if (calls <= 4 * 2)
            return;
    }
    ::tst::fail(__FILE__, __LINE__, "heap calls per compile: " + std::to_string(double(calls) / 4));
}

}  // namespace

#if SCRIPT_LANG_JAVASCRIPT
TEST(javascriptCompilesWithFewHeapCalls)
{
    expectFewCallsPerCompile(Language::JavaScript, "function work#(first, second) { let text = `value ${first} of ${second}`; const o = { name#: text, list: "
                                                   "[1, 2.5, 'a string constant'] }; for (const x of o.list) text += x; return () => text + o.name#; }\n"
                                                   "class Shape# { side = 1; static made = 0; constructor(size = 2) { this.size = size; } get area() { return this.size * 2; } ['m' + 1]() {} }\n");
}
#endif

#if SCRIPT_LANG_PYTHON
TEST(pythonCompilesWithFewHeapCalls)
{
    expectFewCallsPerCompile(Language::Python, "def work#(first, second=2):\n    text = f'value {first} of {second:>5}'\n    items = [x * 2 for x in "
                                               "range(10)]\n    for item in items:\n        text += str(item)\n    return text\n");
}
#endif

#if SCRIPT_LANG_LUA
TEST(luaCompilesWithFewHeapCalls)
{
    expectFewCallsPerCompile(Language::Lua, "function work#(first, second)\n  local text = 'a value that is long ' .. first\n  local t = { name# = text, 1, "
                                            "2.5 }\n  for i = 1, 10 do text = text .. i end\n  return function() return text .. t.name# end\nend\n");
}
#endif

#if SCRIPT_LANG_CSHARP
TEST(csharpCompilesWithFewHeapCalls)
{
    expectFewCallsPerCompile(Language::CSharp, "record Point#(int First, string Second) { public int Sum() { return First + 1; } }\nclass Work# { public int "
                                               "Value; public string Text(int first) { var p = new Point#(first, \"a string constant\"); return $\"value "
                                               "{p.First} of {Value}\"; } }\n");
}
#endif

#if SCRIPT_LANG_C
TEST(cCompilesWithFewHeapCalls)
{
    expectFewCallsPerCompile(Language::C, "struct item# { int first; double second; };\nint work#(int first, int second) { int list[10]; int sum = 0; for (int i = "
                                          "0; i < 10; i++) { list[i] = first * i; sum += list[i]; } printf(\"%d\\n\", second); return sum; }\n",
                             "int main() { return work0(1, 2); }\n");
}
#endif

#if SCRIPT_LANG_CSHARP
TEST(diagnoseDoesNotLeakAssembliesOrTypes)
{
    Context ctx;
    for (int i = 0; i < 40; ++i) {
        const auto diags = ctx.diagnose(
            "class Transient" + std::to_string(i) + " { public Transient" + std::to_string(i) + "[] Items; }\n"
            "int x = 1;",
            "check.cs", nullptr, Language::CSharp);
        CHECK(diags.empty());
    }
    CHECK_EQ(ctx.stats().assemblies, 0u);
    // The transient diagnosed types must not remain visible in the context's TypeTable.
    const auto after = ctx.diagnose("Transient0 t = null;", "after.cs", nullptr, Language::CSharp);
    CHECK(!after.empty());
}
#endif
