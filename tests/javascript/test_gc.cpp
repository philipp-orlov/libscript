// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A tracing collector frees what nothing reaches. These tests watch the heap counters rather than the wall clock.

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>

#include "lang.hpp"
#include "tests/test_util.hpp"

// The table of a Map or a Set that `construct` of a proxy made is on the side. Such objects die together, and the memory they were in
// goes back before their tables do: these do not ask the objects whose they are.
TEST(tablesThatOutliveTheMemoryOfTheirObjects)
{
    js::Context ctx;
    ctx.eval("var M = new Proxy(Map, {}), S = new Proxy(WeakSet, {}), hold = [];"
             "for (var i = 0; i < 200000; i++) hold.push(i & 1 ? new M([[i, i]]) : new S());");
    CHECK_EQ(ctx.eval("hold[1].get(1) + hold[199999].size").toString(), std::string("2"));
    ctx.eval("hold = null");
    for (int i = 0; i < 3; ++i)
        ctx.collectGarbage();
    CHECK_EQ(ctx.eval("new M([[5, 6]]).get(5)").toString(), std::string("6"));
}

TEST(garbageGoesOnceEnoughOfItIsMade)
{
    // The engine collects when the heap has grown by its budget: garbage does not pile up past that.
    js::Context ctx;
    ctx.eval("0");  // the first evaluation creates the engine's intrinsics
    const auto before = ctx.stats();
    ctx.eval("var kept; for (let i = 0; i < 2000000; i++) kept = { a: i, b: [i, i] };");  // (kept: what nothing keeps may not be made at all)
    const auto after = ctx.stats();
    CHECK(after.gcRuns > before.gcRuns);
    CHECK(after.heapBytes < before.heapBytes + (80u << 20));  // of 200 MiB made; a budget is 16 MiB, or up to 64 where collections are dear
}

TEST(whatThingsWeighStaysWhatItIs)
{
    // The memory an embedder pays per object and per element is a promise, so this fails when it grows: a change here is
    // to be argued for, not noticed in a benchmark afterwards.
    js::Context ctx;
    ctx.eval("0");
    const auto weigh = [&](const char* setup) {
        ctx.collectGarbage();  // (what is dropped already is not to go in between)
        const auto before = ctx.stats().heapBytes;
        ctx.eval(setup);
        return (ctx.stats().heapBytes - before) / 100000;
    };
    // A small object: 80 bytes of header and 16 a property, in the one cell; and the array holding them, about 21 each.
    CHECK(weigh("globalThis.o = []; function P(a, b) { this.a = a; this.b = b; }"
                "for (let i = 0; i < 100000; i++) o.push(new P(i, i));") <= 112 + 24);
    ctx.eval("o = null");
    // The same where the prototype has values that each object gets its own of after `new`: they are in the one cell too (75 bytes, not 107).
    CHECK(weigh("globalThis.o = []; function N(k) { this.k = k; this.v = k; } N.prototype.left = null; N.prototype.right = null;"
                "for (let i = 0; i < 100000; i++) { const n = new N(i); n.left = n.right = i; o.push(n); }") <= 96);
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
    // goes back: at most a quarter of its text to spare.
    js::Context ctx;
    ctx.eval("0");
    ctx.eval("globalThis.kept = []; function build(n) { let s = ''; for (let i = 0; i < n; i++) s += 'abcdefg'; kept.push(s); }");
    ctx.eval("for (let i = 0; i < 20000; i++) build(20); kept.length = 0");  // (the optimized code stores strings too)
    ctx.collectGarbage();
    for (const int pieces : {32113, 108523, 244408}) {
        const auto before = ctx.stats().heapBytes;
        ctx.eval(("build(" + std::to_string(pieces) + ")").c_str());
        ctx.collectGarbage();
        const double text = 2.0 * 7 * pieces;
        CHECK(double(ctx.stats().heapBytes - before) <= 1.25 * text + 4096);
    }
    ctx.eval("kept = null");
}

TEST(largeStringsGiveBackWhatTheyWeighed)
{
    // A string past the slots of the heap has a head before it. Its size says so, also once its room to grow went back:
    // the lengths here end on both sides of the largest slot.
    js::Context ctx;
    ctx.eval("globalThis.kept = []; function build(n) { let s = ''; for (let i = 0; i < n; i++) s += 'x'; kept.push(s); }"
             "function round() { for (let n = 4060; n < 4110; n++) build(n); let sum = 0; for (const s of kept) sum += s.length;"
             "  kept.length = 0; return sum; }");
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(ctx.eval("round()").toString(), std::string("204225"));
    ctx.collectGarbage();
    const auto before = ctx.stats().heapBytes;
    for (int i = 0; i < 100; ++i)
        ctx.eval("round()");
    ctx.collectGarbage();
    CHECK(ctx.stats().heapBytes <= before + 16384);  // (5000 strings: 16 bytes of each would be 80000)
}

TEST(cyclesAreReclaimedByTheCollector)
{
    js::Context ctx;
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
    // What a deep frame holds stays through the collections under it, and all of it goes once no frame is left.
    js::Context ctx;
    ctx.eval("0");
    const auto base = ctx.stats().liveObjects;
    CHECK_EQ(ctx.eval("function churn(n) { let g = null; for (let i = 0; i < n; i++) g = { i, next: g ? g.i : 0 }; return g.i; }"
                      "function deep(d) { let mine = { d, tag: 'd' + d }; if (d === 0) return churn(20000);"
                      " let r = deep(d - 1); churn(50); const before = mine.d; mine = { d: d * 2 }; r += churn(50);"
                      " return r + before + mine.d; }"
                      "let total = 0; for (let k = 0; k < 5; k++) total += deep(300); total").toDouble(),
             5.0 * (19999.0 + 300.0 * 49.0 + 3.0 * (300.0 * 301.0 / 2.0)));
    ctx.collectGarbage();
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

TEST(manualCyclesWaitForTheHost)
{
    js::Context::Options options;
    options.cycles = js::Context::Options::Cycles::Manual;
    options.gcThreshold = 4u << 20;  // (the engine collects by itself only after four of these)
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
    // and maps, some shared with what lives; values of a weak table whose keys die; and cells that only a dead map holds.
    const char* setup =
        "var kept = [], weak = new WeakMap(), shared = [], old = null; "
        "for (var i = 0; i < 1000; i++) shared.push({ s: 'shared' + i }); "
        "var long = []; for (var i = 0; i < 70000; i++) long.push(i % 100 ? shared[i % 1000] : { i: i }); "
        "function group(i) { var a = { i: i, name: 'n' + i, list: [i, 'x' + i, shared[i % 1000]] }, b = { a: a }; a.b = b; "
        "  a.f = function () { return a.i + b.a.i; }; if (i % 7 == 0) { a.m = new Map([[a, b], ['k' + i, shared[i % 1000]]]); } return a; } "
        "function round() { for (var i = 0; i < 40000; i++) { var g = group(i); if (i % 10 == 0) kept.push(g); "
        "  if (i % 5 == 0) weak.set(g, { v: 'w' + i, back: g }); } } "
        "function chain(n) { var l = null; for (var i = 0; i < n; i++) l = { l: l, s: 'c' + i }; return l; } "
        "var bad = 0; "
        "function check() { for (var g of kept) { if (g.f() !== 2 * g.i || g.list[1] !== 'x' + g.i || g.list[2] !== shared[g.i % 1000] || "
        "  g.list[2].s !== 'shared' + g.i % 1000 || g.b.a !== g || (g.i % 7 == 0 && g.m.get(g) !== g.b) || weak.get(g).v !== 'w' + g.i || "
        "  weak.get(g).back !== g) bad++; } for (var i = 0; i < 70000; i += 100) if (long[i].i !== i) bad++; "
        "  return kept.length + ':' + bad; } ";
    std::uint64_t alive[2] = {0, 0}, strings[2] = {0, 0};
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
                // The old chain is held by a map in a cycle, made after the collection.
                ctx.eval("(function () { var o = {}; o.m = new Map([[o, old]]); old = null; })(); round();");
                ctx.collectGarbage();
                seen += ctx.eval("check()").toString() + " ";
                if (r < 2)
                    ctx.eval("kept = []");
            }
            CHECK_EQ(seen, std::string("8000:0 8000:0 8000:0 "));
            CHECK(ctx.stats().gcRuns >= 6);
            ctx.collectGarbage();
            alive[helpers ? 1 : 0] = ctx.stats().liveObjects;
            strings[helpers ? 1 : 0] = ctx.stats().liveStrings;
        }
        CHECK_EQ(alive[0], alive[1]);
        // (Two texts with the same characters may be one string or two: compiled code, ready sooner or later, keeps some for the next.)
        CHECK(std::max(strings[0], strings[1]) - std::min(strings[0], strings[1]) <= 256);
        CHECK(alive[0] < 200000);
    }
}

TEST(aHeapOfAnyNumberOfSmallSegmentsKeepsWhatLives)
{
    for (const unsigned small : {0u, 1u, 2u, 5u}) {
        js::Context::Options options;
        options.smallSegments = small;
        options.gcThreshold = 1u << 20;
        js::Context ctx(options);
        // Some 12 MiB in cells of many sizes, two thirds of them garbage; then all of it goes, and it grows again.
        ctx.eval("function cell(i) { const o = { i, list: new Array(i % 60).fill(i), name: 'n' + i }; for (let k = 0; k < i % 5; k++) o['k' + k] = o.list; return o; } "
                 "function round() { const kept = []; for (let i = 0; i < 60000; i++) { const o = cell(i); if (i % 3 === 0) kept.push(o); } "
                 "  return kept.every((o, k) => o.i === 3 * k && o.name === 'n' + o.i && o.list.length === o.i % 60 && o.list.every((x) => x === o.i)); }");
        for (int r = 0; r < 3; ++r) {
            CHECK(ctx.eval("round()").toBool());
            ctx.collectGarbage();
        }
        CHECK(ctx.stats().gcRuns >= 6);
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

TEST(garbageIsBoundedAndGoneWhenTheHostCollects)
{
    // With `Cycles::Manual` the engine collects by itself only after four budgets; the host's collection finds all of it,
    // and what the host's own values held.
    script::Context::Options options;
    options.language = script::Language::JavaScript;
    options.memory = script::Context::Options::Memory::Deferred;
    options.cycles = script::Context::Options::Cycles::Manual;
    script::Context ctx(options);
    // (The texts of the numbers below 1024 are kept once a program writes many of them: all are made before the count.)
    ctx.eval("for (let i = 0; i < 4096; i++) String(i & 1023);");
    const auto before = ctx.stats();
    ctx.eval("var s = 0; for (let i = 0; i < 2000000; i++) { const o = { a: [i], b: 'k' + i + '-' }; s += o.a[0] + o.b.length; }");
    ctx.eval("function nest(n) { const o = { n, s: 'deep' + n }; return n ? nest(n - 1) + o.n + o.s.length : 0; } nest(300);");
    CHECK(ctx.stats().gcRuns > before.gcRuns);
    CHECK(ctx.stats().heapBytes < before.heapBytes + (80u << 20));  // of 300 MiB made; a budget is 16 MiB
    ctx.collectGarbage();
    const auto after = ctx.stats();
    CHECK(after.liveObjects < before.liveObjects + 200);
    CHECK(after.liveStrings < before.liveStrings + 200);
    {
        std::vector<script::Value> held;
        for (int i = 0; i < 5000; ++i)
            held.push_back(ctx.eval("({ x: [1, 2, 3] })"));
        ctx.collectGarbage();
        CHECK(ctx.stats().liveObjects > after.liveObjects + 9000);
    }
    ctx.collectGarbage();
    CHECK(ctx.stats().liveObjects < after.liveObjects + 200);
}

TEST(garbageHeldThroughAnArrayGoes)
{
    // Objects that an array holds and that hold the array's owner.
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
    ctx.collectGarbage();
    CHECK(ctx.stats().liveObjects < before.liveObjects + 2000);  // of 480,000 made; 60 of the owners are kept
}

// Optimized code takes the value of a global that does not change for a constant.
TEST(whatAReplacedGlobalHeldGoesThoughItsReadersDoNotRunAgain)
{
    for (unsigned helpers : {0u, 4u}) {
        script::Context::Options options;
        options.language = script::Language::JavaScript;
        options.helperThreads = helpers;
        script::Context ctx(options);
        ctx.global().set("collect", ctx.function("collect", [&](script::CallInfo&) {
            ctx.collectGarbage();
            return script::Value::undefined();
        }));
        ctx.eval("var cache; function make(k) { return Array.from({ length: 20000 }, (_, i) => ({ v: i + k })); } "
                 "function read(i) { return cache[i % 20000].v; } "
                 "function run(n) { let s = 0; for (let i = 0; i < n; i++) s += read(i); return s; } "
                 "function replaced(n) { const old = cache; let s = 0; "
                 "  for (let i = 0; i < n; i++) { if (i === 150000) { cache = make(1); collect(); collect(); collect(); } "
                 "    s += old[i % 20000].v + cache[i % 20000].v; } return s; } "
                 "cache = make(0); run(300000);");
        const auto full = ctx.stats().liveObjects;
        ctx.eval("cache = []");
        ctx.collectGarbage();
        ctx.collectGarbage();
        // A compile that a helper is at holds the value too: it goes some collections after that is done.
        for (int k = 0; helpers && k < 500 && ctx.stats().liveObjects + 19000 >= full; ++k) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            ctx.collectGarbage();
        }
        CHECK(ctx.stats().liveObjects + 19000 < full);
        // A frame that is in such code keeps what it has read.
        ctx.eval("cache = make(0)");
        CHECK_EQ(ctx.eval("run(300000); replaced(100000); replaced(200000)").toString(), std::string("3999850000"));
    }
}

// Compiled code pushes a frame without `new.target` when the function does not read it: what an earlier frame in the same
// place left there may be a function that a collection freed, with its memory given back.
TEST(whatAnOldFrameLeftIsNotTakenForACell)
{
    script::Context::Options options;
    options.language = script::Language::JavaScript;
    script::Context ctx(options);
    int calls = 0;
    ctx.global().set("collect", ctx.function("collect", [&](js::CallInfo&) -> js::Value {
        if (++calls == 50000)  // (by then the caller is in optimized code again)
            ctx.collectGarbage();
        return js::Value(1.0);
    }, 0));
    std::string more;  // (too large to run in place)
    for (int i = 0; i < 200; ++i)
        more += "s = (s ^ a) + b; ";
    ctx.eval("function leaf(a, b) { let s = 0; if (b === 5) return collect() + a; " + more + " return s; }"
             "function outer(n, b) { let t = 0; for (let i = 0; i < n; i++) t += leaf(i, b); return t; }"
             "for (let k = 0; k < 4000; k++) outer(100, k % 7);"
             "function make(F) { return new F(1).x; }");
    for (int round = 0; round < 4; ++round) {
        // Constructors in the middle of 40 MiB of cells, one called where `leaf` will be: the memory they are in goes too.
        ctx.eval("var list = [], F; function fill() { for (let i = 0; i < 200000; i++) list.push({ i, a: 1, b: 2, c: 3 }); }"
                 "fill(); for (let i = 0; i < 4000; i++) list.push(F = function (x) { this.x = x + i; }); fill();"
                 "make(F); list = F = null;");
        ctx.collectGarbage();
        ctx.collectGarbage();
        calls = 0;
        CHECK_EQ(ctx.eval("outer(60000, 5)").toDouble(), 60000.0 * 59999.0 / 2.0 + 60000.0);
    }
}

// The end of a context frees the cells in the order they were made: a buffer goes before the views of it.
TEST(aBufferGoesBeforeItsViewsAtTheEnd)
{
    script::Context::Options options;
    options.language = script::Language::JavaScript;
    script::Context ctx(options);
    // (Many buffers, so that the memory of the first is used again by the time their views go.)
    CHECK_EQ(ctx.eval("var buffers = [], views = []; for (let i = 0; i < 5000; i++) buffers.push(new ArrayBuffer(64));"
                      "for (const b of buffers) views.push(new Uint8Array(b, 8, 8)); views.length")
                 .toDouble(),
             5000.0);
}

TEST(namesOutliveACollectionThatTakesAFewOrManyOthers)
{
    // Those that go leave the table of interned strings one by one, or it is made again: every other is found after.
    js::Context ctx;
    ctx.eval("var o = {}; for (let i = 0; i < 6000; i++) o['name' + i] = i;");
    const std::uint64_t baseline = ctx.stats().strings;
    for (const int gone : {400, 20000}) {  // (a shape keeps the names of its first 128 children)
        const std::uint64_t runsBefore = ctx.stats().gcRuns;
        ctx.eval(("for (let i = 0; i < " + std::to_string(gone) + "; i++) { const t = {}; t['other' + i] = i; t[String(70000 + i)] = i; }").c_str());
        const std::uint64_t before = ctx.stats().strings;
        const bool collectedInLoop = ctx.stats().gcRuns != runsBefore;
        ctx.collectGarbage();
        if (!collectedInLoop)
            CHECK(ctx.stats().strings + std::uint64_t(gone) / 2 < before);
        CHECK(ctx.stats().strings < baseline + 512);
        CHECK_EQ(ctx.eval("var bad = 0; for (let i = 0; i < 6000; i++) if (o['na' + 'me' + i] !== i) bad++; Object.keys(o).length + ',' + bad").toString(),
                 std::string("6000,0"));
        CHECK_EQ(ctx.eval("var t = {}; for (let i = 0; i < 60; i++) t['other' + i] = i; t.other59 + ',' + ('other60' in t)").toString(), std::string("59,false"));
    }
}

// What the engine's own caches name (the texts of JSON.parse, the last text a character was counted in) goes with the
// program's last reference to it: the collector marks the fields of the VM one by one, and not every word of it.
TEST(cachesDoNotKeepLargeTexts)
{
    js::Context ctx;
    ctx.eval("0");
    ctx.collectGarbage();
    const auto before = ctx.stats().heapBytes;
    ctx.eval(R"(var big = '{"a":"' + 'x'.repeat(2000000) + '","b":"' + 'y'.repeat(2000000) + '"}';
                var parsed = JSON.parse(big);
                var n = big.match(/x/g).length + parsed.a.match(/x/g).length;
                /z/.exec('z');  // (`RegExp.input` keeps the last text matched)
                big = parsed = undefined;)");
    ctx.collectGarbage();
    CHECK(ctx.stats().heapBytes < before + (256u << 10));
}

// A long ASCII text is kept as bytes, and neither cutting it, comparing it nor looking it up widens it; a small slice of
// a large text does not keep the whole.
TEST(longAsciiTextsStayBytes)
{
    js::Context ctx;
    std::string json = "{\"text\":\"";
    for (int i = 0; i < 12800; ++i)
        json += "abcdefgh";
    json += "\"}";
    ctx.global().set("json", ctx.str(json));  // (bytes from the start: what a script builds is units)
    ctx.eval("var doc = JSON.parse(json);");
    const script::Value text = ctx.eval("doc.text");
    CHECK(text.latin1().data() != nullptr);
    CHECK_EQ(ctx.eval(R"(var t = doc.text, big = t.slice(10, 50000), small = t.substring(10, 40), m = new Map([[t, 1]]);
                         var again = JSON.parse(json).text;
                         [big.length, small, big === t.slice(10, 50000), m.get(again), t < again + 'a'].join())")
                 .toString(),
             std::string("49990,cdefghabcdefghabcdefghabcdefgh,true,1,true"));
    CHECK(text.latin1().data() != nullptr);
    CHECK(ctx.eval("big").latin1().data() != nullptr);
    // (The whole widens while a slice reads its bytes: they stay.)
    CHECK_EQ(ctx.eval("t.charCodeAt(3) + big.slice(0, 2) + t.slice(100, 300).length").toString(), std::string("100cd200"));
    ctx.collectGarbage();
    CHECK_EQ(ctx.eval("big.slice(-8) + big.length").toString(), std::string("abcdefgh49990"));
}

TEST(aSmallSliceDoesNotKeepALargeText)
{
    js::Context ctx;
    ctx.eval("0");
    ctx.collectGarbage();
    ctx.eval("var whole = 'x'.repeat(10 * 1024 * 1024), part = whole.slice(100, 100 + 100 * 1024); part.charCodeAt(0); whole = undefined;");
    ctx.collectGarbage();
    CHECK(ctx.stats().heapBytes < (1u << 20));
}

// A few survivors, of sizes that reach over pages, stay whole where the pages around them went back to the system.
TEST(survivorsAmongDiscardedPagesStayWhole)
{
    js::Context ctx;
    ctx.eval("var keep = [];"
             "function make(i) { return i % 3 === 0 ? {i} : i % 3 === 1 ? {i, a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: 7, h: 8}"
             "                                                          : new Array(370).fill(i); }"
             "function fill() { for (var j = 0; j < 100000; j++) { var o = make(j); if (j % 997 === 0) keep.push(o); } }"
             "function wrong() { return keep.filter((o, n) => { var i = n % 101 * 997;"
             "    return Array.isArray(o) ? o.length !== 370 || o.some(x => x !== i) : o.i !== i || (i % 3 === 1 && o.h !== 8); }).length; }");
    for (int round = 0; round < 3; ++round) {
        ctx.eval("fill()");
        ctx.collectGarbage();
        ctx.collectGarbage();
        CHECK_EQ(ctx.eval("wrong()").toInt(), 0);
    }
    CHECK_EQ(ctx.eval("keep.length").toInt(), 303);
}

TEST(truncatingArraysAndClearingTablesReclaimsBuffersImmediately)
{
    js::Context::Options options;
    options.cycles = js::Context::Options::Cycles::Manual;
    options.memory = js::Context::Options::Memory::Counted;
    options.gcThreshold = 64u << 20;
    js::Context ctx(options);
    ctx.eval("var arr = [], sp = [], m = new Map(), s = new Set();");
    ctx.collectGarbage();
    const auto base = ctx.stats().heapBytes;

    // 1. `arr.length = 0` after `shift()` (`kFronted`) reclaims out-of-line element storage with no GC.
    ctx.eval("for (var i = 0; i < 100000; i++) arr.push(i); arr.shift();");
    CHECK(ctx.stats().heapBytes > base + (512u << 10));
    ctx.eval("arr.length = 0;");
    CHECK(ctx.stats().heapBytes < base + (128u << 10));
    CHECK_EQ(ctx.eval("arr.push(42); arr[0] + ':' + arr.length").toString(), std::string("42:1"));

    // 2. `sp.splice(0)` reclaims `sp`'s 1 MiB out-of-line element storage immediately (offsetting the 800 KiB return array),
    // and truncating that return array frees its 800 KiB storage immediately too — all with no GC.
    ctx.eval("for (var i = 0; i < 100000; i++) sp.push({ i });");
    const auto beforeSplice = ctx.stats().heapBytes;
    ctx.eval("var spliced = sp.splice(0);");
    CHECK(ctx.stats().heapBytes + (200u << 10) < beforeSplice);
    ctx.eval("spliced.length = 0;");
    CHECK(ctx.stats().heapBytes + (900u << 10) < beforeSplice);

    // 3. RegExp match array (`pad == 2` embedded slots) keeps its `index` and `input` intact across growth & `length = 0`.
    CHECK_EQ(ctx.eval("var mr = /(a)(b)/.exec('xxabyy'); for (var i = 0; i < 200; i++) mr.push(i); "
                      "mr.length = 0; mr.push('ok'); mr[0] + ':' + mr.index + ':' + mr.input").toString(),
             std::string("ok:2:xxabyy"));

    // 4. `Map.clear()` and `Set.clear()` free backing buffers immediately and remain spec-faithful during iteration.
    const auto beforeTables = ctx.stats().heapBytes;
    ctx.eval("for (var i = 0; i < 50000; i++) { m.set(i, i + 1); s.add(i); }");
    CHECK(ctx.stats().heapBytes > beforeTables + (2u << 20));
    ctx.eval("m.clear(); s.clear();");
    CHECK(ctx.stats().heapBytes < beforeTables + (128u << 10));
    CHECK_EQ(ctx.eval("var seen = []; m.set('a', 1); for (const [k, v] of m) { seen.push(k + v); if (k === 'a') { m.clear(); m.set('b', 2); } } seen.join(',')").toString(),
             std::string("a1,b2"));
}

TEST(maxGcThresholdAndCountedMemoryProfileBoundHeapGrowth)
{
    script::Context::Options compact;
    compact.language = script::Language::JavaScript;
    compact.memory = script::Context::Options::Memory::Counted;
    script::Context countedCtx(compact);

    script::Context::Options capped;
    capped.language = script::Language::JavaScript;
    capped.gcThreshold = 1u << 20;
    capped.maxGcThreshold = 2u << 20;
    script::Context cappedCtx(capped);

    const char* churn =
        "var acc = 0; for (var i = 0; i < 300000; i++) { var o = { a: i, b: [i, i + 1] }; acc += o.b[1]; } acc";
    CHECK(countedCtx.eval(churn).toDouble() > 0);
    CHECK(cappedCtx.eval(churn).toDouble() > 0);
    CHECK(countedCtx.stats().gcRuns >= 3);
    CHECK(cappedCtx.stats().gcRuns >= 5);
    CHECK(countedCtx.stats().heapBytes < (6u << 20));
    CHECK(cappedCtx.stats().heapBytes < (4u << 20));
}

TEST(nurseryMicroSweepsReclaimEphemeralChurnBelowFullThreshold)
{
    js::Context::Options options;
    options.gcThreshold = 64u << 20;  // full GC threshold far above the workload; nursery micro-sweeps do the work
    js::Context ctx(options);
    const char* src = R"(
        var total = 0;
        for (var i = 0; i < 200000; i++) {
            var a = { x: i, y: [i, i + 1, i + 2] };
            var b = { a: a, f: function () { return a.x; } };
            a.b = b;
            if ((i & 255) === 0) {
                var big = 'z'.repeat(12000) + i;
                var buf = new Uint8Array(12000);
                buf[0] = big.charCodeAt(0);
                total += buf[0];
            }
            total += b.f() + a.y[2];
        }
        total
    )";
    const double expected = 200000.0 * 199999.0 + 200000.0 * 2.0 + std::ceil(200000.0 / 256.0) * 122.0;
    CHECK_EQ(ctx.eval(src).toDouble(), expected);
    CHECK(ctx.stats().gcRuns >= 4);
    CHECK(ctx.stats().heapBytes < (10u << 20));
}

TEST(oldToYoungWriteBarriersHoldAcrossInterpreterBaselineAndGraphJit)
{
    js::Context::Options options;
    options.gcThreshold = 64u << 20;  // keep collections on the sticky nursery path
    js::Context ctx(options);

    ctx.eval(R"(
        var oldFixed = { v: null };
        var oldGrow = { a: 1 };
        var oldPoly = [{ k1: 1, v: null }, { k2: 2, v: null }, { k3: 3, v: null }];
        var oldArr = [null, null, null, null];
        var oldPush = [];
        var oldSparse = [];
        var oldMap = new Map();
        var oldSet = new Set();
        var oldTyped = new Uint8Array(32);
        var oldRope = 'prefix_' + '0123456789abcdef'.repeat(4);
        var globalYoung = null;
        var setBox, getBox;
        (function () {
            var captured = null;
            setBox = function (v) { captured = v; };
            getBox = function () { return captured; };
        })();
        function* makeGen() {
            var cur = yield 'ready';
            while (true) cur = yield cur;
        }
        var oldGen = makeGen();
        oldGen.next();
        var oldResolve, settledOut = '';
        var oldProm = new Promise(function (r) { oldResolve = r; });
        oldProm.then(function (v) { settledOut = v.tag + ':' + v.n; });

        function storeSlotHot(o, v) { o.v = v; }
        function storePolyHot(o, v) { o.v = v; }
        function storeElemHot(a, idx, v) { a[idx] = v; }
        function pushHot(a, v) { a.push(v); }
        function boxHot(v) { setBox(v); }

        // Warm all mutators before promoting the old containers so baseline and graph tiers compile.
        for (var w = 0; w < 2600; w++) {
            storeSlotHot(oldFixed, w);
            storePolyHot(oldPoly[w % 3], w);
            storeElemHot(oldArr, w & 3, w);
            boxHot(w);
        }
    )");
    // Promote every container above to StickyOld (`marksOf == 1`, `kLogged` cleared).
    ctx.collectGarbage();

    const std::uint64_t runsBefore = ctx.stats().gcRuns;
    const std::string res = ctx.eval(R"(
        for (var i = 1; i <= 3000; i++) {
            storeSlotHot(oldFixed, { tag: 'fixed_' + i, n: i });
            storePolyHot(oldPoly[i % 3], { tag: 'poly_' + i, n: i });
            storeElemHot(oldArr, i & 3, { tag: 'elem_' + i, n: i });
            boxHot({ tag: 'box_' + i, n: i });
            if (i > 2990) {
                pushHot(oldPush, { tag: 'push_' + i, n: i });
                oldMap.set('mk_' + i, { tag: 'map_' + i, n: i });
                oldSet.add({ tag: 'set_' + i, n: i });
            }
            // Churn ephemeral nursery cells so minor micro-sweeps run mid-loop without a full GC.
            for (var c = 0; c < 40; c++) {
                var scratch = { a: c, b: [c, c + 1] };
            }
        }
        oldGrow.added = { tag: 'added_prop', n: 777 };
        oldSparse[12] = { tag: 'sparse_12', n: 12 };
        globalYoung = { tag: 'global_young', n: 999 };
        oldRope += '_young_' + (3000 + 1);
        var bufObj = oldTyped.buffer;
        bufObj.extra = { tag: 'lazy_buf', n: 32 };
        var genEcho = oldGen.next({ tag: 'gen_val', n: 55 }).value;
        oldResolve({ tag: 'prom_ok', n: 88 });

        // Force one more wave of nursery micro-sweeps after all writes into StickyOld holders.
        var sink = 0;
        for (var k = 0; k < 120000; k++) {
            var tmp = { k: k, arr: [k, k + 1] };
            sink += tmp.arr[1];
        }

        [
            oldFixed.v.tag,
            oldPoly[0].v.tag,
            oldPoly[1].v.tag,
            oldPoly[2].v.tag,
            oldArr[3000 & 3].tag,
            getBox().tag,
            oldPush.length + ':' + oldPush[oldPush.length - 1].tag,
            oldMap.get('mk_3000').tag,
            oldSet.size,
            oldGrow.added.tag,
            oldSparse[12].tag,
            globalYoung.tag,
            oldRope.endsWith('_young_3001'),
            oldTyped.buffer.extra.tag,
            genEcho.tag,
            sink > 0
        ].join('|')
    )").toString();

    // Drain Promise reactions via `runJobs`, churn the nursery once more, and verify `settledOut`.
    ctx.runJobs();
    const std::string promRes = ctx.eval(R"(
        var s2 = 0;
        for (var k = 0; k < 80000; k++) s2 += ({ a: k }).a;
        settledOut + '|' + (s2 > 0)
    )").toString();

    CHECK(ctx.stats().gcRuns > runsBefore);
    CHECK_EQ(res, std::string("fixed_3000|poly_3000|poly_2998|poly_2999|elem_3000|box_3000|10:push_3000|map_3000|10|"
                              "added_prop|sparse_12|global_young|true|lazy_buf|gen_val|true"));
    CHECK_EQ(promRes, std::string("prom_ok:88|true"));
}

TEST(weakTablesWeakRefsAndFinalizersWorkAcrossMinorCollections)
{
    js::Context::Options options;
    options.gcThreshold = 64u << 20;
    js::Context ctx(options);

    ctx.eval(R"(
        var wm = new WeakMap();
        var ws = new WeakSet();
        var finalized = [];
        var reg = new FinalizationRegistry(function (held) { finalized.push(held); });
        var keptOld = { id: 'old' };
        wm.set(keptOld, { payload: 'old_ok' });
        ws.add(keptOld);
        var oldRef = new WeakRef(keptOld);
        var keptYoung = null;
        var liveYoungRef = null;
        var deadRefs = [];
    )");
    ctx.collectGarbage();  // promote weak containers and `keptOld` to StickyOld

    // Turn 1 creates young WeakRef/FinalizationRegistry targets; `runJobs` ends the job (ClearKeptObjects).
    ctx.eval(R"(
        keptYoung = { id: 'young_kept' };
        wm.set(keptYoung, { payload: 'young_ok' });
        ws.add(keptYoung);
        liveYoungRef = new WeakRef(keptYoung);
        for (var i = 0; i < 64; i++) {
            var ephemeral = { dead: i };
            wm.set(ephemeral, { big: 'v' + i });
            ws.add(ephemeral);
            reg.register(ephemeral, 'fin_' + i);
            if (i < 8) deadRefs.push(new WeakRef(ephemeral));
        }
    )");
    ctx.runJobs();

    // Turn 2 triggers nursery micro-sweeps (far below the 64 MiB full-GC threshold).
    const std::uint64_t runsBefore = ctx.stats().gcRuns;
    const std::string res = ctx.eval(R"(
        var acc = 0;
        for (var i = 0; i < 200000; i++) {
            var t = { a: i, b: [i, i + 1] };
            acc += t.b[0];
        }
        var deadAlive = 0;
        for (var r of deadRefs) if (r.deref() !== undefined) deadAlive++;
        [
            wm.get(keptOld).payload,
            ws.has(keptOld),
            oldRef.deref().id,
            wm.get(keptYoung).payload,
            ws.has(keptYoung),
            liveYoungRef.deref().id,
            deadAlive,
            acc > 0
        ].join('|')
    )").toString();

    // `runJobs` runs queued FinalizationRegistry cleanup callbacks.
    ctx.runJobs();
    const int finCount = ctx.eval("finalized.length").toInt();
    CHECK(ctx.stats().gcRuns > runsBefore);
    CHECK_EQ(res, std::string("old_ok|true|old|young_ok|true|young_kept|0|true"));
    CHECK(finCount >= 32);
}
