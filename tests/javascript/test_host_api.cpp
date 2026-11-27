// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What a runtime built on the engine needs from C++: bytes of buffers in place, buffers over host memory, promises
// settled from C++, and the job queue (the vm core only).

#include <cstring>
#include <string>
#include <vector>

#include "lang.hpp"
#include "tests/test_util.hpp"

namespace {

bool vmCore(js::Context& ctx) { return ctx.core() == script::Context::Options::Core::Vm; }

struct Released
{
    int count = 0;
    void* data = nullptr;
};

void releaseInto(void* data, void* owner)
{
    auto* r = static_cast<Released*>(owner);
    ++r->count;
    r->data = data;
}

}  // namespace

TEST(hostBufferReadInScript)
{
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    js::Value u8 = ctx.newUint8Array(4);
    CHECK(u8.isTypedArray());
    js::Value::Bytes b = u8.bytes();
    CHECK_EQ(b.size, std::size_t(4));
    for (std::size_t i = 0; i < 4; ++i)
        CHECK_EQ(int(b.data[i]), 0);
    b.data[0] = 7;
    b.data[3] = 9;
    ctx.global().set("u8", u8);
    CHECK_EQ(ctx.eval("u8 instanceof Uint8Array && u8.length === 4 && u8[0] + u8[3]").toDouble(), 16.0);
    js::Value ab = ctx.newArrayBuffer(8);
    CHECK(ab.isArrayBuffer());
    CHECK_EQ(ab.bytes().size, std::size_t(8));
    js::Value view = ctx.newUint8Array(ab, 2, 4);
    view.bytes().data[0] = 5;
    ctx.global().set("ab", ab);
    CHECK_EQ(ctx.eval("new Uint8Array(ab)[2]").toDouble(), 5.0);
    bool threw = false;
    try {
        ctx.newUint8Array(ab, 6, 4);
    } catch (const js::Error& e) {
        threw = e.code() == js::ErrorCode::RangeError;
    }
    CHECK(threw);
}

TEST(scriptBufferReadInCpp)
{
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    js::Value f64 = ctx.eval("const f = new Float64Array([1.5, 2.5, 3.5]); f");
    js::Value::Bytes b = f64.bytes();
    CHECK_EQ(b.size, std::size_t(24));
    double d;
    std::memcpy(&d, b.data + 8, 8);
    CHECK_EQ(d, 2.5);
    js::Value sub = ctx.eval("f.subarray(1, 2)");
    CHECK_EQ(sub.bytes().size, std::size_t(8));
    CHECK(sub.bytes().data == b.data + 8);
    js::Value dv = ctx.eval("new DataView(f.buffer, 4, 6)");
    CHECK(dv.isDataView());
    CHECK_EQ(dv.bytes().size, std::size_t(6));
    CHECK(dv.bytes().data == b.data + 4);
    bool threw = false;
    try {
        ctx.eval("({})").bytes();
    } catch (const js::Error& e) {
        threw = e.code() == js::ErrorCode::TypeError;
    }
    CHECK(threw);
    CHECK(!ctx.eval("[1]").isTypedArray());
}

TEST(externalBufferReleasedOnce)
{
    Released r;
    std::vector<std::uint8_t> storage(16, 3);
    {
        js::Context ctx;
        if (!vmCore(ctx))
            return;
        {
            js::Value ab = ctx.newArrayBuffer(storage.data(), storage.size(), releaseInto, &r);
            ctx.global().set("ext", ab);
            CHECK_EQ(ctx.eval("new Uint8Array(ext).reduce((a, b) => a + b, 0)").toDouble(), 48.0);
        }
        CHECK_EQ(r.count, 0);
        ctx.eval("ext = undefined");
        ctx.collectGarbage();
        CHECK_EQ(r.count, 1);
        CHECK(r.data == storage.data());
    }
    CHECK_EQ(r.count, 1);
}

TEST(externalBufferReleasedOnDetach)
{
    Released r;
    std::vector<std::uint8_t> storage(8, 1);
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    js::Value ab = ctx.newArrayBuffer(storage.data(), storage.size(), releaseInto, &r);
    ctx.global().set("ext", ab);
    CHECK_EQ(ctx.eval("const moved = ext.transfer(); ext.detached && moved.byteLength === 8 && new Uint8Array(moved)[7]")
                 .toDouble(),
             1.0);
    CHECK_EQ(r.count, 1);
    CHECK_EQ(ab.bytes().size, std::size_t(0));
    ab = js::Value();
    ctx.eval("ext = undefined");
    ctx.collectGarbage();
    CHECK_EQ(r.count, 1);
}

TEST(resizableBufferBytes)
{
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    js::Value ab = ctx.eval("const rb = new ArrayBuffer(4, { maxByteLength: 16 }); rb");
    CHECK_EQ(ab.bytes().size, std::size_t(4));
    ctx.eval("rb.resize(12)");
    CHECK_EQ(ab.bytes().size, std::size_t(12));
}

TEST(externalBuffersSoak)
{
    Released r;
    static std::uint8_t storage[64];
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    js::Value make = ctx.function("make", [&](js::CallInfo& ci) -> js::Value {
        return ci.context().newArrayBuffer(storage, sizeof storage, releaseInto, &r);
    });
    ctx.global().set("make", make);
    ctx.eval("for (let i = 0; i < 100000; i++) make();");
    ctx.runJobs();
    ctx.collectGarbage();
    const auto mid = ctx.stats();
    ctx.eval("for (let i = 0; i < 1000000; i++) make();");
    ctx.runJobs();
    ctx.collectGarbage();
    const auto end = ctx.stats();
    CHECK_EQ(r.count, 1100000);
    CHECK_EQ(end.liveObjects, mid.liveObjects);
    CHECK_EQ(end.heapBytes, mid.heapBytes);
}

TEST(promiseResolvedFromCpp)
{
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    js::Value p = ctx.newPromise();
    CHECK(p.isPromise());
    CHECK(p.promiseState() == js::Value::PromiseState::Pending);
    ctx.global().set("p", p);
    ctx.eval("var seen = 0; p.then(v => { seen = v; });");
    ctx.runJobs();
    ctx.runJobs();
    CHECK_EQ(ctx.eval("seen").toDouble(), 0.0);
    ctx.resolvePromise(p, js::Value(42));
    CHECK_EQ(ctx.eval("seen").toDouble(), 0.0);
    ctx.runJobs();
    CHECK_EQ(ctx.eval("seen").toDouble(), 42.0);
    js::Value out;
    CHECK(p.promiseState(&out) == js::Value::PromiseState::Fulfilled);
    CHECK_EQ(out.toDouble(), 42.0);
    ctx.resolvePromise(p, js::Value(1));  // settled already: no change
    CHECK(p.promiseState(&out) == js::Value::PromiseState::Fulfilled);
    CHECK_EQ(out.toDouble(), 42.0);
}

TEST(promiseRejectedFromCppAndAwaited)
{
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    js::Value p = ctx.newPromise();
    ctx.global().set("p", p);
    ctx.eval("var got = ''; (async () => { try { await p; } catch (e) { got = e.message; } })();");
    ctx.rejectPromise(p, ctx.makeException(js::ErrorCode::TypeError, "nope"));
    ctx.runJobs();
    CHECK_EQ(ctx.eval("got").toString(), std::string("nope"));
    // A thenable is followed.
    js::Value q = ctx.newPromise();
    ctx.global().set("q", q);
    ctx.resolvePromise(q, ctx.eval("({ then(ok) { ok(5); } })"));
    ctx.runJobs();
    js::Value out;
    CHECK(q.promiseState(&out) == js::Value::PromiseState::Fulfilled);
    CHECK_EQ(out.toDouble(), 5.0);
    CHECK(ctx.resolvedPromise(js::Value(3)).promiseState() == js::Value::PromiseState::Fulfilled);
    js::Value rejected = ctx.rejectedPromise(js::Value(4));
    CHECK(rejected.promiseState() == js::Value::PromiseState::Rejected);
    ctx.global().set("r", rejected);
    ctx.eval("r.catch(() => {})");
    ctx.runJobs();
}

TEST(unhandledRejectionReported)
{
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    std::vector<std::string> reported;
    ctx.setUnhandledRejectionHandler([&](const js::Value& v) { reported.push_back(v.toString()); });
    ctx.eval("Promise.reject(1); const h = Promise.reject(2); h.catch(() => {});"
             "(async () => { throw 3; })(); Promise.resolve().then(() => { throw 4; });"
             "const late = Promise.reject(5); Promise.resolve().then(() => late.catch(() => {}));");
    ctx.runJobs();
    CHECK_EQ(reported.size(), std::size_t(3));
    CHECK_EQ(reported[0], std::string("1"));
    CHECK_EQ(reported[1], std::string("3"));
    CHECK_EQ(reported[2], std::string("4"));
    ctx.runJobs();
    CHECK_EQ(reported.size(), std::size_t(3));
}

TEST(microtasksInOrder)
{
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    ctx.eval("var order = [];");
    CHECK(!ctx.hasPendingJobs());
    ctx.eval("Promise.resolve().then(() => order.push('a'));");
    ctx.enqueueMicrotask(ctx.eval("() => order.push('b')"));
    ctx.eval("queueMicrotask(() => order.push('c')); Promise.resolve().then(() => order.push('d'));");
    CHECK(ctx.hasPendingJobs());
    ctx.runJobs();
    CHECK(!ctx.hasPendingJobs());
    CHECK_EQ(ctx.eval("order.join('')").toString(), std::string("abcd"));
    std::vector<std::string> errors;
    ctx.setJobErrorHandler([&](const js::Value& v) { errors.push_back(v.toString()); });
    ctx.eval("queueMicrotask(() => { throw 'x'; }); queueMicrotask(() => order.push('e'));");
    ctx.runJobs();
    CHECK_EQ(errors.size(), std::size_t(1));
    CHECK_EQ(errors[0], std::string("x"));
    CHECK_EQ(ctx.eval("order.join('')").toString(), std::string("abcde"));
}

TEST(proxyIsKnown)
{
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    CHECK(ctx.eval("new Proxy({}, {})").isProxy());
    CHECK(!ctx.eval("({})").isProxy());
}

TEST(asyncContextFollowsPromiseJobs)
{
    // The value current when a `then` or `await` was made is current again in its job; a job queued with nothing set
    // sees undefined; the host's value around `runJobs` comes back after each job.
    js::Context ctx;
    if (!vmCore(ctx))
        return;
    ctx.global().set("setCtx", ctx.function("setCtx", [&ctx](js::CallInfo& ci) -> js::Value {
        ctx.setAsyncContext(ci.arg(0));
        return js::Value::undefined();
    }, 1));
    ctx.global().set("getCtx", ctx.function("getCtx", [&ctx](js::CallInfo&) -> js::Value { return ctx.asyncContext(); }, 0));
    ctx.eval(R"(
        var seen = [];
        var gate;
        var pending = new Promise((r) => { gate = r; });
        async function task(name) {
            setCtx(name);
            seen.push(name + ':start=' + getCtx());
            await null;
            seen.push(name + ':after-await=' + getCtx());
            await pending;
            seen.push(name + ':after-pending=' + getCtx());
        }
        const prev = getCtx();
        setCtx('a'); const pa = task('a');
        setCtx('b'); const pb = task('b');
        setCtx('then'); Promise.resolve().then(() => seen.push('then=' + getCtx()));
        setCtx(undefined);
        queueMicrotask(() => seen.push('micro=' + getCtx()));
        setCtx('gate'); gate();
        setCtx(prev);
    )");
    ctx.setAsyncContext(ctx.str("host"));
    ctx.runJobs();
    CHECK_EQ(ctx.asyncContext().toString(), std::string("host"));
    CHECK_EQ(ctx.eval("seen.join(' ')").toString(),
             std::string("a:start=a b:start=b a:after-await=a b:after-await=b then=then micro=undefined "
                         "a:after-pending=a b:after-pending=b"));
}
