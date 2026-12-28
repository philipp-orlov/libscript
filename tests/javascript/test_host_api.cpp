// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What a runtime built on the engine needs from C++: bytes of buffers in place, buffers over host memory, promises
// settled from C++, the job queue, and values that a host object holds where the collector sees them (the vm core only).

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "lang.hpp"
#include "tests/test_util.hpp"

namespace {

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

TEST(hostUint8ArrayOfAClassPrototype)
{
    js::Context ctx;
    ctx.eval("class Bytes extends Uint8Array { sum() { let s = 0; for (const b of this) s += b; return s; } }", "<test>");
    js::Value made = ctx.newUint8Array(3, ctx.eval("Bytes.prototype", "<test>"));
    js::Value::Bytes b = made.bytes();
    CHECK_EQ(b.size, std::size_t(3));
    b.data[0] = 1;
    b.data[2] = 5;
    ctx.global().set("made", made);
    CHECK_EQ(ctx.eval("[made instanceof Bytes, made instanceof Uint8Array, made.length, made.sum(), made.buffer.byteLength, "
                      "made.subarray(2) instanceof Bytes, Object.getPrototypeOf(made) === Bytes.prototype].join()", "<test>")
                 .toString(),
             std::string("true,true,3,6,3,true,true"));
    bool threw = false;
    try {
        ctx.newUint8Array(3, js::Value(1.0));
    } catch (const js::Error& e) {
        threw = e.code() == js::ErrorCode::TypeError;
    }
    CHECK(threw);
}

TEST(hostCloneDataCopiesPlainDataAndRefusesTheRest)
{
    js::Context ctx;
    const auto clone = [&](const char* source) {
        js::Value copy;
        ctx.global().set("src", ctx.eval(source, "<test>"));
        if (!ctx.cloneData(ctx.global().get("src"), copy))
            return std::string("refused");
        ctx.global().set("copy", copy);
        return ctx.eval("JSON.stringify(copy, (k, v) => typeof v === 'bigint' ? v + 'n' : v) + (copy !== src)", "<test>").toString();
    };
    CHECK_EQ(clone("({ a: 1, b: 'x', c: [1, 2.5, 'y', null, true, [3]], d: { e: { f: 10n } }, g: undefined, h: -0 })"),
             std::string("{\"a\":1,\"b\":\"x\",\"c\":[1,2.5,\"y\",null,true,[3]],\"d\":{\"e\":{\"f\":\"10n\"}},\"h\":0}true"));
    CHECK_EQ(clone("[1, 2, 3]"), std::string("[1,2,3]true"));
    CHECK_EQ(clone("[1.5, 2, -0]"), std::string("[1.5,2,0]true"));
    CHECK_EQ(clone("[]"), std::string("[]true"));
    CHECK_EQ(clone("({})"), std::string("{}true"));
    CHECK_EQ(clone("(() => { const o = {}; for (let i = 0; i < 40; i++) o['k' + i] = i; return o; })()").size(), std::size_t(345));
    // The copy is of its own: a change to it leaves the source, and it has what a program gave the source since.
    CHECK_EQ(ctx.eval("src.k0 = 'changed'; copy.k1 = 'mine'; copy.extra = 1; [src.k1, copy.k0, 'extra' in src, Object.keys(copy).length, "
                      "'g' in ({ ...copy })].join()", "<test>").toString(),
             std::string("1,0,false,41,false"));
    // An object reached twice is copied once; a cycle closes on the copy.
    ctx.eval("var s = { v: 1 }, top = { a: s, b: [s, s], n: { s } }; top.self = top; top.b.push(top.b);", "<test>");
    js::Value copy;
    CHECK(ctx.cloneData(ctx.global().get("top"), copy));
    ctx.global().set("copy", copy);
    CHECK_EQ(ctx.eval("[copy !== top, copy.self === copy, copy.a === copy.b[0], copy.b[1] === copy.a, copy.n.s === copy.a, copy.a !== s, "
                      "copy.b[2] === copy.b, copy.b !== top.b, copy.a.v].join()", "<test>").toString(),
             std::string("true,true,true,true,true,true,true,true,1"));
    // Date, Map and Set, in each other, with keys that are objects, in cycles, and after deletes.
    ctx.eval("var k = { k: 1 }, m = new Map([[k, new Set([k, 2, 'three'])], ['at', new Date(5)], [NaN, -0], ['gone', 1]]);"
             "m.delete('gone'); m.set('self', m); m.set(m, k); var src2 = { m, k, none: new Map(), bad: new Date(NaN) };", "<test>");
    CHECK(ctx.cloneData(ctx.global().get("src2"), copy));
    ctx.global().set("c", copy);
    CHECK_EQ(ctx.eval("var ks = [...c.m.keys()]; [c.m !== m, c.m instanceof Map, c.m.size, ks[0] === c.k, c.k !== k, c.m.get(c.k).has(c.k), c.m.has(k),"
                      "[...c.m.get(c.k)].length, c.m.get(c.k) instanceof Set, c.m.get('at').getTime(), c.m.get('at') instanceof Date, c.m.get(NaN),"
                      "c.m.get('self') === c.m, c.m.get(c.m) === c.k, c.none.size, c.bad.getTime(), m.size].join()", "<test>").toString(),
             std::string("true,true,5,true,true,true,false,3,true,5,true,0,true,true,0,NaN,5"));
    CHECK_EQ(ctx.eval("c.m.set('new', 1).delete(NaN); c.none.set(1, 2); c.m.get('at').setTime(9);"
                      "[c.m.get('new'), c.m.has(NaN), c.m.size, m.has('new'), c.none.get(1), m.get('at').getTime(), src2.none.size].join()", "<test>").toString(),
             std::string("1,false,5,false,2,5,0"));
    // Many objects that are reached twice.
    ctx.eval("var all = Array.from({ length: 1000 }, (_, i) => ({ i })), twice = { a: all, b: all.slice().reverse(), s: new Set(all) };", "<test>");
    CHECK(ctx.cloneData(ctx.global().get("twice"), copy));
    ctx.global().set("c", copy);
    CHECK_EQ(ctx.eval("[c.a.every((x, i) => x !== all[i] && x.i === i && c.b[999 - i] === x && c.s.has(x)), c.s.size].join()", "<test>").toString(), std::string("true,1000"));
    // 'undefined' as a value stays a property.
    CHECK_EQ(clone("({ u: undefined })") == "{}true" && ctx.eval("'u' in copy", "<test>").toBool(), true);
    for (const char* refused :
         {"[1, , 3]", "(() => { const a = [1]; a.x = 1; return a; })()", "({ get g() { return 1; } })", "({ [Symbol('s')]: 1 })", "({ 0: 'a', b: 1 })",
          "({ s: Symbol('v') })", "({ f() {} })", "Object.assign(new Date(0), { x: 1 })", "new (class M extends Map {})()", "new Map([[1, () => 1]])", "new Set([Symbol()])", "Object.create(null)", "Object.create({ inherited: 1 })",
          "Object.freeze({ a: 1 })", "Object.defineProperty({}, 'h', { value: 1 })", "new (class X { constructor() { this.p = 1; } })()",
          "new Proxy({}, {})", "(function () { return arguments; })(1)", "Math", "new Uint8Array(new ArrayBuffer(2, { maxByteLength: 4 }))", "new Uint8Array(new SharedArrayBuffer(2))", "new DataView(new ArrayBuffer(2))", "({ a: { b: [new WeakSet()] } })",
          "(() => { const o = {}; for (let i = 0; i < 700; i++) o['k' + i] = i; for (let i = 0; i < 690; i++) delete o['k' + i]; return o; })()"})
        CHECK_EQ(clone(refused), std::string("refused"));
    js::Value none;
    CHECK(!ctx.cloneData(js::Value(1.0), none));
}

TEST(hostPackedDataIsReadInAnotherContext)
{
    js::Context from, to;
    to.eval("const show = (k, v) => v === undefined ? 'undefined' : Object.is(v, -0) ? '-0' : typeof v === 'number' && !isFinite(v) ? String(v) : v;", "<test>");
    const auto pass = [&](const char* source) {
        std::string bytes = "head";
        if (!from.packData(from.eval(source, "<test>"), bytes)) {
            CHECK_EQ(bytes, std::string("head"));
            return std::string("refused");
        }
        to.global().set("copy", to.unpackData(std::string_view(bytes).substr(4)));
        return to.eval("JSON.stringify(copy, show)", "<test>").toString();
    };
    for (const char* same : {"1", "null", "true", "\"\"", "\"text\"", "\"\\ud800\"", "[]", "{}", "[1,2,3]", "[1.5,\"a\",null,[false,{\"a\":[]}]]",
                             "{\"a\":1,\"b\":\"x\",\"\xC3\xA4\xE2\x82\xAC\":\"\xE2\x82\xAC\",\"d\":{\"e\":{\"f\":[{}]}}}"})
        CHECK_EQ(pass(("(" + std::string(same) + ")").c_str()), std::string(same));
    CHECK_EQ(pass("({ u: undefined, n: NaN, i: -Infinity, z: -0, big: 2 ** 40, h: 0.1 })"),
             std::string("{\"u\":\"undefined\",\"n\":\"NaN\",\"i\":\"-Infinity\",\"z\":\"-0\",\"big\":1099511627776,\"h\":0.1}"));
    // Strings of every form: a rope, a slice, bytes, and a long one that is not bytes.
    from.global().set("bytes8", from.strFill8(5000, [](std::uint8_t* to, void*) { std::memset(to, 0xE4, 5000); }, nullptr));
    CHECK_EQ(pass("var l = 'abc'.repeat(3000); [l, l + '\\u20ac' + l, l.slice(5, 4000), bytes8, 'x' + l.length].map((s) => s.length + s.slice(-3))"),
             from.eval("JSON.stringify([l, l + '\\u20ac' + l, l.slice(5, 4000), bytes8, 'x' + l.length].map((s) => s.length + s.slice(-3)))", "<test>").toString());
    CHECK_EQ(pass("[l, l + '\\u20ac' + l, l.slice(5, 4000), bytes8]"),
             from.eval("JSON.stringify([l, l + '\\u20ac' + l, l.slice(5, 4000), bytes8])", "<test>").toString());
    // An object reached twice is copied once, and a cycle closes on the copy.
    std::string bytes;
    from.eval("var s = { v: 1 }, top = { a: s, b: [s, s], n: { s } }; top.self = top; top.b.push(top.b);", "<test>");
    CHECK(from.packData(from.global().get("top"), bytes));
    to.global().set("copy", to.unpackData(bytes));
    CHECK_EQ(to.eval("[copy.self === copy, copy.a === copy.b[0], copy.b[1] === copy.a, copy.n.s === copy.a, copy.b[2] === copy.b, copy.a.v].join()", "<test>").toString(),
             std::string("true,true,true,true,true,1"));
    // Many objects, with collections on both sides; the copy is an object as any other.
    CHECK(pass("var many = []; for (let i = 0; i < 100000; i++) many.push({ i, name: 'n' + i, in: { half: i / 2 } }); many") ==
          from.eval("JSON.stringify(many)", "<test>").toString());
    CHECK_EQ(to.eval("copy[7].more = 1; copy[8].i = 'x'; delete copy[9].name; [copy.length, Object.keys(copy[7]).join('+'), copy[8].i, copy[9].name, copy[99999].in.half].join()", "<test>").toString(),
             std::string("100000,i+name+in+more,x,,49999.5"));
    for (const char* refused :
         {"[1, , 3]", "(() => { const a = [1]; a.x = 1; return a; })()", "({ get g() { return 1; } })", "({ [Symbol('s')]: 1 })", "({ 0: 'a', b: 1 })", "Symbol()",
          "({ s: Symbol('v') })", "({ f() {} })", "(() => 1)", "new Date(0)", "new Map()", "({ s: new Set() })", "[10n]", "/a/", "Object.create(null)",
          "Object.create({ inherited: 1 })", "Object.freeze({ a: 1 })", "new (class X { constructor() { this.p = 1; } })()", "new Proxy({}, {})",
          "(function () { return arguments; })(1)", "Math", "new Uint8Array(2)", "(() => { let a = []; for (let i = 0; i < 5000; i++) a = [a]; return a; })()"})
        CHECK_EQ(pass(refused), std::string("refused"));
}

TEST(scriptBufferReadInCpp)
{
    js::Context ctx;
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

TEST(takeBytesWithoutCopy)
{
    js::Context ctx;
    js::Value ab = ctx.eval("globalThis.u = new Uint8Array(65536); u.fill(7); u[65535] = 9; u.buffer");
    const std::uint8_t* before = ab.bytes().data;
    void* data = nullptr;
    std::size_t size = 0;
    void (*release)(void*, void*) = nullptr;
    void* owner = nullptr;
    ab.takeBytes(&data, &size, &release, &owner);
    CHECK(data == before);
    CHECK_EQ(size, std::size_t(65536));
    CHECK(release != nullptr);
    CHECK_EQ(int(static_cast<std::uint8_t*>(data)[65535]), 9);
    CHECK_EQ(ctx.eval("u.buffer.detached && u.length === 0 && u.buffer.byteLength === 0").toBool(), true);
    bool threw = false;
    try {
        ab.takeBytes(&data, &size, &release, &owner);
    } catch (const js::Error&) {
        threw = true;
    }
    CHECK(threw);
    ab = js::Value();
    ctx.eval("u = undefined");
    ctx.collectGarbage();
    release(data, owner);  // after the buffer is gone: the bytes were the host's

    // A small one lives in the heap of cells: the host gets a copy.
    js::Value small = ctx.eval("new Uint8Array([1, 2, 3]).buffer");
    small.takeBytes(&data, &size, &release, &owner);
    CHECK_EQ(size, std::size_t(3));
    CHECK_EQ(int(static_cast<std::uint8_t*>(data)[2]), 3);
    small = js::Value();
    ctx.collectGarbage();
    release(data, owner);

    // Lent by a host: the same bytes and release function come back.
    Released r;
    std::vector<std::uint8_t> storage(8, 3);
    js::Value ext = ctx.newArrayBuffer(storage.data(), storage.size(), releaseInto, &r);
    ext.takeBytes(&data, &size, &release, &owner);
    CHECK(data == storage.data());
    CHECK_EQ(size, std::size_t(8));
    CHECK_EQ(r.count, 0);
    release(data, owner);
    CHECK_EQ(r.count, 1);
    ext = js::Value();
    ctx.collectGarbage();
    CHECK_EQ(r.count, 1);

    threw = false;
    try {
        ctx.eval("({})").takeBytes(&data, &size, &release, &owner);
    } catch (const js::Error&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(parseJsonFromBytesMatchesTheStringPath)
{
    js::Context ctx;
    std::string many = "[";
    for (int k = 0; k < 40; ++k)
        many += std::string(k ? "," : "") + "{\"\xC3\xA9t\xC3\xA9\":" + std::to_string(k) + ",\"name\":\"n" + std::to_string(k) +
                "\",\"\\u00e9\":true,\"long name of a key here\":[" + std::to_string(k * 0.25) + "]}";
    many += "]";
    const std::string cases[] = {
        "{\"a\":1,\"b\":[true,false,null],\"c\":{\"d\":\"e\"}}",
        "  [1, -0, 0.5, -12.75e-3, 1e400, 123456789012345678901234567890, 7]  ",
        "\"caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80\"",                      // two, three and four bytes
        "\"bad \xC3 here \xFF and \xE2\x82 cut\"",                              // broken sequences
        "\"esc \\n\\t\\\"\\\\\\/\\u0041\\ud83d\\ude00 \xC3\xA9 after\"",       // escapes mixed with UTF-8
        "{\"k\xC3\xA9y\":\"v\",\"k\\u00e9y\":\"w\"}",                          // the same name twice
        "\"" + std::string(100, 'x') + "\xC3\xA9" + std::string(100, 'y') + "\"",
        many,
        "[1,]",
        "{\"a\" 1}",
        "\xC3\xA9",
        "\"\x01\"",
        "[1] x",
        "",
    };
    for (const std::string& text : cases) {
        std::string viaBytes;
        try {
            ctx.global().set("v", ctx.parseJson(text));
            viaBytes = ctx.eval("JSON.stringify(v)").toString();
        } catch (const js::Error&) {
            viaBytes = "error";
        }
        ctx.global().set("t", ctx.str(text));
        const std::string viaString =
            ctx.eval("(() => { try { return JSON.stringify(JSON.parse(t)); } catch (e) { return e instanceof SyntaxError ? 'error' : 'other'; } })()")
                .toString();
        CHECK_EQ(viaBytes, viaString);
    }

    // A string kept as bytes (Latin-1) is read as bytes.
    static const char latin[] = "{\"k\xE9y\":\"v\xE9\xFF\",\"a\":[1,2.5,-0],\"s\":\"\\u00e9\\n\"}";
    const std::size_t n = sizeof latin - 1 + 3000;
    js::Value narrow = ctx.strFill8(n, [](std::uint8_t* b) {
        std::memcpy(b, latin, sizeof latin - 1);
        std::memset(b + sizeof latin - 1, ' ', 3000);
    });
    ctx.global().set("narrow", narrow);
    CHECK_EQ(ctx.eval("JSON.stringify(JSON.parse(narrow))").toString(),
             std::string("{\"k\xC3\xA9y\":\"v\xC3\xA9\xC3\xBF\",\"a\":[1,2.5,0],\"s\":\"\xC3\xA9\\n\"}"));
    CHECK_EQ(ctx.eval("(() => { try { JSON.parse(narrow + 'x'); return 'no'; } catch (e) { return e.name; } })()").toString(),
             std::string("SyntaxError"));

    // A JSON.parse of the program's own is still called.
    ctx.eval("JSON.parse = (s) => 'mine:' + s.length");
    CHECK_EQ(ctx.parseJson("[1]").toString(), std::string("mine:3"));
}

TEST(resizableBufferBytes)
{
    js::Context ctx;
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

TEST(watchedPromiseStaysUnhandled)
{
    js::Context ctx;
    std::vector<js::Value> reported;
    ctx.setUnhandledRejectionHandler([&](const js::Value&, const js::Value& promise) { reported.push_back(promise); });
    ctx.eval("var log = [], settle; const later = new Promise((_, reject) => { settle = reject; });"
             "const list = [Promise.resolve(1), Promise.reject(2), later, Promise.reject(4)]; list[3].catch(() => {});");
    const js::Value list = ctx.eval("list");
    for (std::uint32_t i = 0; i < 4; ++i)
        ctx.watchPromise(list.get(i), ctx.eval("v => log.push('ok ' + v)"), ctx.eval("e => log.push('no ' + e)"));
    ctx.runJobs();
    ctx.eval("settle(3)");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join()").toString(), std::string("ok 1,no 2,no 4,no 3"));
    CHECK_EQ(reported.size(), std::size_t(2));
    ctx.global().set("reported", ctx.array({reported.at(0), reported.at(1)}));
    CHECK(ctx.eval("reported[0] === list[1] && reported[1] === later").toBool());
}

TEST(microtasksInOrder)
{
    js::Context ctx;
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
    CHECK(ctx.eval("new Proxy({}, {})").isProxy());
    CHECK(!ctx.eval("({})").isProxy());
}

TEST(asyncContextFollowsPromiseJobs)
{
    // The value current when a `then` or `await` was made is current again in its job; a job queued with nothing set
    // sees undefined; the host's value around `runJobs` comes back after each job.
    js::Context ctx;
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
    ctx.global().set("context", ctx.asyncContextFunction());
    CHECK_EQ(ctx.eval("var was = []; for (var i = 0; i < 3000; ++i) was.push(context(i) + ',' + context()); context('host'); "
                      "[was[0], was[1], was[2999], was.length].join(' ')").toString(),
             std::string("host,0 0,1 2998,2999 3000"));
    CHECK_EQ(ctx.asyncContext().toString(), std::string("host"));
    CHECK_EQ(ctx.eval("seen.join(' ')").toString(),
             std::string("a:start=a b:start=b a:after-await=a b:after-await=b then=then micro=undefined "
                         "a:after-pending=a b:after-pending=b"));
}

TEST(plainDataIsCopiedByAFunctionOfTheEngine)
{
    js::Context ctx;
    ctx.global().set("clone", ctx.cloneDataFunction());
    CHECK_EQ(ctx.eval("var o = {a: 1, b: [1, 'x', {c: 2.5}, null], d: new Map([[1, {e: 1}]])}; o.o = o; o.f = o.b; var c = clone(o);"
                      "[c !== o, c.o === c, c.f === c.b, c.b !== o.b, JSON.stringify(c.b), c.d.get(1).e, c.d !== o.d].join(' ')").toString(),
             std::string("true true true true [1,\"x\",{\"c\":2.5},null] 1 true"));
    CHECK_EQ(ctx.eval("[clone(1), clone(), clone([, 1]), clone(['a', , 1]), clone(() => 1), clone({get a() { throw 1; }}), clone([1, [Symbol()]])].join(' ')").toString(),
             std::string("      "));
    // More objects than are kept in place, some reached twice.
    CHECK_EQ(ctx.eval("var l = []; for (let i = 0; i < 100; i++) l.push({i, prev: l[i >> 1]}); var m = clone(l), good = 0;"
                      "for (let i = 1; i < 100; i++) good += m[i].i === i && m[i].prev === (i > 1 ? m[i >> 1] : m[0]) && m[i] !== l[i]; good").toInt(), 99);
    CHECK_EQ(ctx.eval("var n = 0; for (let i = 0; i < 20000; i++) n += clone([i, 'x', [i]])[2][0] === i; n").toInt(), 20000);
    // Bytes, with their buffer when there is one, and RegExps.
    CHECK_EQ(ctx.eval("class My extends Uint8Array {} var u = new My([1, 2, 3]); u.x = 1; var c = clone(u); u[0] = 9; [c, c.constructor.name, c.x, c.buffer.byteLength,"
                      "clone(new Float64Array([1.5, NaN])), clone(new BigInt64Array(1)), clone(new Uint8Array()).length].join(' ')").toString(),
             std::string("1,2,3 Uint8Array  3 1.5,NaN 0 0"));
    CHECK_EQ(ctx.eval("var b = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]).buffer, o = {b, v: new Uint16Array(b, 2, 2), w: new Uint8Array(b, 1)}, c = clone(o); new Uint8Array(b).fill(0);"
                      "[c.b !== b, c.v.buffer === c.b, c.w.buffer === c.b, c.v.byteOffset, c.v, c.w, c.b.byteLength, clone(new ArrayBuffer(0)).byteLength].join(' ')").toString(),
             std::string("true true true 2 1027,1541 2,3,4,5,6,7,8 8 0"));
    CHECK_EQ(ctx.eval("b = new Uint8Array(4); b.buffer.transfer(); [clone(b), clone(b.buffer), clone(new Uint8Array(new ArrayBuffer(2, {maxByteLength: 4})))].join(' ')").toString(),
             std::string("  "));
    CHECK_EQ(ctx.eval("var r = /a(b)/gi; r.lastIndex = 3; r.x = 1; var c = clone([r, r]); [c[0] !== r, c[0] === c[1], c[0], c[0].lastIndex, c[0].x, 'xAB'.replace(c[0], '$1')].join(' ')").toString(),
             std::string("true true /a(b)/gi 0  xB"));
}

TEST(shortTextAndBytesByFunctionsOfTheEngine)
{
    js::Context ctx;
    ctx.global().set("B", ctx.bytesFunctions());
    ctx.eval("var ab, gb; class My extends Uint8Array {} var P = My.prototype, show = (v) => v === undefined ? '-' : v instanceof My ? 'My' + [...v] : String(v);"
             "var u = B.encode('hello, hello', P);");
    const auto all = [&](const char* calls) { return ctx.eval(std::string("[") + calls + "].map(show).join(' ')").toString(); };
    CHECK_EQ(all("B.make(3, P), B.make(0, P), B.make(-1, P), B.make(1.5, P), B.make(65537, P), B.make(3), B.make(), B.make('3', P)"),
             std::string("My0,0,0 My - - - - - -"));
    CHECK_EQ(all("B.encode('', P), B.encode('ab', P), B.encode('abcdefghijk', P), B.encode('\\u00e9', P), B.encode('abcdefghijk\\u0100', P), B.encode(1, P), "
                 "B.encode('x'.repeat(256), P).length, B.encode('x'.repeat(65537), P), B.encode('a')"),
             std::string("My My97,98 My97,98,99,100,101,102,103,104,105,106,107 - - - 256 - -"));
    // Longer text, kept as units or (from 1,024) as bytes, joined or not yet.
    CHECK_EQ(all("[257, 1023, 1024, 5000].map((n) => { const s = 'abcdefg'.repeat(n).slice(0, n), b = B.encode(s, P), t = B.text(b, 0, n), c = new Uint8Array(n + 1); const w = B.write(t, c, 1, n);"
                 "return [B.size(s), b.length, t === s, t.length, w, c[n] === s.charCodeAt(n - 1), B.size(s + '\u20ac') === undefined || B.size(s.slice(1) + '\u00e9'), B.encode((s + '\u00e9').slice(1), P), B.text(b.fill(200, n - 1), 0, n)] })"),
             std::string("257,257,true,257,257,true,true,,,1023,1023,true,1023,1023,true,true,,,1024,1024,true,1024,1024,true,true,,,5000,5000,true,5000,5000,true,true,,"));
    CHECK_EQ(all("B.size(''), B.size('abc'), B.size('\\u00e9\\u20acx'), B.size('\\ud800'), B.size({}), B.size('\\u00e9'.repeat(256)), B.size('a\\u20ac'.repeat(20000)), B.size('a'.repeat(30000) + '\\udc00')"), std::string("0 3 6 - - 512 80000 -"));
    CHECK_EQ(all("B.view(u, 1, 3, P), B.view(u, 12, 0, P), B.view(u, 12, 1, P), B.view(u, -1, 1, P), B.view([1], 0, 1, P), B.view(new Int8Array(2), 0, 1, P), "
                 "B.view(B.view(u, 2, 5, P), 1, 2, P), B.view(u, 0, 1)"),
             std::string("My101,108,108 My - - - - My108,111 -"));
    CHECK_EQ(all("(ab = new ArrayBuffer(4), new Uint8Array(ab).set([1, 2, 3, 4]), B.view(ab, 1, 2, P)), B.view(ab, 4, 0, P), B.view(ab, 2, 3, P), B.view(ab, 0, 1), B.view(ab, 1, 2, P).buffer === ab, "
                 "B.view(new ArrayBuffer(2, {maxByteLength: 4}), 0, 1, P), (gb = new ArrayBuffer(4), gb.transfer(), B.view(gb, 0, 0, P)), B.view(new SharedArrayBuffer(2), 0, 2, P)"),
             std::string("My2,3 My - - true - - My0,0"));
    CHECK_EQ(ctx.eval("var v = B.view(u, 0, 5, P); v[0] = 74; [u[0], v.buffer === u.buffer, v.byteOffset, B.view(u, 7, 1, P).byteOffset].join()").toString(),
             std::string("74,true,0,7"));
    CHECK_EQ(all("B.write('ab', u, 1, 2), B.write('ab', u, 1, 1), B.write('ab', u, 11, 1), B.write('ab', u, 13, 0), B.write('\\u0100', u, 0, 9), B.write('ab', {}, 0, 9), B.write('ab', u, 0, 13), B.text(u, 0, 12)"),
             std::string("2 - - - - - - Jablo, hello"));
    CHECK_EQ(all("B.text(u, 0, 0), B.text(u, 11, 12), B.text(u, 0, 13), B.text(u, 5, 4), B.text(new Uint8Array([65, 200]), 0, 2), B.text(new Uint8Array([65, 200]), 0, 1)"),
             std::string(" o - - - A"));
    CHECK_EQ(all("B.find(u, 'lo', 0), B.find(u, 'lo', 4), B.find(u, 'o', 11), B.find(u, 'o', 12), B.find(u, 'o', 13), B.find(u, 'lox', 0), B.find(u, '', 0), B.find(new Uint8Array(1025), 'a', 0)"),
             std::string("3 10 11 -1 - -1 - -"));
    CHECK_EQ(all("(u = B.encode('hello, hello', P), B.copy(u, 5, u, 0, 4)), B.copy(u, 12, u, 12, 0), B.copy(u, 0, u, 9, 4), B.copy(u, 9, u, 0, 4), B.copy(u, 13, u, 0, 0), "
                 "B.copy(u, 0, [1], 0, 1), B.copy(u, -1, u, 0, 1), B.copy(u, 0, u, 0), B.text(u, 0, 12)"),
             std::string("4 0 - - - - - - hellohellllo"));
    CHECK_EQ(all("B.latin1(new Uint8Array([65, 200]), 0, 2), B.latin1(new Uint8Array(300).fill(233), 0, 300) === '\\u00e9'.repeat(300), B.latin1(new Uint8Array(2000).fill(233), 1, 1999) === '\\u00e9'.repeat(1998)"),
             std::string("A\u00c8 true true"));
    CHECK_EQ(all("(u = new Uint8Array(5), B.hex('00fFa1', u, 1, 4)), String(u), B.hex('0102030405', u, 3, 2), String(u), B.hex('01zz', u, 0, 5), B.hex('012', u, 0, 5), B.hex('0', u, 0, 5), B.hex('', u, 5, 0), B.hex('01', u, 5, 1), "
                 "B.hex(1, u, 0, 1), B.hex('0'.repeat(258), new Uint8Array(200), 0, 200), B.hex('\\u0130\\u0131', u, 0, 5), u[0]"),
             std::string("3 0,0,255,161,0 2 0,0,255,1,2 1 1 0 0 - - - 1 1"));
    CHECK_EQ(all("(u = new Uint8Array(9), B.store(u, 0, -2n, false, false)), String(u), B.store(u, 0, 258n, true, true), String(u), B.store(u, 0, -1n, true, true), B.store(u, 0, 2n ** 63n, false, false), B.store(u, 0, -(2n ** 63n), false, true), String(u), "
                 "B.store(u, 0, 2n ** 64n, true, true), B.store(u, 0, 2n ** 64n - 1n, true, true), u[0], B.store(u, 0, -(2n ** 63n) - 1n, false, true), B.store(u, 1, 0n), u[1], B.store(u, -1, 0n), B.store(u, 2, 0n), B.store(u, 0, 1), B.store({}, 0, 0n)"),
             std::string("8 254,255,255,255,255,255,255,255,0 8 0,0,0,0,0,0,1,2,0 - - 8 128,0,0,0,0,0,0,0,0 - 8 255 - 9 0 - - - -"));
    CHECK_EQ(all("(u = new Uint8Array([9, 0, 0, 0, 0, 0, 0, 1, 2]), B.load(u, 1, false, true)), B.load(u, 0, false, false), B.load(u, 2, false, false), B.load(u.fill(255), 0, false, false), B.load(u, 1, true, false), "
                 "B.load([1], 0, false, false), B.load(new Uint8Array(3), 0, false, false)"),
             std::string("258 72057594037927945 - -1 18446744073709551615 - -"));
    CHECK_EQ(all("B.order(new Uint8Array([1, 200]), new Uint8Array([1, 3])), B.order(new Uint8Array([1]), new Uint8Array([1, 0])), B.order(new Uint8Array([2, 0]), new Uint8Array([2])), "
                 "B.order(u, u), B.order(new Uint8Array(0), new Uint8Array(0)), B.order([1], u), B.same(new Uint8Array([1, 2]), new Uint8Array([1, 2])), B.same(new Uint8Array([1, 2]), new Uint8Array([3, 2])), "
                 "B.same(new Uint8Array(1), new Uint8Array(2)), B.same(u, [1])"),
             std::string("1 -1 1 0 0 - true false - -"));
    CHECK_EQ(all("(u = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]), B.swap(u, 2)), String(u), B.swap(u, 4), String(u), B.swap(u, 8), String(u), B.swap(u, 3), B.swap(new Uint8Array(6), 4), B.swap([1, 2], 2), "
                 "B.fill(u, 1, 7, 'abc'), String(u), B.fill(u, 0, 2, 'xyz'), String(u), B.fill(u, 0, 9, 'x'), B.fill(u, 3, 2, 'x'), B.fill(u, 0, 8, ''), B.fill(u, 0, 8, '\u00e9'), B.fill(u, 8, 8, 'x')"),
             std::string("true 2,1,4,3,6,5,8,7 true 3,4,1,2,7,8,5,6 true 6,5,8,7,2,1,4,3 - - - true 6,97,98,99,97,98,99,3 true 120,121,98,99,97,98,99,3 - - - - true"));
    CHECK_EQ(ctx.eval("var gone = new Uint8Array(4), moved = gone.buffer.transfer(); [B.view(gone, 0, 0, P), B.text(gone, 0, 0), B.write('', gone, 0, 0)].map(show).join(' ')").toString(),
             std::string("- - -"));
    CHECK_EQ(ctx.eval("var n = 0; for (let i = 0; i < 30000; i++) { const b = B.encode('key' + i, P), c = B.make(9, P); B.write('ab', c, i % 7, 2);"
                      "n += B.text(b, 3, b.length) == i && B.view(c, i % 7, 2, P)[1] === 98 && B.size('key') === 3 && B.find(b, 'y', 0) === 2 && B.copy(c, 0, b, 1, 3) === 3 && c[2] === b[3] && B.load(c, 1, true, false) > 0n; } n").toInt(), 30000);
}

TEST(aClassTheHostMadeCallableIsAnOldConstructorFunction)
{
    js::Context ctx;
    ctx.global().set("K", ctx.kindFunctions());
    CHECK_EQ(ctx.eval("class A { #p = 1; f = 2; constructor(x) { this.x = x; this.t = new.target; } get p() { return this.#p; } static s = 5; }"
                      "class B extends A { g = this.f + 1; constructor(x) { super(x + 1); } } class C extends B {} class D extends Map { d = 1; }"
                      "class N {} for (const c of [A, B, C, D]) K.callable(c); K.callable(1); K.callable(Map);"
                      "var out = []; for (const F of [A, B, C]) for (var i = 0; i < 300; ++i) {"
                      "  function S(x) { const r = F.call(this, x); this.r = r; } Object.setPrototypeOf(S.prototype, F.prototype);"
                      "  const s = new S(3), n = F(4), m = {F}.F(5); if (i % 299 == 0)"
                      "    out.push([s.p, s.f, s.x, s.g, s.r, s.t === F, s instanceof S, n.p, n.x, n.constructor === F, m.x].join()); }"
                      "const say = (f) => { try { return f(); } catch (e) { return e.name + ' ' + e.message; } };"
                      "out.push(say(() => N()), say(() => N.call(new N)), say(() => D([[1, 2]]).size), say(() => Reflect.apply(A, new A(1), [2])), say(() => Map())); out.join('; ')").toString(),
             std::string("1,2,3,,,true,true,1,4,true,5; 1,2,3,,,true,true,1,4,true,5; 1,2,4,3,,true,true,1,5,true,6; 1,2,4,3,,true,true,1,5,true,6; "
                         "1,2,4,3,,true,true,1,5,true,6; 1,2,4,3,,true,true,1,5,true,6; TypeError Cannot call a class constructor N without |new|; "
                         "TypeError Cannot call a class constructor N without |new|; 1; TypeError Cannot initialize #p twice on the same object; "
                         "TypeError Constructor Map requires 'new'"));
}

TEST(theKindOfAValueIsToldByTheEngine)
{
    js::Context ctx;
    ctx.global().set("K", ctx.kindFunctions());
    const auto all = [&](const char* values) { return ctx.eval(std::string("[") + values + "].map((v) => K.kind(v)).join(' ')").toString(); };
    CHECK_EQ(all("1, 'a', null, undefined, Symbol(), 2n, {}, Object.create(null), new (class A {}), globalThis, new WeakRef({})"), std::string("0 0 0 0 0 0 0 0 0 0 0"));
    CHECK_EQ(all("[], [1.5], Object.assign([], {length: 4e9}), () => 1, class {}, new Error('x'), Object(true), Object(1), Object('a'), Object(Symbol()), Object(2n)"),
             std::string("1 1 1 2 2 3 4 5 6 7 8"));
    CHECK_EQ(all("new Date(0), /a/, new (class R extends RegExp {})('a'), new Map, new Set, new WeakMap, new WeakSet, Promise.resolve(), new ArrayBuffer(1), "
                 "new Uint8Array(1), new DataView(new ArrayBuffer(1)), new Proxy({}, {}), new Proxy(class {}, {}), new SharedArrayBuffer(1)"),
             std::string("9 10 10 11 12 13 14 15 16 17 18 19 19 23"));
    CHECK_EQ(all("[].values(), 'a'[Symbol.iterator](), [].values().map((x) => x), (function () { return arguments; })(), (function* () {})(), (async function* () {})(), "
                 "new Map().keys(), new Set().values()"),
             std::string("20 20 20 21 22 22 24 25"));
    // A prototype changed, or a name that says something else.
    CHECK_EQ(all("Object.setPrototypeOf(new Date(0), null), Object.setPrototypeOf(new Map, null), Object.create(Date.prototype), Object.create(Error.prototype), "
                 "{[Symbol.toStringTag]: 'Map Iterator'}, new (class M extends Map {}), Map.prototype"),
             std::string("9 11 0 0 0 11 0"));
    CHECK_EQ(ctx.eval("var m = new Map([[1, 'a'], [2, 'b'], [3, 'c']]), e = m.entries(), k = m.keys(), s = new Set([5, 6]).entries(); e.next(); m.delete(2); m.set(4, 'd');"
                      "var show = (v) => { const r = K.rest(v); return r && r.pairs + ':' + r; }; [show(e), show(e), [...e], show(e), show(k), show(m.values()), show(s), show(new Set([7]).values()),"
                      "show([1].values()), show(m), show(1), show(Object.setPrototypeOf(m.keys(), null))].join(' ')").toString(),
             std::string("true:3,c,4,d true:3,c,4,d 3,c,4,d true: false:1,3,4 false:a,c,d true:5,5,6,6 false:7    false:1,3,4"));
    CHECK_EQ(ctx.eval("var t = {}, h = {get() { throw 1; }}, p = new Proxy(t, h), q = Proxy.revocable(() => 1, h); var f = K.target(q.proxy)(); q.revoke();"
                      "[K.target(p) === t, K.handler(p) === h, K.target(t), K.target(1), f, K.target(q.proxy), K.handler(q.proxy), K.kind(q.proxy)].join(' ')").toString(),
             std::string("true true   1   19"));
    CHECK_EQ(ctx.eval("var y = Symbol('y'), a = Object.assign([1, 2], {x: 1, [y]: 2}), o = {b: 1, 7: 2, [y]: 3, a: 4, 3: 5, get c() { throw 1; }}; Object.defineProperty(o, 'h', {value: 1});"
                      "var far = [1]; far[4e9] = 2; far.z = 1; class P { #p = 1; q = 2; }"
                      "[[a], [a, true, true], [a, false, true], [o], [o, true], [o, false, true], [new Uint8Array(2), false, true], [new Uint8Array(2), false, false], [Object('ab'), true, true],"
                      "[Object('ab'), true], [far, false, true], [far, true, true], [new P], [() => 1, true], [new Proxy({}, {})], [5], [{}]].map((v) => { const r = K.names(...v); return r && r.map(String).join(); }).join(' ')").toString(),
             std::string("0,1,x,Symbol(y) length,x,Symbol(y) x,Symbol(y) 3,7,b,a,c,Symbol(y) 3,7,b,a,c,h,Symbol(y) b,a,c,Symbol(y)  0,1 length 0,1,length z length,z q length,name   "));
}

TEST(plainDataIsComparedByTheEngine)
{
    js::Context ctx;
    ctx.global().set("same", ctx.sameDataFunction());
    const auto all = [&](const char* pairs) {
        return ctx.eval(std::string("[") + pairs + "].map(([a, b, s = true]) => same(a, b, s)).join(' ')").toString();
    };
    CHECK_EQ(all("[1, 1], [1, 2], [0, -0], [0, -0, false], [NaN, NaN], [1, '1'], [1, '1', false], ['a', 'a'], ['a', 'b', false], [null, undefined], "
                 "[2n, 2n], [null, {}]"),
             std::string("1 0 0 1 1 0 -1 1 0 0 1 0"));
    CHECK_EQ(all("[[], []], [[1, [2]], [1, [2]]], [[1, [2]], [1, [3]]], [[1], [1, 2]], [[, 1], [, 1]], [{}, {}], [{a: 1, b: 2}, {b: 2, a: 1}], "
                 "[{a: 1, b: 2}, {b: 2, c: 1}], [{a: 1}, {a: 1, b: 1}], [{a: {b: ['x'.repeat(9)]}}, {a: {b: ['xxx'.repeat(3)]}}], [[], {}]"),
             std::string("1 1 0 -1 -1 1 1 0 0 1 -1"));
    CHECK_EQ(all("[{get a() { throw 1; }}, {a: 1}], [{[Symbol.iterator]: 1}, {}], [new Date(0), new Date(0)], [Object.create(null), {}], "
                 "[new (class A {}), {}], [{0: 1}, {0: 1}], [Object.defineProperty({}, 'a', {value: 1}), {a: 1}], [Object.assign([], {a: 1}), []], [Map, Map], [() => 1, () => 1]"),
             std::string("-1 -1 1 0 0 -1 -1 -1 1 -1"));
    // Dates, tables, bytes and objects of a class.
    CHECK_EQ(all("[new Date(1), new Date(2)], [new Date(NaN), new Date(NaN)], [new Date(NaN), new Date(NaN), 2], [new Map([[1, {a: 1}], ['b', 2]]), new Map([['b', 2], [1, {a: 1}]])], [new Map([[1, 2]]), new Map([[1, 3]])], "
                 "[new Map([[1, 2]]), new Map([[2, 2]])], [new Map([[1, 2]]), new Map([['1', 2]]), false], [new Map([[{}, 2]]), new Map([[{}, 2]])], [new Set([1, 'b', 1.5]), new Set(['b', 1.5, 1])], "
                 "[new Set([1]), new Set([2])], [new Set([1]), new Set(['1']), false], [new Set([1]), new Set([1, 2])], [new Set, new Map], [Object.assign(new Map, {a: 1}), new Map], [new (class M extends Map {}), new Map]"),
             std::string("0 1 0 1 0 0 0 -1 1 0 -1 0 -1 -1 -1"));
    CHECK_EQ(ctx.eval("var gone = new Map([[1, 1], [2, 2], [3, 3]]); gone.delete(2); [same(gone, new Map([[3, 3], [1, 1]]), true), same(gone, new Map([[2, 2], [1, 1]]), true)].join(' ')").toString(), std::string("1 0"));
    CHECK_EQ(all("[new Uint8Array([1, 2]), new Uint8Array([1, 2])], [new Uint8Array([1, 2]), new Uint8Array([1, 3])], [new Uint8Array(2), new Uint8Array(3)], [new Uint8Array(0), new Uint8Array(0)], "
                 "[new Uint8Array(2), new Int8Array(2)], [new Float64Array([NaN]), new Float64Array([NaN])], [new Float64Array([0]), new Float64Array([-0])], [new Float64Array(1), new Float64Array(1), false], "
                 "[new Uint8Array(new Uint8Array([0, 1, 2]).buffer, 1), new Uint8Array([1, 2])], [Object.assign(new Uint8Array(1), {a: 1}), new Uint8Array(1)], [new BigInt64Array([5n]), new BigInt64Array([5n])], "
                 "[new Uint8Array([7]).buffer, new Uint8Array([7]).buffer], [new ArrayBuffer(1), new Uint8Array([7]).buffer], [new ArrayBuffer(1), new ArrayBuffer(2)], [new SharedArrayBuffer(1), new SharedArrayBuffer(1)]"),
             std::string("1 0 0 1 -1 1 0 -1 1 -1 1 1 0 0 -1"));
    CHECK_EQ(ctx.eval("class A { constructor(x) { this.x = x; } } class B extends A {} class P extends A { #p = 1; } class T { x = 1; get [Symbol.toStringTag]() { return 'T'; } } var bare = (x) => Object.assign(Object.create(null), {x});"
                      "[same(new A(1), new A(1), true), same(new A(1), new A(2), true), same(new A(1), new B(1), true), same(new A(1), new B(1), false), same(new B([1]), new B([1]), true), same(new P(1), new P(1), true),"
                      "same(new T, new T, true), same(bare(1), bare(1), true), same(bare(1), {x: 1}, true), same(bare(1), {x: 1}, 2), same(new Proxy({}, {}), {}, true)].join(' ')").toString(),
             std::string("1 0 0 -1 1 -1 -1 1 0 -1 -1"));
    CHECK_EQ(all("[{a: 1}, {a: 1, b: undefined}, 2], [{a: undefined}, {b: undefined}, 2], [{a: 1}, {a: 2}, 2], [0, -0, 2], [1, '1', 2], [{a: 1}, {a: 1}, 2], [[1], [1, undefined], 2], [new Set([1]), new Set(['1']), 2]"),
             std::string("-1 -1 0 0 0 1 -1 0"));
    // Loops end at the most levels it goes down; so does deep data.
    CHECK_EQ(ctx.eval("var p = {}; p.p = p; var q = {}; q.p = q; var d = [], e = []; for (let i = 0; i < 1e5; i++) { d = [d]; e = [e]; }"
                      "[same(p, q, true), same(d, e, true), same(p, p, true)].join(' ')").toString(),
             std::string("-1 -1 1"));
    CHECK_EQ(ctx.eval("var n = 0; for (let i = 0; i < 20000; i++) n += same({a: i % 7, b: [1, 'x']}, {a: 3, b: [1, 'x']}, true); n").toInt(), 2857);
}

namespace {

/// A string of `n` characters, each `32 + (i * 7) % 200` (ASCII and Latin-1 above it), kept as bytes when it is long.
js::Value bytesString(js::Context& ctx, std::size_t n)
{
    return ctx.strFill8(n, [n](std::uint8_t* bytes) {
        for (std::size_t i = 0; i < n; ++i)
            bytes[i] = std::uint8_t(32 + (i * 7) % 200);
    });
}

}  // namespace

TEST(stringUtf8IsWrittenPieceByPieceWithNothingMade)
{
    js::Context ctx;
    ctx.global().set("big", bytesString(ctx, 9000));
    // Ropes of bytes and of units, a surrogate pair whose halves are in two pieces, lone surrogates, a long ASCII run.
    ctx.eval("var ascii = ''; for (let i = 0; i < 3000; i++) ascii += String.fromCharCode(97 + i % 26);"
             "var wide = 'caf\\u00e9 \\u20ac \\ud83d\\ude00 '.repeat(300);"
             "var cases = [big + wide + '\\ud83d', '\\ude00' + big, wide + '\\ud83d' + ('\\ude00' + ascii),"
             " ascii + big + ascii, '\\udc00x\\ud800', 'short', '', big, big.slice(1, 18), big.slice(3, 10), big.slice(5, 13), big.slice(13, 14), 'x'.repeat(5000) + '\\u20ac' + 'y'.repeat(4100) + '\\ud83d\\ude00z\\ud800' + 'q'.repeat(9) + '\\udc00abc'];");
    // Every length around the sixteen-unit steps, with one character in `step` above ASCII (two bytes, three, a pair,
    // a lone surrogate), as units and as a rope of two halves.
    ctx.eval("for (const ch of ['\\u00e9', '\\u20ac', '\\ud83d\\ude00', '\\udc00', '\\ud800'])"
             " for (const step of [1, 3, 5, 17, 40])"
             "  for (let n = 0; n < 70; n += (n < 36 ? 1 : 7)) {"
             "   let s = ''; for (let i = 0; i < n; i++) s += i % step == step - 1 ? ch : String.fromCharCode(48 + i % 70);"
             "   cases.push(s, s + 'tail-of-plain-text-0123456789-0123456789' + s);"
             "  }");
    // Text kept as bytes with one character in `step` above ASCII (and runs of them), at every length around the
    // sixteen- and sixty-four-byte blocks; the same text as units; and both with a three-byte character now and then.
    for (const std::size_t step : {1u, 2u, 3u, 6u, 9u, 16u, 33u, 64u, 200u})
        for (std::size_t n = 0; n < 400; n += (n < 100 ? 1 : 37)) {
            const std::string name = "lat" + std::to_string(step) + "_" + std::to_string(n);
            ctx.global().set(name.c_str(), ctx.strFill8(n, [n, step](std::uint8_t* bytes) {
                for (std::size_t i = 0; i < n; ++i)
                    bytes[i] = std::uint8_t(i % step == step - 1 || (i / 50) % 5 == 4 ? 0x80 + (i * 37) % 128 : 33 + i % 90);
            }));
            ctx.eval("cases.push(" + name + ", " + name + ".slice(1), " + name + ".split('').join(''), " + name
                     + ".split('').map((c, i) => i % 29 == 28 ? '\\u4e2d' : c).join(''));");
        }
    const int count = ctx.eval("cases.length").toInt();
    for (int k = 0; k < count; ++k) {
        js::Value v = ctx.eval("cases[" + std::to_string(k) + "]");
        std::string written;
        std::size_t calls = 0;
        const std::size_t length = v.utf8Length();
        CHECK(v.writeUtf8([&](const char* data, std::size_t size) {
            written.append(data, size);
            ++calls;
        }));
        std::vector<char> copy(length + 1, '#');
        CHECK_EQ(v.copyUtf8(copy.data(), length ? length - 1 : 0), length ? length : 0);  // too small: nothing written
        CHECK(copy[0] == '#' || !length);
        CHECK_EQ(v.copyUtf8(copy.data(), length), length);
        CHECK(copy[length] == '#');
        std::vector<char> ascii(v.stringLength() + 1, '#');
        const bool isAscii = v.putAscii(ascii.data());
        CHECK_EQ(isAscii, length == v.stringLength());
        CHECK(ascii.back() == '#');
        const std::string whole = v.toString();  // (joins a rope, so last)
        CHECK(!isAscii || std::string(ascii.data(), length) == whole);
        CHECK_EQ(written, whole);
        CHECK_EQ(length, whole.size());
        CHECK(std::string(copy.data(), length) == whole);
        CHECK(calls >= (whole.size() + 4095) / 4096 / 2);
    }
    // No string: nothing written.
    js::Value n = ctx.eval("42");
    CHECK(!n.writeUtf8([](const char*, std::size_t) {}));
    CHECK_EQ(n.utf8Length(), ~std::size_t(0));
    char room[4];
    CHECK(!n.putAscii(room));
    CHECK_EQ(n.copyUtf8(room, sizeof room), ~std::size_t(0));
}

TEST(jsonIsWrittenToASinkInPieces)
{
    js::Context ctx;
    // Big enough for many flushes; text past ASCII, pairs of surrogates, a toJSON that itself calls JSON.stringify, members
    // left out (undefined, a function) at the boundaries.
    ctx.eval("var rows = []; for (let i = 0; i < 20000; i++) rows.push({ id: i, name: 'caf\\u00e9 \\ud83d\\ude00 ' + i,"
             " skip: undefined, f: function () {}, nested: { a: [i, i + 0.5, null, true], s: 'x'.repeat(i % 50) },"
             " inner: { toJSON() { return JSON.stringify([i]); } } });");
    // At the last row, pieces have gone to the sink already: the text is not made whole first.
    std::size_t calls = 0, callsBeforeLast = 0;
    ctx.global().set("probe", ctx.function("probe", [&](js::CallInfo&) -> js::Value {
        callsBeforeLast = calls;
        return js::Value(0.0);
    }, 0));
    ctx.eval("rows[rows.length - 1].last = { toJSON() { return probe(); } };");
    for (const int indent : {0, 2}) {
        js::Value rows = ctx.eval("rows");
        std::string written;
        std::size_t most = 0;
        calls = 0;
        callsBeforeLast = 0;
        rows.writeJson(
            [&](const char* data, std::size_t size) {
                written.append(data, size);
                ++calls;
                most = std::max(most, size);
            },
            indent);
        CHECK(callsBeforeLast > 20);
        const std::string whole = rows.toJson(indent);
        CHECK(whole.size() > (std::size_t(2) << 20));
        CHECK(written == whole);
        CHECK(calls > 20);
        CHECK(most <= 8192);
    }
    // A JSON.stringify a script put in place: what it makes, in one piece.
    ctx.eval("var saved = JSON.stringify; JSON.stringify = function (v) { return 'replaced:' + saved(v); };");
    std::string replaced;
    ctx.eval("({ a: 1 })").writeJson([&](const char* data, std::size_t size) { replaced.append(data, size); });
    CHECK_EQ(replaced, std::string("replaced:{\"a\":1}"));
    ctx.eval("JSON.stringify = saved;");
    // Nothing for undefined; a primitive as toJson has it; the built-in one makes strings again afterwards.
    std::string none;
    ctx.eval("undefined").writeJson([&](const char* data, std::size_t size) { none.append(data, size); });
    CHECK(none.empty());
    std::string text;
    ctx.eval("'a\\u20ac'").writeJson([&](const char* data, std::size_t size) { text.append(data, size); });
    CHECK_EQ(text, ctx.eval("'a\\u20ac'").toJson());
    CHECK_EQ(ctx.eval("JSON.stringify({ b: [2] })").toString(), std::string("{\"b\":[2]}"));
    // A toJSON that throws: the exception comes out, and the next call is whole.
    ctx.eval("var bad = [1, { toJSON() { throw new Error('no'); } }];");
    bool threw = false;
    try {
        ctx.eval("bad").writeJson([](const char*, std::size_t) {});
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    CHECK_EQ(ctx.eval("JSON.stringify([3])").toString(), std::string("[3]"));
}

TEST(stringKeptAsBytesReadsAsAnyString)
{
    js::Context ctx;
    const std::size_t n = 5000;
    js::Value s = bytesString(ctx, n);
    CHECK(s.isString());
    // Kept as bytes: the length and the bytes are there with no conversion.
    CHECK(s.latin1().data() != nullptr);
    CHECK_EQ(s.latin1().size(), n);
    CHECK_EQ(s.stringLength(), n);
    ctx.global().set("s", s);
    ctx.eval("var twin = ''; for (let i = 0; i < 5000; i++) twin += String.fromCharCode(32 + (i * 7) % 200);");
    CHECK_EQ(ctx.eval("s.length").toInt(), int(n));
    CHECK_EQ(ctx.eval("typeof s").toString(), std::string("string"));
    CHECK(s.latin1().data() != nullptr);  // the length did not widen it
    // UTF-8 with no look at its units: a character from 128 is two bytes.
    const std::string utf8 = s.toString();
    CHECK_EQ(utf8, ctx.eval("twin").toString());
    CHECK(s.latin1().data() != nullptr);
    // A script reads its characters: it is a string as any other, and no longer kept as bytes.
    CHECK(ctx.eval("s === twin").toBool());
    CHECK(s.latin1().data() == nullptr);
    CHECK_EQ(s.units().size(), n);
    CHECK_EQ(s.stringLength(), n);
    CHECK_EQ(s.toString(), utf8);

    // Each way a script can first meet the bytes gives what the UTF-16 twin gives.
    const char* firstLooks[] = {
        "x.charCodeAt(4999) === twin.charCodeAt(4999) && x.charCodeAt(0) === 32",
        "x[1234] === twin[1234]",
        "x.indexOf(twin.slice(3000, 3010)) === twin.indexOf(twin.slice(3000, 3010))",
        "x.slice(100, 4900) === twin.slice(100, 4900)",
        "(x + '!').length === 5001 && (x + '!') === twin + '!'",
        "('<' + x + x).slice(1) === twin + twin",
        "x.split(' ').length === twin.split(' ').length",
        "/\\xE7+/.exec(x).index === /\\xE7+/.exec(twin).index",
        "x.toUpperCase() === twin.toUpperCase()",
        "x < twin + 'a' && !(x < twin) && x <= twin",
        "new Map([[x, 1]]).get(twin) === 1",
        "({ [x]: 7 })[twin] === 7",
        "[...x].length === 5000",
        "JSON.parse(JSON.stringify(x)) === twin",
        "x.substring(4000) === twin.substring(4000)",
        "encodeURIComponent(x) === encodeURIComponent(twin)",
        "x.localeCompare(twin) === 0",
        "x.at(-1) === twin.at(-1)",
        "x.codePointAt(77) === twin.codePointAt(77)",
        "x.startsWith(twin.slice(0, 2000)) && x.endsWith(twin.slice(2000))",
        "x.repeat(2) === twin.repeat(2)",
        "x.padEnd(5010, '-') === twin.padEnd(5010, '-')",
        "x.trim().length === twin.trim().length",
        "`${x}` === twin",
        "String(x) === twin && x.valueOf() === twin && Object(x).length === 5000",
        "x.replace(/a/g, 'b') === twin.replace(/a/g, 'b')",
        "x == twin",
        "(function (a) { let t = 0; for (let i = 0; i < a.length; i++) t += a.charCodeAt(i); return t; })(x) === "
        "(function (a) { let t = 0; for (let i = 0; i < a.length; i++) t += a.charCodeAt(i); return t; })(twin)",
    };
    for (const char* look : firstLooks) {
        js::Value x = bytesString(ctx, n);
        CHECK(x.latin1().data() != nullptr);
        ctx.global().set("x", x);
        if (!ctx.eval(look).toBool())
            tst::fail(__FILE__, __LINE__, std::string("a string kept as bytes differs in: ") + look);
        // Whatever the look was, the string is still the same text.
        CHECK(ctx.eval("x === twin").toBool());
    }
    // Compiled code: the same loop run hot over strings that arrive as bytes.
    ctx.eval("function sum(a) { let t = 0; for (let i = 0; i < a.length; i++) t += a.charCodeAt(i); return t; }"
             "var want = 0; for (let k = 0; k < 300; k++) want = sum(twin);");
    for (int round = 0; round < 50; ++round) {
        ctx.global().set("x", bytesString(ctx, n));
        CHECK(ctx.eval("sum(x) === want").toBool());
    }
}

TEST(stringKeptAsBytesShortAndFreed)
{
    js::Context ctx;
    // A short one is a string as any other from the start.
    js::Value small = ctx.strFill8(5, [](std::uint8_t* b) { std::memcpy(b, "h\xE9llo", 5); });
    CHECK(small.latin1().data() == nullptr);
    CHECK_EQ(small.toString(), std::string("h\xC3\xA9llo"));
    CHECK_EQ(ctx.strFill8(0, [](std::uint8_t*) {}).toString(), std::string());
    CHECK_EQ(ctx.strFill8(1023, [](std::uint8_t* b) { std::memset(b, 'a', 1023); }).units().size(), std::size_t(1023));

    // The heap is the same after a million made and dropped, half of them widened before they go.
    ctx.global().set("make", ctx.function("make", [&ctx](js::CallInfo&) -> js::Value { return bytesString(ctx, 3000); }, 0));
    ctx.eval("var keep = 0; for (let i = 0; i < 100000; i++) { const s = make(); if (i & 1) keep += s.charCodeAt(5); else keep += s.length; }");
    ctx.collectGarbage();
    const auto mid = ctx.stats();
    ctx.eval("for (let i = 0; i < 900000; i++) { const s = make(); if (i & 1) keep += s.charCodeAt(5); else keep += s.length; }");
    ctx.collectGarbage();
    const auto end = ctx.stats();
    CHECK_EQ(end.liveObjects, mid.liveObjects);
    CHECK_EQ(end.liveStrings, mid.liveStrings);
    CHECK_EQ(end.heapBytes, mid.heapBytes);
    // A memory limit counts the bytes, and the units when it is widened.
    js::Context::Options options;
    options.memoryLimit = 64 << 20;
    js::Context small64(options);
    CHECK_THROWS(small64.strFill8(std::size_t(80) << 20, [](std::uint8_t*) {}), script::ErrorCode::OutOfMemory);
}

TEST(aFunctionOfNumbers)
{
    struct Seen
    {
        std::size_t count = 0;
        int released = 0;
    } seen;
    {
        js::Context ctx;
        const auto sum = [](void* data, const double* args, std::size_t count) -> double {
            static_cast<Seen*>(data)->count = count;
            double total = 0;
            for (std::size_t i = 0; i < count; ++i)
                total += args[i] == args[i] ? args[i] : 1000;  // a missing argument is NaN
            return total;
        };
        ctx.global().set("sum", ctx.numberFunction("sum", sum, &seen, 2, true,
                                                   [](void* data) { ++static_cast<Seen*>(data)->released; }));
        CHECK_EQ(ctx.eval("sum(1, 2.5)").toDouble(), 3.5);
        CHECK_EQ(seen.count, std::size_t(2));
        CHECK_EQ(ctx.eval("sum('4', { valueOf() { return 6; } }, true)").toDouble(), 11.0);
        CHECK_EQ(seen.count, std::size_t(3));
        CHECK_EQ(ctx.eval("sum(5)").toDouble(), 1005.0);
        CHECK_EQ(seen.count, std::size_t(2));
        CHECK_EQ(ctx.eval("sum.name + sum.length").toString(), std::string("sum2"));
        const auto same = [](void*, const double* args, std::size_t) -> double { return args[0]; };
        ctx.global().set("same", ctx.numberFunction("same", same, nullptr, 1));
        CHECK(ctx.eval("Object.is(same(-0), -0) && Object.is(same(), NaN) && same(2 ** 40 + 0.5) === 2 ** 40 + 0.5").toBool());
        // What the conversion of an argument throws, and what the function throws, reach the program.
        CHECK_EQ(ctx.eval("try { sum({ valueOf() { throw new RangeError('no'); } }); } catch (e) { e.name + e.message }").toString(),
                 std::string("RangeErrorno"));
        const auto fails = [](void*, const double*, std::size_t) -> double { throw js::Error(js::ErrorCode::TypeError, "not this"); };
        ctx.global().set("fails", ctx.numberFunction("fails", fails, nullptr, 0, false));
        CHECK_EQ(ctx.eval("try { fails(); } catch (e) { e.name + ':' + e.message }").toString(), std::string("TypeError:not this"));
        const auto nothing = [](void*, const double*, std::size_t) -> double { return 7; };
        ctx.global().set("nothing", ctx.numberFunction("nothing", nothing, nullptr, 0, false));
        CHECK(ctx.eval("nothing() === undefined").toBool());
        CHECK_EQ(seen.released, 0);
    }
    CHECK_EQ(seen.released, 1);
}

// What `aFunctionsSecondWayIn` counts: calls of each way, and the C function's `busy`.
int gSlow = 0, gFast = 0, gAsked = 0, gBusy = 0;
int plainC(int a, double b, const char* p) { ++gFast; return a + int(b) + p[0]; }

TEST(aFunctionsSecondWayIn)
{
    using Entry = js::Context::NumberEntry;
    js::Context ctx;
    // Fails for a negative number without doing anything: the ordinary way is called then, once for each call.
    const auto entry = [](void* data, Entry& out) {
        ++gAsked;
        out.call = [](void*, std::uint64_t* slots) {
            if (std::int32_t(slots[0]) < 0)
                return 1;
            ++gFast;
            float f;
            std::memcpy(&f, &slots[1], 4);
            const double r = double(std::int32_t(slots[0])) + double(f);
            std::memcpy(slots, &r, 8);
            return 0;
        };
        out.target = data;
        out.count = 2;
        out.params[0] = Entry::Int32;
        out.params[1] = Entry::Float;
        out.result = Entry::Double;
        return true;
    };
    ctx.global().set("add", ctx.numberFunction("add", [](void*, const double* a, std::size_t) {
        ++gSlow;
        if (a[0] == -5)
            throw js::Error(js::ErrorCode::RangeError, "five");
        return a[0] + a[1];
    }, nullptr, 2, true, nullptr, entry));
    ctx.eval("function run(n, from) { let s = 0; for (let i = 0; i < n; i++) s += add(i + from, 0.5); return s; }");
    CHECK_EQ(ctx.eval("let t = 0; for (let k = 0; k < 20; k++) t += run(1000, 0); t").toDouble(), 20 * (499500.0 + 500));
    CHECK_EQ(gSlow + gFast, 20000);
#if defined(__aarch64__) || defined(_M_ARM64)
    CHECK(gAsked <= 1);
#endif
    gSlow = gFast = 0;
    CHECK_EQ(ctx.eval("run(10, -4)").toDouble(), 10.0);
    CHECK_EQ(gSlow + gFast, 10);
    CHECK_EQ(ctx.eval("try { run(10, -8); } catch (e) { e.name + e.message }").toString(), std::string("RangeErrorfive"));
    CHECK_EQ(ctx.eval("add('4', { valueOf() { return 6; } })").toDouble(), 10.0);

    // A C function that compiled code calls itself, and leaves alone while `busy` is not 0.
    static const char text[] = "A";
    gSlow = gFast = 0;
    js::Value f = ctx.function("plain", [](js::CallInfo& ci) -> js::Value {
        ++gSlow;
        const int r = plainC(ci.arg(0).toInt(), ci.arg(1).toDouble(), text);
        --gFast;
        return js::Value(r);
    }, 3);
    ctx.numberEntry(f, nullptr, [](void*, Entry& out) {
        out.function = reinterpret_cast<void*>(&plainC);
        out.busy = &gBusy;
        out.count = 3;
        out.params[0] = Entry::Int32;
        out.params[1] = Entry::Double;
        out.params[2] = Entry::Address;
        out.result = Entry::Int32;
        return true;
    });
    ctx.global().set("plain", f);
    ctx.global().set("at", js::Value(double(reinterpret_cast<std::uintptr_t>(text))));
    ctx.eval("function runPlain(n) { let s = 0; for (let i = 0; i < n; i++) s += plain(-i, 2.75, at); return s; }");
    for (int busy : {0, 1, 0}) {
        gBusy = busy;
        gSlow = gFast = 0;
        CHECK_EQ(ctx.eval("runPlain(20000)").toDouble(), 20000 * 67.0 - 199990000.0);
        CHECK_EQ(gSlow + gFast, 20000);
        if (busy)
            CHECK_EQ(gFast, 0);
    }
    bool refused = false;
    try {
        ctx.numberEntry(ctx.eval("Math.max"), nullptr, entry);
    } catch (const js::Error&) {
        refused = true;
    }
    CHECK(refused);
}

// The quick way of `aFunctionWithAQuickWay`: what it gives says what it saw. It counts its calls, and those it leaves.
int gQuick = 0, gLeft = 0;
std::uint64_t quickLook(const js::Context::QuickCall& call)
{
    ++gQuick;
    std::uint8_t* data;
    std::size_t size;
    double number;
    const char16_t* units;
    const char* bytes;
    if (call.bytes(0, data, size)) {
        double sum = 0;
        for (std::size_t i = 0; i < size; ++i)
            sum += data[i];
        return call.number(sum);
    }
    if (call.number(0, number))
        return number < 0 ? call.undefined() : call.bigUint64(std::uint64_t(number));
    if (call.text(0, units, bytes, size) && size)
        return call.isTrue(1) ? call.argument(0) : call.number(bytes ? static_cast<unsigned char>(bytes[size - 1]) : units[size - 1]);
    if (call.isUndefined(0))
        return call.boolean(call.size() == 0);
    ++gLeft;
    return 0;
}

TEST(aFunctionWithAQuickWay)
{
    js::Context ctx;
    int slow = 0;
    js::Value f = ctx.function("look", [&](js::CallInfo& ci) -> js::Value {
        ++slow;
        return ctx.str("slow " + ci.arg(0).toString());
    }, 2);
    ctx.quick<quickLook>(f);
    ctx.global().set("look", f);
    const auto run = [&](const char* arg, const char* body) {
        gQuick = gLeft = slow = 0;
        return ctx.eval(std::string("(a => { let v; for (let i = 0; i < 20000; i++) v = ") + body + "; return typeof v + ' ' + String(v); })(" + arg + ")").toString();
    };
    CHECK_EQ(run("new Uint8Array([1, 2, 250])", "look(a)"), std::string("number 253"));
    CHECK(gQuick > 10000 && slow + gQuick == 20000);
    CHECK_EQ(run("new Uint16Array([1, 256]).buffer", "look(a)"), std::string("number 2"));
    CHECK_EQ(run("new DataView(new Uint8Array([1, 2, 3, 4]).buffer, 1, 2)", "look(a)"), std::string("number 5"));
    CHECK_EQ(run("(b => (b.transfer(), b))(new ArrayBuffer(8))", "look(a)"), std::string("number 0"));
    CHECK_EQ(run("9007199254740991", "look(a)"), std::string("bigint 9007199254740991"));
    CHECK_EQ(run("-1", "look(a)"), std::string("undefined undefined"));
    CHECK_EQ(run("\"ab\"", "look(a)"), std::string("number 98"));
    CHECK_EQ(run("\"\\u0416\"", "look(a)"), std::string("number 1046"));
    CHECK_EQ(run("\"x\".repeat(5000)", "look(a)"), std::string("number 120"));
    CHECK_EQ(run("\"ab\"", "look(a, true)"), std::string("string ab"));
    CHECK_EQ(run("undefined", "look(a)"), std::string("boolean false"));
    CHECK_EQ(run("undefined", "look()"), std::string("boolean true"));
    // What it leaves goes to the function itself.
    CHECK_EQ(run("null", "look(a)"), std::string("string slow null"));
    CHECK(gLeft > 0 && gLeft == gQuick && slow == 20000);
    bool refused = false;
    try {
        ctx.quick<quickLook>(ctx.eval("Math.max"));
    } catch (const js::Error&) {
        refused = true;
    }
    CHECK(refused);
}

// What `aFunctionThatFails` counts, and the int its C function sets.
int gFailed = 0, gRuns = 0, gThrown = 0;
double quotientC(int a, int b, float c)
{
    ++gRuns;
    if (!b) {
        gFailed = 1;
        return 0;
    }
    return a / b + double(c);
}
bool oddC(int a) { return (a & 1) != 0; }
void noteC(int a) { gRuns += a & 1; }

TEST(aFunctionThatFails)
{
    // Called from the code of every tier, between values that live across the call: each failure throws once, and the C
    // function has run once for each call.
    using Entry = js::Context::NumberEntry;
    js::Context ctx;
    const auto native = [](js::CallInfo& ci) -> js::Value {
        if (gFailed) {
            gFailed = 0;
            ++gThrown;
            throw js::Error(js::ErrorCode::RangeError, "no quotient");
        }
        const double r = quotientC(ci.arg(0).toInt(), ci.arg(1).toInt(), float(ci.arg(2).toDouble()));
        if (std::exchange(gFailed, 0)) {
            ++gThrown;
            throw js::Error(js::ErrorCode::RangeError, "no quotient");
        }
        return js::Value(r);
    };
    js::Value quotient = ctx.function("quotient", native, 3);
    ctx.numberEntry(quotient, nullptr, [](void*, Entry& out) {
        out.function = reinterpret_cast<void*>(&quotientC);
        out.failed = &gFailed;
        out.count = 3;
        out.params[0] = out.params[1] = Entry::Int32;
        out.params[2] = Entry::Float;
        out.result = Entry::Double;
        return true;
    });
    js::Value odd = ctx.function("odd", [](js::CallInfo& ci) -> js::Value { return js::Value(oddC(ci.arg(0).toInt())); }, 1);
    ctx.numberEntry(odd, nullptr, [](void*, Entry& out) {
        out.function = reinterpret_cast<void*>(&oddC);
        out.count = 1;
        out.params[0] = Entry::Int32;
        out.result = Entry::Bool;
        return true;
    });
    js::Value note = ctx.function("note", [](js::CallInfo& ci) -> js::Value { noteC(ci.arg(0).toInt()); return js::Value::undefined(); }, 1);
    ctx.numberEntry(note, nullptr, [](void*, Entry& out) {
        out.function = reinterpret_cast<void*>(&noteC);
        out.count = 1;
        out.params[0] = Entry::Int32;
        return true;
    });
    ctx.global().set("quotient", quotient);
    ctx.global().set("odd", odd);
    ctx.global().set("note", note);
    ctx.eval("function run(n, every) { let a = 1, x = 0.5, bad = 0, odds = 0, none = 0; for (let i = 0; i < n; i++) {"
             "  try { x = x * 0.5 + quotient(i, i % every ? 3 : 0, 0.25); a = (a * 5 + i) | 0; } catch (e) { bad++; a ^= 1; }"
             "  if (odd(i)) odds++; if (note(i) === undefined) none++; }"
             "  return [a, x.toFixed(3), bad, odds, none].join(); }");
    gRuns = gThrown = 0;
    const std::string first = ctx.eval("run(300000, 1e9)").toString();  // (it fails at the first)
    CHECK_EQ(gRuns, 450000);
    CHECK_EQ(gThrown, 1);
    CHECK_EQ(first.substr(first.find(',') + 1), std::string("199998.214,1,150000,300000"));
    gRuns = gThrown = 0;
    const std::string often = ctx.eval("run(300000, 1000)").toString();
    CHECK_EQ(gRuns, 450000);
    CHECK_EQ(gThrown, 300);
    CHECK_EQ(often, ctx.eval("function plain(n, every) { let a = 1, x = 0.5, bad = 0; for (let i = 0; i < n; i++) {"
                             "  if (i % every) { x = x * 0.5 + Math.trunc(i / 3) + 0.25; a = (a * 5 + i) | 0; } else { bad++; a ^= 1; } }"
                             "  return [a, x.toFixed(3), bad, n / 2, n].join(); } plain(300000, 1000)").toString());
}

TEST(numberFunctionDataReleasedWhileTheCellsAreThere)
{
    // At the end of the context the data of a number function goes while every cell is still there, as the captured
    // values of a host function do: it can let go of what it holds (AddressSanitizer saw a freed cell before).
    struct Held
    {
        std::vector<js::Value> made;
        int released = 0;
    };
    Held held;
    {
        js::Context ctx;
        const auto get = [](void*, const double*, std::size_t) { return 1.0; };
        // Cells of one kind, made one after the other: the held ones before and after the one that holds them.
        std::vector<js::Value> made;
        for (int i = 0; i < 8; ++i)
            made.push_back(ctx.numberFunction("made", get, nullptr, 0));
        ctx.global().set("get", ctx.numberFunction("get", get, &held, 0, true, [](void* data) {
            Held& h = *static_cast<Held*>(data);
            h.made.clear();
            ++h.released;
        }));
        for (int i = 0; i < 8; ++i)
            made.push_back(ctx.numberFunction("made", get, nullptr, 0));
        held.made = std::move(made);
    }
    CHECK_EQ(held.released, 1);
}

TEST(typedArraySetBetweenIntegerKindsOfOneWidth)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("const a = new Int8Array([-1, 2, -128, 127]); const b = new Uint8Array(6); b.set(a, 1); b.join()").toString(),
             std::string("0,255,2,128,127,0"));
    CHECK_EQ(ctx.eval("const c = new Uint32Array([0xffffffff, 7]); const d = new Int32Array(2); d.set(c); d.join()").toString(),
             std::string("-1,7"));
    CHECK_EQ(ctx.eval("const e = new Int8Array([-1, 5]); const f = new Uint8ClampedArray(2); f.set(e); f.join()").toString(),
             std::string("0,5"));
    CHECK_EQ(ctx.eval("const g = new Uint8Array([200, 5]); const h = new Uint8ClampedArray(2); h.set(g); h.join()").toString(),
             std::string("200,5"));
    CHECK_EQ(ctx.eval("const i = new Uint8Array([1, 2, 3, 4]); new Int8Array(i.buffer, 1).set(i.subarray(0, 3)); i.join()").toString(),
             std::string("1,1,2,3"));
    CHECK_EQ(ctx.eval("const j = new Float32Array([1.5, -2]); const k = new Int32Array(2); k.set(j); k.join()").toString(),
             std::string("1,-2"));
}

TEST(aCallWithAnArrayOfArgumentsAsWithAVector)
{
    js::Context ctx;
    const js::Value f = ctx.eval("(function (...a) { return a.length + ':' + a.join(','); })", "<test>");
    const js::Value args[3] = {js::Value(1), ctx.str("two"), js::Value(true)};
    CHECK_EQ(f.call(args, 3).toString(), std::string("3:1,two,true"));
    CHECK_EQ(f.call(args, 0).toString(), std::string("0:"));
    std::vector<js::Value> many;
    for (int i = 0; i < 12; ++i)
        many.push_back(js::Value(i));
    CHECK_EQ(f.call(many.data(), many.size()).toString(), f.call(many).toString());
    const js::Value thrower = ctx.eval("(function () { throw new RangeError('no'); })", "<test>");
    bool threw = false;
    try {
        thrower.call(args, 1);
    } catch (const js::Exception&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(dataTextRowsAndElementsInOneCall)
{
    // What a native that makes many rows uses: text that is data (`Context::text`), an array and an object made in one
    // call, and the elements of an array read in one call.
    js::Context ctx;
    js::Value global = ctx.global();
    global.set("row", ctx.function("row", [&ctx](js::CallInfo& ci) -> js::Value {
        const js::Value keys[3] = {ctx.str("id"), ctx.str("name"), ctx.str("id")};  // a name given twice: the last wins
        const js::Value cells[3] = {js::Value(1), ctx.text(ci.arg(0).toString()), js::Value(7.5)};
        return ctx.array({ctx.object(keys, cells, 3), ctx.array(cells, 3), ctx.object(nullptr, nullptr, 0), ctx.array(cells, 0)});
    }, 1));
    global.set("sum", ctx.function("sum", [](js::CallInfo& ci) -> js::Value {
        js::Value few[4];
        const std::uint32_t n = ci.arg(0).elements(few, 4);
        double total = n * 1000.0;
        for (std::uint32_t i = 0; i < n && i < 4; ++i)
            total += few[i].isNumber() ? few[i].toDouble() : few[i].isUndefined() ? 100 : few[i].isString() ? 10 : 0;
        return js::Value(total + (ci.arg(0).isArray() ? ci.arg(0).get(std::uint32_t(0)).isUndefined() ? 0.5 : 0 : 0.25));
    }, 1));
    const char* program = R"js((function () {
        const out = [];
        for (const text of ['', 'a', 'short text', 'héllo 世界', 'x'.repeat(40), 'x'.repeat(5000)]) {
            const [o, a, emptyObject, emptyArray] = row(text);
            out.push([o.id, o.name === text, typeof o.name, o.name.length, Object.keys(o).join(), a.length, a[1] === text, a[2],
                      Object.keys(emptyObject).length, emptyArray.length, o.name + '!' === text + '!', ({ [o.name]: 1 })[text]].join(':'));
        }
        const holes = [1, , 3]; const long = [1, 2, 3, 4, 5, 6]; const mixed = [1.5, 'text', undefined, null];
        out.push(sum([]), sum([1, 2, 3]), sum(holes), sum(long), sum(mixed), sum('no array'), sum({ length: 2, 0: 5 }), sum(new Uint8Array(3)));
        return out.join(' ');
    })())js";
    CHECK_EQ(ctx.eval(program, "<test>").toString(),
             std::string("7.5:true:string:0:id,name:3:true:7.5:0:0:true:1 7.5:true:string:1:id,name:3:true:7.5:0:0:true:1 "
                         "7.5:true:string:10:id,name:3:true:7.5:0:0:true:1 7.5:true:string:8:id,name:3:true:7.5:0:0:true:1 "
                         "7.5:true:string:40:id,name:3:true:7.5:0:0:true:1 7.5:true:string:5000:id,name:3:true:7.5:0:0:true:1 "
                         "0.5 3006 3104 6010 4111.5 0.25 0.25 0.25"));
}

namespace {
int gHeldFinalized = 0;
const char kHeldKey = 0;
}  // namespace

TEST(aValueAHostObjectHoldsIsNoRoot)
{
    js::Context ctx;
    gHeldFinalized = 0;
    // A host object that holds a script object that holds the host object: garbage once nothing else has them. (With
    // the script object in a Value of the host's instead, the two would stay for good.)
    {
        js::Value box = ctx.native(&kHeldKey, &gHeldFinalized, [](void* count) { ++*static_cast<int*>(count); });
        js::Value o = ctx.eval("({ tag: 'held' })");
        o.set("box", box);
        ctx.hold(box, o);
        ctx.global().set("box", box);
    }
    ctx.collectGarbage();
    CHECK_EQ(gHeldFinalized, 0);
    CHECK_EQ(ctx.eval("typeof box").toString(), std::string("object"));
    ctx.eval("box = undefined");
    ctx.collectGarbage();
    CHECK_EQ(gHeldFinalized, 1);

    // What is held lives while its holder does, and the host knows it by identity; a hold is taken back by an unhold,
    // one for one.
    js::Value fn = ctx.function("f", [](js::CallInfo&) -> js::Value { return js::Value(1); }, 0);
    js::Value number = ctx.numberFunction("n", [](void*, const double*, std::size_t) { return 2.0; }, nullptr, 0);
    const void* id = nullptr;
    script::Type type = script::Type::Undefined;
    {
        js::Value o = ctx.eval("globalThis.weak = undefined; ({ n: 42 })");
        id = o.identity();
        type = o.type();
        ctx.hold(fn, o);
        ctx.hold(fn, o);
        ctx.hold(number, o);
        ctx.hold(fn, js::Value(7));  // (no cell: nothing to hold)
        ctx.global().set("probe", o);
        ctx.eval("weak = new WeakRef(probe); probe = undefined");
    }
    ctx.runJobs();  // (a WeakRef keeps what it was made for until the job ends)
    ctx.collectGarbage();
    CHECK_EQ(js::Value::fromIdentity(type, id).get("n").toDouble(), 42.0);
    ctx.unhold(fn, js::Value::fromIdentity(type, id));
    ctx.unhold(number, js::Value::fromIdentity(type, id));
    ctx.unhold(number, js::Value::fromIdentity(type, id));  // (it holds none any more: nothing)
    ctx.collectGarbage();
    CHECK_EQ(js::Value::fromIdentity(type, id).get("n").toDouble(), 42.0);  // (the other hold of `fn`)
    ctx.unhold(fn, js::Value::fromIdentity(type, id));
    ctx.collectGarbage();
    CHECK(ctx.eval("weak.deref() === undefined").toBool());

    // Only an object the host made holds for it.
    bool refused = false;
    try {
        ctx.hold(ctx.eval("({})"), fn);
    } catch (const script::Error&) {
        refused = true;
    }
    CHECK(refused);
    ctx.unhold(ctx.eval("({})"), fn);

    // Values at places: each lives while it has its place, a place given back is given out again, and a cycle through
    // one is garbage like any other.
    gHeldFinalized = 0;
    {
        js::Value box = ctx.native(&kHeldKey, &gHeldFinalized, [](void* count) { ++*static_cast<int*>(count); });
        ctx.global().set("box", box);
        ctx.eval("globalThis.seen = []; globalThis.registry = new FinalizationRegistry((n) => seen.push(n));");
        std::vector<std::uint32_t> places;
        for (int i = 0; i < 100; i++) {
            js::Value o = ctx.eval("(() => { const o = { n: " + std::to_string(i) + ", box }; registry.register(o, o.n); return o; })()");
            places.push_back(ctx.holdAt(box, o));
        }
        CHECK_EQ(ctx.holdAt(box, js::Value(1.5)), 100u);  // (no cell: a place all the same)
        ctx.runJobs();
        ctx.collectGarbage();
        ctx.runJobs();
        CHECK_EQ(ctx.eval("seen.length").toDouble(), 0.0);
        for (int i = 0; i < 100; i += 2)
            ctx.unholdAt(box, places[std::size_t(i)]);
        ctx.unholdAt(box, 5000);  // (no such place: nothing)
        ctx.collectGarbage();
        ctx.runJobs();
        CHECK_EQ(ctx.eval("seen.length").toDouble(), 50.0);
        CHECK(ctx.eval("seen.every((n) => n % 2 === 0)").toBool());
        js::Value again = ctx.eval("({ n: 1000, box })");
        const std::uint32_t place = ctx.holdAt(box, again);
        CHECK(place < 100u && place % 2 == 0);
    }
    ctx.eval("box = undefined");
    ctx.collectGarbage();
    ctx.runJobs();
    CHECK_EQ(gHeldFinalized, 1);
    CHECK_EQ(ctx.eval("seen.length").toDouble(), 100.0);
}

TEST(aContextEndsWithFunctionsThatCaptureValues)
{
    // A function the host made keeps the values its closure captured to the end of the context: the context frees them
    // all, in any order, and no value outlives what it points to (run under ASan).
    gHeldFinalized = 0;
    {
        js::Context ctx;
        js::Value o = ctx.eval("({ n: 3 })");
        js::Value box = ctx.native(&kHeldKey, &gHeldFinalized, [](void* count) { ++*static_cast<int*>(count); });
        js::Value f = ctx.function("f", [o, box](js::CallInfo&) -> js::Value { return o.get("n"); }, 0);
        js::Value g = ctx.function("g", [f](js::CallInfo&) -> js::Value { return f.call({}); }, 0);
        ctx.global().set("g", g);
        CHECK_EQ(ctx.eval("g()").toDouble(), 3.0);
    }
    CHECK_EQ(gHeldFinalized, 1);
}

TEST(aUint8ArrayWhoseBytesTheHostWrites)
{
    js::Context ctx;
    js::Value proto = ctx.eval("class Bytes extends Uint8Array { first() { return this[0]; } } Bytes.prototype");
    js::Value plain = ctx.newUint8ArrayUncleared(5);
    js::Value derived = ctx.newUint8ArrayUncleared(3, proto);
    CHECK_EQ(plain.bytes().size, std::size_t(5));
    std::memset(plain.bytes().data, 9, 5);
    std::memset(derived.bytes().data, 4, 3);
    ctx.global().set("plain", plain);
    ctx.global().set("derived", derived);
    CHECK_EQ(ctx.eval("[plain.join(''), plain.constructor === Uint8Array, derived.first(), derived.length, derived instanceof Bytes].join()")
                 .toString(),
             std::string("99999,true,4,3,true"));
    CHECK_EQ(ctx.newUint8ArrayUncleared(0).bytes().size, std::size_t(0));
}

// ----------------------------------------------------------------- realms ---

namespace {

/// `createRealm()` (the global object of a new realm) and `loadString(source)` (runs it in the realm of the function).
void installRealmShell(script::Context& ctx)
{
    ctx.global().set("loadString", ctx.function("loadString", [](js::CallInfo& ci) -> js::Value {
        return ci.context().eval(ci.arg(0).toString(), "<loadString>");
    }, 1));
    ctx.global().set("createRealm", ctx.function("createRealm", [](js::CallInfo& ci) -> js::Value {
        script::Context& c = ci.context();
        const script::Context::Realm realm = c.createRealm();
        if (!realm)
            ci.fail(script::ErrorCode::RangeError, "no room for one more realm");
        script::Context::RealmScope scope(c, realm);
        installRealmShell(c);
        return c.global();
    }, 0));
}

}  // namespace

TEST(aRealmHasAGlobalObjectAndBuiltInObjectsOfItsOwn)
{
    js::Context::Options options;
    options.runtimeCode = true;  // (`new Function` below)
    js::Context ctx(options);
    ctx.eval("var x = 1; function here() { return [globalThis.x]; }");
    const script::Context::Realm realm = ctx.createRealm();
    CHECK(realm != 0);
    CHECK_EQ(ctx.realm(), script::Context::Realm(0));
    js::Value first = ctx.global();
    js::Value there;
    {
        script::Context::RealmScope scope(ctx, realm);
        CHECK_EQ(ctx.realm(), realm);
        CHECK_EQ(ctx.eval("typeof x + ',' + typeof here").toString(), std::string("undefined,undefined"));
        ctx.eval("var x = 2; function there() { return [globalThis.x]; }");
        ctx.global().set("first", first);
        // An object of the first realm is an ordinary object here, with the prototype it was made with.
        CHECK_EQ(ctx.eval("var a = first.here(); [a[0], a instanceof Array, a instanceof first.Array, Array.isArray(a), "
                          "first.Array === Array, first.Object.prototype === Object.prototype].join()")
                     .toString(),
                 std::string("1,false,true,true,false,false"));
        there = ctx.global();
        // The functions of a promise made here are ordinary functions of this realm, also for the collector.
        CHECK_EQ(ctx.eval("var fns; new Promise((res, rej) => { fns = [res, rej]; }); fns.push(fns);"
                          " [fns[0].length, Object.getPrototypeOf(fns[1]) === Function.prototype, fns[0].name].join()")
                     .toString(),
                 std::string("1,true,"));
        ctx.collectGarbage();
        // A function the host makes here is this realm's: it runs here, whoever calls it.
        ctx.global().set("where", ctx.function("where", [](js::CallInfo& ci) -> js::Value {
            return js::Value(double(ci.context().realm()));
        }, 0));
    }
    CHECK_EQ(ctx.realm(), script::Context::Realm(0));
    ctx.global().set("there", there);
    CHECK_EQ(ctx.eval("[x, there.x, there.there()[0], there.there() instanceof there.Array, there.where(), "
                      "new there.Array(3) instanceof there.Array, Reflect.construct(Array, [], there.Object) instanceof Array, "
                      "(function () { var nt = new there.Function(); nt.prototype = null; "
                      "return Object.getPrototypeOf(Reflect.construct(Date, [], nt)) === there.Date.prototype; })()].join()")
                 .toString(),
             "1,2,2,true," + std::to_string(realm) + ",true,false,true");
    // A value of a global variable that the other realm's code has read many times, written from here.
    CHECK_EQ(ctx.eval("there.loop = new there.Function('var s = 0; for (var i = 0; i < 100000; i++) s += x; return s'); "
                      "var before = there.loop(); there.x = 3; [before, there.loop()].join()")
                 .toString(),
             std::string("200000,300000"));
}

TEST(aFunctionRunsInItsRealmFromEveryKindOfCall)
{
    // Calls between two realms from loops that turn hot, through every way a call is made: what each function makes has
    // the prototypes of the function's own realm. With the compiler and without.
    for (const bool jit : {true, false}) {
        js::Context::Options options;
        if (!jit)
            options.jit.mode = script::JitOptions::Mode::Off;
        js::Context ctx(options);
        installRealmShell(ctx);
        ctx.eval(R"JS(
var g = createRealm();
g.loadString("function mkArr(){ return [1]; } function mkObj(){ return {a:1}; } var holder = { m(){ return []; } }; var K = class { f(){ return new Map(); } };");
// 1: global constant holding other-realm function, hot
var mk = g.mkArr, bad = 0;
function hot1(){ var a = mk(); if (Object.getPrototypeOf(a) !== g.Array.prototype) bad++; }
for (var i = 0; i < 200000; i++) hot1();
// 2: method on other-realm object
var h = g.holder; function hot2(){ var a = h.m(); if (Object.getPrototypeOf(a) !== g.Array.prototype) bad++; }
for (var i = 0; i < 200000; i++) hot2();
// 3: closure constant
var hot3 = (function(f){ return function(){ var o = f(); if (Object.getPrototypeOf(o) !== g.Object.prototype) bad++; }; })(g.mkObj);
for (var i = 0; i < 200000; i++) hot3();
// 4: callbacks across realms through builtins
var arr = [1,2,3,4]; var cb = g.loadString("(function(x){ return [x]; })");
for (var i = 0; i < 50000; i++) { var r = arr.map(cb); if (Object.getPrototypeOf(r) !== Array.prototype || Object.getPrototypeOf(r[0]) !== g.Array.prototype) bad++; }
// 5: other realm's map with our callback
var garr = g.mkArr(); for (var i = 0; i < 50000; i++) { var r = garr.map(function(x){ return {}; }); if (Object.getPrototypeOf(r) !== g.Array.prototype || Object.getPrototypeOf(r[0]) !== Object.prototype) bad++; }
// 6: new of other-realm class, bound functions, getters
var K = g.K; for (var i = 0; i < 100000; i++) { var k = new K(); if (!(k instanceof g.K) || Object.getPrototypeOf(k.f()) !== g.Map.prototype) bad++; }
var bnd = g.mkArr.bind(null); for (var i = 0; i < 100000; i++) if (Object.getPrototypeOf(bnd()) !== g.Array.prototype) bad++;
var og = g.loadString("({ get v(){ return []; }, set v(x){ this.w = [x]; } })");
for (var i = 0; i < 100000; i++) { if (Object.getPrototypeOf(og.v) !== g.Array.prototype) bad++; og.v = i; if (Object.getPrototypeOf(og.w) !== g.Array.prototype) bad++; }
// 7: typed arrays, Array ctor, Function.prototype.call/apply
var U = g.Uint8Array, GA = g.Array; for (var i = 0; i < 100000; i++) { if (Object.getPrototypeOf(new U(4)) !== g.Uint8Array.prototype) bad++; if (Object.getPrototypeOf(new GA(3)) !== g.Array.prototype) bad++; if (Object.getPrototypeOf(mk.call(null)) !== g.Array.prototype) bad++; if (Object.getPrototypeOf(mk.apply(null, [])) !== g.Array.prototype) bad++; }
// 8: globals of the other realm written from here are seen by its hot code
g.loadString("var cfg = 1; function rd(){ return cfg; }"); var rd = g.rd, sum = 0;
for (var i = 0; i < 200000; i++) { if (i == 150000) g.cfg = 2; sum += rd(); }
// 9: async and generators across realms
var ag = g.loadString("(async function(){ await null; return [globalThis]; })");
var res; ag().then(v => { res = v; });
// 10: exceptions unwinding through realms keep the right realm
var thrower = g.loadString("(function(f){ try { f(); } catch (e) { return [e]; } })");
for (var i = 0; i < 50000; i++) { var r = thrower(function(){ throw 1; }); if (Object.getPrototypeOf(r) !== g.Array.prototype || Object.getPrototypeOf([]) !== Array.prototype) bad++; }
try { g.loadString("(function(){ null.x; })")(); } catch (e) { if (!(e instanceof g.TypeError)) bad++; }
if (Object.getPrototypeOf([]) !== Array.prototype || Object.getPrototypeOf({}) !== Object.prototype) bad++;
Promise.resolve().then(()=>0).then(()=>0).then(() => { if (!res || Object.getPrototypeOf(res) !== g.Array.prototype || res[0] !== g) bad++; globalThis.out = bad + ',' + sum; });
)JS");
        ctx.runJobs();
        CHECK_EQ(ctx.global().get("out").toString(), std::string("0,250000"));
    }
}

TEST(aRealmLetGoOfLeavesItsNumberToANewOne)
{
    js::Context ctx;
    installRealmShell(ctx);
    const script::Context::Realm realm = ctx.createRealm();
    js::Value kept;
    {
        script::Context::RealmScope scope(ctx, realm);
        kept = ctx.eval("(function () { return 7; })");
    }
    CHECK_EQ(kept.call({}).toDouble(), 7.0);
    ctx.releaseRealm(realm);
    CHECK_THROWS(kept.call({}), script::ErrorCode::TypeError);
    CHECK_THROWS(script::Context::RealmScope(ctx, realm), script::ErrorCode::TypeError);
    // A realm that lets go of itself goes when its code has returned.
    CHECK_EQ(ctx.eval("var g = createRealm(); g.loadString('var n = 5; function f() { return n; }'); g.f()").toDouble(), 5.0);
    // More realms over time than there are numbers: each is let go of, and `kept` goes, so the numbers come back.
    kept = js::Value();
    const script::Context::Stats before = ctx.stats();
    for (int i = 0; i < 600; ++i) {
        const script::Context::Realm r = ctx.createRealm();
        CHECK(r != 0);
        {
            script::Context::RealmScope scope(ctx, r);
            CHECK_EQ(ctx.eval("var o = { f() { return [1, 2, 3].map(x => x * 2).join(); } }; o.f()").toString(), std::string("2,4,6"));
        }
        ctx.releaseRealm(r);
        if (i % 50 == 49)
            ctx.collectGarbage();
    }
    ctx.collectGarbage();
    const script::Context::Stats after = ctx.stats();
    CHECK(after.heapBytes < before.heapBytes + (std::uint64_t(4) << 20));
    // All at once there is room for 255 more than the first.
    js::Context many;
    int made = 0;
    while (many.createRealm())
        ++made;
    CHECK_EQ(made, 255);
}

TEST(aProgramRunsInOneRealm)
{
    js::Context ctx;
    script::Assembly program = ctx.compile("var ran = (typeof ran === 'number' ? ran : 0) + 1; ran");
    CHECK_EQ(ctx.run(program).toDouble(), 1.0);
    CHECK_EQ(ctx.run(program).toDouble(), 2.0);
    const script::Context::Realm realm = ctx.createRealm();
    script::Context::RealmScope scope(ctx, realm);
    CHECK_THROWS(ctx.run(program), script::ErrorCode::InvalidOperation);
    script::Assembly again = ctx.compile("var ran = (typeof ran === 'number' ? ran : 0) + 1; ran");
    CHECK_EQ(ctx.run(again).toDouble(), 1.0);
}

// ------------------------------------------------------------ ShadowRealm ---

TEST(aShadowRealmRunsSourceTextBehindACallableBoundary)
{
    js::Context::Options options;
    options.runtimeCode = true;
    js::Context ctx(options);
    CHECK_EQ(ctx.eval(
                    "var r = [];"
                    "function name(f) { try { f(); return 'none'; } catch (e) { return e.name + (e instanceof Error ? '' : '?'); } }"
                    "var realm = new ShadowRealm();"
                    "var marker = 1;"
                    "r.push(realm.evaluate('1 + 1'), realm.evaluate('typeof marker'), realm.evaluate('var kept = 5; typeof ShadowRealm'), realm.evaluate('kept'));"
                    // A function comes back as a wrapped function of this realm, a new one each time.
                    "var add = realm.evaluate('(function add(a, b) { return a + b + kept; })');"
                    "r.push(typeof add, add(1, 2), add.name, add.length, Object.getPrototypeOf(add) === Function.prototype, 'prototype' in add);"
                    "r.push(realm.evaluate('globalThis.same = () => 1; same') === realm.evaluate('same'), name(() => new add()));"
                    // Its arguments and its result are wrapped likewise; any other object does not cross.
                    "var call = realm.evaluate('(f, x) => f(x) * 2');"
                    "r.push(call((x) => x + 1, 20), realm.evaluate('(f) => Object.getPrototypeOf(f) === Function.prototype')(() => 0));"
                    "r.push(name(() => realm.evaluate('({})')), name(() => add({}, 1)), name(() => realm.evaluate('() => []')()));"
                    // What the source or a wrapped function throws is a TypeError of this realm; bad source is a SyntaxError of it.
                    "r.push(name(() => realm.evaluate('throw new RangeError()')), name(() => realm.evaluate('() => { throw 1; }')()), name(() => realm.evaluate('var +')));"
                    "r.push(name(() => realm.evaluate(1)), name(() => ShadowRealm()), name(() => ShadowRealm.prototype.evaluate.call({}, '1')));"
                    "r.push(Object.prototype.toString.call(realm), realm.evaluate('this === globalThis'));"
                    "r.join()")
                 .toString(),
             std::string("2,undefined,function,5,function,8,add,2,true,false,false,TypeError,42,true,TypeError,TypeError,TypeError,"
                         "TypeError,TypeError,SyntaxError,TypeError,TypeError,TypeError,[object ShadowRealm],true"));
    // Without code made at run time, a shadow realm evaluates nothing, as `eval` does.
    js::Context closed;
    CHECK_EQ(closed.eval("try { new ShadowRealm().evaluate('1'); 'none'; } catch (e) { e.name; }").toString(), std::string("EvalError"));
}

/// Writes zeros over the machine stack below the caller: a word that a finished `eval` left there keeps a cell alive when a
/// later frame covers it and does not write it (docs/vm-core.md, "What the collector sees").
[[gnu::noinline]] static void clearDeadStack()
{
    volatile char room[256 * 1024];
    for (std::size_t i = 0; i < sizeof room; ++i)
        room[i] = 0;
}

TEST(aShadowRealmThatNothingHoldsIsLetGoOf)
{
    js::Context::Options options;
    options.runtimeCode = true;
    js::Context ctx(options);
    // Many more than a context has room for at a time; the ones a wrapped function holds stay.
    CHECK_EQ(ctx.eval(
                    "var keep = [], sum = 0;"
                    "for (var i = 0; i < 50; i++) keep.push(new ShadowRealm().evaluate('var k = ' + i + '; () => k'));"
                    "for (var i = 0; i < 700; i++) sum += new ShadowRealm().evaluate('1 + 1');"
                    "for (var i = 0; i < 50; i++) sum += (0, keep[i])();"  // (a `this` that is an object does not cross)
                    "sum")
                 .toDouble(),
             1400.0 + 1225.0);
    // A realm that holds its maker's function, held by its maker only.
    ctx.eval("for (var i = 0; i < 300; i++) {"
             "  var outer = new ShadowRealm();"
             "  outer.evaluate('var inner = new ShadowRealm(); var give = inner.evaluate(\"var got; (f) => { got = f; return f(1); }\"); give((x) => x + 1)');"
             "}");
    // A job of a realm that nothing holds any more still runs.
    ctx.eval("var got = []; new ShadowRealm().evaluate('(f) => { Promise.resolve(7).then(f); }')((v) => got.push(v));"
             "for (var i = 0; i < 300; i++) new ShadowRealm();");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("got.join()").toString(), std::string("7"));
    // All at once there is room for 255.
    ctx.eval("keep = []; outer = null;");
    clearDeadStack();
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    // (The scan of the machine stack takes old words in the large frames of a sanitizer for realms still in use.)
    CHECK(ctx.eval("var all = []; try { for (;;) all.push(new ShadowRealm()); } catch (e) { e.name === 'RangeError' ? all.length : 0; }").toDouble() >= 245.0);
#else
    CHECK_EQ(ctx.eval("var all = []; try { for (;;) all.push(new ShadowRealm()); } catch (e) { e.name + all.length; }").toString(),
             std::string("RangeError255"));
#endif
}

TEST(theHostGivesAShadowRealmWhatItImports)
{
    js::Context::Options options;
    options.runtimeCode = true;
    js::Context ctx(options);
    // With no handler a shadow realm loads no modules.
    ctx.eval("var out = []; new ShadowRealm().importValue('a', 'x').then((v) => out.push(v), (e) => out.push(e.name));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("out.join()").toString(), std::string("TypeError"));
    int made = 0;
    ctx.setShadowRealmHandler([&ctx, &made](script::Context::Realm realm) {
        ++made;
        CHECK_EQ(ctx.realm(), realm);
        // (A host's loader gives a module namespace object: here, any object with the exports.)
        ctx.eval("Object.defineProperty(globalThis, '%module', { configurable: true, value: { import(specifier) {"
                 "  return specifier === 'bad' ? Promise.reject(new RangeError()) : Promise.resolve({ x: specifier + '!', f: (a) => a * 2, o: {} }); } } });");
    });
    ctx.eval("var realm = new ShadowRealm(); out = [];"
             "var show = (label) => [(v) => out.push(label + ':' + (typeof v === 'function' ? v(21) : v)), (e) => out.push(label + ':' + e.name)];"
             "realm.importValue('a', 'x').then(...show(1));"
             "realm.importValue('a', 'f').then(...show(2));"
             "realm.importValue('a', 'o').then(...show(3));"
             "realm.importValue('a', 'none').then(...show(4));"
             "realm.importValue('bad', 'x').then(...show(5));"
             "try { realm.importValue('a', 1); } catch (e) { out.push('6:' + e.name); }"
             "out.push(realm.evaluate('Object.getOwnPropertyDescriptor(globalThis, \"%module\").configurable'));");
    ctx.runJobs();
    CHECK_EQ(made, 1);
    CHECK_EQ(ctx.eval("out.sort().join()").toString(), std::string("1:a!,2:42,3:TypeError,4:TypeError,5:TypeError,6:TypeError,true"));
    // What the handler throws, the constructor throws.
    ctx.setShadowRealmHandler([](script::Context::Realm) { throw script::Error(script::ErrorCode::RangeError, "no realms today"); });
    CHECK_EQ(ctx.eval("try { new ShadowRealm(); 'none'; } catch (e) { e.name + ': ' + e.message; }").toString(), std::string("RangeError: no realms today"));
}

TEST(aStringsUtf8OfEveryKindAndLength)
{
    js::Context ctx;
    // Below and above the text that is made on the stack: ASCII, Latin-1, two bytes a unit, pairs, and halves that are alone.
    for (const std::size_t n : {std::size_t(1), std::size_t(20), std::size_t(63), std::size_t(64), std::size_t(65), std::size_t(500)}) {
        const auto check = [&](const char* unit, const std::string& utf8) {
            std::string all;
            for (std::size_t i = 0; i < n; ++i)
                all += utf8;
            CHECK(ctx.eval("('" + std::string(unit) + "').repeat(" + std::to_string(n) + ")").toString() == all);
        };
        check("a", "a");
        check("\\xe9", "\xc3\xa9");
        check("\\u20ac", "\xe2\x82\xac");
        check("a\\u{1f600}", "a\xf0\x9f\x98\x80");
        check("\\ud800x", "\xed\xa0\x80x");
    }
}
