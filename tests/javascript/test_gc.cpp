// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Reference counting reclaims immediately; the cycle collector picks up the
// rest. These tests watch the heap counters rather than the wall clock.

#include <cstdlib>
#include <string>

#include "lang.hpp"
#include "tests/test_util.hpp"

TEST(acyclicGarbageGoesAwayWithoutCollecting)
{
    js::Context ctx;
    ctx.eval("0");  // the first evaluation creates the engine's intrinsics
    const auto before = ctx.stats();
    ctx.eval("for (let i = 0; i < 2000; i++) { const o = { a: i, b: [i, i] }; o.a; }");
    const auto after = ctx.stats();
    CHECK(after.liveObjects < before.liveObjects + 200);
    CHECK(after.gcRuns == before.gcRuns);
}

TEST(whatThingsWeighStaysWhatItIs)
{
    // The memory an embedder pays per object and per element is a promise, so this fails when it grows: a change here is
    // to be argued for, not noticed in a benchmark afterwards.
    js::Context ctx;
    ctx.eval("0");
    const auto weigh = [&](const char* setup) {
        const auto before = ctx.stats().heapBytes;
        ctx.eval(setup);
        return (ctx.stats().heapBytes - before) / 100000;
    };
    // A small object: 80 bytes of header and 16 a property, in the one cell; and the array holding them, about 21 each.
    CHECK(weigh("globalThis.o = []; function P(a, b) { this.a = a; this.b = b; }"
                "for (let i = 0; i < 100000; i++) o.push(new P(i, i));") <= 112 + 24);
    ctx.eval("o = null");
    // A number in an array: 8 bytes, or at most twice that for the room to grow.
    CHECK(weigh("globalThis.n = []; for (let i = 0; i < 100000; i++) n.push(i);") <= 24);
    ctx.eval("n = null");
    CHECK(weigh("globalThis.h = new Array(100000);") <= 8);
    ctx.eval("h = null");
    // A small array: one cell, with its elements in it.
    CHECK(weigh("globalThis.s = []; for (let i = 0; i < 100000; i++) s.push([i, i]);") <= 96 + 32 + 24);
}

TEST(aBuiltStringThatIsStoredKeepsLittleRoom)
{
    // `+=` grows a string in a buffer with room (1.5x its length past 32K units); once it is stored, what it does not use
    // goes back: at most a quarter of its text to spare. (In frames with counts, `Memory::Counted`, a string one
    // register holds is appended to in place after any read, so its room stays.)
    if (const char* d = std::getenv("SCRIPT_VM_DEFERRED"); d && std::atoi(d) == 0)
        return;
    js::Context ctx;
    ctx.eval("0");
    ctx.eval("globalThis.kept = []; function build(n) { let s = ''; for (let i = 0; i < n; i++) s += 'abcdefg'; kept.push(s); }");
    for (const int pieces : {32113, 108523, 244408}) {
        const auto before = ctx.stats().heapBytes;
        ctx.eval(("build(" + std::to_string(pieces) + ")").c_str());
        const double text = 2.0 * 7 * pieces;
        CHECK(double(ctx.stats().heapBytes - before) <= 1.25 * text + 4096);
    }
    ctx.eval("kept = null");
}

TEST(cyclesAreReclaimedByTheCollector)
{
    js::Context ctx;
    // Held by an array until the cycles are old: a cycle that dies young goes without the collector.
    ctx.eval("function makeCycle() { const a = {}; const b = { a }; a.b = b; return a; }"
             "(function () { const keep = []; for (let i = 0; i < 500; i++) keep.push(makeCycle()); })();");
    const auto leaked = ctx.stats();
    ctx.collectGarbage();
    const auto collected = ctx.stats();
    CHECK(collected.liveObjects < leaked.liveObjects);
    CHECK(collected.gcFreed >= 500);
}

TEST(deepFramesKeepWhatTheyHoldAcrossScans)
{
    // Scans count only the registers that changed since the last one; what a deep frame holds keeps its count in between,
    // a register it overwrites after a return lets go of the old cell, and all of it goes once no frame is left.
    js::Context ctx;
    ctx.eval("0");
    const auto base = ctx.stats().liveObjects;
    CHECK_EQ(ctx.eval("function churn(n) { let g = null; for (let i = 0; i < n; i++) g = { i, next: g ? g.i : 0 }; return g.i; }"
                      "function deep(d) { let mine = { d, tag: 'd' + d }; if (d === 0) return churn(20000);"
                      " let r = deep(d - 1); churn(50); const before = mine.d; mine = { d: d * 2 }; r += churn(50);"
                      " return r + before + mine.d; }"
                      "let total = 0; for (let k = 0; k < 5; k++) total += deep(300); total").toDouble(),
             5.0 * (19999.0 + 300.0 * 49.0 + 3.0 * (300.0 * 301.0 / 2.0)));
    CHECK(ctx.stats().liveObjects < base + 200);
}

TEST(closureCyclesAreReclaimed)
{
    js::Context ctx;
    ctx.eval("function build() { const state = {}; state.fn = () => state; return null; }"
             "for (let i = 0; i < 300; i++) build();");
    const auto leaked = ctx.stats();
    ctx.collectGarbage();
    CHECK(ctx.stats().liveObjects < leaked.liveObjects);
}

TEST(valuesHeldFromCppSurviveCollection)
{
    js::Context ctx;
    js::Value kept = ctx.eval("({ marker: 'alive', nested: { deep: [1, 2, 3] } })");
    ctx.collectGarbage();
    ctx.collectGarbage();
    CHECK_EQ(kept.get("marker").toString(), std::string("alive"));
    CHECK_EQ(kept.get("nested").get("deep").get(2u).toDouble(), 3.0);
}

TEST(theHeapShrinksBackToAQuietBaseline)
{
    js::Context ctx;
    ctx.eval("globalThis.big = [];"
             "for (let i = 0; i < 5000; i++) big.push({ i, s: 'x' + i });");
    const auto loaded = ctx.stats();
    ctx.eval("big = null");
    ctx.collectGarbage();
    CHECK(ctx.stats().liveObjects < loaded.liveObjects / 2);
}

TEST(memoryLimitsAreEnforced)
{
    js::Context::Options options;
    options.memoryLimit = 4u << 20;
    options.gcThreshold = 1u << 12;
    js::Context ctx(options);
    bool stopped = false;
    try {
        ctx.eval("const a = []; for (let i = 0; i < 5000000; i++) a.push({ i });");
    } catch (const js::Error&) {
        stopped = true;
    }
    CHECK(stopped);
}

TEST(growingOneContainerStillHitsTheLimit)
{
    // Pushing numbers allocates no cells at all, so only the interpreter's
    // periodic check can notice this one.
    js::Context::Options options;
    options.memoryLimit = 4u << 20;
    js::Context ctx(options);
    bool stopped = false;
    try {
        ctx.eval("const a = []; for (let i = 0; i < 50000000; i++) a.push(i);");
    } catch (const js::Error&) {
        stopped = true;
    }
    CHECK(stopped);
    CHECK(ctx.stats().heapBytes < (16u << 20));
}

TEST(nativeInstancesAreFinalized)
{
    struct Tracked
    {
        int* counter;
        ~Tracked() { ++*counter; }
    };
    int destroyed = 0;
    {
        js::Context ctx;
        js::Class<Tracked>(ctx, "Tracked").install();
        ctx.global().set("make", ctx.function("make", [&destroyed](js::CallInfo& ci) {
                             return ci.context().native(
                                 js::typeKey<Tracked>(), new Tracked{&destroyed},
                                 [](void* p) { delete static_cast<Tracked*>(p); });
                         }));
        ctx.eval("for (let i = 0; i < 10; i++) make();");
    }
    CHECK_EQ(destroyed, 10);
}

TEST(aBoundedFreeLeavesTheRestForLater)
{
    // `freeBudget`: letting go of a long list frees a part of it at a time; the rest goes as the program allocates, and
    // all of it when the host collects.
    js::Context::Options options;
    options.memory = js::Context::Options::Memory::Counted;
    options.freeBudget = 1000;
    js::Context ctx(options);
    ctx.eval("0");
    const auto base = ctx.stats().liveObjects;
    ctx.eval("globalThis.l = null; for (let i = 0; i < 200000; i++) l = { next: l };");
    CHECK(ctx.stats().liveObjects >= base + 200000);
    ctx.eval("l = null");
    CHECK(ctx.stats().liveObjects >= base + 150000);  // most of it waits
    ctx.eval("for (let i = 0; i < 50; i++) ({ i });");  // each allocation frees a part
    const auto after = ctx.stats().liveObjects;
    CHECK(after < base + 200000);
    ctx.collectGarbage();
    CHECK(ctx.stats().liveObjects < base + 100);
    // Still correct afterwards: what is made and dropped again goes the same way.
    CHECK_EQ(ctx.eval("let s = 0; for (let k = 0; k < 3; k++) { let m = null; for (let i = 0; i < 20000; i++) m = { v: i, n: m };"
                      " for (let p = m; p; p = p.n) s += p.v; m = null; } s").toDouble(), 3.0 * 199990000.0);
}

TEST(manualCyclesWaitForTheHost)
{
    js::Context::Options options;
    options.cycles = js::Context::Options::Cycles::Manual;
    options.gcThreshold = 1u << 12;
    js::Context ctx(options);
    ctx.eval("function makeCycle() { const a = {}; const b = { a }; a.b = b; return a; }"
             "(function () { const keep = []; for (let i = 0; i < 20000; i++) keep.push(makeCycle()); })();");
    const auto before = ctx.stats();
    CHECK(before.gcRuns == 0);
    ctx.collectGarbage();
    const auto after = ctx.stats();
    CHECK(after.gcRuns == 1);
    CHECK(after.gcFreed >= 20000);
    CHECK(after.liveObjects < before.liveObjects);
}

TEST(aLargeHeapIsCollectedAlikeWithAndWithoutHelpers)
{
    // Enough cells for helper threads (`Options::helperThreads`). Among what dies: cycles that hold strings, arrays, closures
    // and maps, some shared with what lives; values of a weak table whose keys die; and old cells that only a dead map holds,
    // which a minor collection frees by their count.
    const char* setup =
        "var kept = [], weak = new WeakMap(), shared = [], old = null; "
        "for (var i = 0; i < 1000; i++) shared.push({ s: 'shared' + i }); "
        "function group(i) { var a = { i: i, name: 'n' + i, list: [i, 'x' + i, shared[i % 1000]] }, b = { a: a }; a.b = b; "
        "  a.f = function () { return a.i + b.a.i; }; if (i % 7 == 0) { a.m = new Map([[a, b], ['k' + i, shared[i % 1000]]]); } return a; } "
        "function round() { for (var i = 0; i < 40000; i++) { var g = group(i); if (i % 10 == 0) kept.push(g); "
        "  if (i % 5 == 0) weak.set(g, { v: 'w' + i, back: g }); } } "
        "function chain(n) { var l = null; for (var i = 0; i < n; i++) l = { l: l, s: 'c' + i }; return l; } "
        "var bad = 0; "
        "function check() { for (var g of kept) { if (g.f() !== 2 * g.i || g.list[1] !== 'x' + g.i || g.list[2] !== shared[g.i % 1000] || "
        "  g.list[2].s !== 'shared' + g.i % 1000 || g.b.a !== g || (g.i % 7 == 0 && g.m.get(g) !== g.b) || weak.get(g).v !== 'w' + g.i || "
        "  weak.get(g).back !== g) bad++; } return kept.length + ':' + bad; } ";
    std::uint64_t alive[2] = {0, 0};
    for (const auto memory : {js::Context::Options::Memory::Counted, js::Context::Options::Memory::Deferred}) {
        for (const unsigned helpers : {0u, 4u}) {
            js::Context::Options options;
            options.memory = memory;
            options.helperThreads = helpers;
            js::Context ctx(options);
            ctx.eval(setup);
            std::string seen;
            for (int r = 0; r < 3; ++r) {
                ctx.eval("old = chain(20000); round();");
                ctx.collectGarbage();
                // The old chain is held by a map in a cycle, made after the collection: a minor one finds the map dead.
                ctx.eval("(function () { var o = {}; o.m = new Map([[o, old]]); old = null; })(); round();");
                ctx.collectGarbage();
                seen += ctx.eval("check()").toString() + " ";
                if (r < 2)
                    ctx.eval("kept = []");
            }
            CHECK_EQ(seen, std::string("8000:0 8000:0 8000:0 "));
            CHECK(ctx.stats().gcRuns >= 6);
            alive[helpers ? 1 : 0] = ctx.stats().liveObjects + ctx.stats().liveStrings;
        }
        CHECK_EQ(alive[0], alive[1]);
        CHECK(alive[0] < 200000);
    }
}

TEST(spreadArgumentsLiveUntilTheirCallIsOver)
{
    // Their registers reach past the caller's, and the list they came from has lost its own: a native that runs other
    // code before it reads them, an arguments object, a rest parameter.
    const char* program =
        "var out = []; "
        "function mk(i) { return { i: i, toString() { var g = []; for (var k = 0; k < 300; k++) g.push({ k: k, s: 'x' + k }); return 's' + i; } }; } "
        "function list(n) { var a = []; for (var i = 0; i < n; i++) a.push(mk(i)); return a; } "
        "function go(n) { return String.prototype.concat.call('', ...list(n)); } "
        "for (var r = 0; r < 60; r++) { var s = go(40); if (r % 20 == 0) out.push(s.length); } "
        "function direct(n) { return ''.concat(...list(n)); } "
        "for (var r = 0; r < 60; r++) { var s = direct(40); if (r % 20 == 0) out.push(s.length, s.slice(0, 12)); } "
        "function take(a, b) { var g = []; for (var k = 0; k < 200; k++) g.push({ k }); return arguments.length + ':' + arguments[35].i + ':' + a.i + b.i; } "
        "for (var r = 0; r < 60; r++) { var s = take(...list(40)); if (r % 20 == 0) out.push(s); } "
        "class A { constructor(...xs) { var g = []; for (var k = 0; k < 200; k++) g.push({ k }); this.n = xs.length + xs[xs.length - 1].i; } } "
        "for (var r = 0; r < 60; r++) { var s = new A(...list(40)).n; if (r % 20 == 0) out.push(s); } "
        "out.join(' ') ";
    for (int mode = 0; mode < 2; ++mode) {
        script::Context::Options options;
        options.language = script::Language::JavaScript;
        options.memory = mode ? script::Context::Options::Memory::Deferred : script::Context::Options::Memory::Counted;
        script::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("110 110 110 110 s0s1s2s3s4s5 110 s0s1s2s3s4s5 110 s0s1s2s3s4s5 40:35:01 40:35:01 40:35:01 79 79 79"));
    }
}

TEST(tailCallArgumentsLiveUntilTheCalleeHasThem)
{
    // A tail call moves its arguments down to where its caller's were: more of them than the caller's caller made room
    // for reach past that frame's registers. A scan while the callee's rest array, arguments object or bound arguments
    // are made must leave them as they are. (The interpreter makes the tail calls; compiled code makes none.)
    const char* program =
        "'use strict'; "
        "function rest(...xs) { return xs[0] + xs[1] + xs[2]; } "
        "function args() { return arguments[0] + arguments[1] + arguments[2]; } "
        "const bound = rest.bind(null, 10); "
        "function viaRest(e) { return rest(e, 2, 3); } "
        "function viaArgs(e) { return args(e, 2, 3); } "
        "function viaBound(e) { return bound(e, 2); } "
        "function one(fn, e) { const v = fn(e); return v; } "
        "var bad = [0, 0, 0]; "
        "for (var i = 0; i < 20000; i++) { "
        "  if (one(viaRest, 1) !== 6) bad[0]++; "
        "  if (one(viaArgs, 1) !== 6) bad[1]++; "
        "  if (one(viaBound, 1) !== 13) bad[2]++; "
        "} "
        "bad.join() ";
    script::Context::Options options;
    options.language = script::Language::JavaScript;
    options.memory = script::Context::Options::Memory::Deferred;
    options.jit.mode = script::JitOptions::Mode::Off;
    script::Context ctx(options);
    CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("0,0,0"));
}

TEST(deferredGarbageIsBoundedAndGoneWhenTheHostIsBack)
{
    // Frames hold values without counts: garbage waits for a scan, but not for a collection, and none waits once no script
    // runs. Values the host drops then go at once.
    script::Context::Options options;
    options.language = script::Language::JavaScript;
    options.memory = script::Context::Options::Memory::Deferred;
    options.cycles = script::Context::Options::Cycles::Manual;
    script::Context ctx(options);
    // (The texts of the numbers below 1024 are kept once a program writes many of them: all are made before the count.)
    ctx.eval("for (let i = 0; i < 4096; i++) String(i & 1023);");
    const auto before = ctx.stats();
    ctx.eval("var s = 0; for (let i = 0; i < 200000; i++) { const o = { a: [i], b: 'k' + i + '-' }; s += o.a[0] + o.b.length; }");
    ctx.eval("function nest(n) { const o = { n, s: 'deep' + n }; return n ? nest(n - 1) + o.n + o.s.length : 0; } nest(300);");
    const auto after = ctx.stats();
    CHECK(after.gcRuns == before.gcRuns);
    CHECK(after.liveObjects < before.liveObjects + 200);
    CHECK(after.liveStrings < before.liveStrings + 200);
    {
        std::vector<script::Value> held;
        for (int i = 0; i < 5000; ++i)
            held.push_back(ctx.eval("({ x: [1, 2, 3] })"));
        CHECK(ctx.stats().liveObjects > after.liveObjects + 9000);
    }
    CHECK(ctx.stats().liveObjects < after.liveObjects + 200);
}

TEST(garbageHeldThroughAnArrayDiesYoung)
{
    // Objects that an array holds and that hold the array's owner: the array counts them, and is garbage itself. A scan
    // must free them all, and not keep them as an old cycle for the collector (which does not run here).
    script::Context::Options options;
    options.language = script::Language::JavaScript;
    options.memory = script::Context::Options::Memory::Deferred;
    options.cycles = script::Context::Options::Cycles::Manual;
    script::Context ctx(options);
    const char* program =
        "function Item(owner, n) { this.owner = owner; this.n = n; } "
        "function Owner() { this.items = new Array(6); this.sum = 0; } "
        "function one(k) { const o = new Owner(); for (let i = 0; i < 6; i++) o.items[i] = new Item(o, k + i); "
        "  for (let i = 0; i < 6; i++) o.sum += o.items[i].n + o.items[i].owner.items.length; return o; } "
        // What is alive through such an array, new or old, stays whole.
        "var kept = [], bad = 0; "
        "for (let k = 0; k < 60000; k++) { const o = one(k); if (o.sum !== 6 * k + 51) bad++; "
        "  if (k % 1000 === 0) kept.push({ list: o.items, more: [[o]] }); "
        "  if (k % 7000 === 0) kept = kept.map(e => ({ list: e.list, more: e.more })); } "
        "for (const e of kept) for (let i = 0; i < 6; i++) "
        "  if (e.list[i].owner !== e.more[0][0] || e.list[i].n !== e.list[0].n + i) bad++; "
        "bad + ' ' + kept.length";
    const auto before = ctx.stats();
    CHECK_EQ(ctx.eval(program).toString(), std::string("0 60"));
    const auto after = ctx.stats();
    CHECK(after.gcRuns == before.gcRuns);
#if defined(__aarch64__)
    CHECK(after.liveObjects < before.liveObjects + 60000);  // of 480,000 made
#endif
}
