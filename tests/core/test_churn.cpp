// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Programs that make something new every round -- names, classes, code, regular expressions, symbols, sizes -- and drop
// it again. A process that runs for months does this all the time; what it holds must stay where it was once the program
// has warmed up: the heap, the pools, the compiled code, the shape ids it has spent, the general allocator.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "script/script.hpp"
#include "sys/proc.hpp"
#include "tests/test_util.hpp"

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define SCRIPT_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SCRIPT_TEST_SANITIZED 1
#endif
#endif

using script::Context;
using script::Language;
using script::Value;

std::uint64_t mallocInUse()
{
#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 33)
    const struct mallinfo2 mi = mallinfo2();
    return mi.uordblks + mi.hblkhd;
#else
    return 0;
#endif
#else
    return 0;
#endif
}

struct Snapshot
{
    Context::Stats s;
    std::uint64_t malloc;
};

Snapshot snap(Context& ctx)
{
    return Snapshot{ctx.stats(), mallocInUse()};
}

Context::Options vmOptions(bool runtimeCode = false)
{
    Context::Options o;
    o.language = Language::JavaScript;
    o.runtimeCode = runtimeCode;
    return o;
}

/// Whether `after` is within `slack` of `before`: by a fraction of it, or by `floor` bytes (or things), whichever is more.
bool flat(std::uint64_t before, std::uint64_t after, double slack, std::uint64_t floor)
{
    if (after <= before)
        return true;
    const std::uint64_t grew = after - before;
    return grew <= floor || double(grew) <= slack * double(before);
}

/// Runs `round(r)` of `body` for `rounds` rounds, collecting every fifth; compares what is held after `from` with the end.
void churn(const char* name, const std::string& body, int rounds = 120, int from = 40, bool runtimeCode = false, bool helpers = true)
{
    Context::Options options = vmOptions(runtimeCode);
    if (!helpers)
        options.helperThreads = 0;
    Context ctx(options);
    Value fn = ctx.eval("(function (r) {" + body + "})", "<churn>", Language::JavaScript);
    Snapshot a{};
    for (int r = 0; r < rounds; ++r) {
        (void)fn.call({Value(double(r))});
        ctx.runJobs();
        if (r % 5 == 4 || r == from)
            ctx.collectGarbage();
        if (r == from)
            a = snap(ctx);
    }
    ctx.collectGarbage();
    const Snapshot b = snap(ctx);
    auto check = [&](const char* what, std::uint64_t x, std::uint64_t y, double slack, std::uint64_t floor) {
        if (!flat(x, y, slack, floor)) {
            char msg[256];
            std::snprintf(msg, sizeof msg, "%s: %s grew from %llu to %llu", name, what, (unsigned long long)x,
                          (unsigned long long)y);
            ::tst::fail(__FILE__, __LINE__, msg);
        }
    };
    check("heap bytes", a.s.heapBytes, b.s.heapBytes, 0.02, 64 << 10);
    check("reserved bytes", a.s.reservedBytes, b.s.reservedBytes, 0.02, 256 << 10);
    check("live objects", a.s.liveObjects, b.s.liveObjects, 0.02, 64);
    check("shapes alive", a.s.shapesAlive, b.s.shapesAlive, 0.02, 64);
    check("shape ids retired", a.s.shapeIdsRetired, b.s.shapeIdsRetired, 0.0, 16);
    check("retired code bytes", a.s.codeRetiredBytes, b.s.codeRetiredBytes, 0.0, 16 << 10);
    check("native code bytes", a.s.nativeCodeBytes, b.s.nativeCodeBytes, 0.05, 64 << 10);
    check("code hole bytes", a.s.codeHoleBytes, b.s.codeHoleBytes, 0.05, 64 << 10);
    check("collector tables", a.s.tableBytes, b.s.tableBytes, 0.02, 16 << 10);
    check("general allocator", a.malloc, b.malloc, 0.02, 128 << 10);
}

/// A mode that fails today names the task that fixes it and runs only with SCRIPT_CHURN_ALL=1 until then.
[[maybe_unused]] bool disabledUntil(const char* task)
{
    if (std::getenv("SCRIPT_CHURN_ALL"))
        return false;
    std::printf("  (disabled until %s)\n", task);
    return true;
}

}  // namespace

#if SCRIPT_LANG_JAVASCRIPT && SCRIPT_VM

TEST(churnUniqueKeys)
{
    churn("keys", "for (var i = 0; i < 20000; i++) { var o = {}; o['k' + r + '_' + i] = i; } return 0;");
}

TEST(churnDictionary)
{
    churn("dict", "var d = {}; for (var i = 0; i < 20000; i++) { d['k' + r + '_' + i] = i; if (i >= 64) delete d['k' + r + '_' + (i - 64)]; }"
                  " return Object.keys(d).length;",
          240, 140);  // (each round gives the empty object's shape one more child, up to `kMaxRuntimeTransitions`)
}

TEST(churnDelete)
{
    // Every object becomes a dictionary: each used to spend a shape id for good.
    churn("delete", "for (var i = 0; i < 50000; i++) { var o = { a: 1, b: 2 }; delete o.a; } return 0;");
}

TEST(churnClasses)
{
    churn("protos", "var s = 0; for (var i = 0; i < 2000; i++) { var C = class { constructor() { this.a = 1; this.b = 2; }"
                    " m() { return this.a; } }; s += new C().m(); } return s;");
}

TEST(churnCode)
{
    churn("code", "var s = 0; for (var i = 0; i < 40; i++) { var f = new Function('a', 'var s=0; for (var i=0;i<3000;i++) s+=a+' +"
                  " (r * 1000 + i) + '; return s;'); s += f(1); } return s;",
          110, 60, true);  // (freed code is not used again before there is 1 MiB of it: code_region.cpp)
}

TEST(churnCodeHoles)
{
    // Every eighth function stays alive, so the freed ones leave holes between live code that first fit must reuse.
    churn("codeholes", "var keep = globalThis.K || (globalThis.K = []); var s = 0; for (var i = 0; i < 40; i++) {"
                       " var f = new Function('a', 'var s=0; for (var i=0;i<3000;i++) s+=a+' + (r * 1000 + i) + '; return s;');"
                       " s += f(1); if ((i & 7) === 0) keep[(r * 5 + (i >> 3)) % 200] = f; } return s;",
          110, 60, true);  // (the kept set is full from round 40)
}

TEST(churnRegExp)
{
    churn("regexp", "var s = 0; for (var i = 0; i < 2000; i++) { var re = new RegExp('a' + (r * 100000 + i) + 'b?');"
                    " s += re.test('xa' + i + 'b') ? 1 : 0; } return s;");
}

/// Twenty runs each of 40 patterns no round before had.
const char* const kNewLiterals = "var s = 0; for (var i = 0; i < 40; i++) s += new Function('var s = 0; for (var k = 0; k < 20; k++) s += /q' +"
                                 " (r * 1000 + i) + 'z?/.test(\"q' + (r * 1000 + i) + '\") ? 1 : 0; return s;')(); return s;";

TEST(churnRegExpLiteral)
{
    // The texts of literals made anew: each RegExp of one holds a count of it.
    // (The caches of programs are full by round 200. No helpers: how far they are with the matchers is not the same twice.)
    churn("regexpliteral", kNewLiterals, 300, 200, true, false);
}

TEST(matchersMadeByHelpersAreFreed)
{
    // A pattern takes some 600 bytes of code: 18 MB, were they kept.
    Context ctx(vmOptions(true));
    Value fn = ctx.eval(std::string("(function (r) {") + kNewLiterals + "})", "<churn>", Language::JavaScript);
    for (int r = 0; r < 800; ++r) {
        (void)fn.call({Value(double(r))});
        if (r % 5 == 4)
            ctx.collectGarbage();
    }
    const Context::Stats s = ctx.stats();
    CHECK(s.nativeCodeBytes + s.codeHoleBytes < (6u << 20));
}

TEST(churnPendingPromises)
{
    // Promises that nothing settles, with more reactions than their cells have room for.
    churn("pending", "for (var i = 0; i < 2000; i++) { var p = new Promise(function () {}); p.then(1); p.then(2); p.then(3); } return 0;");
}

TEST(churnJson)
{
    churn("json", "var s = 0; for (var i = 0; i < 3000; i++) { var j = JSON.parse('{\"u' + r + '_' + i + '\":1,\"b\":[1,2,3]}');"
                  " s += j.b.length; } return s;");
}

TEST(churnSymbols)
{
    // (`r + 5000`: the names of small numbers are atoms, and the table of their joins, 1,024 at most, would fill during the test.)
    churn("symbols", "var s = 0; for (var i = 0; i < 5000; i++) { var o = {}; var y = Symbol('s' + i); o[y] = 1; s += o[y];"
                     " s += Symbol.for('g' + (r + 5000) + '_' + i) === Symbol.for('g' + (r + 5000) + '_' + i) ? 1 : 0; } return s;");
}

TEST(churnSymbolsWithLongNames)
{
    churn("symbols with long names", "var s = 0; for (var i = 0; i < 5000; i++) { var y = Symbol('a name that is longer than what the cell holds ' + i);"
                                     " s += y.description.length; } return s;");
}

TEST(churnSizes)
{
    // A live set whose sizes drift from round to round: what the pools hold must not climb.
    churn("sizes", "var live = globalThis.L || (globalThis.L = []); for (var i = 0; i < 4000; i++) {"
                   " var n = 16 + ((i * 2654435761 + r * 40503) >>> 0) % (1 + (r % 8) * 3000);"
                   " live[i % 1024] = new Uint8Array(n); if ((i & 3) === 0) live[(i * 7) % 1024] = 'x'.repeat(n); } return 0;",
          120, 47);  // (the same phase of the eight-round drift at both ends)
}

TEST(churnAsync)
{
    churn("async", "var p = Promise.resolve(0); for (var i = 0; i < 5000; i++) p = p.then(function (v) { return v + 1; });"
                   " function* g(k) { for (var i = 0; i < k; i++) yield i; } var s = 0; for (var x of g(5000)) s += x; return s;");
}

TEST(churnPrototypeUsers)
{
    // `for...of` over an object whose `Symbol.iterator` is a generator method made anew: each generator has a prototype
    // of its own, whose chain (to the long-lived generator prototypes and `Object.prototype`) is learned from. The lists
    // of those long-lived objects used to keep a cell of every such prototype, gone or not.
    churn("protousers", "var s = 0; for (var i = 0; i < 3000; i++) { var o = { *[Symbol.iterator]() { yield i; } };"
                        " for (var x of o) s += x; } return s;");
}

TEST(burstMapGivesBack)
{
    // Grown once to a million entries, then holding ten: the table goes back to its size.
    churn("mapburst", "var m = globalThis.M || (globalThis.M = new Map()); var n = r === 3 ? 1000000 : 10;"
                      " for (var i = 0; i < n; i++) m.set('x' + i, i); for (var i = 10; i < n; i++) m.delete('x' + i); return m.size;",
          60, 20);
    Context ctx(vmOptions());
    // (The pool is the process's: from what the tests before left of it.)
    const std::uint64_t heldBefore = ctx.stats().payloadMappedBytes - ctx.stats().payloadRetainedBytes;
    Value fn = ctx.eval("(function (n) { var m = globalThis.M || (globalThis.M = new Map()); for (var i = 0; i < n; i++) m.set(i, i);"
                        " for (var i = 10; i < n; i++) m.delete(i); return m.size; })", "<burst>", Language::JavaScript);
    (void)fn.call({Value(1000000.0)});
    for (int i = 0; i < 4; ++i) {
        (void)fn.call({Value(10.0)});
        ctx.collectGarbage();
    }
    CHECK(ctx.stats().heapBytes < (2u << 20));
    // The table's own storage (out of line, in the payload pool) too.
    const Context::Stats st = ctx.stats();
    CHECK(st.payloadMappedBytes - st.payloadRetainedBytes < heldBefore + (4u << 20));
}

TEST(burstJobsGiveBack)
{
    // Two million jobs queued at once, then a few: the queue, the zero-count table and the rest go back (L7).
    Context ctx(vmOptions());
    Value fn = ctx.eval("(function (n) { var s = 0; for (var i = 0; i < n; i++) Promise.resolve(i).then(function (v) { s += v; });"
                        " return n; })",
                        "<burst>", Language::JavaScript);
    for (int i = 0; i < 3; ++i) {
        (void)fn.call({Value(1000.0)});
        ctx.runJobs();
        ctx.collectGarbage();
    }
    const Context::Stats before = ctx.stats();
    (void)fn.call({Value(2000000.0)});
    ctx.runJobs();
    const Context::Stats peak = ctx.stats();
    for (int i = 0; i < 2; ++i) {
        (void)fn.call({Value(1000.0)});
        ctx.runJobs();
        ctx.collectGarbage();
    }
    const Context::Stats after = ctx.stats();
    std::printf("  reserved %llu -> peak %llu -> %llu; tables %llu -> %llu -> %llu\n", (unsigned long long)before.reservedBytes,
                (unsigned long long)peak.reservedBytes, (unsigned long long)after.reservedBytes,
                (unsigned long long)before.tableBytes, (unsigned long long)peak.tableBytes, (unsigned long long)after.tableBytes);
    CHECK(after.reservedBytes <= before.reservedBytes + (1u << 20));
    CHECK(after.tableBytes <= before.tableBytes + (64u << 10));
}

TEST(aStringBuiltByAppendKeepsLittleSlack)
{
    // 10 MiB units built by +=, then kept: the buffer grows by half above 64 KiB, so it holds at most half again (L12).
    Context ctx(vmOptions());
    const std::uint64_t before = ctx.stats().heapBytes;
    ctx.eval("globalThis.kept = (function () { var s = ''; for (var i = 0; i < 1000000; i++) s += 'abcdefghij'; return s; })();",
             "<append>", Language::JavaScript);
    ctx.collectGarbage();
    const std::uint64_t held = ctx.stats().heapBytes - before, text = 10000000ull * 2;
    std::printf("  held %llu for %llu bytes of text\n", (unsigned long long)held, (unsigned long long)text);
    CHECK(held <= text + text / 2 + (1u << 20));
    CHECK_EQ(ctx.eval("kept.length").toDouble(), 10000000.0);

    // The same on a global (no register to append in): it used to be a rope of a cell per piece, 64 bytes for 20.
    const std::uint64_t before2 = ctx.stats().heapBytes;
    ctx.eval("var g = ''; for (var i = 0; i < 1000000; i++) g += 'abcdefghij'; globalThis.kept2 = g; g = null;", "<append2>",
             Language::JavaScript);
    ctx.collectGarbage();
    const std::uint64_t held2 = ctx.stats().heapBytes - before2;
    std::printf("  held %llu on a global\n", (unsigned long long)held2);
    CHECK(held2 <= text + text / 2 + (1u << 20));
    CHECK(ctx.stats().liveStrings < 10000);
    CHECK_EQ(ctx.eval("kept2 === kept").toBool(), true);
}

TEST(aLargeArrayGrowsWithoutATrail)
{
    // 13 million elements by push: the store's block is remapped as it grows (L15), not copied into a new one each
    // time, so no trail of freed blocks of every size is left idle in the pool.
    // The pool is the process's: what earlier tests left idle is counted from, not in.
    Context ctx(vmOptions());
    (void)ctx.eval("0", "<start>", Language::JavaScript);  // (the pools reserve addresses at the start of the first context)
    ctx.collectGarbage();
    const std::uint64_t idleBefore = ctx.stats().payloadRetainedBytes;
    ctx.eval("globalThis.big = []; for (var i = 0; i < 13000000; i++) big.push(i);", "<push>", Language::JavaScript);
    ctx.collectGarbage();
    const Context::Stats st = ctx.stats();
    const std::uint64_t idleAdded = st.payloadRetainedBytes > idleBefore ? st.payloadRetainedBytes - idleBefore : 0;
    std::printf("  mapped %llu, idle added %llu\n", (unsigned long long)st.payloadMappedBytes, (unsigned long long)idleAdded);
    CHECK(idleAdded < (24u << 20));
    CHECK_EQ(ctx.eval("big.length + big[12999999]").toDouble(), 13000000.0 + 12999999.0);
}

TEST(aLargeBufferWaitsForTheGarbageBeforeIt)
{
    // One buffer of 9 to 13 MB after the other, each of another size: before one is made the collector looks for those that
    // nothing holds, and their blocks go back, for no other size fits in them.
    Context ctx(vmOptions());
    (void)ctx.eval("0", "<start>", Language::JavaScript);  // (the pools reserve addresses at the start of the first context)
    ctx.collectGarbage();
    const std::uint64_t before = ctx.stats().payloadMappedBytes;
    std::uint64_t high = 0;
    ctx.global().set("probe", ctx.function("probe", [&](script::CallInfo&) {
        high = std::max(high, ctx.stats().payloadMappedBytes);
        return Value::undefined();
    }));
    CHECK_EQ(ctx.eval("var s = 0; for (let i = 0; i < 40; i++) { const a = new Uint8Array((9 + i * 7 % 5) << 20); a[i] = 1; s += a[i]; probe(); } s",
                      "<buffers>", Language::JavaScript).toInt(), 40);
    std::printf("  mapped: before %llu, at most %llu\n", (unsigned long long)before, (unsigned long long)high);
    CHECK(high < before + (56u << 20));  // (the budget, the one in hand, and 16 MB of idle blocks)
}

TEST(garbageGoesBeforeALargeBufferThatCostsMoreThanTheWalk)
{
    // What lives is large, so the heap may grow by a part of it: one dropped buffer of 32 MB fits in that, and stayed.
    Context ctx(vmOptions());
    (void)ctx.eval("0", "<start>", Language::JavaScript);  // (the pools reserve addresses at the start of the first context)
    ctx.collectGarbage();
    const std::uint64_t before = ctx.stats().payloadMappedBytes;
    std::uint64_t high = 0;
    ctx.global().set("probe", ctx.function("probe", [&](script::CallInfo&) {
        high = std::max(high, ctx.stats().payloadMappedBytes);
        return Value::undefined();
    }));
    CHECK_EQ(ctx.eval("var keep = new Uint8Array(160 << 20), s = 0; for (let i = 0; i < 8; i++) { const a = new Uint8Array(32 << 20); a[i] = 1; s += a[i]; probe(); } s",
                      "<buffers>", Language::JavaScript).toInt(), 8);
    std::printf("  mapped: before %llu, at most %llu\n", (unsigned long long)before, (unsigned long long)high);
    CHECK(high < before + (260u << 20));  // (the one in hand and the one before)
}

TEST(burstArrayGivesBack)
{
    Context ctx(vmOptions());
    const std::uint64_t heldBefore = ctx.stats().payloadMappedBytes - ctx.stats().payloadRetainedBytes;
    Value fn = ctx.eval("(function (n, how) { var a = globalThis.A || (globalThis.A = []); for (var i = 0; i < n; i++) a.push(i);"
                        " if (how) a.length = 10; else while (a.length > 10) a.pop(); return a.length; })",
                        "<burst>", Language::JavaScript);
    for (int how = 0; how < 2; ++how) {
        (void)fn.call({Value(1000000.0), Value(double(how))});
        for (int i = 0; i < 4; ++i) {
            (void)fn.call({Value(0.0), Value(double(how))});
            ctx.collectGarbage();
        }
        CHECK(ctx.stats().heapBytes < (2u << 20));
        const Context::Stats st = ctx.stats();
        CHECK(st.payloadMappedBytes - st.payloadRetainedBytes < heldBefore + (4u << 20));  // (the elements, out of line)
    }
}

TEST(anArrayFilledAndClearedKeepsItsBuffer)
{
    // A queue filled and cleared round after round keeps the buffer of the last round (no free and no growth by doubling
    // each time); the first clear after a short round gives it back.
    Context ctx(vmOptions());
    Value fn = ctx.eval("(function (n, how) { var a = globalThis.Q || (globalThis.Q = []); for (var i = 0; i < n; i++) a.push(i);"
                        " if (how) a.length = 0; else a.splice(1, a.length - 1); return a.length; })",
                        "<queue>", Language::JavaScript);
    auto inUse = [&] {
        ctx.collectGarbage();
        return ctx.stats().heapBytes;
    };
    for (int how = 0; how < 2; ++how) {
        (void)fn.call({Value(500000.0), Value(double(how))});
        const std::uint64_t held = inUse();
        CHECK(held >= (4u << 20));  // (500000 slots of eight bytes, kept)
        for (int i = 0; i < 4; ++i) {
            (void)fn.call({Value(400000.0), Value(double(how))});
            CHECK_EQ(inUse(), held);
        }
        (void)fn.call({Value(10.0), Value(double(how))});
        CHECK(inUse() < (1u << 20));
    }
}

#endif

#if SCRIPT_LANG_JAVASCRIPT && SCRIPT_VM
TEST(aShortSliceKeepsNoHugeString)
{
    // The text's 2 MiB are out-of-line storage (the payload pool): what that pool has in use must come back down.
    Context ctx(vmOptions());
    auto inUse = [&] {
        const Context::Stats st = ctx.stats();
        return st.payloadMappedBytes - st.payloadRetainedBytes;
    };
    ctx.collectGarbage();
    const std::uint64_t before = inUse();
    (void)ctx.eval("var big = 'x'.repeat(1 << 20) + 'y'; big = big.slice(0); var t = big; while (t.length > 100) t = t.slice(t.length >> 1);"
                   " globalThis.T = t; big = null;", "<slice>", Language::JavaScript);
    ctx.collectGarbage();
    const std::uint64_t after = inUse();
    if (after > before + (1u << 20))  // (the text is 2 MiB)
        ::tst::fail(__FILE__, __LINE__, "payload in use " + std::to_string(before) + " -> " + std::to_string(after));
}
#endif

TEST(readingIndexesNoObjectHasMakesNoNames)
{
    // `o[i]` of an index no object has by name used to make the name `"<i>"` (interned, swept again later) at every read:
    // a loop over an array-like or a map by ids spent its time in the string table.
    Context ctx(vmOptions());
    ctx.eval("globalThis.o = {length: 300000}; globalThis.n = 0;", "<setup>", Language::JavaScript);
    const std::uint64_t before = ctx.stats().strings;
    CHECK_EQ(ctx.eval("for (var i = 0; i < 300000; i++) if (o[i] === undefined) n++; n", "<reads>", Language::JavaScript).toInt(),
             300000);
    CHECK_EQ(ctx.eval("Array.from(o).length", "<from>", Language::JavaScript).toInt(), 300000);
    CHECK(ctx.stats().strings < before + 1000);
    // A name made since is found.
    CHECK_EQ(ctx.eval("o[250000] = 'x'; Object.prototype[260000] = 'y'; o[250000] + o[260000] + o[270000]", "<named>",
                      Language::JavaScript).toString(), std::string("xyundefined"));
}

TEST(retiredCodeGoesWhileScriptRuns)
{
    // A program that never returns to the host with no frame (a server's loop): optimized code its functions leave after
    // a value of another kind comes is freed at a collection, not kept until the program ends (L3).
    Context ctx(vmOptions());
    std::uint64_t most = 0, last = 0;
    ctx.global().set("probe", ctx.function("probe", [&](script::CallInfo&) {
        ctx.collectGarbage();
        last = ctx.stats().codeRetiredBytes;
        most = std::max(most, last);
        return script::Value::undefined();
    }));
    // Twenty functions of their own source each (no eval in a test context).
    std::string source = "var fns = [];";
    for (int f = 0; f < 20; ++f)
        source += "fns.push(function (a, b) { var s = a; for (var i = 0; i < 40; i++) s = s + b * i + " + std::to_string(f) +
                  "; return s; });";
    source +=
        "var vals = [1, 1.5, 'x', 2, 2.5], sink = 0;"
        "for (var round = 0; round < 15; round++) {"
        "  var v = vals[round % vals.length];"
        "  for (var f = 0; f < fns.length; f++) for (var k = 0; k < 3000; k++) { var r = fns[f](v, k & 3); sink += typeof r === 'number' ? 1 : r.length; }"
        "  probe();"
        "}"
        "sink";
    CHECK(ctx.eval(source, "<server>", Language::JavaScript).toDouble() > 0);
    std::printf("  retired code at a collection: most %llu, last %llu\n", (unsigned long long)most, (unsigned long long)last);
    CHECK_EQ(most, std::uint64_t(0));
}

TEST(aDeepRecursionGivesItsStackPagesBack)
{
    // Registers of a deep recursion (a host that allows deep calls, big frames) stay committed in the value stack. Once the
    // host has the stack again and a collection has run, the pages past 256 KiB go back (L16b); the stack works as before.
    Context::Options options = vmOptions();
    options.stackLimit = 20000;
    Context ctx(options);
    // The gauge read at the bottom of the recursion: back at the host, with a collection run while it was deep, the trim
    // may have run already.
    std::size_t high = 0;
    ctx.global().set("probe", ctx.function("probe", [&](script::CallInfo&) {
        high = std::max<std::size_t>(high, ctx.stats().valueStackBytes);
        return script::Value::undefined();
    }));
    std::string body = "function deep(n) { var s = 0;";
    for (int i = 0; i < 260; ++i)
        body += " var v" + std::to_string(i) + " = n + " + std::to_string(i) + ";";
    // Registers that hold counted values too: the trim lets go of them once.
    body += " var keepA = [n, {n: n}], keepB = 'r' + n, keepC = {list: keepA};";
    body += " if (n > 0) s = deep(n - 1); else probe();";
    body += " s += keepC.list[1].n === n ? 0 : 1000000; s += keepB.length > 0 ? 0 : 1000000;";
    for (int i = 0; i < 260; ++i)
        body += " s += v" + std::to_string(i) + " & 1;";
    body += " return s; }";
    ctx.eval(body, "<setup>", Language::JavaScript);
    // (The stack's own gauge: the resident size moves with the heap and the machine stack too, by memory mode and tier.)
    const std::size_t before = ctx.stats().valueStackBytes;
    const double first = ctx.eval("deep(2500)", "<deep>", Language::JavaScript).toDouble();
    CHECK(first == first);
    // (A shorter recursion for the check after the trim: compiled by then, a frame of the older optimizing tier takes more
    // of the machine stack than the interpreter's first run did.)
    const double shorter = ctx.eval("deep(300)", "<short>", Language::JavaScript).toDouble();
    ctx.collectGarbage();
    CHECK_EQ(ctx.eval("1 + 1", "<back>", Language::JavaScript).toInt(), 2);  // back at the host: the trim runs
    const std::size_t after = ctx.stats().valueStackBytes;
    std::printf("  value stack: before %zu, during %zu, after %zu (resident %zu)\n", before, high, after, sys::residentBytes());
    CHECK(high > before + (4u << 20));
    CHECK(after <= (512u << 10));
    CHECK_EQ(ctx.eval("deep(300)", "<again>", Language::JavaScript).toDouble(), shorter);
}

#if SCRIPT_LANG_PYTHON
TEST(aBurstGivesItsBlocksBackToAProgramThatMakesLittle)
{
    // The budget armed at a burst's peak is not reached again by a program that makes little after it: the collector looks at
    // the time as well, once a second, and what the burst took goes back.
    Context::Options options;
    options.language = Language::Python;
    Context ctx(options);
    Value round = ctx.eval("def round_(size):\n"
                           "    items = []\n"
                           "    for i in range(size):\n"
                           "        items.append({'value': i, 'name': 'node number ' + str(i)})\n"
                           "    return len(items)\n"
                           "round_\n",
                           "<burst>", Language::Python);
    for (int i = 0; i < 50; ++i)
        CHECK_EQ(round.call({Value(300.0)}).toInt(), 300);
    const std::uint64_t before = ctx.stats().reservedBytes;
    CHECK_EQ(round.call({Value(400000.0)}).toInt(), 400000);
    const std::uint64_t peak = ctx.stats().reservedBytes;
    for (int i = 0; i < 50; ++i)
        CHECK_EQ(round.call({Value(300.0)}).toInt(), 300);
    // Not at once: a program ending just after its burst would pay for it for nothing.
    const std::uint64_t soon = ctx.stats().reservedBytes;
    // (Later when the last collection took long, which it does with the checks of a sanitizer.)
#if defined(SCRIPT_TEST_SANITIZED)
    std::this_thread::sleep_for(std::chrono::milliseconds(4000));
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
#endif
    for (int i = 0; i < 50; ++i)
        CHECK_EQ(round.call({Value(300.0)}).toInt(), 300);
    const std::uint64_t after = ctx.stats().reservedBytes;
    CHECK(soon > before + (16u << 20));
    std::printf("  reserved: before %llu, after the burst %llu, then %llu\n", (unsigned long long)before,
                (unsigned long long)peak, (unsigned long long)after);
    CHECK(peak > before + (16u << 20));
    CHECK(after < before + (4u << 20));
}

#if !defined(SCRIPT_TEST_SANITIZED)
/// A variable that optimized code keeps in a register of the machine leaves what older code wrote to its place in the frame, and the
/// C++ functions that allocate have holes in theirs. Each call has its frames at these addresses again: one old node there would keep all
/// that the list gained since. (Not with a sanitizer: the interpreter's frame is some KB there, and keeps the first nodes.)
TEST(churnStaleRegister)
{
    Context::Options options = vmOptions();
    options.memoryLimit = 96u << 20;  // (the list in all: some 200 MB)
    Context ctx(options);
    Value done = ctx.eval(R"(var tail = { next: null, p: null };
        function add(i) { tail.next = { next: null, p: [i, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11] }; tail = tail.next; return i; }
        function step(n) { if (n === -1) return new.target; var s = 0; for (var i = 0; i < n; i++) { add(i); var last = tail; if (last.p[0] === -1) s++; } return s; }
        function many(n) { var t = 0; for (var k = 0; k < n; k++) t += step(80); return t; }
        for (var r = 0; r < 150; r++) many(100);
        'done')", "<churn>", Language::JavaScript);
    CHECK_EQ(done.toString(), std::string("done"));
}
#endif
#endif
