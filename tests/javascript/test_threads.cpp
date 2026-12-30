// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Contexts share nothing, and one Context serializes concurrent callers.

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "lang.hpp"
#include "tests/test_util.hpp"

TEST(independentContextsRunInParallel)
{
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([t, &failures] {
            js::Context ctx;
            ctx.global().set("seed", js::Value(t));
            const double sum =
                ctx.eval("let total = 0; for (let i = 0; i < 2000; i++) total += i + seed; total")
                    .toDouble();
            if (sum != 1999.0 * 2000 / 2 + 2000.0 * t)
                ++failures;
        });
    }
    for (std::thread& w : workers)
        w.join();
    CHECK_EQ(failures.load(), 0);
}

TEST(oneContextSurvivesConcurrentUse)
{
    js::Context ctx;
    ctx.eval("globalThis.hits = 0; function bump() { hits++; return hits; }");

    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&ctx] {
            for (int i = 0; i < 250; ++i)
                ctx.eval("bump()");
        });
    }
    for (std::thread& w : workers)
        w.join();
    CHECK_EQ(ctx.eval("hits").toDouble(), 1000.0);
}

// A thread that looks at a context while another one runs in it leaves that one's stack alone.
TEST(oneThreadLooksWhileOthersRun)
{
    js::Context contexts[3];
    std::atomic<int> running{3};
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (js::Context& ctx : contexts) {
        workers.emplace_back([&] {
            const js::Value work = ctx.eval("(function (n) { let list = []; for (let i = 0; i < n; i++) list.push({ i, text: 'number ' + i }); return list.length; })");
            for (int i = 0; i < 400; ++i)
                failures += work.call({js::Value(10000)}).toDouble() != 10000;
            --running;
        });
    }
    while (running) {
        for (js::Context& ctx : contexts)
            ctx.stats();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    for (std::thread& w : workers)
        w.join();
    CHECK_EQ(failures.load(), 0);
}

TEST(lockGroupsSeveralOperations)
{
    js::Context ctx;
    ctx.eval("globalThis.list = []");
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&ctx, t] {
            for (int i = 0; i < 50; ++i) {
                js::Context::Lock lock(ctx);
                js::Value list = ctx.global().get("list");
                list.push(js::Value(t));
                list.push(js::Value(t));
            }
        });
    }
    for (std::thread& w : workers)
        w.join();
    CHECK_EQ(ctx.eval("list.length").toDouble(), 400.0);
    CHECK_EQ(ctx.eval("list.every((v, i) => i % 2 === 1 ? v === list[i - 1] : true)").toString(),
             std::string("true"));
}

TEST(nativeCallbacksReenterSafely)
{
    js::Context ctx;
    ctx.global().set("twice", ctx.function("twice", [](js::CallInfo& ci) {
                         js::Value fn = ci.arg(0);
                         return js::Value(fn.call({ci.arg(1)}).toDouble() +
                                          fn.call({ci.arg(1)}).toDouble());
                     }));
    CHECK_EQ(ctx.eval("twice(x => x * 3, 7)").toDouble(), 42.0);
}

TEST(sharedArrayBufferIsOneBlockInTwoContexts)
{
    js::Context main;
    js::Value sab = main.eval("globalThis.v = new Int32Array(new SharedArrayBuffer(16)); v[3] = 7; v.buffer");
    const std::shared_ptr<void> memory = sab.shareBytes();
    CHECK_EQ(main.eval("v[3]").toDouble(), 7.0);  // the bytes moved, and the view followed them

    // The other context waits on element 0, and Atomics.notify from this one wakes it.
    std::string outcome;
    std::thread worker([&memory, &outcome] {
        js::Context ctx;
        ctx.global().set("sab", ctx.newSharedArrayBuffer(memory));
        outcome = ctx.eval("const v = new Int32Array(sab); const seen = v[3]; Atomics.add(v, 1, 1);"
                           "[sab instanceof SharedArrayBuffer, sab.byteLength, seen, Atomics.wait(v, 0, 0)].join()")
                      .toString();
    });
    main.eval("while (Atomics.load(v, 1) !== 1) {} while (Atomics.notify(v, 0) !== 1) {}");
    worker.join();
    CHECK_EQ(outcome, std::string("true,16,7,ok"));

    // Atomics.add from two threads loses no update.
    std::thread adder([&memory] {
        js::Context ctx;
        ctx.global().set("sab", ctx.newSharedArrayBuffer(memory));
        ctx.eval("const v = new Int32Array(sab); for (let i = 0; i < 20000; i++) Atomics.add(v, 2, 1);");
    });
    main.eval("for (let i = 0; i < 20000; i++) Atomics.add(v, 2, 1);");
    adder.join();
    CHECK_EQ(main.eval("v[2]").toDouble(), 40000.0);

    bool threw = false;
    try {
        main.eval("new ArrayBuffer(8)").shareBytes();
    } catch (const js::Error&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(sharedArrayBufferOverBytesOfTheHost)
{
    std::int32_t bytes[4] = {1, 2, 3, 4};
    int released = 0;
    {
        std::shared_ptr<void> memory;
        {
            js::Context a;
            js::Value sab = a.newSharedArrayBuffer(bytes, sizeof bytes, [](void*, void* n) { ++*static_cast<int*>(n); }, &released);
            a.global().set("sab", sab);
            CHECK_EQ(a.eval("const v = new Int32Array(sab); v[1] = 20; [sab instanceof SharedArrayBuffer, v.join()].join()").toString(),
                     std::string("true,1,20,3,4"));
            CHECK_EQ(bytes[1], 20);
            memory = sab.shareBytes();
        }
        CHECK_EQ(released, 0);
        js::Context b;
        b.global().set("sab", b.newSharedArrayBuffer(memory));
        CHECK_EQ(b.eval("new Int32Array(sab)[1]").toDouble(), 20.0);
    }
    CHECK_EQ(released, 1);
}

TEST(atomicsWaitAndWaitAsync)
{
    js::Context ctx;
    // Atomics.wait with nobody to wake it runs out of time; a value that is not there ends it at once.
    CHECK_EQ(ctx.eval("globalThis.v = new Int32Array(new SharedArrayBuffer(8)); [Atomics.wait(v, 0, 1), Atomics.wait(v, 0, 0, 1), Atomics.wait(v, 0, 0, 0)].join()").toString(),
             std::string("not-equal,timed-out,timed-out"));
    CHECK_EQ(ctx.eval("const a = Atomics.waitAsync(v, 0, 1), b = Atomics.waitAsync(v, 0, 0, 0);"
                      "[a.async, a.value, b.async, b.value, Object.keys(a).join('+'), Atomics.waitAsync.length].join()")
                 .toString(),
             std::string("false,not-equal,false,timed-out,async+value,4"));
    CHECK(ctx.settleAsyncWaits() < 0);  // nothing waits

    // Two waits on one element: notify wakes them in the order they began, and a third runs out of time.
    ctx.eval("globalThis.log = []; const w = (n, ms) => { const r = Atomics.waitAsync(v, 1, 0, ms); log.push(r.async, r.value instanceof Promise);"
             "r.value.then(o => log.push(n + ':' + o)); }; w('first'); w('second', 1e6); w('short', 1);");
    CHECK_EQ(ctx.eval("Atomics.notify(v, 1, 1)").toDouble(), 1.0);
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join()").toString(), std::string("true,true,true,true,true,true"));  // settled by the host's loop
    double next = ctx.settleAsyncWaits(1000);  // the first is ready: this does not wait
    ctx.runJobs();
    CHECK(next >= 0);
    while (ctx.eval("log.length").toDouble() < 8)
        ctx.settleAsyncWaits(1000), ctx.runJobs();
    CHECK_EQ(ctx.eval("log.slice(6).sort().join()").toString(), std::string("first:ok,short:timed-out"));
    CHECK(ctx.settleAsyncWaits() > 1000);  // the second, with its long timeout
    CHECK_EQ(ctx.eval("[Atomics.notify(v, 1), Atomics.notify(v, 1)].join()").toString(), std::string("1,0"));
    CHECK(ctx.settleAsyncWaits() < 0);
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log[8]").toString(), std::string("second:ok"));
    ctx.eval("Atomics.waitAsync(v, 0, 0)");  // still waits when the context goes

    // An agent that cannot block.
    js::Context::Options options;
    options.canBlock = false;
    js::Context strict(options);
    CHECK_EQ(strict.eval("const v = new Int32Array(new SharedArrayBuffer(8)); let e; try { Atomics.wait(v, 0, 0, 0); } catch (x) { e = x; }"
                         "[e instanceof TypeError, Atomics.waitAsync(v, 0, 0, 1).async].join()")
                 .toString(),
             std::string("true,true"));
}
