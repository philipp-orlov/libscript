// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Hostile and pathological input. A program the host did not write -- deeply nested source, a cycle in data, a size
// chosen to exhaust memory, a callback that changes the array it is called from -- must end in an error the host can
// catch, never in a crash and never in an allocation the memory limit did not see.
#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <pthread.h>
#if defined(__GLIBC__)
#include <ucontext.h>
#endif
#endif

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "script/script.hpp"
#include "tests/test_util.hpp"

namespace {

using script::Context;
using script::Error;
using script::ErrorCode;
using script::Language;

std::string repeat(const std::string& unit, std::size_t n)
{
    std::string out;
    out.reserve(unit.size() * n);
    for (std::size_t i = 0; i < n; ++i)
        out += unit;
    return out;
}

/// Run `source` and return the error code it ended with, or `fallthrough` when it ran to the end.
ErrorCode outcome(Context& ctx, const std::string& source, const char* name, ErrorCode fallthrough = ErrorCode::Ok)
{
    try {
        (void)ctx.eval(source, name);
    } catch (const Error& error) {
        return error.code();
    }
    return fallthrough;
}

bool isRefusal(ErrorCode code)
{
    return code == ErrorCode::SyntaxError || code == ErrorCode::CompileError || code == ErrorCode::StackOverflow;
}

struct Job
{
    std::string source;
    std::string name;
    ErrorCode code = ErrorCode::Ok;
    bool finished = false;
};

#if defined(_WIN32)
DWORD WINAPI runJob(void* arg)
#else
void* runJob(void* arg)
#endif
{
    Job* job = static_cast<Job*>(arg);
    Context ctx;
    job->code = outcome(ctx, job->source, job->name.c_str());
    job->finished = true;
    return 0;
}

/// Run a job on a thread whose stack is only `bytes` long, the way a host with small worker threads would.
Job runOnSmallStack(std::string source, std::string name, std::size_t bytes)
{
    Job job;
    job.source = std::move(source);
    job.name = std::move(name);
#if defined(_WIN32)
    const HANDLE thread = CreateThread(nullptr, bytes, runJob, &job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread)
        ::tst::fail(__FILE__, __LINE__, "could not start a thread");
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, bytes);
    pthread_t thread;
    if (pthread_create(&thread, &attr, runJob, &job) != 0) {
        pthread_attr_destroy(&attr);
        ::tst::fail(__FILE__, __LINE__, "could not start a thread");
    }
    pthread_join(thread, nullptr);
    pthread_attr_destroy(&attr);
#endif
    return job;
}

}  // namespace

// ----------------------------------------------------------- nesting ---

#if SCRIPT_LANG_JAVASCRIPT
TEST(javascriptRefusesSourceNestedTooDeeply)
{
    Context ctx;
    CHECK(isRefusal(outcome(ctx, repeat("(", 10000) + "1" + repeat(")", 10000), "deep.js")));
    CHECK(isRefusal(outcome(ctx, repeat("[", 10000) + repeat("]", 10000), "deep.js")));
    CHECK(isRefusal(outcome(ctx, "1" + repeat("+1", 10000), "long.js")));
    CHECK(isRefusal(outcome(ctx, "var a = {}; a" + repeat(".b", 10000), "long.js")));
    // What real code does stays well inside the limits.
    CHECK_EQ(int(outcome(ctx, repeat("(", 100) + "1" + repeat(")", 100), "ok.js")), int(ErrorCode::Ok));
    CHECK_EQ(int(outcome(ctx, "1" + repeat("+1", 1500), "ok.js")), int(ErrorCode::Ok));
}

TEST(jsonRefusesDeepAndCyclicData)
{
    Context ctx;
    CHECK(outcome(ctx, "JSON.parse('" + repeat("[", 10000) + repeat("]", 10000) + "')", "deep.js") != ErrorCode::Ok);
    CHECK(outcome(ctx, "var o = {}; o.o = o; JSON.stringify(o)", "cycle.js") == ErrorCode::TypeError);
    CHECK(outcome(ctx, "var a = []; a.push(a); JSON.stringify(a)", "cycle.js") == ErrorCode::TypeError);
    CHECK(outcome(ctx,
                  "var a = []; for (var i = 0; i < 10000; i++) a = [a]; JSON.stringify(a)", "deep.js") !=
          ErrorCode::Ok);
    // Shared, not cyclic, is fine.
    CHECK_EQ(int(outcome(ctx, "var s = [1]; JSON.stringify([s, s, {a: s}])", "shared.js")), int(ErrorCode::Ok));
    CHECK_EQ(int(outcome(ctx, "JSON.parse('" + repeat("[", 500) + repeat("]", 500) + "')", "ok.js")),
             int(ErrorCode::Ok));
}

TEST(flatAcceptsInfinityAndRefusesAbsurdNesting)
{
    Context ctx;
    CHECK_EQ(int(outcome(ctx, "[1,[2,[3,[4]]]].flat(Infinity).length", "flat.js")), int(ErrorCode::Ok));
    CHECK_EQ(Context().eval("[1,[2,[3,[4]]]].flat(Infinity).length", "flat.js").toInt(), 4);
    // On a stack of a known size: the depth that a stack takes goes with its size, and ctest gives the program's own
    // thread 64 MB on macOS.
    CHECK(runOnSmallStack("var a = []; for (var i = 0; i < 100000; i++) a = [a]; a.flat(Infinity)", "deep.js", 8u << 20).code !=
          ErrorCode::Ok);
}
#endif

#if SCRIPT_LANG_PYTHON
TEST(pythonRefusesSourceNestedTooDeeply)
{
    Context ctx;
    CHECK(isRefusal(outcome(ctx, "x = " + repeat("[", 10000) + repeat("]", 10000) + "\n", "deep.py")));
    CHECK(isRefusal(outcome(ctx, "x = 1" + repeat("+1", 10000) + "\n", "long.py")));
}

TEST(pythonListMultiplicationIsLinear)
{
    // It used to concatenate the whole result on every pass, which is quadratic: this took minutes.
    Context ctx;
    const auto begin = std::chrono::steady_clock::now();
    CHECK_EQ(ctx.eval("len([0] * 300000)", "mul.py").toInt(), 300000);
    CHECK_EQ(ctx.eval("len([1, 2, 3] * 100000)", "mul.py").toInt(), 300000);
    CHECK_EQ(ctx.eval("len([0] * 0) + len([0] * -3)", "mul.py").toInt(), 0);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    CHECK(elapsed < std::chrono::seconds(10));  // a sanitizer build is far too slow for a wall-clock bound
#else
    (void)elapsed;
#endif
}
#endif

#if SCRIPT_LANG_CSHARP
TEST(csharpRefusesSourceNestedTooDeeply)
{
    Context ctx;
    CHECK(isRefusal(outcome(ctx, "class P { static int Main() { return " + repeat("(", 10000) + "1" + repeat(")", 10000) + "; } }",
                            "deep.cs")));
    CHECK(isRefusal(outcome(ctx, "class P { static int Main() { return 1" + repeat("+1", 10000) + "; } }", "long.cs")));
}
#endif

#if SCRIPT_LANG_C
TEST(cRefusesSourceNestedTooDeeply)
{
    Context ctx;
    CHECK(isRefusal(outcome(ctx, "int main() { return " + repeat("(", 10000) + "1" + repeat(")", 10000) + "; }", "deep.c")));
    CHECK(isRefusal(outcome(ctx, "int main() { return 1" + repeat("+1", 10000) + "; }", "long.c")));
}
#endif

// ------------------------------------------------------- small stacks ---

#if SCRIPT_LANG_JAVASCRIPT
TEST(smallThreadStackGivesAnErrorNotACrash)
{
    // 256 KiB is what some hosts give a worker thread; the default call limit of 512 needs more than that.
    const std::size_t stack = 256 * 1024;
    Job recursion = runOnSmallStack("function f() { return f(); } f()", "recurse.js", stack);
    CHECK(recursion.finished);
    CHECK(recursion.code == ErrorCode::StackOverflow);

    Job nesting = runOnSmallStack(repeat("(", 5000) + "1" + repeat(")", 5000), "deep.js", stack);
    CHECK(nesting.finished);
    CHECK(isRefusal(nesting.code));

    Job chain = runOnSmallStack("1" + repeat("+1", 1500), "long.js", stack);
    CHECK(chain.finished);
    CHECK(chain.code == ErrorCode::Ok || isRefusal(chain.code));
}

#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
namespace {
ucontext_t threadContext, stackContext;
std::string onHostStackSays;
void onHostStack()
{
    Context::Options options;
    options.stackLimit = 100000;
    options.gcThreshold = 1;  // collections find what only this stack holds
    Context context(options);
    onHostStackSays = context.eval(R"js(
        function deep(n) { try { return deep(n + 1); } catch (e) { return n; } }
        function hold(n) { const o = { n }; return n ? hold(n - 1) + o.n : 0; }
        let sum = 0;
        for (let i = 0; i < 200; i++) { sum += hold(100); new Array(5000).fill({}); }
        (deep(0) > 500) + ' ' + sum
    )js", "stack.js", Language::JavaScript).toString();
}
}  // namespace

TEST(aStackTheHostMadeIsLookedAtInsteadOfTheThreads)
{
    // The thread's own stack is much larger, and at another place.
    std::thread([] {
        std::vector<char> stack(std::size_t(1) << 20);
        script::setThreadStack(stack.data(), stack.size());
        getcontext(&stackContext);
        stackContext.uc_stack.ss_sp = stack.data();
        stackContext.uc_stack.ss_size = stack.size();
        stackContext.uc_link = &threadContext;
        makecontext(&stackContext, onHostStack, 0);
        swapcontext(&threadContext, &stackContext);
    }).join();
    CHECK_EQ(onHostStackSays, std::string("true 1010000"));
}
#endif

TEST(buffersOfAContextsStartGoOnAnyThread)
{
    // Past what a start takes from its regions, with strings and tables of many sizes, some that grow; then the whole
    // context goes on another thread, and the next one starts where it was.
    for (int round = 0; round < 3; ++round) {
        auto context = std::make_unique<Context>();
        CHECK_EQ(context->eval(R"js(
            const keep = [], m = new Map();
            for (let i = 0; i < 3000; i++) {
                keep.push(new Uint8Array(i * 7), 'x'.repeat(i * 5) + i, { ['k' + i]: i });
                m.set(i, 'v' + i);
            }
            keep.length + m.size + keep.reduce((a, v) => a + (v.length || 0), 0)
        )js", "start.js", Language::JavaScript).toDouble(), 9000.0 + 3000 + 3000.0 * 2999 / 2 * 12 + 10890);
        if (round & 1)
            std::thread([&] { context.reset(); }).join();
    }
}
#endif

#if SCRIPT_LANG_CSHARP
TEST(smallThreadStackGivesAnErrorNotACrashInCsharp)
{
    const std::size_t stack = 256 * 1024;
    Job recursion = runOnSmallStack("class P { static int F(int x) { return F(x + 1); } static int Main() { return F(0); } }",
                                    "recurse.cs", stack);
    CHECK(recursion.finished);
    CHECK(recursion.code == ErrorCode::StackOverflow);

    Job chain = runOnSmallStack("class P { static int Main() { return 1" + repeat("+1", 1500) + "; } }", "long.cs", stack);
    CHECK(chain.finished);
    CHECK(chain.code == ErrorCode::Ok || isRefusal(chain.code));
}

TEST(csharpStringAndListSizesRespectTheMemoryLimit)
{
    Context::Options options;
    options.memoryLimit = 32u << 20;
    Context ctx(options);
    // Each of these built gigabytes in a temporary before the limit was consulted.
    CHECK(outcome(ctx, "class A { static int Main() { return \"x\".PadLeft(2000000000).Length; } }", "a.cs") ==
          ErrorCode::OutOfMemory);
    CHECK(outcome(ctx, "class B { static int Main() { return \"x\".PadRight(2000000000).Length; } }", "b.cs") ==
          ErrorCode::OutOfMemory);
    CHECK(outcome(ctx,
                  "using System.Collections.Generic; class C { static int Main() { var l = new List<int>(2000000000); return l.Count; } }",
                  "c.cs") == ErrorCode::OutOfMemory);
    CHECK(outcome(ctx,
                  "class D { static int Main() { string big = \"abcdefghij\"; for (int i = 0; i < 18; i++) big = big + big;"
                  " string t = \"aaaaaaaaaa\"; for (int i = 0; i < 12; i++) t = t + t; return t.Replace(\"a\", big).Length; } }",
                  "d.cs") == ErrorCode::OutOfMemory);
    // The ordinary forms still work, including the overloads with a padding character.
    CHECK_EQ(ctx.eval("class E { static string Main() { return \"7\".PadLeft(3, (char)48) + \"|\" + \"ab\".PadRight(4) + \"|\" + \"toolong\".PadLeft(3); } }",
                      "e.cs")
                 .toString(),
             std::string("007|ab  |toolong"));
}
#endif

#if SCRIPT_LANG_CPP
TEST(cppStringFillRespectsTheMemoryLimit)
{
    Context::Options options;
    options.memoryLimit = 32u << 20;
    Context ctx(options);
    CHECK(outcome(ctx, "#include <string>\nint main() { std::string s(2000000000, (char)97); return (int)s.size(); }", "s.cpp") ==
          ErrorCode::OutOfMemory);
    CHECK_EQ(ctx.eval("#include <string>\nint main() { std::string s(5, (char)97); return (int)s.size(); }", "ok.cpp").toInt(), 5);
}
#endif

#if SCRIPT_LANG_CSHARP
TEST(interpreterAndNativeCodeAgreeOnConversions)
{
    // The same program must give the same answer whether a method is interpreted or compiled, or it changes
    // behaviour the moment it gets hot. These two conversions used to differ: an infinity converted to an integer was
    // 0 interpreted and a saturated value native, and (double)(uint)-1 was 1.8e19 interpreted and 4294967295 native.
    const char* program =
        "class P { static string Main() {"
        "  double big = 1e300; double inf = big * big; double ninf = -inf; double nan = inf - inf;"
        "  int minusOne = -1; long wide = -9223372036854775807L;"
        "  return ((int)inf).ToString() + \",\" + ((int)ninf).ToString() + \",\" + ((int)nan).ToString() + \",\" +"
        "         ((long)inf).ToString() + \",\" + ((long)ninf).ToString() + \",\" + ((short)inf).ToString() + \",\" +"
        "         ((double)(uint)minusOne).ToString() + \",\" + ((double)(uint)(minusOne * 2)).ToString() + \",\" +"
        "         ((int)(float)inf).ToString() + \",\" + ((double)(ulong)wide).ToString(); } }";
    std::string results[2];
    for (int native = 0; native < 2; ++native) {
        Context::Options options;
        options.jit.mode = native ? script::JitOptions::Mode::Eager : script::JitOptions::Mode::Off;
        Context ctx(options);
        results[native] = ctx.eval(program, "convert.cs").toString();
    }
    CHECK_EQ(results[0], results[1]);
    CHECK(results[0].find("4294967295") != std::string::npos);
    CHECK(results[0].rfind("0,0,0,0,0,0,", 0) == 0);
}

TEST(unsignedValuesPrintAsUnsigned)
{
    // A uint is an int slot and a ulong a long slot, so printing them by tag showed 4000000000u as -294967296.
    const char* program =
        "class P { static string Main() {"
        "  uint u = 4000000000u; ulong ul = 18446744073709551615UL; ulong big = 10000000000000000000UL;"
        "  string s = \"n=\"; s += u; s += \",\"; s += ul;"
        "  return u.ToString() + \",\" + ul.ToString() + \",\" + big + \",\" + (u + u) + \",\" + $\"{u}|{ul}\" + \",\" + s +"
        "         \",\" + (ushort)65535 + \",\" + (-3) + \",\" + 5000000000L; } }";
    const std::string expected =
        "4000000000,18446744073709551615,10000000000000000000,3705032704,4000000000|18446744073709551615,"
        "n=4000000000,18446744073709551615,65535,-3,5000000000";
    for (int native = 0; native < 2; ++native) {
        Context::Options options;
        options.jit.mode = native ? script::JitOptions::Mode::Eager : script::JitOptions::Mode::Off;
        Context ctx(options);
        CHECK_EQ(ctx.eval(program, "unsigned.cs").toString(), expected);
    }
}

TEST(jitPollsTheInterruptHandlerSparingly)
{
    // Native code used to call the handler on every loop iteration -- a clock read each time -- where the
    // interpreter asks once in 4096 instructions.
    Context::Options options;
    options.jit.mode = script::JitOptions::Mode::Eager;
    Context ctx(options);
    long polls = 0;
    ctx.setInterruptHandler([&] { ++polls; return false; });
    ctx.eval("class P { static long Main() { long s = 0; for (int i = 0; i < 5000000; i++) s += i; return s; } }", "loop.cs");
    CHECK(polls < 20000);
    // And it must still stop a loop that never ends.
    long calls = 0;
    ctx.setInterruptHandler([&] { return ++calls > 50; });
    CHECK(outcome(ctx, "class Q { static void Main() { long s = 0; while (true) s++; } }", "forever.cs") ==
          ErrorCode::Interrupted);
}
#endif

#if SCRIPT_LANG_JAVASCRIPT
TEST(anInterruptHandlerThatEntersTheContextStopsNativeLoops)
{
    // Native code in a loop has what it knows about its objects in registers, so it cannot go on from a change made under it.
    Context ctx;
    ctx.eval("var a = [1, 2, 3];", "setup.js");
    std::uint64_t seen = 0;
    ctx.setInterruptHandler([&] {
        seen = ctx.stats().liveObjects;  // a look is fine
        return false;
    });
    CHECK_EQ(ctx.eval("var t = 0; for (var i = 0; i < 200000; i++) t += a[i & 1]; t", "look.js").toInt(), 300000);
    CHECK(seen > 0);
    ctx.setInterruptHandler([&] {
        ctx.eval("a.length = 0", "under.js");
        return false;
    });
    CHECK(outcome(ctx, "var t = 0; for (var i = 0; i < 200000; i++) t += a[i & 1]; t", "touch.js") == ErrorCode::Interrupted);
}
#endif

#if SCRIPT_LANG_JAVASCRIPT
TEST(loopsOfGetterAndSetterCallsStillStop)
{
    // Compiled code calls a getter or a setter in place and counts it as a call; its way to the runtime counts again and
    // asks the handler, so a loop that does nothing else still stops, and its accessors run in place again afterwards.
    Context ctx;
    ctx.eval("class P { constructor() { this.x = 1; } get g() { return this.x; } set s(v) { this.x = v; } } var p = new P();"
             "function reads(n) { var t = 0; for (var i = 0; i != n; i = (i + 1) & 1023) t = (t + p.g) | 0; return t; }"
             "function writes(n) { for (var i = 0; i != n; i = (i + 1) & 1023) p.s = i; return p.x; }"
             "for (var k = 0; k < 200; k++) { reads(1000); writes(1000); }",
             "defs.js");
    long calls = 0;
    ctx.setInterruptHandler([&] { return ++calls > 50; });
    CHECK(outcome(ctx, "reads(-1)", "reads.js") == ErrorCode::Interrupted);
    calls = 0;
    CHECK(outcome(ctx, "writes(-1)", "writes.js") == ErrorCode::Interrupted);
    ctx.setInterruptHandler(nullptr);
    CHECK_EQ(ctx.eval("writes(1000)", "again.js").toInt(), 999);
    CHECK_EQ(ctx.eval("reads(1000)", "again2.js").toInt(), 999 * 1000);
}
#endif

#if SCRIPT_LANG_JAVASCRIPT
TEST(aStringThatGrowsInAnyPlaceIsNotCopiedForEachPiece)
{
    // Long and short pieces in turn: each long one was a rope, which the short one after it joined, all of it.
    for (const char* body : {"let s = ''; each((i) => { s += long(i); s += '\\n'; }); return s;",
                             "let s = ''; each((i) => { s += long(i); if (i + 1 < 1000) s += i; }); return s + '\\n999';",
                             "let s = ''; each((i) => { s += `<${long(i)}>`; s += i; s += ','; }); return s;",
                             "const o = { s: '' }; each((i) => { o.s += long(i); o.s += '\\n'; }); return o.s;",
                             "const a = ['']; for (let i = 0; i < 1000; i++) { a[0] += long(i); a[0] += '\\n'; } return a[0];",
                             "let s = ''; for (let i = 0; i < 1000; i++) { s += long(i); s += '\\n'; if (s === 'x') return; } return s;"}) {
        Context::Options o;
        o.language = Language::JavaScript;
        Context ctx(o);
        ctx.eval("const text = 'abcdefghij'.repeat(30); const long = (i) => text + i + text;"
                 "const each = (f) => { for (let i = 0; i < 1000; i++) f(i); };",
                 "<t>", Language::JavaScript);
        const std::uint64_t before = ctx.stats().totalAllocated;
        const std::string code = std::string("(() => {") + body + "})()";
        const std::string s = ctx.eval(code, "<t>", Language::JavaScript).toString();
        const std::uint64_t made = ctx.stats().totalAllocated - before;
        if (made > 40000000) {  // (the text is 1.2 MB; a copy of it for each piece would be 600 MB)
            std::printf("  %s: %llu bytes\n", body, (unsigned long long)made);
            CHECK(false);
        }
        CHECK(s.size() > 600000 && s.find("j999a") != std::string::npos);
    }
}

TEST(aHandlerSetWhileALoopIsCompiledStillStopsIt)
{
    // A helper thread may be at a loop's code when the host sets a handler: that code does not look at the flag and is not
    // used. (A long body, so that the helper takes a while; the calls before the handler end at another point each time.)
    std::string body;
    for (int k = 0; k < 400; k++)
        body += "s = (s ^ (i + " + std::to_string(k) + ")) & 1023; ";
    for (int warm = 90; warm < 210; warm += 8) {
        Context ctx;
        ctx.eval("function spin(n) { var s = 0; for (var i = 0; i != n; i = (i + 1) & 1023) { " + body + "} return s; }", "defs.js");
        ctx.eval("for (var k = 0; k < " + std::to_string(warm) + "; k++) spin(20);", "warm.js");
        const auto begin = std::chrono::steady_clock::now();
        ctx.setInterruptHandler([&] { return std::chrono::steady_clock::now() - begin > std::chrono::milliseconds(30); });
        CHECK(outcome(ctx, "spin(-1)", "forever.js") == ErrorCode::Interrupted);
    }
}
#endif

#if SCRIPT_LANG_JAVASCRIPT
TEST(aHandlerSetAfterALoopWasCompiledStillStopsIt)
{
    // Optimized loops made while the host has no handler do not look at its flag: setting one makes them leave.
    // (The counters wrap below int32, so no loop leaves its code for an overflow.)
    Context ctx;
    const char* defs = "function spin(n) { var s = 0; for (var i = 0; i != n; i = (i + 1) & 1023) s = (s + i) | 0; return s; }"
                       "function nest(n) { var s = 0; for (var i = 0; i != n; i = (i + 1) & 1023) for (var j = 0; j < 3; j++) s = (s + j) | 0; return s; }";
    const char* work = "var t = 0; for (var k = 0; k < 20000; k++) t += spin(1000) + nest(300); t";
    ctx.eval(defs, "defs.js");
    const double before = ctx.eval(work, "warm.js").toDouble();
    long calls = 0;
    ctx.setInterruptHandler([&] { return ++calls > 50; });
    CHECK(outcome(ctx, "spin(-1)", "forever.js") == ErrorCode::Interrupted);
    calls = 0;
    CHECK(outcome(ctx, "nest(-1)", "forever2.js") == ErrorCode::Interrupted);
    // The same code goes on to work, with the handler and without it.
    calls = -100000000;
    CHECK_EQ(ctx.eval(work, "again.js").toDouble(), before);
    ctx.setInterruptHandler(nullptr);
    CHECK_EQ(ctx.eval(work, "again2.js").toDouble(), before);
    // Calls with no loop around them: a direct call of optimized code counts nothing down either while there is no
    // handler, and leaves its code once there is one.
    Context ctx3;
    ctx3.eval("function a(n) { return n < 2 ? n : b(n - 1) + b(n - 2); } function b(n) { return n < 2 ? n : a(n - 1) + a(n - 2) + 0; }"
              "var w = 0; for (var k = 0; k < 40; k++) w += a(18);", "warm3.js");
    long calls3 = 0;
    ctx3.setInterruptHandler([&] { return ++calls3 > 20; });
    CHECK(outcome(ctx3, "a(40)", "deep.js") == ErrorCode::Interrupted);
    // The same of a function that calls itself through a variable (made in place a few levels down, then called directly
    // by the optimizing tier).
    Context ctx4;
    ctx4.eval("var fib = (function() { function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); } return fib; })();"
              "var w = 0; for (var k = 0; k < 40; k++) w += fib(20);", "warm4.js");
    long calls4 = 0;
    ctx4.setInterruptHandler([&] { return ++calls4 > 20; });
    CHECK(outcome(ctx4, "fib(45)", "deep4.js") == ErrorCode::Interrupted);
    ctx4.setInterruptHandler(nullptr);
    CHECK_EQ(ctx4.eval("fib(20)", "after4.js").toDouble(), 6765.0);
    // A handler set from inside a loop that is running.
    Context ctx2;
    long calls2 = 0;
    ctx2.global().set("arm", ctx2.function("arm", [&](script::CallInfo&) {
        ctx2.setInterruptHandler([&] { return ++calls2 > 20; });
        return script::Value::undefined();
    }));
    CHECK(outcome(ctx2, "function run() { var s = 0, k = 0; for (var i = 0; ; i = (i + 1) & 1023) { s = (s + i) | 0; "
                        "k = (k + 1) & 0xfffffff; if (k == 3000000) arm(); } } run()",
                  "arm.js") == ErrorCode::Interrupted);
}
#endif

// ------------------------------------------------------- memory limit ---

#if SCRIPT_LANG_JAVASCRIPT
TEST(memoryLimitHoldsForSizesAProgramChooses)
{
    Context::Options options;
    options.memoryLimit = 32u << 20;
    Context ctx(options);
    // Each of these used to allocate gigabytes before anything looked at the limit.
    // (Past 2^24 elements an array is sparse and takes no room for its length.)
    CHECK(outcome(ctx, "new Array(1.6e7).length", "big.js") == ErrorCode::OutOfMemory);
    CHECK(outcome(ctx, "var a = []; a.length = 1.6e7; a.length", "big.js") == ErrorCode::OutOfMemory);
    CHECK(outcome(ctx, "new Array(1e8).join('xxxxxxxx').length", "big.js") == ErrorCode::OutOfMemory);
    CHECK(outcome(ctx, "var a = new Array(2e6).fill(0); a.concat(a, a, a, a, a, a, a, a, a)", "big.js") ==
          ErrorCode::OutOfMemory);

    // The loop that builds {length: 1e9} must stop at the limit, and quickly.
    const auto begin = std::chrono::steady_clock::now();
    CHECK(outcome(ctx, "Array.from({length: 1e9}).length", "big.js") == ErrorCode::OutOfMemory);
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(10));

    // The frames that an error ended are gone, and what they referred to: many errors leave the room for as deep a recursion.
    const char* const measure = "var depth = 0; function f() { depth++; f(); } try { f(); } catch (e) {} depth";
    const int before = ctx.eval(measure, "deep.js").toInt();
    for (int i = 0; i < 200; ++i)
        CHECK(outcome(ctx, "(function g(n) { return n ? g(n - 1) + 1 : new Array(1.6e7).length; })(20)", "big.js") == ErrorCode::OutOfMemory);
    CHECK(ctx.eval(measure, "deep.js").toInt() > before - before / 20);

    // The context is still usable afterwards, and ordinary work fits.
    CHECK_EQ(ctx.eval("var a = []; for (var i = 0; i < 1000; i++) a.push(i); a.length", "ok.js").toInt(), 1000);
}

TEST(infiniteIteratorsStopAtTheLimits)
{
    // Each step of the iterator is a short call, too short to reach the interpreter's own poll, so the loop that
    // collects the values has to check by itself. It used to run until the process was killed.
    const char* source =
        "var it = {[Symbol.iterator]() { return { next() { return { value: 1, done: false }; } }; }};"
        "Array.from(it).length";
    {
        Context::Options options;
        options.memoryLimit = 32u << 20;
        Context ctx(options);
        CHECK(outcome(ctx, source, "inf.js") == ErrorCode::OutOfMemory);
    }
    {
        Context ctx;
        int polls = 0;
        ctx.setInterruptHandler([&] { return ++polls > 3; });
        CHECK(outcome(ctx, source, "inf.js") == ErrorCode::Interrupted);
    }
}

TEST(interruptStopsLongBuiltins)
{
    Context ctx;
    int polls = 0;
    ctx.setInterruptHandler([&] { return ++polls > 3; });
    CHECK(outcome(ctx, "Array.from({length: 4000000000}).length", "long.js") == ErrorCode::Interrupted);
}

TEST(stringSizesAreCheckedWithoutWrapping)
{
    Context ctx;
    // 4 * 2**62 wraps to zero in 64 bits, which used to pass the size check and then loop for ever.
    CHECK(outcome(ctx, "'abcd'.repeat(Math.pow(2, 62))", "wrap.js") == ErrorCode::RangeError);
    CHECK_EQ(ctx.eval("''.repeat(Math.pow(2, 62)).length", "empty.js").toInt(), 0);
    CHECK_EQ(ctx.eval("'ab'.repeat(3)", "ok.js").toString(), std::string("ababab"));
    // A pad length past the limit must say so instead of quietly returning the unpadded string.
    CHECK(outcome(ctx, "'x'.padStart(1e10)", "pad.js") == ErrorCode::RangeError);
    CHECK_EQ(ctx.eval("'7'.padStart(3, '0')", "ok.js").toString(), std::string("007"));
}

// ---------------------------------------- callbacks that change the array ---

TEST(arrayMethodsSurviveCallbacksThatShrinkTheArray)
{
    // Run under the sanitizers these read past the end of the array before the fix.
    Context ctx;
    CHECK_EQ(ctx.eval("var a = [1, 2, 3, 4, 5, 6, 7, 8]; a.reduce(function (s, x) { a.length = 1; return s + x; }, 0)",
                      "reduce.js")
                 .toInt(),
             1);
    CHECK_EQ(ctx.eval("var a = [1, 2, 3, 4, 5, 6, 7, 8]; a.reduceRight(function (s, x) { a.length = 1; return s + x; }, 0)",
                      "reduceRight.js")
                 .toInt(),
             9);  // 8 first, then the elements that are gone are skipped, then index 0
    CHECK_EQ(int(outcome(ctx,
                         "var a = []; for (var i = 0; i < 64; i++) a.push(64 - i);"
                         "a.sort(function (x, y) { a.length = 0; return x - y; });",
                         "sort.js")),
             int(ErrorCode::Ok));
    CHECK_EQ(int(outcome(ctx,
                         "var a = []; for (var i = 0; i < 64; i++) a.push(64 - i);"
                         "a.sort(function (x, y) { a.push(1, 2, 3); return x - y; });",
                         "sort.js")),
             int(ErrorCode::Ok));
    // The write-back makes the array as long as what it writes again: it used to write past a shortened one's end.
    CHECK_EQ(ctx.eval("var a = []; for (var i = 0; i < 64; i++) a.push(64 - i); var b = 0;"
                      "a.sort(function (x, y) { if (!b++) a.length = 0; return x - y; }); a.length + ':' + a[0] + ':' + a[63]",
                      "sortShrunk.js")
                 .toString(),
             std::string("64:1:64"));
    // Arguments whose `valueOf` shortens the array: what is copied or removed is held to the length it has then.
    CHECK_EQ(ctx.eval("var a = []; for (var i = 0; i < 100; i++) a.push({}); var r = a.slice(0, { valueOf() { a.length = 0; return 100; } });"
                      "r.length + ':' + (0 in r)", "sliceShrunk.js")
                 .toString(),
             std::string("100:false"));
    CHECK_EQ(ctx.eval("var a = []; for (var i = 0; i < 100; i++) a.push({}); var r = a.splice(90, { valueOf() { a.length = 0; return 5; } }, 1);"
                      "r.length + ':' + a.length", "spliceShrunk.js")
                 .toString(),
             std::string("5:96"));
    CHECK_EQ(ctx.eval("var a = [3, 1, 2]; a.sort(function (x, y) { return x - y; }); a.join(',')", "sorted.js")
                 .toString(),
             std::string("1,2,3"));
}

TEST(objectSpreadKeepsWhatItCopies)
{
    Context ctx;
    // A spread into a young object takes the slots without counts: what it holds must outlive the object it came from.
    CHECK_EQ(ctx.eval("function make(i) { var o = { a: { v: i }, b: 'x' + i, c: [i] }; return { ...o, d: i }; }"
                      "var keep = [], s = 0;"
                      "for (var i = 0; i < 50000; i++) { var q = make(i); if (i % 1000 === 0) keep.push(q); s += q.a.v + q.c[0] + q.d; }"
                      "var bad = 0;"
                      "for (var j = 0; j < keep.length; j++) { var k = keep[j], n = j * 1000;"
                      "  if (k.a.v !== n || k.b !== 'x' + n || k.c[0] !== n || k.d !== n) bad++; }"
                      "s + ':' + keep.length + ':' + bad",
                      "spread.js")
                 .toString(),
             std::string("3749925000:50:0"));
    CHECK_EQ(ctx.eval("var g = { get z() { return 9; } }, h = Object.defineProperty({ p: 1 }, 'q', { value: 2 });"
                      "var o = { x: 1 }; o[5] = 'e';"
                      "JSON.stringify([{ ...g }, { ...h }, { ...o, y: 2 }, { ...'hi', ...[7, 8], ...null }])",
                      "spreadKinds.js")
                 .toString(),
             std::string("[{\"z\":9},{\"p\":1},{\"5\":\"e\",\"x\":1,\"y\":2},{\"0\":7,\"1\":8}]"));
}
#endif
