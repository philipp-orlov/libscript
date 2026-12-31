// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The standard library surface the JavaScript engine ships.

#include <limits>

#include "script/zone.hpp"
#include "lang.hpp"
#include "tests/test_util.hpp"

namespace {

std::string run(const char* source)
{
    js::Context ctx;
    return ctx.eval(source, "<test>").toString();
}

}  // namespace

TEST(objectStatics)
{
    CHECK_EQ(run("Object.keys({ a: 1, b: 2 }).join(',')"), std::string("a,b"));
    CHECK_EQ(run("Object.values({ a: 1, b: 2 }).join(',')"), std::string("1,2"));
    CHECK_EQ(run("JSON.stringify(Object.entries({ a: 1 }))"), std::string("[[\"a\",1]]"));
    CHECK_EQ(run("JSON.stringify(Object.assign({}, { a: 1 }, { b: 2 }))"),
             std::string("{\"a\":1,\"b\":2}"));
    CHECK_EQ(run("JSON.stringify(Object.fromEntries([['a', 1]]))"), std::string("{\"a\":1}"));
    CHECK_EQ(run("const o = Object.freeze({ a: 1 }); o.a = 2; `${o.a}${Object.isFrozen(o)}`"),
             std::string("1true"));
    CHECK_EQ(run("({ a: 1 }).hasOwnProperty('a') + ' ' + ({}).hasOwnProperty('a')"),
             std::string("true false"));
    CHECK_EQ(run("const o = {}; Object.defineProperty(o, 'x', { get: () => 7 }); `${o.x}`"),
             std::string("7"));
}

TEST(arrayMethods)
{
    CHECK_EQ(run("[3,1,2].sort().join('')"), std::string("123"));
    CHECK_EQ(run("[3,1,2].sort((a, b) => b - a).join('')"), std::string("321"));
    CHECK_EQ(run("[1,2,3].map(x => x * 2).filter(x => x > 2).join(',')"), std::string("4,6"));
    CHECK_EQ(run("[1,2,3,4].reduce((a, b) => a + b)"), std::string("10"));
    CHECK_EQ(run("[1,2,3].reduceRight((a, b) => a + '' + b)"), std::string("321"));
    CHECK_EQ(run("[1,2,3].find(x => x > 1) + ',' + [1,2,3].findIndex(x => x > 1)"),
             std::string("2,1"));
    CHECK_EQ(run("[1,2,3].some(x => x > 2) + ' ' + [1,2,3].every(x => x > 0)"),
             std::string("true true"));
    CHECK_EQ(run("[1,[2,[3]]].flat(2).join('')"), std::string("123"));
    CHECK_EQ(run("[1,2,3].slice(1).join('') + [1,2,3].at(-1)"), std::string("233"));
    CHECK_EQ(run("const a = [1,2,3,4]; a.splice(1, 2, 9); a.join(',')"), std::string("1,9,4"));
    CHECK_EQ(run("[1,2,3].includes(2) + ' ' + [1,2,3].indexOf(9)"), std::string("true -1"));
    CHECK_EQ(run("Array.from({ length: 3 }, (_, i) => i).join('')"), std::string("012"));
    CHECK_EQ(run("Array.isArray([]) + ' ' + Array.isArray({})"), std::string("true false"));
    CHECK_EQ(run("[...[1,2].entries()].map(e => e.join(':')).join(',')"), std::string("0:1,1:2"));
    CHECK_EQ(run("const a = [1,2,3]; a.length = 1; a.join('')"), std::string("1"));
}

TEST(stringMethods)
{
    CHECK_EQ(run("'Hello'.toUpperCase() + 'X'.toLowerCase()"), std::string("HELLOx"));
    CHECK_EQ(run("'  pad  '.trim() + '|' + 'a'.padStart(3, '-')"), std::string("pad|--a"));
    CHECK_EQ(run("'a,b,c'.split(',').join('-')"), std::string("a-b-c"));
    CHECK_EQ(run("'abc'.slice(1, -1) + 'abc'.substring(1) + 'abc'.charAt(0)"),
             std::string("bbca"));
    CHECK_EQ(run("'abcabc'.replace('b', 'X') + '|' + 'abcabc'.replaceAll('b', 'X')"),
             std::string("aXcabc|aXcaXc"));
    CHECK_EQ(run("'ab'.repeat(3) + 'ab'.includes('b') + 'ab'.startsWith('a')"),
             std::string("ababab" "truetrue"));
    CHECK_EQ(run("'abc'.indexOf('c') + ',' + 'abc'.length + ',' + 'abc'[1]"),
             std::string("2,3,b"));
    CHECK_EQ(run("String.fromCharCode(104, 105)"), std::string("hi"));
    CHECK_EQ(run("'héllo'.length"), std::string("5"));
    // The length and the characters of a String object cannot be deleted.
    CHECK_EQ(run("var s = new String('ab'); [delete s.length, delete s[1], delete s[2], s.length, s[1]].join()"),
             std::string("false,false,true,2,b"));
    CHECK_EQ(run("try { (function () { 'use strict'; delete new String('ab').length; })(); } catch (e) { e instanceof TypeError }"),
             std::string("true"));
}

#if SCRIPT_UNICODE_PROPERTIES
TEST(stringNormalize)
{
    CHECK_EQ(run("'e\\u0301'.normalize().length + ',' + '\\u00e9'.normalize('NFD').length"), std::string("1,2"));
    CHECK_EQ(run("'\\ufb01'.normalize('NFKC') + '\\ufb01'.normalize('NFC').length"), std::string("fi1"));
    // Marks go in the order of their classes, and one behind a mark of its own class does not compose.
    CHECK_EQ(run("escape('a\\u0301\\u0323'.normalize('NFD')) + escape('a\\u0323\\u0301'.normalize('NFC'))"),
             std::string("a%u0323%u0301%u1EA1%u0301"));
    // Hangul by arithmetic; a lone surrogate stays.
    CHECK_EQ(run("'\\uac01'.normalize('NFD').length + ',' + '\\u1100\\u1161\\u11a8'.normalize() + ',' + '\\ud800\\u00e9'.normalize('NFD').length"),
             std::string("3,\xea\xb0\x81,3"));
    CHECK_EQ(run("try { 'a'.normalize('NFX') } catch (e) { e instanceof RangeError }"), std::string("true"));
}
#endif

TEST(stringIndexOfAgreesWithASearchPlaceByPlace)
{
    // The search looks at sixteen and eight places at a time for the first and last units of the needle: texts of every
    // length up to 80 around those steps, needles of 0-12 units, from places inside and past the text.
    CHECK_EQ(run("function naive(t, s, from) { from = Math.max(0, Math.min(from | 0, t.length));"
                 "  for (let i = from; i + s.length <= t.length; i++) if (t.substr(i, s.length) === s) return i;"
                 "  return -1; }"
                 "let seed = 7; const rnd = n => (seed = (seed * 1103515245 + 12345) & 0x7fffffff) % n;"
                 "const alpha = ['a', 'b', 'c', 'ab', '\\u0100', '\\uffff', 'z']; let bad = 0;"
                 "for (let round = 0; round < 3000; round++) {"
                 "  let t = ''; const len = rnd(80); for (let i = 0; i < len; i++) t += alpha[rnd(alpha.length)];"
                 "  let s = ''; const sl = rnd(6); for (let i = 0; i < sl; i++) s += alpha[rnd(alpha.length)];"
                 "  if (rnd(3) == 0 && t.length > 4) { const at = rnd(t.length - 2); s = t.substr(at, 1 + rnd(Math.min(12, t.length - at))); }"
                 "  const from = rnd(4) == 0 ? rnd(t.length + 2) : 0, want = naive(t, s, from);"
                 "  if (t.indexOf(s, from) !== want || t.includes(s, from) !== (want >= 0)) bad++; }"
                 "bad"),
             std::string("0"));
}

TEST(aSpreadOrApplyRunInPlaceStillIteratesAsTheProgramSays)
{
    // `f(...list)` and `f.apply(null, list)` of a hot function run its body in place behind a test of the list: a replaced
    // array iterator is used by the spread while it is there (and not by `apply`), and an array-like goes the long way.
    CHECK_EQ(run("function add3(a, b, c) { return a + '|' + b + '|' + c; }"
                 "const out = []; const l = [1, 2, 3];"
                 "for (let i = 0; i < 6000; i++) {"
                 "  const r = add3(...l) + '/' + add3.apply(null, l);"
                 "  if (i == 3000) { globalThis.saved = Array.prototype[Symbol.iterator];"
                 "    Array.prototype[Symbol.iterator] = function () { let d = 0; return { next: () => ({ value: 'it', done: d++ > 0 }) }; }; }"
                 "  if (i == 3100) Array.prototype[Symbol.iterator] = globalThis.saved;"
                 "  if (i % 50 == 0 || i == 3001) out.push(r);"
                 "  if (i % 1000 == 0) out.push(add3.apply(null, { length: 2, 0: 'p', 1: 'q' })); }"
                 "[...new Set(out)].join(' ')"),
             std::string("1|2|3/1|2|3 p|q|undefined it|undefined|undefined/1|2|3"));
}

TEST(aHoleIsReadThroughThePrototypesBySpreadIterationJoinSliceAndPush)
{
    // A hole of an array is `Get` through its prototypes: a spread, a literal spread, for-of, apply, join, slice and the
    // stores of push meet an element (or an accessor) the prototypes gain once the loop is hot, as the language says.
    // The expected text is what V8 prints.
    CHECK_EQ(run("function f() { var s = ''; for (var i = 0; i < arguments.length; i++) s += arguments[i] + ','; return s; }"
                 "function run(h) { var r = f(...h) + '|' + [...h].join(':') + '|' + h.join('-') + '|';"
                 "  for (var x of h) r += x + ',';"
                 "  var q = []; try { q.push(1, 2, 3); r += 'n' + q.length; } catch (e) { r += e.constructor.name; }"
                 "  return r + '|' + h.slice(0).hasOwnProperty(1) + '|' + f.apply(null, h); }"
                 "var out = [];"
                 "for (var k = 0; k < 6000; k++) {"
                 "  if (k === 3000) { Object.prototype[1] = 'P';"
                 "    Object.defineProperty(Array.prototype, 2, { get: function () { return 'G'; }, configurable: true }); }"
                 "  var r = run([1, , , 4]); if (out[out.length - 1] !== r) out.push(r); }"
                 "delete Object.prototype[1]; delete Array.prototype[2]; out.push(run([1, , 3]));"
                 "out.join(' ')"),
             std::string("1,undefined,undefined,4,|1:::4|1---4|1,undefined,undefined,4,n3|false|1,undefined,undefined,4, "
                         "1,P,G,4,|1:P:G:4|1-P-G-4|1,P,G,4,TypeError|true|1,P,G,4, "
                         "1,undefined,3,|1::3|1--3|1,undefined,3,n3|false|1,undefined,3,"));
}

TEST(aMutatorMeetsWhatThePrototypesHaveAtAHoleOrPastTheEnd)
{
    // With an element or an accessor without a setter above the array, its methods take the language's own steps: a hole
    // copied by concat, Array.from and splice is read through the prototypes, and a store meeting the getter throws.
    // The expected text is what V8 prints.
    CHECK_EQ(run(
                 "Object.prototype[1] = 'P';"
                 "Object.defineProperty(Array.prototype, 2, { get: function () { return 'G'; }, configurable: true });"
                 "var h = function () { return [1, , , 4]; }, o = '';"
                 "function t(n, f) { try { o += n + '=' + f() + ' '; } catch (e) { o += n + '!' + e.constructor.name + ' '; } }"
                 "t('concat', function () { var c = [].concat(h()); return c.hasOwnProperty(1) + c.join(); });"
                 "t('from', function () { return Array.from(h()).join(); });"
                 "t('sort', function () { var a = h(); a.sort(); return a.join(); });"
                 "t('reverse', function () { var a = h(); a.reverse(); return a.join(); });"
                 "t('splice', function () { var a = h(); var r = a.splice(0, 3); return r.join() + '/' + r.hasOwnProperty(1) + a.join(); });"
                 "t('shift', function () { var a = h(); a.shift(); return a.join(); });"
                 "t('unshift', function () { var a = [5]; a.unshift(0, 1); return a.join(); });"
                 "t('copyWithin', function () { var a = h(); a.copyWithin(0, 1); return a.join(); });"
                 "t('pop', function () { var a = [1, , , ]; return a.pop() + ',' + a.length; });"
                 "t('shift1', function () { var a = [, 7]; return a.shift() + ',' + a.join(); });"
                 "delete Object.prototype[1]; delete Array.prototype[2];"
                 "o"
),
             std::string("concat=true1,P,G,4 from=1,P,G,4 sort!TypeError reverse!TypeError splice=1,P,G/true4 shift!TypeError "
                         "unshift!TypeError copyWithin!TypeError pop=G,2 shift1=undefined,7 "));
}

TEST(numberAndMath)
{
    CHECK_EQ(run("(1234.5678).toFixed(2)"), std::string("1234.57"));
    CHECK_EQ(run("(0.000001234).toExponential(2)"), std::string("1.23e-6"));
    CHECK_EQ(run("Number.isInteger(3) + ' ' + Number.isInteger(3.5)"), std::string("true false"));
    CHECK_EQ(run("parseInt('42px') + parseFloat('3.5rem')"), std::string("45.5"));
    CHECK_EQ(run("Math.max(1, 5, 3) + Math.min(1, 5, 3) + Math.abs(-2)"), std::string("8"));
    CHECK_EQ(run("Math.round(2.5) + ',' + Math.round(-2.5) + ',' + Math.floor(-2.5)"),
             std::string("3,-2,-3"));
    CHECK_EQ(run("Math.sqrt(16) + Math.pow(2, 10)"), std::string("1028"));
    CHECK_EQ(run("const r = Math.random(); r >= 0 && r < 1"), std::string("true"));
}

TEST(numberFormattingRoundsTiesAwayFromZero)
{
    CHECK_EQ(run("[(2.5).toFixed(0), (-2.5).toFixed(0), (0.5).toFixed(0), (1.25).toFixed(1),"
                 " (8.345).toFixed(2), (1.005).toFixed(2), (-0).toFixed(1), (-0.0001).toFixed(2),"
                 " (0.9).toFixed(0), (99.5).toFixed(0)].join(' ')"),
             std::string("3 -3 1 1.3 8.35 1.00 0.0 -0.00 1 100"));
    CHECK_EQ(run("[(2.5).toPrecision(1), (1.25).toPrecision(2), (9.99).toPrecision(2),"
                 " (123456).toPrecision(2), (0.000123).toPrecision(2), (0).toPrecision(3),"
                 " (-1.5).toPrecision(1)].join(' ')"),
             std::string("3 1.3 10 1.2e+5 0.00012 0.00 -2"));
    CHECK_EQ(run("[(2.5).toExponential(0), (1.25).toExponential(1), (9.5).toExponential(0),"
                 " (0).toExponential(2), (-12345).toExponential(2)].join(' ')"),
             std::string("3e+0 1.3e+0 1e+1 0.00e+0 -1.23e+4"));
}

TEST(numberFormattingAnswersANumberThatIsNotFiniteBeforeLookingAtTheDigits)
{
    CHECK_EQ(run("[NaN.toExponential(1000), Infinity.toExponential(-1), (-Infinity).toPrecision(0), NaN.toPrecision(101)].join()"),
             std::string("NaN,Infinity,-Infinity,NaN"));
    CHECK_EQ(run("var r = []; for (var f of [() => (1).toExponential(101), () => (1).toExponential(-1), () => (1).toPrecision(0),"
                 " () => (1).toPrecision(101), () => (1).toFixed(101)]) { try { f(); r.push('no'); } catch (e) { r.push(e.constructor.name); } } r.join()"),
             std::string("RangeError,RangeError,RangeError,RangeError,RangeError"));
}

TEST(errorCauseComesFromTheOptionsArgument)
{
    CHECK_EQ(run("const e = new TypeError('m', { cause: 1 });"
                 " [e.cause, 'cause' in e, Object.keys(e).length, e.message].join(' ')"),
             std::string("1 true 0 m"));
    CHECK_EQ(run("const o = Object.create({ cause: 'up' }); const e = new Error('m', o);"
                 " [e.cause, Object.hasOwn(e, 'cause')].join(' ')"),
             std::string("up true"));
    CHECK_EQ(run("[('cause' in new Error('m')), ('cause' in new Error('m', {})),"
                 " ('cause' in new Error('m', 5)), new Error('m', { cause: undefined }).hasOwnProperty('cause')].join(' ')"),
             std::string("false false false true"));
    CHECK_EQ(run("const a = new AggregateError([1, 2], 'm', { cause: 'c' });"
                 " [a.cause, a.errors.length, a.message].join(' ')"),
             std::string("c 2 m"));
}

TEST(dateParsingRefusesADayThatTheMonthLacks)
{
    CHECK_EQ(run("['2020-02-30', '2020-04-31', '2021-02-29', '2020-02-30T10:00:00Z', '2020/02/30', '02/30/2020',"
                 " '2020-13-01', '2020-04-30', '2021-02-28', '1900-02-29', '2000-02-29', '2020-12-31']"
                 ".map(s => String(new Date(s).getTime())).join(' ')"),
             std::string("NaN NaN NaN NaN NaN NaN NaN 1588204800000 1614470400000 NaN 951782400000 1609372800000"));
}

TEST(objectAssignCopiesTheIndicesOfAString)
{
    CHECK_EQ(run("JSON.stringify(Object.assign({}, 'ab'))"), std::string("{\"0\":\"a\",\"1\":\"b\"}"));
    CHECK_EQ(run("JSON.stringify(Object.assign({ 1: 'x', k: 1 }, 'a', 5, true, null, undefined, 'cd', ''))"),
             std::string("{\"0\":\"c\",\"1\":\"d\",\"k\":1}"));
    CHECK_EQ(run("Object.keys(Object.assign([], 'xyz')).join() + ' ' + Object.assign([], 'xyz').length"),
             std::string("0,1,2 3"));
}

TEST(applyInCodeCompiledBeforeItsParametersWereSeen)
{
    // The array of `f.apply(x, list)` may be a parameter that code compiled before any call types as a number, or a
    // constant: neither has a tag or a cell to guard, so the call is made the long way.
    const char* program =
        "function viaParam(f, list) { return f.apply(null, list); }"
        "function viaConst(f) { return f.apply(null, null); }"
        "function viaLiteral(f) { return f.apply(null, [4, 5]); }"
        "function sum() { var s = 0; for (var i = 0; i < arguments.length; i++) s += arguments[i]; return s; }"
        "var out = [viaParam(sum, [1, 2, 3]), viaConst(sum), viaLiteral(sum)];"
        "try { viaParam(sum, 7); out.push('no'); } catch (e) { out.push(e.constructor.name); }"
        "for (var i = 0; i < 200; i++) viaParam(sum, [i, i]);"
        "out.push(viaParam(sum, [10, 20]));"
        "out.join(',')";
    for (auto mode : {script::JitOptions::Mode::Off, script::JitOptions::Mode::Eager}) {
        script::Context::Options options;
        options.jit.mode = mode;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("6,0,9,TypeError,30"));
    }
}

TEST(jsonRoundTrips)
{
    CHECK_EQ(run("JSON.stringify({ a: [1, 'two', null, true], b: { c: 3 } })"),
             std::string("{\"a\":[1,\"two\",null,true],\"b\":{\"c\":3}}"));
    CHECK_EQ(run("JSON.parse('{\"a\":[1,2]}').a[1]"), std::string("2"));
    CHECK_EQ(run("JSON.stringify({ a: 1 }, null, 2)"), std::string("{\n  \"a\": 1\n}"));
    CHECK_EQ(run("JSON.stringify({ a: undefined, b: () => 1, c: 1 })"), std::string("{\"c\":1}"));
    CHECK_EQ(run("JSON.stringify('a\\nb')"), std::string("\"a\\nb\""));
}

// JSON.stringify writes plain objects and arrays straight from their slots; a toJSON on the way takes the long way and
// may change what is being written.
TEST(jsonStringifyWritesFromTheSlots)
{
    CHECK_EQ(run(R"js(
        const rows = [];
        for (let i = 0; i < 3; i++) rows.push({ id: i, name: 'n' + i, tags: ['a', i, 1.5, null, true, undefined], more: { ok: false, none: undefined, f() {} } });
        JSON.stringify(rows) + JSON.stringify(rows[1])
    )js"),
             std::string("[{\"id\":0,\"name\":\"n0\",\"tags\":[\"a\",0,1.5,null,true,null],\"more\":{\"ok\":false}},"
                         "{\"id\":1,\"name\":\"n1\",\"tags\":[\"a\",1,1.5,null,true,null],\"more\":{\"ok\":false}},"
                         "{\"id\":2,\"name\":\"n2\",\"tags\":[\"a\",2,1.5,null,true,null],\"more\":{\"ok\":false}}]"
                         "{\"id\":1,\"name\":\"n1\",\"tags\":[\"a\",1,1.5,null,true,null],\"more\":{\"ok\":false}}"));
    CHECK_EQ(run("JSON.stringify([0, 9, 10, 99, 100, 12345, 123456789, 2147483647, -2147483648, -1, -10, 1e21, -0, 0.1])"),
             std::string("[0,9,10,99,100,12345,123456789,2147483647,-2147483648,-1,-10,1e+21,0,0.1]"));
    CHECK_EQ(run("JSON.stringify({ a: [1, { b: [] }], c: {} }, null, 2)"),
             std::string("{\n  \"a\": [\n    1,\n    {\n      \"b\": []\n    }\n  ],\n  \"c\": {}\n}"));
    // A toJSON that changes the array or the object it is in.
    CHECK_EQ(run(R"js(
        const out = [];
        for (let round = 0; round < 3; round++) {
            const arr = [{ a: { toJSON() { arr.length = 1; return 1; } }, b: 2 }, 3, 4];
            const holder = { a: { toJSON() { delete holder.b; holder.z = 9; return 1; } }, b: 2, c: 3 };
            const holes = [{ toJSON() { delete holes[1]; return 1; } }, 2, 3];
            out.push(JSON.stringify(arr), JSON.stringify(holder), JSON.stringify(holes));
        }
        out.slice(6).join(' ')
    )js"),
             std::string("[{\"a\":1,\"b\":2},null,null] {\"a\":1,\"c\":3} [1,null,3]"));
    CHECK_EQ(run(R"js(
        const o = { a: 1, b: { c: 2 } }, a = [1, [2]];
        const r = [JSON.stringify(o), JSON.stringify(a)];
        Object.prototype.toJSON = function () { return 'P'; };
        r.push(JSON.stringify(o), JSON.stringify(a), JSON.stringify([{ x: 1 }]));
        delete Object.prototype.toJSON;
        o.b.toJSON = () => 'own';
        r.push(JSON.stringify(o), JSON.stringify(a));
        const c = { n: 1 }; c.self = [c];
        try { JSON.stringify(c); } catch (e) { r.push(e.name); }
        r.join(' ')
    )js"),
             std::string("{\"a\":1,\"b\":{\"c\":2}} [1,[2]] \"P\" \"P\" \"P\" {\"a\":1,\"b\":\"own\"} [1,[2]] TypeError"));
    // A Proxy for an array is written as an array (IsArray), its elements read through the Proxy.
    CHECK_EQ(run("const seen = []; const p = new Proxy([1, [2], { a: 3 }], { get(t, k, r) { seen.push(String(k)); return Reflect.get(t, k, r); } });"
                 "[JSON.stringify(p), JSON.stringify({ q: new Proxy([], {}) }), JSON.stringify(new Proxy({ a: [1] }, {})), JSON.stringify(p, null, 1).length, seen.slice(0, 5).join()].join(' ')"),
             std::string("[1,[2],{\"a\":3}] {\"q\":[]} {\"a\":[1]} 33 toJSON,length,0,1,2"));
    // A long text is kept as bytes when every unit is below 256, and reads the same.
    CHECK_EQ(run(R"js(
        const rows = [], wide = [];
        for (let i = 0; i < 200; i++) { rows.push({ i, s: 'row ' + i }); wide.push({ i, s: 'row ж ' + i }); }
        const t = JSON.stringify(rows), w = JSON.stringify(wide), e = JSON.stringify('é'.repeat(2000));
        [t.length, t.slice(0, 22), t.charCodeAt(t.length - 1), JSON.parse(t)[199].s, t === JSON.stringify(JSON.parse(t)),
         w.length, w.charCodeAt(17), JSON.parse(w)[199].s.length, e.length, e.charCodeAt(1000), (t + w).length].join(' ')
    )js"),
             std::string("4581 [{\"i\":0,\"s\":\"row 0\"},{ 93 row 199 true 4981 1078 9 2002 233 9562"));
}

// JSON.parse keeps the steps from one shape to the next from call to call: objects alike, read again, come out the same.
TEST(jsonParseObjectsAlike)
{
    CHECK_EQ(run(R"js(
        const out = [];
        const texts = ['{"a":1,"b":"x","c":[1,2]}', '{"a":1,"c":2}', '{"b":1,"a":2}', '{"a":1,"a":2,"b":3}',
                       '[{"k":1,"n":{"k":2}},{"k":3,"n":{"k":4,"m":5}}]', '{"":1,"x":{"":2}}', '{"ab":1}', '{"a\\u0062":2}'];
        for (let round = 0; round < 4; round++)
            for (const t of texts) out.push(JSON.stringify(JSON.parse(t)));
        out.slice(24).join(' ')
    )js"),
             std::string("{\"a\":1,\"b\":\"x\",\"c\":[1,2]} {\"a\":1,\"c\":2} {\"b\":1,\"a\":2} {\"a\":2,\"b\":3} "
                         "[{\"k\":1,\"n\":{\"k\":2}},{\"k\":3,\"n\":{\"k\":4,\"m\":5}}] {\"\":1,\"x\":{\"\":2}} {\"ab\":1} {\"ab\":2}"));
    // A name with a quote in it is not taken for the text that spells it without the escape.
    CHECK_EQ(run(R"js(
        let r = '';
        for (let i = 0; i < 4; i++) {
            r += Object.keys(JSON.parse('{"a\\"b":1}'))[0];
            try { JSON.parse('{"a"b":1}'); r += '!'; } catch (e) { r += e.name; }
        }
        r
    )js"),
             std::string("a\"bSyntaxErrora\"bSyntaxErrora\"bSyntaxErrora\"bSyntaxError"));
    // __proto__ is a property of its own.
    CHECK_EQ(run(R"js(
        let r = [];
        for (let i = 0; i < 4; i++) {
            const o = JSON.parse('{"__proto__":null,"a":1}');
            r.push(Object.getPrototypeOf(o) === Object.prototype, Object.keys(o).join());
        }
        r.slice(6).join()
    )js"),
             std::string("true,__proto__,a"));
    CHECK_EQ(run(R"js(
        ['-0', '0', '1.50', '123456789', '1234567890', '-2147483648', '0.1', '1e400', '-1e400', '1e-400', '5e-324',
         '9007199254740993', '0.30000000000000004', '1.7976931348623157e308', '123456789012345678901234567890', '1E+2']
            .map(t => { const v = JSON.parse(t); return Object.is(v, -0) ? '-0' : String(v); }).join(' ')
    )js"),
             std::string("-0 0 1.5 123456789 1234567890 -2147483648 0.1 Infinity -Infinity 0 5e-324 9007199254740992 "
                         "0.30000000000000004 1.7976931348623157e+308 1.2345678901234568e+29 100"));
    CHECK_EQ(run(R"js(
        ['01', '1.', '.5', '-', '+1', '1e', '1e+', '- 1', '"a\\nb', '"\\u12G4"', '"a\\tb"', '["a\tb"]']
            .map(t => { try { JSON.parse(t); return 'ok'; } catch (e) { return e.name[0]; } }).join('')
    )js"),
             std::string("SSSSSSSSSSokS"));
    CHECK_EQ(run(R"js(JSON.parse('"' + 'x'.repeat(100) + '\\n' + 'y'.repeat(100) + '\\u0041"').length + JSON.parse('"' + 'z'.repeat(77) + '"'))js"),
             std::string("202") + std::string(77, 'z'));
}

TEST(mapAndSet)
{
    CHECK_EQ(run("const m = new Map([['a', 1]]); m.set('b', 2); "
                 "`${m.size}${m.get('a')}${m.has('c')}`"),
             std::string("21false"));
    CHECK_EQ(run("const m = new Map(); const k = {}; m.set(k, 'v'); m.get(k)"), std::string("v"));
    CHECK_EQ(run("[...new Set([1, 1, 2, 3])].join('')"), std::string("123"));
    CHECK_EQ(run("const s = new Set([1, 2]); s.delete(1); `${s.size}${s.has(2)}`"),
             std::string("1true"));
    CHECK_EQ(run("const m = new Map([['a', 1], ['b', 2]]); "
                 "[...m].map(([k, v]) => k + v).join(',')"),
             std::string("a1,b2"));
}

TEST(symbolsAndIterators)
{
    CHECK_EQ(run("typeof Symbol('x')"), std::string("symbol"));
    CHECK_EQ(run("Symbol.for('k') === Symbol.for('k')"), std::string("true"));
    CHECK_EQ(run("Symbol('x') === Symbol('x')"), std::string("false"));
    CHECK_EQ(run(R"(
        const range = { from: 1, to: 3, [Symbol.iterator]() {
            let n = this.from, last = this.to;
            return { next: () => n <= last ? { value: n++, done: false } : { done: true } };
        } };
        [...range].join('')
    )"),
             std::string("123"));
}

TEST(errorsHaveNamesAndStacks)
{
    CHECK_EQ(run("new TypeError('x').name"), std::string("TypeError"));
    CHECK_EQ(run("String(new Error('boom'))"), std::string("Error: boom"));
    CHECK_EQ(run("new RangeError('x') instanceof Error"), std::string("true"));
    CHECK_EQ(run("try { undefinedName } catch (e) { e.name }"), std::string("ReferenceError"));
    js::Context ctx;
    CHECK(!ctx.eval("function f() { return new Error('e'); } f().stack").toString().empty());
}

TEST(functionPrototypeMethods)
{
    CHECK_EQ(run("function f(a, b) { return this.n + a + b; } f.call({ n: 1 }, 2, 3)"),
             std::string("6"));
    CHECK_EQ(run("function f(a, b) { return this.n + a + b; } f.apply({ n: 1 }, [2, 3])"),
             std::string("6"));
    CHECK_EQ(run("function f(a, b) { return this.n + a + b; } f.bind({ n: 1 }, 2)(3)"),
             std::string("6"));
}

TEST(promisesResolveThroughTheJobQueue)
{
    js::Context ctx;
    ctx.eval("globalThis.log = ''");
    ctx.eval("Promise.resolve(1).then(v => { log += 'a' + v; return v + 1; })"
             "  .then(v => { log += 'b' + v; })");
    CHECK_EQ(ctx.eval("log").toString(), std::string(""));
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log").toString(), std::string("a1b2"));

    ctx.eval("log = ''; Promise.reject(new Error('x')).catch(e => { log += e.message; })");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log").toString(), std::string("x"));

    ctx.eval("log = ''; Promise.all([Promise.resolve(1), 2]).then(v => { log += v.join(','); })");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log").toString(), std::string("1,2"));
}

TEST(promisesMadeForPromiseItselfSettleAsTheirFunctionsWould)
{
    // Promise.resolve, reject, all, allSettled, any, race, try and withResolvers settle a promise of Promise's own in
    // place, and make its resolve and reject only where something is handed them: what each does is the same.
    js::Context ctx;
    ctx.eval(
             "var log = [];"
             "Promise.resolve(1).then(v => log.push('r' + v));"
             "Promise.reject(2).catch(v => log.push('j' + v));"
             "Promise.resolve({ then(f) { f(3); } }).then(v => log.push('t' + v));"
             "Promise.all([1, Promise.resolve(2), { then(f) { f(3); } }]).then(v => log.push('all' + v));"
             "Promise.all([1, Promise.reject(9)]).catch(v => log.push('allrej' + v));"
             "Promise.race([new Promise(r => r(5)), 6]).then(v => log.push('race' + v));"
             "Promise.any([Promise.reject(1), Promise.resolve(7)]).then(v => log.push('any' + v));"
             "Promise.any([Promise.reject(1)]).catch(e => log.push('anyerr' + e.constructor.name + e.errors));"
             "Promise.allSettled([1, Promise.reject(2)]).then(v => log.push('settled' + JSON.stringify(v)));"
             "var w = Promise.withResolvers(); w.promise.then(v => log.push('wr' + v)); w.resolve(8); w.resolve(9);"
             "Promise.try(() => 10).then(v => log.push('try' + v)); Promise.try(() => { throw 11; }).catch(v => log.push('tryerr' + v));"
             "class MyP extends Promise {} MyP.resolve(12).then(v => log.push('sub' + v + (MyP.resolve(1) instanceof MyP)));"
             "var p = Promise.resolve(13); log.push(Promise.resolve(p) === p);"
             "Promise.resolve(14).finally(() => log.push('fin')).then(v => log.push('afterfin' + v));"
             "var selfp = Promise.resolve().then(() => selfp); selfp.catch(e => log.push('self' + e.constructor.name));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join(' ')").toString(),
             std::string("true r1 j2 wr8 try10 tryerr11 sub12true fin t3 allrej9 race5 any7 anyerrAggregateError1 "
                         "settled[{\"status\":\"fulfilled\",\"value\":1},{\"status\":\"rejected\",\"reason\":2}] selfTypeError "
                         "all1,2,3 afterfin14"));
}

TEST(consoleGoesThroughThePrintHandler)
{
    js::Context ctx;
    std::string captured;
    ctx.setPrintHandler(
        [&captured](std::string_view line, bool) { captured += std::string(line); });
    ctx.eval("console.log('n =', 42, [1, 2], { a: 1 })");
    CHECK_EQ(captured, std::string("n = 42 [ 1, 2 ] { a: 1 }\n"));
}

TEST(arrayIsArrayFromNativeCodeAndElsewhere)
{
    // Array.isArray, the first built-in with a direct entry for native code: in a hot loop over arrays, objects, a proxy of
    // an array, a typed array; with no argument, through call and apply and a proxy; and new on it, which throws.
    const char* program =
        "var out = []; function S(v) { out.push(String(v)); }"
        "function f(x) { return Array.isArray(x); } var n = 0, xs = [[], {}, 'a', new Proxy([], {}), null, undefined, new Uint8Array(2)];"
        "for (var k = 0; k < 7000; k++) if (f(xs[k % 7])) n++; S(n); S(Array.isArray()); S(Array.isArray.call(null, [])); S(Array.isArray.apply(null, [{}]));"
        "S(Array.isArray.length); S(Array.isArray.name); S(new Proxy(Array.isArray, {})([1]));"
        "try { new Array.isArray([]); } catch (e) { S(e.constructor.name); }"
        "out.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("2000 false true false 1 isArray true TypeError"));
    }
}

TEST(arrayPushFromNativeCodeAndOnArrayLikes)
{
    // Array.prototype.push from native code onto an array, and on an array-like, a frozen array and null, where its direct
    // entry hands over to the generic one.
    const char* program =
        "var out = [], k; function S(v) { out.push(String(v)); }"
        "function f(a, i) { return a.push(i, i + 1); } var arr = [], n = 0;"
        "for (k = 0; k < 3000; k++) n += f(arr, k); S(n); S(arr.length); S(arr[5999]);"
        "var like = {length: 2, 0: 'a', 1: 'b'}; S(Array.prototype.push.call(like, 'c')); S(like[2] + like.length);"
        "var fr = Object.freeze([1]); try { fr.push(2); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { Array.prototype.push.call(null, 1); } catch (e) { S(e.constructor.name); }"
        "S([].push()); var b = [1]; b.push(); S(b.length); S(Array.prototype.push.length);"
        "var g = [], P = Array.prototype.push; function h(o, i) { return P.call(o, i); } for (k = 0; k < 3000; k++) h(k % 2 ? g : like, k); S(g.length); S(like.length);"
        "out.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("9003000 6000 3000 3 c3 TypeError:Cannot assign to read only property of a frozen array TypeError 0 1 1 1500 1503"));
    }
}

TEST(dataViewAndBufferGettersFromNativeCode)
{
    // DataView reads and writes and the byteLength, byteOffset and length getters of views, typed arrays and buffers, from
    // native code in a hot loop, with missing arguments, out of range, on the wrong receiver, through call and apply.
    const char* program =
        "var out = [], k; function S(v) { out.push(String(v)); }"
        "var buf = new ArrayBuffer(64), dv = new DataView(buf, 8), ta = new Float64Array(buf, 16, 4);"
        "function rw(i) { dv.setFloat64(i * 8, i + 0.5, true); dv.setInt16(40, -i, false); return dv.getFloat64(i * 8, true) + dv.getInt16(40) + dv.byteLength + ta.length + ta.byteLength + ta.byteOffset + buf.byteLength; }"
        "var s = 0; for (k = 0; k < 3000; k++) s += rw(k % 5); S(s);"
        "S(dv.getFloat64(8)); S(dv.getUint8(0)); S(dv.getFloat64()); dv.setUint32(0); S(dv.getUint32(0));"
        "dv.setBigInt64(16, -5n, true); S(dv.getBigInt64(16, true)); S(dv.getBigUint64(16, true));"
        "try { dv.getFloat64(100); } catch (e) { S(e.constructor.name); }"
        "try { DataView.prototype.getInt8.call({}, 0); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { Object.getOwnPropertyDescriptor(DataView.prototype, 'byteLength').get.call([]); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'byteLength').get.call(new SharedArrayBuffer(2)); } catch (e) { S(e.constructor.name); }"
        "try { Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Int8Array.prototype), 'length').get.call(dv); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "S(DataView.prototype.setFloat64.length); S(DataView.prototype.getFloat64.name); S(Object.getOwnPropertyDescriptor(DataView.prototype, 'byteLength').get.name);"
        "S(dv.getFloat32.call(dv, 0, true)); S(Reflect.apply(dv.getInt8, dv, [3]));"
        "out.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("517500 3.13984e-319 0 2.8363e-319 0 -5 18446744073709551611 RangeError TypeError:not a DataView TypeError:not a DataView TypeError TypeError:not a typed array 2 getFloat64 get byteLength 0 0"));
    }
}

TEST(collectionsFromNativeCode)
{
    // Map get, set and has, Set add and has, WeakMap get, set and has, WeakSet add and has from native code, with missing
    // arguments, keys that are no objects, NaN and -0, and each on the wrong kind of receiver.
    const char* program =
        "var out = [], k; function S(v) { out.push(String(v)); }"
        "var m = new Map(), st = new Set(), wm = new WeakMap(), ws = new WeakSet(), keys = [];"
        "for (k = 0; k < 20; k++) keys.push({k: k});"
        "function work(i) { var o = keys[i % 20]; m.set(i % 7, i); st.add(i % 5); wm.set(o, i); ws.add(o);"
        "  return (m.get(i % 7) | 0) + (m.has(i % 9) ? 1 : 0) + (st.has(i % 6) ? 2 : 0) + (wm.get(o) | 0) + (wm.has(o) ? 4 : 0) + (ws.has(o) ? 8 : 0); }"
        "var s = 0; for (k = 0; k < 4000; k++) s += work(k); S(s); S(m.size); S(st.size);"
        "S(m.get()); S(m.has()); m.set(); S(m.has(undefined)); S(st.add() === st); S(m.set(NaN, 1).get(NaN)); S(m.get(-0) === m.get(0));"
        "S(wm.get(1)); S(wm.has('x')); S(ws.has(null));"
        "try { wm.set(1, 2); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { ws.add(3); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { Map.prototype.get.call(st, 1); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { Set.prototype.has.call(m, 1); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { WeakMap.prototype.get.call(ws, {}); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { WeakSet.prototype.has.call({}, {}); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "S(Map.prototype.set.length); S(Set.prototype.has.name); S(WeakMap.prototype.set.call(wm, keys[0], 'v') === wm); S(wm.get(keys[0]));"
        "var sym = Symbol('s'); wm.set(sym, 'sym'); S(wm.get(sym));"
        "out.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("16053780 7 5 undefined false true true 1 true undefined false false TypeError:invalid value used as a WeakMap key TypeError:invalid value used in a WeakSet TypeError:not a Map TypeError:not a Set TypeError:not a WeakMap TypeError:not a WeakSet 2 has true v sym"));
    }
}

TEST(weakReferencesLetGoOfTheirTargets)
{
    // The target of a WeakRef stays for the job that made the reference or read it, and goes at a collection after
    // it; a FinalizationRegistry is called back with what it held for each target that went, not for one that was
    // unregistered or still lives; a target in a cycle goes too. The same with the compilers on.
    for (int mode = 0; mode < 2; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        js::Context ctx(options);
        ctx.eval("var log = [], reg = new FinalizationRegistry(function (h) { log.push(h); }), refs = [], tok = {}, kept = {k: 1};"
                 "(function () { for (var i = 0; i < 6; i++) { var o = {i: i}; if (i == 5) o.self = o; refs.push(new WeakRef(o));"
                 "  reg.register(o, 'h' + i, i == 2 ? tok : undefined); } })();"
                 "refs.push(new WeakRef(kept)); reg.register(kept, 'kept');"
                 "function alive() { return refs.map(function (r) { return r.deref() === undefined ? 0 : 1; }).join(''); }",
                 "<test>");
        CHECK_EQ(ctx.eval("alive()", "<test>").toString(), std::string("1111111"));
        ctx.collectGarbage();
        CHECK_EQ(ctx.eval("alive()", "<test>").toString(), std::string("1111111"));  // (the job that made them has not ended)
        ctx.runJobs();
        CHECK_EQ(ctx.eval("reg.unregister(tok) + ',' + reg.unregister(tok)", "<test>").toString(), std::string("true,false"));
        ctx.runJobs();
        ctx.collectGarbage();
        ctx.runJobs();
        CHECK_EQ(ctx.eval("alive() + ' ' + log.sort().join()", "<test>").toString(), std::string("0000001 h0,h1,h3,h4,h5"));
        // Read in this job: held to its end.
        ctx.eval("var w = new WeakRef({big: 1}); var seen = w.deref() !== undefined;", "<test>");
        ctx.collectGarbage();
        CHECK_EQ(ctx.eval("seen + ',' + (w.deref() !== undefined)", "<test>").toString(), std::string("true,true"));
        ctx.runJobs();
        ctx.collectGarbage();
        CHECK_EQ(ctx.eval("String(w.deref())", "<test>").toString(), std::string("undefined"));
        // A registry that goes calls nothing, and what it held goes with it.
        ctx.eval("var n = 0; (function () { var r = new FinalizationRegistry(function () { n++; }); r.register({}, 1); })();", "<test>");
        ctx.runJobs();
        ctx.collectGarbage();
        ctx.runJobs();
        CHECK_EQ(ctx.eval("n", "<test>").toString(), std::string("0"));
    }
}

TEST(stringAndMathMethodsFromNativeCode)
{
    // toLowerCase, toUpperCase, charAt, charCodeAt, startsWith, includes, substring, Math.sign, max and min from native code,
    // with missing arguments, objects converted by valueOf, a String object, and null as the receiver.
    const char* program =
        "var out = [], k; function S(v) { out.push(String(v)); }"
        "var words = ['Hello', 'WORLD', 'MiXeD', 'ÀÉÎ', ''];"
        "function w(i) { var x = words[i % 5]; return x.toLowerCase() + x.toUpperCase().charAt(1) + x.charCodeAt(0) + (x.startsWith('M') ? 1 : 0) + (x.includes('l') ? 2 : 0) + x.substring(1, 3) + Math.sign(i - 2000) + Math.max(i, 7, -1) + Math.min(i, 3); }"
        "var s = ''; for (k = 0; k < 3000; k++) s = w(k).slice(0, 30); S(s);"
        "S('abc'.charAt()); S('abc'.charCodeAt(9)); S('abc'.startsWith('b', 1)); S('abc'.substring(2, 0)); S('abc'.substring()); S('abc'.includes());"
        "S(Math.max()); S(Math.min()); S(Math.sign()); S(Math.max(1, NaN)); S(Math.min(-0, 0)); S(1 / Math.min(0, -0)); S(Math.sign(-0));"
        "S(Math.max({valueOf() { return 9; }}, 2)); S(String.prototype.toLowerCase.call(42)); S(new String('XY').toLowerCase());"
        "try { String.prototype.charAt.call(null); } catch (e) { S(e.constructor.name + ':' + e.message); }"
        "try { ''.includes.call(undefined); } catch (e) { S(e.constructor.name); }"
        "try { 'a'.startsWith(Symbol()); } catch (e) { S(e.constructor.name); }"
        "S(''.toLocaleLowerCase.name); S(''.charCodeAt.length); S(Math.max.length);"
        "out.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("NaN00129993 a NaN true ab abc false -Infinity Infinity NaN NaN 0 -Infinity 0 9 42 xy TypeError:String.prototype method called on null or undefined TypeError TypeError toLocaleLowerCase 1 2"));
    }
}

TEST(indexOfScansTheStorageAndReadsAHoleFromThePrototype)
{
    // indexOf and includes scan the elements as stored, by the target's kind; a hole is read the long way, from the
    // prototype, through a getter that may change the array.
    const char* program =
        "var o = {}, p = {}, s = Symbol(), out = [];"
        "var a = [1, o, 'x', p, NaN, -0, s, null, undefined];"
        "out.push(a.indexOf(o), a.indexOf(p), a.indexOf('x'), a.indexOf(NaN), a.indexOf(0), a.indexOf(s), a.indexOf(null), a.indexOf(undefined), a.indexOf({}), a.indexOf(p, 4), a.indexOf(o, -9), a.indexOf(1, -1));"
        "var n = [1.5, 2, 3, 0]; out.push(n.indexOf(3), n.indexOf(-0), n.indexOf('3'), n.indexOf(o));"
        "var h = [1, , 3]; out.push(h.indexOf(undefined)); Array.prototype[1] = o; out.push(h.indexOf(o)); delete Array.prototype[1];"
        "var hn = [1.5, , 2.5]; Array.prototype[1] = 7; out.push(hn.indexOf(7)); delete Array.prototype[1];"
        "var g = [0, , 2, 3]; Object.defineProperty(Array.prototype, 1, { get() { g.length = 1; return 'no'; }, configurable: true });"
        "out.push(g.indexOf(3)); delete Array.prototype[1];"
        "var big = []; for (var i = 0; i < 1000; i++) big.push({i}); var t = big[700], c = 0;"
        "for (var k = 0; k < 2000; k++) c += big.indexOf(t); out.push(c);"
        "out.join(\" \")";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1 3 2 -1 5 6 7 8 -1 -1 1 -1 2 3 -1 -1 -1 1 1 -1 1400000"));
    }
}

TEST(includesStartsFromItsSecondArgument)
{
    // includes takes a start, negative from the end, and finds NaN, holes as undefined and elements of the prototype.
    const char* program =
        "var o={}, out=[]; var a=[1,o,NaN,,'s'];"
        "out.push(a.includes(o), a.includes(NaN), a.includes(undefined), a.includes('s'), a.includes(1,1), a.includes(o,-4), a.includes(o,-3), a.includes(2), [].includes(undefined), [1,2].includes(2, 5), [,].includes(undefined));"
        "Array.prototype[3]=9; out.push(a.includes(9)); delete Array.prototype[3];"
        "out.join(\" \")";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("true true true true false true false false false false true true"));
    }
}

TEST(aPatternStartingWithOneUnitIsSearchedForIt)
{
    // A pattern whose every match starts with one code unit scans for that unit, eight at a time past the first few;
    // a surrogate half of a pair under u is left to the general scan.
    const char* program =
        "var s = 'abc'.repeat(1000) + 'xyz' + 'q'.repeat(7) + 'x', out = [];"
        "out.push(/xyz/.exec(s).index, /x/.test('abc'), /x/g.exec('aaaaaaaaaaaaaaaaaaaaxbx').index, 'aaxaaaaaaaaaaaxaaa'.replace(/x/g, '-'), /é/.exec('aaaaaaaaaaaaaaaaé').index, /\\ud83d/.exec('aaaaaaaaaaaa😀').index, /😀/u.exec('aaaaaaaaaaaa😀b').index, /x$/.exec(s).index, /(?:x)y/.exec(s).index, 'x'.match(/x/).index, ''.search(/x/), 'ab'.repeat(9).search(/b/));"
        "var re = /q+x/g; re.lastIndex = 2990; out.push(re.exec(s).index);"
        "out.join(\" \")";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("3000 false 20 aa-aaaaaaaaaaa-aaa 16 12 12 3010 3000 0 -1 1 3003"));
    }
}

TEST(arrayIsArrayInNativeCodeAsksAProxyTheLongWay)
{
    // Array.isArray done in native code: an array is one, a proxy is asked (and a revoked one throws), the rest are not.
    const char* program =
        "var out = [], vals = [[], [1], {}, 'x', 5, null, undefined, new Proxy([], {}), new Proxy({}, {}), new Uint8Array(2), function () {}, Object.create(Array.prototype), (function () { return arguments; })()];"
        "function f(v) { return Array.isArray(v); }"
        "var s = ''; for (var k = 0; k < 5000; k++) s = vals.map(f).join('');"
        "out.push(s, Array.isArray(), Array.isArray.call(null, []), Array.isArray([], 1));"
        "var rev = Proxy.revocable([], {}); rev.revoke(); try { Array.isArray(rev.proxy); } catch (e) { out.push(e.constructor.name); }"
        "for (var k = 0; k < 3000; k++) { try { f(rev.proxy); } catch (e) { s = e.constructor.name; } } out.push(s);"
        "out.join(\" \")";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("truetruefalsefalsefalsefalsefalsetruefalsefalsefalsefalsefalse false true true TypeError TypeError"));
    }
}

TEST(errorCaptureStackTrace)
{
    js::Context ctx;
    ctx.eval("function a() { return b(); } function b() { return c(); }"
             "function c() { const o = {}; Error.captureStackTrace(o, b); return o.stack; }");
    const std::string s = ctx.eval("a()").toString();
    CHECK(s.rfind("Error\n    at a (", 0) == 0);
    CHECK(s.find("at b") == std::string::npos);
    CHECK_EQ(ctx.eval("const e = { name: 'MyErr', message: 'boom' }; Error.captureStackTrace(e); e.stack.split('\\n')[0]")
                 .toString(),
             std::string("MyErr: boom"));
    CHECK_EQ(ctx.eval("Error.stackTraceLimit").toDouble(), 10.0);
    CHECK_EQ(ctx.eval("Error.stackTraceLimit = 1; function d(n) { return n ? d(n - 1) : new Error('x').stack; }"
                      "d(5).split('\\n').length")
                 .toDouble(),
             2.0);
    CHECK_EQ(ctx.eval("Error.stackTraceLimit = 0; new Error('y').stack").toString(), std::string("Error: y"));
    CHECK_EQ(ctx.eval("Error.stackTraceLimit = undefined; new Error('z').stack").toString(), std::string("Error: z"));
}

TEST(typedArrayFillCopiesTheFirstElementOn)
{
    // fill converts the value once and copies its bytes over the range: every kind, partial and relative ranges.
    js::Context ctx;
    CHECK_EQ(ctx.eval("Array.from(new Uint8Array(6).fill(300, 1, -1)).join()").toString(), std::string("0,44,44,44,44,0"));
    CHECK_EQ(ctx.eval("Array.from(new Int16Array(5).fill(-2, 2)).join()").toString(), std::string("0,0,-2,-2,-2"));
    CHECK_EQ(ctx.eval("Array.from(new Float64Array(4).fill(1.5, -3, 3)).join()").toString(), std::string("0,1.5,1.5,0"));
    CHECK_EQ(ctx.eval("Array.from(new Uint8ClampedArray(3).fill(300)).join()").toString(), std::string("255,255,255"));
    CHECK_EQ(ctx.eval("new BigInt64Array(7).fill(-1n).join()").toString(), std::string("-1,-1,-1,-1,-1,-1,-1"));
    CHECK_EQ(ctx.eval("Array.from(new Uint32Array(3).fill(1, 2, 1)).join()").toString(), std::string("0,0,0"));
    CHECK_EQ(ctx.eval("const s = new Uint16Array(new ArrayBuffer(12), 2, 4); s.fill(0xabcd, 1);"
                      "Array.from(new Uint8Array(s.buffer)).join()").toString(),
             std::string("0,0,0,0,205,171,205,171,205,171,0,0"));
}

TEST(arrayShiftQueue)
{
    // A queue of push and shift: each shift moves the start of the elements, not the elements (a quadratic shift
    // takes minutes here).
    CHECK_EQ(run("const q = []; let s = 0; for (let i = 0; i < 300000; i++) { q.push({ i }); q.push({ i }); s += q.shift().i; }"
                 " while (q.length) s += q.shift().i; s"),
             std::string("89999700000"));
    // Elements of each kind, holes, and the methods after shifts.
    CHECK_EQ(run("const a = [1, 2, 3, 4, 5, 6, 7, 8, 9]; a.shift(); a.shift(); a.unshift(0); a.splice(2, 1, 'x');"
                 " a.push(1.5); a[a.length + 1] = 2; a.shift(); a.join(',') + ' ' + a.length"),
             std::string("3,x,5,6,7,8,9,1.5,,2 10"));
    // A long queue drained to a few elements, then grown again.
    CHECK_EQ(run("const a = Array.from({ length: 5000 }, (_, i) => 'v' + i); while (a.length > 3) a.shift();"
                 " for (let i = 0; i < 2000; i++) a.push(i); a.slice(0, 4).join(',') + ' ' + a.length + ' ' + a[2002]"),
             std::string("v4997,v4998,v4999,0 2003 1999"));
}

TEST(builtinGettersReadInPlace)
{
    // byteLength, byteOffset and buffer of typed arrays, byteLength of ArrayBuffers and size of Maps and Sets, read by
    // compiled code without a call: every shape at one site, buffers resized and detached, receivers the getters refuse,
    // and getters replaced. The output is JSC's.
    CHECK_EQ(run(
                 "var log = [];"
                 "function hot(f, x) { let r = 0; for (let i = 0; i < 60000; i++) r = f(x); return r; }"
                 "function tryHot(f, x) { try { return hot(f, x); } catch (e) { return e.constructor.name; } }"
                 "const bl = x => x.byteLength, bo = x => x.byteOffset, sz = x => x.size, bf = x => x.buffer, len = x => x.length;"
                 "const ab = new ArrayBuffer(64), u8 = new Uint8Array(10), f64 = new Float64Array(ab, 16, 3), i16 = new Int16Array(ab, 2);"
                 "class Buf extends Uint8Array { }"
                 "const sub = new Buf(7), dv = new DataView(ab, 4, 8);"
                 "for (const x of [u8, f64, i16, sub, dv, ab, u8.subarray(3), f64.subarray(1, 1), new Uint8Array(0), new BigInt64Array(2)])"
                 "  log.push(hot(bl, x) + '/' + (x instanceof ArrayBuffer ? '-' : hot(bo, x)));"
                 "log.push(hot(bf, u8) === u8.buffer, hot(bf, f64) === ab, hot(bf, sub).byteLength, hot(x => x.buffer.byteLength, new Uint8Array(5)));"
                 "const rb = new ArrayBuffer(16, { maxByteLength: 32 }), track = new Uint8Array(rb, 4), fixed = new Uint16Array(rb, 8, 4), zero = new Uint8Array(ab, 8, 0);"
                 "log.push(hot(bo, zero), hot(bl, track), hot(bl, fixed), hot(bl, rb));"
                 "rb.resize(32); log.push(hot(bl, track), hot(bl, fixed), hot(bo, fixed), hot(bl, rb), hot(len, track));"
                 "rb.resize(10); log.push(hot(bl, track), hot(bl, fixed), hot(bo, fixed), hot(bo, track), hot(bl, rb));"
                 "rb.resize(2); log.push(hot(bl, track), hot(bo, track), hot(len, track));"
                 "const gone = new Uint8Array(8); const gb = gone.buffer; hot(bl, gone); gb.transfer();"
                 "log.push(hot(bl, gone), hot(bo, gone), hot(bl, gb), gb.detached, hot(bf, gone) === gb);"
                 "log.push(tryHot(bl, Object.create(Uint8Array.prototype)), tryHot(bo, Object.create(u8)), tryHot(sz, Object.create(Map.prototype)), tryHot(bl, Object.create(ArrayBuffer.prototype)));"
                 "const sab = new SharedArrayBuffer(24); log.push(hot(bl, sab), tryHot(x => Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'byteLength').get.call(x), sab));"
                 "Object.setPrototypeOf(sab, ArrayBuffer.prototype); log.push(tryHot(bl, sab));"
                 "const m = new Map(), s = new Set(); class M2 extends Map { }"
                 "const m2 = new M2([[1, 2]]); const m3 = new Map([[1, 1], [2, 2], [3, 3]]); m3.extra = 1; Object.freeze(m3);"
                 "function fill() { const mm = new Map(); for (let i = 0; i < 50; i++) mm.set(i, i); for (let i = 0; i < 20; i++) mm.delete(i * 2); return mm; }"
                 "let made; for (let i = 0; i < 20000; i++) made = fill();"
                 "log.push(hot(sz, m), hot(sz, s), hot(sz, m2), hot(sz, m3), hot(sz, made));"
                 "for (let i = 0; i < 100; i++) { m.set('k' + i, i); s.add(i % 10); } log.push(hot(sz, m), hot(sz, s));"
                 "for (let i = 0; i < 90; i++) m.delete('k' + i); s.delete(3); log.push(hot(sz, m), hot(sz, s)); m.clear(); log.push(hot(sz, m));"
                 "log.push(tryHot(sz, new WeakMap()), tryHot(x => Object.getOwnPropertyDescriptor(Map.prototype, 'size').get.call(x), s));"
                 "const keepSize = Object.getOwnPropertyDescriptor(Map.prototype, 'size');"
                 "Object.defineProperty(Map.prototype, 'size', { get() { return 42; }, configurable: true }); log.push(hot(sz, made), hot(sz, s));"
                 "Object.defineProperty(Map.prototype, 'size', keepSize); log.push(hot(sz, made));"
                 "const TA = Object.getPrototypeOf(Uint8Array.prototype), keepBl = Object.getOwnPropertyDescriptor(TA, 'byteLength');"
                 "Object.defineProperty(TA, 'byteLength', { get() { return -1; }, configurable: true }); log.push(hot(bl, u8), hot(bl, dv));"
                 "Object.defineProperty(TA, 'byteLength', keepBl); Object.defineProperty(u8, 'byteLength', { value: 99 }); log.push(hot(bl, u8), hot(bl, f64));"
                 "Object.setPrototypeOf(i16, Float64Array.prototype); log.push(hot(bl, i16), hot(bo, i16));"
                 "log.join(' ')"),
             std::string("10/0 24/16 62/2 7/0 8/4 64/- 7/3 0/24 0/0 16/0 true true 7 5 8 12 8 16 28 8 8 32 28 6 0 0 4 10 0 0 0 0 0 0 true true TypeError TypeError TypeError TypeError 24 TypeError TypeError 0 0 1 3 30 100 10 10 9 0  TypeError 42 9 30 -1 8 99 24 62 2"));
}

TEST(regexpSearchAndScansForTheFirstUnit)
{
    // search on a plain RegExp runs no exec and leaves lastIndex; a subclass, an own or a replaced exec are called. A
    // program that begins with a string or a set of ASCII units finds its start many units at a time: long subjects,
    // units past 255, matches at the ends of the blocks. The output is JSC's.
    CHECK_EQ(run(
                 "var log = [];"
                 "const s = 'ab12cd345 ef';"
                 "const g = /\\d+/g, y = /\\d+/y, p = /cd/; g.lastIndex = 7; y.lastIndex = 2;"
                 "log.push(s.search(g), g.lastIndex, s.search(y), y.lastIndex, s.search(p), s.search(/zz/), 'x'.search(/(?:)/), s.search('d3'), RegExp.$_ === s, RegExp.lastMatch);"
                 "p.lastIndex = 'q'; log.push(s.search(p), p.lastIndex);"
                 "const sub = new (class R extends RegExp { exec(t) { log.push('exec'); return super.exec(t); } })('cd'); log.push(s.search(sub));"
                 "const own = /cd/; own.exec = function () { log.push('own'); return null; }; log.push(s.search(own));"
                 "for (let i = 0; i < 20000; i++) s.search(g);"
                 "const keep = RegExp.prototype.exec; RegExp.prototype.exec = function (t) { log.push('patched'); return keep.call(this, t); }; log.push(s.search(/12/)); RegExp.prototype.exec = keep;"
                 "const fr = Object.freeze(/cd/); log.push(s.search(fr));"
                 "const big = 'x'.repeat(2000) + 'needle Z9 4242'; const L1 = String.fromCharCode(0x141), E1 = String.fromCharCode(0xe9);"
                 "log.push(big.search(/needle Z/), big.search(/[A-Z]\\d/), big.search(/\\d{4}/), big.search(/[!?]/), big.search(/ne+dle/), (E1.repeat(40) + 'A1').search(/[A-Z]\\d/), (L1.repeat(40) + '7').search(/\\d/), big.replace(/[A-Z]\\d/, '#').length, 'aXbXXcX1dX2'.search(/X\\d/), ('ab'.repeat(30) + 'abc').search(/abc/), ('a'.repeat(33) + 'b').search(/ab/), ('a'.repeat(17)).search(/ab/), ('q'.repeat(15) + '5').search(/[0-9]/), ('q'.repeat(16) + '5').search(/[0-9]/), ('q'.repeat(31) + '\\x7f').search(/[\\x7f\\x00]/), ('q'.repeat(20) + '\\0').search(/[\\x7f\\x00]/), (L1.repeat(20) + String.fromCharCode(0x130, 0x31)).search(/[01]/), ('ab'.repeat(20)).search(/ba$/), 'xxabxxab'.replace(/ab/g, '-'), ('z'.repeat(40) + 'ab').match(/(a)(b)/).index);"
                 "log.join(' ')"),
             std::string("2 7 -1 2 4 -1 0 5 true d3 4 q exec 4 own -1 patched 2 4 2000 2007 2010 -1 2000 40 40 2013 6 60 32 -1 15 16 31 20 21 -1 xx-xx- 40"));
}

TEST(regexpResultsAndPlainRegExpPaths)
{
    // What a match cuts out of a text: the whole text is the same string, a part is equal to a literal and usable as a
    // name. matchAll, replace with /g, split and test on a plain RegExp, a subclass and a replaced exec. A program that
    // has two known units at one place after its start, on subjects that end and begin in them. Texts of digits as
    // numbers. A part cut again and again is one cell: appending to it changes no other. The output is JSC's.
    CHECK_EQ(run(R"JS(var log = [];
const line = 'GET /api/users/1000/posts?limit=10&offset=7 HTTP/1.1';
const reA = /^(\w+) (\S+) HTTP\/(\d)\.(\d)$/, reB = /\/users\/(\d+)/, reC = /[&?]offset=(\d+)/;
let m = reA.exec(line);
log.push(m[0] === line, m[1] === 'GET', ({ GET: 5 })[m[1]], new Map([['GET', 6]]).get(m[1]), m[2], m[3] + m[4], m.index, m.input === line, m.groups, m.length);
switch (m[1]) { case 'GET': log.push('sw'); break; default: log.push('nosw'); }
const o = {}; o[reB.exec(line)[1]] = 1; log.push(Object.keys(o).join(), reB.exec(line)[1] === reB.exec('x/users/1000')[1], typeof m[1], m[1].length);
const long = 'k=' + 'v'.repeat(100) + ';';
m = /k=(v+)/.exec(long); log.push(m[1].length, m[1] === 'v'.repeat(100), m[0].slice(0, 4), /(v{70})/.exec(long)[1].length, /(;)/.exec(long)[1], /()/.exec(long)[1] === '', /(x)?k/.exec(long)[1]);
const named = /(?<a>\d)(?<b>x)?/d.exec('q7'); log.push(named.groups.a, named.groups.b, named.indices[1].join(), named.indices.groups.a.join(), named[0]);
// matchAll
const g = /\d+/g; g.lastIndex = 20;
log.push([...line.matchAll(g)].map(x => x[0] + '@' + x.index).join(), g.lastIndex);
g.lastIndex = 0; log.push([...line.matchAll(g)].map(x => x[0]).join(), [...'abc'.matchAll(/(?:)/g)].map(x => x.index).join(), [...'a\u{1f600}b'.matchAll(/(?:)/gu)].map(x => x.index).join(), [...'a\u{1f600}b'.matchAll(/(?:)/g)].map(x => x.index).join());
try { 'a'.matchAll(/a/); log.push('no throw'); } catch (e) { log.push(e.constructor.name); }
const it = 'a1b22'.matchAll(/\d+/g); log.push(Object.prototype.toString.call(it), it.next().value[0], it.next().value[0], it.next().done, it.next().done);
g.lastIndex = 2.5; log.push([...line.matchAll(g)].length, g.lastIndex); g.lastIndex = '30'; log.push([...line.matchAll(g)].length, g.lastIndex); g.lastIndex = 1e20; log.push([...line.matchAll(g)].length); g.lastIndex = -3; log.push([...line.matchAll(g)].length); g.lastIndex = 0;
log.push([...'x1y2'.matchAll(/(?<d>\d)/g)].map(x => x.groups.d).join(''), [...'aXbx'.matchAll(/x/gi)].length, [...'ab'.matchAll(/b/gy)].length, [...'ab'.matchAll(/a/gy)].length);
class R2 extends RegExp { exec(t) { log.push('sub'); return super.exec(t); } }
log.push([...'a1'.matchAll(new R2('\\d', 'g'))].length);
const ownFlags = /\d/g; Object.defineProperty(ownFlags, 'flags', { value: 'g' }); log.push([...'a1b2'.matchAll(ownFlags)].length);
const st = /a/g; const iter = 'aaa'.matchAll(st); st.lastIndex = 2; log.push(iter.next().value.index, st.lastIndex);
// replace with /g and no $
log.push(line.replace(/\d+/g, '#'), 'abc'.replace(/(?:)/g, '-'), 'a\u{1f600}b'.replace(/(?:)/gu, '-').length, 'aaa'.replace(/a/g, ''), 'aaa'.replace(/a+/g, 'b'), 'ab'.replace(/[ab]/g, '') === '', 'xax'.replace(/x/g, ''), 'abc'.replace(/z/g, 'q') === 'abc', '0123456789012345678901234567890123456789'.replace(/\d/g, 'ab').length, 'a-b-c-d-e-f-g-h-i-j-k-l-m-n-o-p-q-r-s-t'.replace(/-/g, '+'), 'aXbX'.replace(/x/gi, 'yy'));
const rg = /b/g; rg.lastIndex = 5; log.push('abab'.replace(rg, 'c'), rg.lastIndex, RegExp.lastMatch, RegExp['$\x60'], 'abab'.replace(/(b)/g, '[$1]'), 'abab'.replace(/b/g, () => '$1'), 'abab'.replace(/b/gy, 'c'), 'bbab'.replace(/b/gy, 'c'));
// split
log.push(JSON.stringify(line.split(/\s+/)), JSON.stringify('a1b2c'.split(/(\d)/)), JSON.stringify('a1b2c'.split(/(\d)|(x)/, 4)), JSON.stringify('abc'.split(/(?:)/)), JSON.stringify(''.split(/a/)), JSON.stringify(''.split(/(?:)/)), JSON.stringify('a b'.split(/ /y)), JSON.stringify('a\u{1f600}b'.split(/(?:)/u).length), 'abc'.split(/z/)[0] === 'abc', JSON.stringify('a,b,c'.split(/,/, 2)), JSON.stringify('a,b'.split(/,/, 0)), JSON.stringify('xay'.split(/a/).concat('aXb'.split(/x/i))));
// test and search by a pair of units at a place
const tg = /a/g; log.push(tg.test('ba'), tg.lastIndex, tg.test('ba'), tg.lastIndex); const ty = /a/y; ty.lastIndex = 1; log.push(ty.test('ba'), ty.lastIndex, ty.test('ba'), ty.lastIndex); tg.lastIndex = 9; log.push(tg.test('a'), tg.lastIndex, /a/.test(), /undefined/.test(), /1/.test(1));
const hits = []; const pats = [/[&?]offset=(\d+)/, /.bc/, /[ab]cd/, /\wxy/, /^.bc/m, /(?:a|b)cd/, /\d\dZZ/, /[^]q9/];
for (const p of pats) for (const s of [line, 'bc', 'xbc', 'xy', '0xy', 'a\nzbc', 'q9', 'Łq9', 'y'.repeat(37) + 'acd', 'y'.repeat(16) + '12ZZ', 'y'.repeat(15) + '12ZZ' + 'bcd', 'cd', 'ZZ12ZZ', 'x'.repeat(64) + '?offset=42', 'offset=1&offset=2']) {
    const first = s.search(p); let same = true; for (let i = 0; i < 40; i++) same = same && s.search(p) === first && p.test(s) === (first >= 0); hits.push(same ? first : 'DIFF'); }
log.push(hits.join());
// for-of asks for Symbol.iterator and next each time
const src = { n: 0, [Symbol.iterator]() { return { i: 0, next() { return this.i < 2 ? { value: this.i++, done: false } : { done: true }; } }; } };
let sum = 0; for (let k = 0; k < 50; k++) { for (const v of src) sum += v; if (k === 30) src[Symbol.iterator] = function () { return [10, 20][Symbol.iterator](); }; } log.push(sum);
const ip = Object.getPrototypeOf('a'.matchAll(/a/g)); const keepNext = ip.next; let calls = 0;
for (let k = 0; k < 40; k++) { if (k === 20) ip.next = function () { calls++; return keepNext.call(this); }; for (const x of 'a1b2'.matchAll(/\d/g)) sum += +x[0]; } ip.next = keepNext; log.push(sum, calls);
const keep = RegExp.prototype.exec; let patched = 0; RegExp.prototype.exec = function (t) { patched++; return keep.call(this, t); };
log.push([...'a1b2'.matchAll(/\d/g)].length, 'a1'.replace(/\d/g, 'x'), /\d/.test('5'), 'a1b'.split(/\d/).length, patched); RegExp.prototype.exec = keep;
log.push(+'007', +'123456789012345', +'1234567890123456', +' 12 ', +'', +'12a', +'0x10', +'1e3', +'-5', +'٣', Number('000000000000000000012'));
log.push(String.prototype.match.call(1234, /2(3)/)[1], String.prototype.search.call({ toString() { return 'xyz'; } }, /z/), 'a1b2'.match(/\d/g).join(), 'abc'.match(/z/g), 'abc'.match(/z/), 'abc'.search(/c/), 'x'.match(/(?:)/g).length);
const seen = []; for (let i = 0; i < 60; i++) { const m = /(\w+)-(\d+)/.exec('tok-' + (i % 3)); let a = m[1]; a += 'X' + i; a += a; seen.push(a.length, m[1] === 'tok', m[2]); if (/(\w+)-/.exec('tok-9')[1] !== 'tok') seen.push('BAD'); }
let acc = /(ab)/.exec('xxabxx')[1]; for (let i = 0; i < 40; i++) { acc += 'cd'; if (/(ab)/.exec('xxabxx')[1] !== 'ab') acc = 'BAD'; }
const cnt = {}; for (let i = 0; i < 30; i++) { const k = /(\w+)=/.exec('key' + (i % 3) + '=v')[1]; cnt[k] = (cnt[k] || 0) + 1; }
log.push(seen.join('').length, seen.includes('BAD'), acc.length, acc.slice(0, 6), JSON.stringify(cnt), 'k1=a;k2=b;k1=c;k1=d'.split(/;/).map(p => /(\w+)=/.exec(p)[1]).join());
log.join(' '))JS"),
             std::string("true true 5 6 /api/users/1000/posts?limit=10&offset=7 11 0 true  5 sw 1000 true string 3 100 true k=vv 70 ; true  7  1,2 1,2 7 10@32,7@42,1@49,1@51 20 1000,10,7,1,1 0,1,2,3 0,1,3,4 0,1,2,3,4 TypeError [object RegExp String Iterator] 1 22 true true 5 2.5 4 30 0 5 12 2 0 1 sub sub 1 2 0 2 GET /api/users/#/posts?limit=#&offset=# HTTP/#.# -a-b-c- 8  b true a true 80 a+b+c+d+e+f+g+h+i+j+k+l+m+n+o+p+q+r+s+t ayybyy acac 0 b aba a[b]a[b] a$1a$1 abab ccab [\"GET\",\"/api/users/1000/posts?limit=10&offset=7\",\"HTTP/1.1\"] [\"a\",\"1\",\"b\",\"2\",\"c\"] [\"a\",\"1\",null,\"b\"] [\"a\",\"b\",\"c\"] [\"\"] [] [\"a\",\"b\"] 3 true [\"a\",\"b\"] [] [\"x\",\"y\",\"a\",\"b\"] true 2 false 0 true 2 false 0 false 0 false true true 34,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,64,8,-1,-1,0,-1,-1,2,-1,-1,-1,-1,18,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,37,-1,19,-1,-1,-1,-1,-1,-1,-1,-1,0,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,0,-1,-1,2,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,37,-1,19,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,16,15,-1,2,-1,-1,-1,-1,-1,-1,-1,-1,-1,0,-1,-1,-1,-1,-1,-1,-1 601 721 60 2 ax true 2 9 7 123456789012345 1234567890123456 12 0 NaN 16 1000 -5 NaN 12 3 2 1,2   2 2 420 false 82 abcdcd {\"key0\":10,\"key1\":10,\"key2\":10} k1,k2,k1,k1"));
}

TEST(manyViewsOnOneBuffer)
{
    // Typed arrays on one buffer leave its list of views in one step each (a search of the list takes minutes here).
    CHECK_EQ(run("const b = new Uint8Array(64); let n = 0; for (let i = 0; i < 200000; i++) { const v = b.subarray(i & 31, 40);"
                 " n += v.length; } const keep = [b.subarray(1, 2), b.subarray(2, 4)]; b[1] = 7; n + ' ' + keep[0][0] + ' ' + keep[1].length"),
             std::string("4900000 7 2"));
}

TEST(typedArraySpeciesAsMadeUntilChanged)
{
    // subarray, slice and map make a typed array of the same kind without the species lookups while the constructor, its
    // prototype and the species getter are as made; each change is seen. The output is JSC's.
    CHECK_EQ(run(
                 "var log = [];"
                 "function warm(C) { const a = new C(8); for (let i = 0; i < 300; i++) { a.subarray(1, 3); a.slice(1, 3); a.map(x => x); } return a; }"
                 "{ const a = warm(Int8Array); a.constructor = { [Symbol.species]: function (b, o, l) { log.push('own' + (typeof b)); return new Int16Array(4); } };"
                 "  log.push(a.subarray(1, 3).constructor.name, a.slice(1, 3).constructor.name); }"
                 "{ const a = warm(Uint16Array); Object.defineProperty(Uint16Array, Symbol.species, { value: Uint32Array, configurable: true });"
                 "  log.push(a.subarray(2, 4).constructor.name + a.subarray(2, 4).length, a.slice(1, 3).constructor.name); delete Uint16Array[Symbol.species];"
                 "  log.push(a.subarray(1, 3).constructor.name); }"
                 "{ const a = warm(Int16Array); const keep = Int16Array.prototype.constructor;"
                 "  Int16Array.prototype.constructor = { [Symbol.species]: Float32Array };"
                 "  log.push(a.slice(0, 2).constructor.name); Int16Array.prototype.constructor = keep; log.push(a.slice(0, 2).constructor.name); }"
                 "{ const a = warm(Int32Array); const keep = Object.getPrototypeOf(Int32Array);"
                 "  Object.setPrototypeOf(Int32Array, { get [Symbol.species]() { log.push('asked'); return undefined; } });"
                 "  log.push(a.subarray(0, 2).constructor.name); Object.setPrototypeOf(Int32Array, keep); }"
                 "{ const a = warm(Uint32Array); Object.setPrototypeOf(a, Float64Array.prototype);"
                 "  log.push(Object.getPrototypeOf(Uint32Array.prototype.subarray.call(a, 0, 1)) === Float64Array.prototype); }"
                 "{ const a = warm(Float32Array); const TA = Object.getPrototypeOf(Float32Array);"
                 "  const d = Object.getOwnPropertyDescriptor(TA, Symbol.species);"
                 "  Object.defineProperty(TA, Symbol.species, { get() { log.push('getter'); return Uint8Array; }, configurable: true });"
                 "  log.push(a.subarray(0, 2).constructor.name, a.slice(0, 2).constructor.name); Object.defineProperty(TA, Symbol.species, d);"
                 "  log.push(a.subarray(0, 2).constructor.name); }"
                 "{ class B extends Uint8Array { }; const b = new B(4); for (let i = 0; i < 300; i++) b.subarray(1); log.push(b.subarray(1) instanceof B, b.slice(1) instanceof B, b.subarray(1).length); }"
                 "log.join(' ')"),
             std::string("ownobject ownnumber Int16Array Int16Array Uint32Array2 Uint32Array Uint16Array Float32Array Int16Array asked Int32Array true getter getter Uint8Array Uint8Array Float32Array true true 3"));
}

TEST(typedArrayMakesItsBufferWhenAsked)
{
    // A typed array made with a length has its bytes alone; its ArrayBuffer is made around them when something asks.
    // The output is JSC's but for one value: the RangeError for 2^31 elements (JSC allocates them).
    CHECK_EQ(run(
                 "var log = [];"
                 "function make(n) { return new Uint8Array(n); }"
                 "let keep = [];"
                 "for (let i = 0; i < 20000; i++) { const a = make(8); a[3] = i; if (i % 5000 === 0) keep.push(a); }"
                 "const a = keep[1]; const buf = a.buffer;"
                 "log.push(a[3], buf === a.buffer, buf.byteLength, a.byteOffset, a.byteLength, new Uint8Array(buf)[3], new DataView(buf).getUint8(3));"
                 "const view = a.subarray(2, 6); view[0] = 9; log.push(a[2], view.buffer === buf, view.byteOffset, view.length);"
                 "const f = new Float64Array(4); f[1] = 1.5; log.push(f.buffer.byteLength, new Float64Array(f.buffer, 8, 1)[0], f.byteLength);"
                 "const z = new Uint8Array(0); log.push(z.length, z.buffer.byteLength, z.subarray(0).length, z.slice().length);"
                 "let b2 = (() => { const t = new Uint8Array(16); t[5] = 77; return t.buffer; })(); log.push(new Uint8Array(b2)[5]);"
                 "const t3 = new Uint8Array(4); t3[0] = 5; const moved = t3.buffer.transfer(8); log.push(t3.length, t3.byteLength, t3.byteOffset, moved.byteLength, new Uint8Array(moved)[0]);"
                 "let threw = ''; try { t3.subarray(0, 1).fill(1); } catch (e) { threw = e.constructor.name; } log.push(threw);"
                 "log.push(Object.getPrototypeOf(Reflect.construct(Uint8Array, [2], Object)) === Object.prototype, Reflect.construct(Uint8Array, [2], Object).length);"
                 "try { Uint8Array(2); } catch (e) { log.push(e.constructor.name); }"
                 "try { new Uint8Array(-1); } catch (e) { log.push(e.constructor.name); }"
                 "function mk(n) { return new Int16Array(n); }"
                 "for (let i = 0; i < 20000; i++) mk(i & 3);"
                 "log.push(mk(3.7).length, mk('5').length, mk(undefined).length, mk(null).length, mk([1, 2]).length, mk(true).length);"
                 "try { mk(-1); } catch (e) { log.push(e.constructor.name); }"
                 "try { mk(2 ** 31); } catch (e) { log.push(e.constructor.name); }"
                 "log.push(Object.keys(new Uint8Array(2)).join(), JSON.stringify(new Uint8Array(2)), ArrayBuffer.isView(make(1)), Object.isFrozen(make(0)));"
                 "const s = new Uint8Array([1, 2, 3, 4, 5]); log.push(s.slice(1, 4).join(''), s.subarray(1, 4).slice(1).join(''), s.map(x => x * 2).join(''), s.filter(x => x & 1).join(''), s.toReversed().join(''), s.with(0, 9).join(''));"
                 "const ov = new Uint8Array([1, 2, 3, 4, 5, 6]); class Ov extends Uint8Array { static get [Symbol.species]() { return function () { return ov.subarray(1); }; } }"
                 "const src2 = new Ov(ov.buffer, 0, 4); log.push(src2.slice(0, 4).join(''), ov.join(''));"
                 "log.join(' ')"),
             std::string("136 true 8 0 8 136 136 9 true 2 4 32 1.5 32 0 0 0 0 77 0 0 0 8 5 TypeError true  TypeError RangeError 3 5 0 0 2 1 RangeError RangeError 0,1 {\"0\":0,\"1\":0} true false 234 34 246810 135 54321 92345 11116 111116"));
}

TEST(newOfAClassWithNoConstructorOnceThatConstructorIsCompiled)
{
    // The constructor a class gets without writing one is compiled once it has run often in the interpreter. `new` in
    // compiled code still takes the long way then: the constructor the class inherits runs, or the typed array is made.
    CHECK_EQ(run("class A { constructor(x) { this.x = x; this.nt = new.target.name; } } class B extends A {} class C extends B { y = 2; }"
                 "class FB extends Uint8Array {}"
                 "function f1(K, v) { return new K(v); } function f2(K, v) { return new K(v); } function f3(K, v) { return new K(v); }"
                 "let s = 0;"
                 "for (let r = 0; r < 3; r++) for (const f of [f1, f2, f3]) for (let i = 0; i < 20000; i++) {"
                 "  const b = f(B, i), c = f(C, i), t = f(FB, i & 7);"
                 "  s += b.x + c.x + c.y + t.length + (b.nt === 'B') + (c.nt === 'C') + (t instanceof FB) + (Object.getPrototypeOf(c) === C.prototype); }"
                 "s"),
             std::string("3601530000"));
}

TEST(classOverATypedArrayMakesItWithoutItsImplicitConstructors)
{
    // `new` of a class with no constructor of its own over a typed array's makes the typed array with the class's
    // prototype; a constructor, a field, another new target and a changed parent are what they were. The output is JSC's.
    CHECK_EQ(run(
                 "var log = [];"
                 "class FB extends Uint8Array { }"
                 "class FB2 extends FB { }"
                 "class Own extends Uint8Array { constructor(n) { super(n * 2); this.tag = 'own'; } }"
                 "class Fld extends Float64Array { x = 5; }"
                 "function mk(C, ...a) { return new C(...a); }"
                 "function mk1(C, a) { return new C(a); }"
                 "function mk3(C, a, b, c) { return new C(a, b, c); }"
                 "const ab = new ArrayBuffer(32);"
                 "let last;"
                 "for (let i = 0; i < 30000; i++) { last = mk1(FB, 8); mk1(FB2, i & 7); mk3(FB, ab, 4, 8); mk1(Own, 2); mk1(Fld, 3); }"
                 "const a = mk1(FB, 8), b = mk1(FB2, 3), c = mk3(FB, ab, 4, 8), d = mk1(Own, 2), e = mk1(Fld, 3), f = mk1(FB, [1, 2, 3]), g = mk1(FB, new Uint16Array([7, 8])), h = mk1(FB, 2.9), z = mk(FB);"
                 "log.push(a instanceof FB, a.constructor === FB, a.length, Object.getPrototypeOf(a) === FB.prototype, a.buffer.byteLength);"
                 "log.push(b instanceof FB2, b instanceof FB, b.length, c.buffer === ab, c.byteOffset, c.length, d.length, d.tag, e.x, e.length, e instanceof Fld);"
                 "log.push(f.join(''), g.join(''), h.length, z.length, a.subarray(1, 3) instanceof FB, a.slice(1, 3) instanceof FB, a.map(x => x) instanceof FB);"
                 "try { mk1(FB, -1); } catch (err) { log.push(err.constructor.name); }"
                 "try { mk3(FB, ab, 40, 1); } catch (err) { log.push(err.constructor.name); }"
                 "try { mk3(Uint16Array, ab, 3, 1); } catch (err) { log.push(err.constructor.name); }"
                 "try { FB(3); } catch (err) { log.push(err.constructor.name); }"
                 "let seen; class NT extends Uint8Array { }; const R = Reflect.construct(NT, [4], FB2); log.push(R instanceof FB2, R instanceof NT, R.length);"
                 "Object.setPrototypeOf(FB, Uint16Array); log.push(mk1(FB, 4).byteLength, mk1(FB, 4) instanceof FB, mk1(FB2, 2).byteLength);"
                 "Object.setPrototypeOf(FB, function () { return { made: 1 }; }); let r; try { r = mk1(FB, 4); log.push(typeof r, r.made, r instanceof FB); } catch (err) { log.push(err.constructor.name); }"
                 "log.join(' ')"),
             std::string("true true 8 true 8 true true 3 true 4 8 4 own 5 3 true 123 78 2 0 true true true RangeError RangeError RangeError TypeError true false 4 8 true 4 object 1 false"));
}

TEST(promiseAllWithoutElementFunctionsWhereNothingSeesThem)
{
    // Promise.all and allSettled of plain promises and values take internal reactions; a `then` or `Promise.resolve`
    // replaced, or a subclass, sees the element functions as before.
    js::Context ctx;
    ctx.eval("var log = [], ps = [];"
             "for (let i = 0; i < 100000; i++) ps.push(i % 3 ? Promise.resolve(i) : i);"
             "Promise.all(ps).then(v => log.push('big' + v.length + ':' + v[99999]));"
             "let late; const pending = new Promise(r => { late = r; });"
             "Promise.allSettled([pending, Promise.reject(1)]).then(v => log.push('late' + v.map(e => e.status).join()));"
             "const odd = Promise.resolve(5); odd.then = function (f, r) { log.push('own then'); return Promise.prototype.then.call(this, f, r); };"
             "Promise.all([odd]).then(v => log.push('odd' + v));"
             "class Sub extends Promise {} Sub.all([1, Sub.resolve(2)]).then(v => log.push('sub' + v + (this instanceof Object)));"
             "const keep = Promise.resolve; Promise.resolve = function (v) { log.push('resolve'); return keep.call(this, v); };"
             "Promise.all([3]).then(v => log.push('patched' + v)); Promise.resolve = keep;"
             "late(4);");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join(' ')").toString(),
             std::string("own then resolve big100000:99999 odd5 sub1,2true patched3 latefulfilled,rejected"));  // as JSC
}

TEST(promiseResolversShareTheirHeaderUntilChanged)
{
    // A promise's resolve and reject functions share one slot header and Rare until a program changes one: a property
    // added, deleted (a dictionary), defined, frozen; bound; called twice; and the pair a thenable gets after the
    // constructor's ran. Many are kept and freed at the end.
    js::Context ctx;
    ctx.eval("var log = [], keep = [];"
             "let r1, j1; const p1 = new Promise((a, b) => { r1 = a; j1 = b; });"
             "r1.tag = 'x'; delete r1.tag; r1.other = 2; Object.defineProperty(j1, 'z', { value: 3 }); Object.freeze(j1);"
             "log.push(r1.length + ':' + r1.name + ':' + r1.other + ':' + j1.z + ':' + Object.isFrozen(j1) + ':' + typeof r1.bind);"
             "r1(1); r1(2); j1(3); p1.then(v => log.push('p1 ' + v));"
             "const w = Promise.withResolvers(); const b = w.reject.bind(null, 'bound'); b(); w.resolve(9); w.promise.catch(e => log.push('w ' + e));"
             "let r3; const p3 = new Promise(a => { r3 = a; });"
             "r3({ then(ok) { ok('thenable'); ok('twice'); } }); r3('late'); p3.then(v => log.push('p3 ' + v));"
             "for (let i = 0; i < 20000; i++) { let a; keep.push(new Promise(x => { a = x; })); keep.push(a); }"
             "keep[19999](7); keep[19998].then(v => log.push('kept ' + v));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join(' ')").toString(), std::string("1::2:3:true:function p1 1 w bound kept 7 p3 thenable"));
}

TEST(promiseExecutorRunsInPlace)
{
    // `new Promise(arrow)` runs the arrow's body in place while `Promise` is %Promise% (`Compiler::promiseInPlace`):
    // a throw rejects unless settled before, `return` ends the body, a parameter only called settles the promise, one
    // that escapes, is shadowed or reassigned is a function, and another `Promise` takes the closure and `new`. The
    // loops run long enough for compiled code. The expected text is what JSC prints.
    js::Context ctx;
    ctx.eval("var log = [];"
             "const p1 = new Promise(r => r(1)); p1.then(v => log.push('p1 ' + v));"
             "new Promise(() => { throw new Error('e2'); }).catch(e => log.push('p2 ' + e.message));"
             "new Promise(r => { r(3); throw new Error('no'); }).then(v => log.push('p3 ' + v));"
             "let s4; new Promise((r, j) => { s4 = [r, j]; }).then(v => log.push('p4 ' + v + s4[0].length)); s4[0](4); s4[1](0);"
             "new Promise(r => { for (let i = 0; ; i++) { if (i === 5) { try { r(i); return; } finally { log.push('fin'); } } } r(-1); }).then(v => log.push('p5 ' + v));"
             "new Promise(r => { { let r = v => log.push('inner ' + v); r(6); } r(60); }).then(v => log.push('p6 ' + v));"
             "new Promise(r => { r = v => log.push('swapped ' + v); r(7); });"
             "const o9 = { v: 9, m() { return new Promise(r => r(this.v)); } }; o9.m().then(v => log.push('p9 ' + v));"
             "const P = Promise; Promise = class extends P { constructor(e) { log.push('sub'); super(e); } };"
             "function f10() { return new Promise(r => r(10)); } f10().then(v => log.push('p10 ' + v)); Promise = P; f10().then(v => log.push('p10b ' + v));"
             "log.push(3 + (new Promise(r => { 7; }) ? 1 : 0));"
             "new Promise(r => { a: for (;;) { break a; } r(11); }).then(v => log.push('p11 ' + v));"
             "(async () => log.push('p12 ' + await new Promise(r => r(12))))();"
             "function* g13() { yield new Promise(r => r(13)); } g13().next().value.then(v => log.push('p13 ' + v));"
             "new Promise(r => r(undefinedName14)).catch(e => log.push('p14 ' + e.name));"
             "let sum = 0; for (let i = 0; i < 20000; i++) new Promise(r => r(i)).then(v => { sum += v; });"
             "let last, bad = 0; for (let i = 0; i < 20000; i++) { last = new Promise((r, j) => { if (i % 2) j(i); else r(i); }); last.catch(() => { bad++; }); } last.catch(e => log.push('last ' + e + ' ' + bad));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join(' ') + ' sum' + sum").toString(),
             std::string("fin inner 6 swapped 7 sub sub 4 p1 1 p2 e2 p3 3 p4 41 p5 5 p6 60 p9 9 p10 10 p10b 10 p11 11 p12 12 p13 13 p14 ReferenceError last 19999 10000 sum199990000"));
}

TEST(promiseKeepsPropertiesAndManyReactions)
{
    // A promise has no slots in its cell: its own properties go to a slot buffer. The reactions after the first are
    // in a list made for the second. The expected text is what node and JSC print.
    js::Context ctx;
    ctx.eval(
             "var log = []; "
             "const L = s => log.push(s); "
             "const p = new Promise(r => setR = r); "
             "var setR; "
             "p.a = 1; "
             "p.b = 'two'; "
             "p.c = [3]; "
             "p.d = 4; "
             "p.e = 5; "
             "for (let i = 0; "
             "i < 6; "
             "i++) p.then(v => L('r' + i + v)); "
             "p.then(null, null).then(v => L('pass' + v)); "
             "p.finally(() => L('fin')); "
             "L(Object.keys(p).join('') + p.a + p.b + p.c + p.d + p.e); "
             "setR('!'); "
             "const q = Promise.reject(new Error('no')); "
             "q.x = 1; "
             "for (let i = 0; "
             "i < 4; "
             "i++) q.catch(e => L('c' + i + e.message)); "
             "q.then(() => L('never'), e => L('rej' + q.x)); "
             "class MyP extends Promise {} const m = MyP.resolve(7); "
             "m.tag = 't'; "
             "m.then(v => L('my' + v + m.tag + (m.then(() => 0) instanceof MyP))); "
             "let keep = []; "
             "for (let i = 0; "
             "i < 20000; "
             "i++) { const z = Promise.resolve(i); "
             "if (i % 5000 == 0) { z.k = i; "
             "keep.push(z); "
             "z.then(v => L('k' + v + z.k)); "
             "z.then(v => L('K' + v)); "
             "z.then(v => L('KK' + v)); "
             "} else z.then(v => v); "
             "} const w = Promise.withResolvers(); "
             "w.promise.p1 = 1; "
             "w.promise.then(v => L('w' + v + w.promise.p1)); "
             "w.promise.then(v => L('W' + v)); "
             "w.resolve('ok'); "
             "p.then(v => L('late' + v)); ");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join(' ')").toString(),
             std::string("abcde1two345 r0! r1! r2! r3! r4! r5! fin c0no c1no c2no c3no rej1 my7ttrue k00 K0 KK0 k50005000 K5000 KK5000 "
                         "k1000010000 K10000 KK10000 k1500015000 K15000 KK15000 wok1 Wok late! pass!"));
}

TEST(builtinShortcutsKeepTheirResults)
{
    // Object.keys from the shape, spread and Object.assign by the shape, slice and Array.from in one step, toFixed by
    // whole numbers, parseInt of a few digits, the search of indexOf and its kin. The expected text is what JSC prints.
    js::Context ctx;
    CHECK_EQ(ctx.eval(
             "var o = []; var sym = Symbol('s'); var a = {b: 1, 2: 'x', a: 2, 1: 'y', [sym]: 5}; var h = {x: 1}; "
             "Object.defineProperty(h, 'hid', {value: 2, enumerable: false}); h.y = 3; var g = {get g() { return 1; }, v: "
             "2}; var big = {}; for (var i = 0; i < 300; i++) big['k' + i] = i; o.push(Object.keys(a).join(), "
             "Object.keys(h).join(), Object.keys(g).join(), Object.keys(big).length, Object.keys(Object.create({inh: "
             "1})).length); var s1 = {...a}, s2 = {...h}, s3 = {...g}, s4 = {pre: 0, ...h, y: 9}; s1.a = 100; delete s2.x; "
             "o.push(JSON.stringify([s1, s2, s3, s4, a, h]), s1[sym], Object.getOwnPropertyDescriptor(s3, 'g').value); var "
             "hit = 0; Object.defineProperty(Object.prototype, 'trap', {set(v) { hit += v; }, configurable: true}); var t1 = "
             "Object.assign({}, {trap: 7, other: 1}), t2 = {...{trap: 7, other: 1}}; delete Object.prototype.trap; "
             "o.push(Object.keys(t1).join(), hit, Object.keys(t2).join(), JSON.stringify(Object.assign({}, h, a)), "
             "Object.isFrozen(Object.assign({}, Object.freeze({z: 1})))); var ia = [1, 2, 3, 4, 5, 6, 7, 8, 9], na = [1.5, "
             "2.5, 3.5], ha = [1, , 3]; var sl = ia.slice(2, 5); sl.push('x'); var ns = na.slice(1); ns.push('s'); "
             "o.push(sl.join(), ns.join(), ia.join(), na.join(), 1 in ha.slice(), ha.slice(-2).length, ia.slice(7, "
             "100).join(), ia.slice(5, 2).length); var f1 = Array.from(ha), f2 = Array.from(na); f2.push(7); o.push(1 in f1, "
             "f1.length, f2.join(), na.length, Array.from('ab').join(), Array.from(ia, x => x * 2)[8]); var own = [1, 2]; "
             "own[Symbol.iterator] = function* () { yield 'own'; }; o.push(Array.from(own).join()); "
             "o.push((1.005).toFixed(2), (2.5).toFixed(0), (1.45).toFixed(1), (-1.5).toFixed(0), (-0.0001).toFixed(2), "
             "(1e20).toFixed(2), (0.000001).toFixed(7), (123.456).toFixed(30), (5e-324).toFixed(3), "
             "(4503599627370496.5).toFixed(1), (0.5).toFixed(22), (0.1).toFixed(23)); o.push(parseInt('123456789012345'), "
             "parseInt('1234567890123456'), parseInt('99999999999999999999'), parseInt('0x1f', 0), parseInt('0X1F', 16), "
             "parseInt('-0x10'), parseInt('0x1f', 10), parseInt('000123'), parseInt('12abc'), parseInt(''), parseInt('-0') "
             "=== 0 && 1 / parseInt('-0') < 0); var hay = 'the quick brown fox jumps over the lazy dog'; "
             "o.push(hay.indexOf('lazy'), hay.indexOf('the', 1), hay.indexOf(''), hay.indexOf('', 99), hay.indexOf('dog!'), "
             "hay.includes('g', 42), hay.includes('g', 43), 'aXaXaXaXb'.indexOf('aXb'), 'aaab'.indexOf('ab', -5), "
             "hay.startsWith('quick', 4), hay.endsWith('lazy', 39), hay.startsWith(''), ''.endsWith(''), "
             "'ab'.startsWith('abc')); o.join(' ')").toString(),
             std::string("1,2,b,a x,y g,v 300 0 [{\"1\":\"y\",\"2\":\"x\",\"b\":1,\"a\":100},{\"y\":3},{\"g\":1,\"v\":2},{\"pre\":0,\"x\":1,\"y\":9},{\"1\":\"y\",\"2\":\"x\",\"b\":1,\"a\":2},{\"x\":1,\"y\":3}] 5 1 other 7 trap,other {\"1\":\"y\",\"2\":\"x\",\"x\":1,\"y\":3,\"b\":1,\"a\":2} false 3,4,5,x 2.5,3.5,s 1,2,3,4,5,6,7,8,9 1.5,2.5,3.5 false 2 8,9 0 true 3 1.5,2.5,3.5,7 3 a,b 18 own 1.00 3 1.4 -2 -0.00 100000000000000000000.00 0.0000010 123.456000000000003069544618483633 0.000 4503599627370496.0 0.5000000000000000000000 0.10000000000000000555112 123456789012345 1234567890123456 100000000000000000000 31 31 -16 0 123 12 NaN true 35 31 0 43 -1 true false 6 2 true true true true false"));
}

TEST(errorStackOfTheSamePlaceIsKept)
{
    // An error made again in the same place takes the text of the frames from the error before it. The first line, a
    // change of Error.stackTraceLimit and another place still show.
    js::Context ctx;
    CHECK_EQ(ctx.eval(
             "function mk(i) { return new Error('m' + i); } function deep(n, i) { return n ? deep(n - 1, i) : mk(i); } var "
             "es = []; for (var i = 0; i < 4; i++) es.push(i == 2 ? deep(3, i) : mk(i)); var tail = function (s) { return "
             "s.slice(s.indexOf('at ')); }; var lines = function (e) { return e.stack.split('at ').length; }; var r = "
             "[es[0].stack.slice(0, 9), es[1].stack.slice(0, 9), tail(es[0].stack) === tail(es[1].stack), tail(es[0].stack) "
             "=== tail(es[3].stack), tail(es[2].stack) !== tail(es[0].stack), lines(es[2]) - lines(es[0])]; "
             "Error.stackTraceLimit = 1; r.push(lines(deep(5, 0))); Error.stackTraceLimit = 0; r.push(mk(9).stack); "
             "Error.stackTraceLimit = 10; r.push(lines(mk(5)) === lines(es[0])); var own = mk(6); own.stack = 'own'; "
             "r.push(own.stack, mk(7).stack.slice(0, 9)); class E2 extends Error { constructor(m) { super(m); } } "
             "r.push(lines(new E2('x')) === lines(es[0]) - 1, new E2('x').stack.slice(0, 8)); r.join(' ')").toString(),
             std::string("Error: m0 Error: m1 true true true 4 2 Error: m9 true own Error: m7 true Error: x"));
}

TEST(arrayCallbackLoopsInScript)
{
    // forEach, map, filter, some, every, find, findIndex, findLast, findLastIndex and reduce hand a call to a loop written
    // in JavaScript (builtins_array.cpp) once the VM has done 4096 elements and the array has 8 or more. The first
    // statement does that many; every array after it is long enough. Holes, changes made by the callback, elements and
    // setters of a prototype, a subclass, a proxy and the order of its traps, errors and stacks are as the native
    // loops have them: the expected text is what they give (SCRIPT_VM_SCRIPTCB=0), and JSC but for the stack lines.
    js::Context ctx;
    CHECK_EQ(ctx.eval(
             "var o = []; var P = Array.prototype; var warm = []; for (var i = 0; i < 6000; i++) warm.push(i); var ws = 0; "
             "warm.forEach(function (v) { ws += v; }); o.push(ws); function L(tail) { return [10, 11, 12, 13, 14, 15, 16, "
             "17].concat(tail || []); } var h = [1, , 3, undefined, 5, , 7, 8, , 10]; var a = [5, 1, 4, 2, 3, 9, 8, 7, 6, "
             "0]; var m1 = h.map(function (v) { return v; }); o.push(m1.length, 1 in m1, 3 in m1, 5 in m1, 8 in m1, "
             "h.filter(function () { return true; }).join(), JSON.stringify(a.map(function (v, i, r) { return v * 2 + i + (r "
             "=== a ? 0 : 100); }))); var log = []; h.forEach(function (v, i) { log.push(i); }); h.find(function (v, i) { "
             "log.push('f' + i); }); h.findLast(function (v, i) { log.push('l' + i); }); h.findIndex(function (v, i) { "
             "log.push('x' + i); }); h.findLastIndex(function (v, i) { log.push('y' + i); }); h.some(function (v, i) { "
             "log.push('s' + i); }); h.every(function (v, i) { log.push('e' + i); return true; }); o.push(log.join('')); "
             "o.push(a.some(function (v) { return v > 8; }), a.every(function (v) { return v > 0; }), a.find(function (v) { "
             "return v > 7; }), a.findIndex(function (v) { return v == 9; }), a.findLast(function (v) { return v < 3; }), "
             "a.findLastIndex(function (v) { return v > 99; }), a.reduce(function (x, y) { return x + y; }, 0), "
             "a.reduce(function (x, y) { return x + y; }, undefined), h.reduce(function (x, y, i) { return x + '|' + i + y; "
             "}, 's'), a.reduce(function (x, y) { return x + y; })); var m = L(); log = []; m.forEach(function (v, i) { "
             "log.push(v); if (i == 0) m.push(99); if (i == 1) { m.pop(); m.pop(); m.pop(); } }); o.push(log.join(), "
             "m.join()); m = L(); var r1 = m.map(function (v, i) { if (i == 0) delete m[5]; return v; }); o.push(r1.join(), "
             "5 in r1, r1.length); m = L(); r1 = m.map(function (v, i) { if (i == 2) m.length = 4; return v + 1; }); "
             "o.push(r1.join(), 6 in r1, r1.length); m = L(); r1 = m.map(function (v, i) { if (i == 2) m.length = 20; return "
             "v + 1; }); o.push(r1.join(), r1.length); m = L(); r1 = m.filter(function (v, i) { if (i == 0) { m[7] = 'x'; "
             "m[3] = 1.5; } return i != 1; }); o.push(r1.join()); m = L(); o.push(m.reduce(function (x, v, i) { if (i == 0) "
             "m.length = 3; return x + v; }, 0)); m = L(); o.push(m.some(function (v, i) { if (i < 7) m[i + 1] = 7; return v "
             "=== 7; })); m = L(); log = []; m.findLast(function (v, i) { log.push(i + ':' + v); m.length = 0; }); "
             "o.push(log.join()); m = L(); log = []; m.find(function (v, i) { log.push(i + ':' + v); if (i == 1) m.length = "
             "0; }); o.push(log.join()); m = L(); log = []; m.forEach(function (v, i) { if (i == 0) Object.defineProperty(m, "
             "6, {get: function () { log.push('get'); return 'G'; }, configurable: true}); log.push(v); }); "
             "o.push(log.join()); m = L(); log = []; m.forEach(function (v, i) { if (i == 1) m.unshift('u'); if (i == 3) "
             "m.shift(); if (i == 5) m.reverse(); log.push(v); }); o.push(log.join()); m = L(); r1 = m.map(function (v, i) { "
             "if (i == 1) m[4] = 2.5; if (i == 2) m[6] = 's'; if (i == 3) m[7] = {k: 1}; return typeof v; }); "
             "o.push(r1.join()); m = L(); var depth = 0; r1 = m.map(function (v) { depth++; var inner = depth < 3 ? "
             "m.map(function (w) { return w + depth; }) : []; depth--; return inner.length + v; }); o.push(r1.join()); m = "
             "L(); r1 = m.filter(function (v, i) { if (i == 4) m.splice(0, 2); return true; }); o.push(r1.join(), m.join()); "
             "P[9] = 'p9'; var sparse = [1, 2, 3, 4, 5, 6, 7, 8, 9, , 11]; o.push(sparse.map(function (v) { return v; "
             "}).join(), sparse.filter(function () { return true; }).join(), sparse.reduce(function (x, y) { return x + y; "
             "}, ''), 9 in sparse.map(function (v) { return v; })); log = []; sparse.forEach(function (v) { log.push(v); }); "
             "o.push(log.join()); delete P[9]; var hits = 0; Object.defineProperty(P, 3, {set: function (v) { hits++; }, "
             "get: function () { return 'g'; }, configurable: true}); var rr = L().map(function (v) { return v + 1; }), rf = "
             "L().filter(function () { return true; }); var d3 = Object.getOwnPropertyDescriptor(rr, 3); delete P[3]; "
             "o.push(rr.join(), rf.join(), hits, d3.value, d3.writable, d3.enumerable, d3.configurable); var self = {t: 1}; "
             "log = []; L().forEach(function () { log.push(this === self); }, self); L().forEach(function () { 'use strict'; "
             "log.push(this === undefined); }); L().map(function () { log.push(typeof this); }, 7); o.push(log[0], log[8], "
             "log[16]); class Sub extends Array {} var s = Sub.from(L()); o.push(s.map(function (v) { return v; }) "
             "instanceof Sub, s.filter(function (v) { return v; }) instanceof Sub, s.map(function (v) { return v; "
             "}).length); var sp = L(); sp.constructor = {}; sp.constructor[Symbol.species] = function (n) { return {made: "
             "n}; }; o.push(JSON.stringify(sp.map(function (v) { return v; })).length, JSON.stringify(sp.filter(function (v) "
             "{ return v > 15; }))); var withProp = L(); withProp.tag = 't'; o.push(withProp.map(function (v) { return v; "
             "}).join(), Object.keys(withProp.map(function (v) { return v; })).length); var traps = []; var px = new "
             "Proxy([1, , 3, 4, 5, 6, 7, 8, 9], {get: function (t, k, r) { if (typeof k == 'string') traps.push('g' + k); "
             "return Reflect.get(t, k, r); }, has: function (t, k) { traps.push('h' + k); return Reflect.has(t, k); }}); "
             "P.forEach.call(px, function () {}); P.map.call(px, function (v) { return v; }); o.push(traps.join('')); for "
             "(var bad of [function () { L().forEach(); }, function () { L().map(5); }, function () { L().filter({}); }, "
             "function () { L().reduce('x', 1); }, function () { L().find(null); }, function () { L().some(class K {}); }, "
             "function () { L().forEach(function (v) { if (v == 14) throw new RangeError('stop' + v); }); }, function () { "
             "L().map(function (v) { return null.x; }); }]) { try { bad(); o.push('none'); } catch (e) { "
             "o.push(e.constructor.name + (e.message.indexOf('stop') == 0 ? e.message : '')); } } var keepPush = P.push, "
             "keepCall = Function.prototype.call, keepApply = Function.prototype.apply; P.push = function () { throw new "
             "Error('push'); }; Function.prototype.call = function () { throw new Error('call'); }; Function.prototype.apply "
             "= function () { throw new Error('apply'); }; var ok; try { ok = L().filter(function (v) { return v > 12; "
             "}).join('') + L().map(function (v) { return v; }).join('') + L().reduce(function (x, y) { return x + y; }, 0) "
             "+ L().find(function (v) { return v == 12; }); } catch (e) { ok = e.message; } P.push = keepPush; "
             "Function.prototype.call = keepCall; Function.prototype.apply = keepApply; o.push(ok); function thrower() { "
             "L().map(function inner() { throw new Error('deep'); }); } try { thrower(); } catch (e) { "
             "o.push(e.stack.indexOf('at map') < 0, e.stack.indexOf('<array>') < 0, e.stack.indexOf('at inner') > 0, "
             "e.stack.indexOf('at thrower') > 0, e.stack.indexOf('at inner') < e.stack.indexOf('at thrower')); } function "
             "deepStack() { var got; L().forEach(function a1() { L().filter(function a2() { L().reduce(function a3() { if "
             "(!got) got = new Error('x').stack; return 0; }, 0); }); }); return got; } var ds = deepStack(); "
             "o.push(ds.indexOf('a3') < ds.indexOf('a2'), ds.indexOf('a2') < ds.indexOf('a1'), ds.indexOf('a1') < "
             "ds.indexOf('deepStack'), ds.indexOf('forEach') < 0, ds.indexOf('reduce') < 0); var big = []; for (var i = 0; i "
             "< 3000; i++) big.push(i); var kept = big.filter(function (v) { return v % 1000 == 0; }); kept.push('m'); "
             "o.push(kept.join(), kept.length, big.map(function (v) { return v * 2; }).reduce(function (x, y) { return x + "
             "y; }, 0), big.findLast(function (v) { return v % 7 == 0; }), big.findIndex(function (v) { return v == 2999; "
             "}), big.every(function (v) { return v < 3000; }), big.some(function (v) { return v > 2999; })); var fz = "
             "Object.freeze(L()); o.push(fz.map(function (v) { return v + 0.5; }).join(), Object.isFrozen(fz.filter(function "
             "() { return true; })), [1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5].map(function (v) { return v * 2; }).join(), "
             "L().map(function (v) { return 's' + v; }).join(''), ['a', {x: 1}, null, undefined, 1, 2.5, true, "
             "'s'].map(function (v) { return typeof v; }).join(), L().map(function (v) { return v % 2 ? v : undefined; "
             "}).join(), L().filter(function (v) { return v % 3; }).length, L().map(async function (v) { return v; "
             "}).length, L().map(String).join(''), ['1', '2', '3', '4', '5', '6', '7', '8'].map(Number).join(''), "
             "L().map(Math.sqrt.bind(null, 16)).join(''), L().map(new Proxy(function (v) { return v * 3; }, {})).join()); "
             "var res = L().filter(function (v) { return v == 12; }); res.push(1, 2, 3, 4, 5, 6, 7, 8, 9); "
             "o.push(res.join(), res.length); var e8 = L().filter(function () { return false; }); e8[0] = 'z'; "
             "o.push(e8.length, e8.join()); o.join(' ')").toString(),
             std::string(
                         "17997000 10 false true false false 1,3,,5,7,8,10 [10,3,10,7,10,23,22,21,20,9] 0234679f0f1f2f3f4f5f6f"
                         "7f8f9l9l8l7l6l5l4l3l2l1l0x0x1x2x3x4x5x6x7x8x9y9y8y7y6y5y4y3y2y1y0s0s2s3s4s6s7s9e0e2e3e4e6e7e9 true f"
                         "alse 9 5 0 -1 45 NaN s|01|23|3undefined|45|67|78|910 45 10,11,12,13,14,15 10,11,12,13,14,15 10,11,12"
                         ",13,14,,16,17 false 8 11,12,13,14,,,, false 8 11,12,13,14,15,16,17,18 8 10,12,1.5,14,15,16,x 33 true"
                         " 7:17,6:undefined,5:undefined,4:undefined,3:undefined,2:undefined,1:undefined,0:undefined 0:10,1:11,"
                         "2:undefined,3:undefined,4:undefined,5:undefined,6:undefined,7:undefined 10,11,12,13,14,15,get,G,17 1"
                         "0,11,11,12,14,15,11,10 number,number,number,number,number,number,string,object 18,19,20,21,22,23,24,"
                         "25 10,11,12,13,14,17 12,13,14,15,16,17 1,2,3,4,5,6,7,8,9,p9,11 1,2,3,4,5,6,7,8,9,p9,11 123456789p911"
                         " true 1,2,3,4,5,6,7,8,9,p9,11 11,12,13,14,15,16,17,18 10,11,12,13,14,15,16,17 0 14 true true true tr"
                         "ue true object true true 8 66 {\"0\":16,\"1\":17,\"made\":0} 10,11,12,13,14,15,16,17 8 glengthh0g0h1h2g2h3"
                         "g3h4g4h5g5h6g6h7g7h8g8glengthgconstructorh0g0h1h2g2h3g3h4g4h5g5h6g6h7g7h8g8 TypeError TypeError Type"
                         "Error TypeError TypeError TypeError RangeErrorstop14 TypeError 1314151617101112131415161710812 true "
                         "true true true true true true true true true 0,1000,2000,m 4 8997000 2996 2999 true false 10.5,11.5,"
                         "12.5,13.5,14.5,15.5,16.5,17.5 false 3,5,7,9,11,13,15,17 s10s11s12s13s14s15s16s17 string,object,objec"
                         "t,undefined,number,number,boolean,string ,11,,13,,15,,17 6 8 1011121314151617 12345678 44444444 30,3"
                         "3,36,39,42,45,48,51 12,1,2,3,4,5,6,7,8,9 10 1 z"));
}

TEST(awaitGoesOnInPlaceInTheOrderOfJobs)
{
    // An `await` in a frame a job resumed goes on in place when no other job waits and what it awaits is no object or a
    // fulfilled promise as made (`awaitInPlace`); a call it follows may go on the same way, and makes no promise for a
    // result that is no object (`VM::startAsync`). The order of everything logged is the order with every job run:
    // the expected text is what JSC prints. The last loops run long enough for compiled code.
    js::Context ctx;
    ctx.eval("var log = []; const L = s => log.push(s);"
             "async function leaf(x) { L('l' + x); return x + 1; }"
             "async function obj(x) { return { v: x }; }"
             "async function mid(x) { L('m' + x); const v = await leaf(x); L('n' + x); return v * 2; }"
             "async function slow(x) { await null; L('s' + x); await 1; return x; }"
             "async function bad(x) { await null; throw new Error('e' + x); }"
             "async function then10(x) { return { then(r) { L('t' + x); r(x * 10); } }; }"
             "async function A(n, k) { for (let i = 0; i < k; i++) { L(n + 'a' + i); await i; L(n + 'b' + i); L(n + 'c' + await mid(i)); } return n; }"
             "async function B() { await A('z', 2); queueMicrotask(() => L('q1')); await null; L('B1'); Promise.resolve().then(() => L('q2')); L('B2 ' + await mid(7));"
             " const p = leaf(9); L('B3'); L('B4 ' + await p); L('B5 ' + (await obj(3)).v + await slow(4)); L('B6 ' + await then10(6));"
             " try { await bad(1); } catch (e) { L('B7 ' + e.message); } L('B8 ' + await Promise.resolve(42));"
             " const g = { get then() { L('get'); } }; await g; let res; const pend = new Promise(r => { res = r; }); queueMicrotask(() => { L('r'); res('late'); }); L('B9 ' + await pend);"
             " const f = Promise.resolve(1); f.then = function (a, b) { L('own'); return Promise.prototype.then.call(this, a, b); }; L('B10 ' + await f); }"
             "async function run() { await Promise.all([A('x', 2), A('y', 2)]); L('|'); await B(); L('|'); let s = 0; for (let i = 0; i < 20000; i++) s += await mid2(i) + await i; L('sum' + s); await Promise.all([hot('p'), hot('q')]); L(order); }"
             "async function mid2(x) { return await leaf2(x) * 2; } async function leaf2(x) { return x + 1; }"
             "var order = ''; async function hot(n) { for (let i = 0; i < 3000; i++) { await i; await leaf2(i); if (i > 2997) order += n + i; } }"
             "run(); Promise.resolve().then(() => L('first'));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join(' ')").toString(),
             std::string("xa0 ya0 xb0 m0 l0 yb0 m0 l0 first n0 n0 xc2 xa1 yc2 ya1 xb1 m1 l1 yb1 m1 l1 n1 n1 xc4 yc4 | za0 zb0 m0 l0 n0 zc2 za1 zb1 m1 l1 n1 zc4 q1 B1 m7 l7 q2 n7 B2 16 l9 B3 B4 10 s4 B5 34 t6 B6 60 B7 e1 B8 42 get r B9 late B10 1 | sum600010000 p2998q2998p2999q2999"));
}

TEST(arrayMethodsOnArrayLikesAndSpecies)
{
    // slice, splice and concat make their result by the species; the mutators on an array-like take the language's steps
    // with lengths up to 2**53-1; a proxy's traps are what defines an element; Array.prototype[Symbol.unscopables].
    // (The expected text is node's.)
    js::Context ctx;
    CHECK_EQ(ctx.eval(
             "var r = [];"
             "class MyA extends Array {}"
             "var m = MyA.from([1, 2, 3, 4]);"
             "r.push(m.slice(1).constructor === MyA, m.splice(0, 1).constructor === MyA, m.concat([9]).constructor === MyA, m.join());"
             "var o = {length: 2 ** 53 - 1};"
             "try { Array.prototype.push.call(o, 1); } catch (e) { r.push(e.name); }"
             "var big = {length: 2 ** 53 - 3, [2 ** 53 - 4]: 'x'};"
             "r.push(Array.prototype.pop.call(big), big.length);"
             "r.push(JSON.stringify(Array.prototype.splice.call({0: 'a', 1: 'b', 2: 'c', length: 3}, 1, 1, 'X', 'Y')));"
             "var al = {0: 'a', 1: 'b', length: 2}; Array.prototype.unshift.call(al, 'z'); r.push(al[0] + al[2] + al.length);"
             "try { Array.prototype.push.call(''); } catch (e) { r.push(e.name); }"
             "r.push(Array.prototype.concat.call(5)[0] instanceof Number, [].concat(new Proxy([1, 2], {})).length);"
             "var log = []; var p = new Proxy([], { defineProperty(t, k, d) { log.push(k); return Reflect.defineProperty(t, k, d); } });"
             "var src = [1, 2]; src.constructor = { [Symbol.species]: function () { return p; } };"
             "src.slice(0); r.push(log.join());"
             "r.push(Object.keys(Array.prototype[Symbol.unscopables]).length, Object.getPrototypeOf(Array.prototype[Symbol.unscopables]));"
             "var re = /(b)/.exec('abc'); r.push(re.slice(0).length, Array.isArray(re.slice(1)));"
             "r.join('|')", "<test>").toString(),
             std::string("true|true|true|2,3,4|TypeError|x|9007199254740988|[\"b\"]|zb3|TypeError|true|2|0,1,length|16||2|true"));
}

TEST(setOperations)
{
    CHECK_EQ(run("const a = new Set([1, 2, 3]), b = new Set([3, 4]);"
                 "[[...a.union(b)], [...a.intersection(b)], [...a.difference(b)], [...a.symmetricDifference(b)],"
                 " a.isSubsetOf(b), new Set([3]).isSubsetOf(a), a.isSupersetOf(new Set([1, 3])), a.isDisjointFrom(b),"
                 " a.isDisjointFrom(new Set([9]))].join('|')"),
             std::string("1,2,3,4|3|1,2|1,2,4|false|true|true|false|true"));
    // The other set is any object with size, has and keys; a Map's keys count, and -0 is 0.
    CHECK_EQ(run("const m = new Map([[2, 'x'], [-0, 'y']]);"
                 "const r = new Set([0, 1, 2]).intersection(m); [...r].join() + Object.is([...new Set([1]).union(m)][2], 0)"),
             std::string("2,0true"));  // (in the order of the smaller set, the Map)
    CHECK_EQ(run("const like = { size: 1, has: (k) => k === 'a', keys() { return ['a'].values(); } };"
                 "[...new Set(['a', 'b']).difference(like)] + ',' + new Set(['a']).isSubsetOf(like)"),
             std::string("b,true"));
    CHECK_EQ(run("var e = []; for (const bad of [1, { size: NaN }, { size: -1, has() {}, keys() {} }, { size: 1 }])"
                 "  try { new Set().union(bad); } catch (x) { e.push(x.constructor.name); } e.join()"),
             std::string("TypeError,TypeError,RangeError,TypeError"));
}

TEST(errorIsErrorMathSumPreciseAndArrayFromAsync)
{
    CHECK_EQ(run("[Error.isError(new TypeError('x')), Error.isError({ message: 'x' }), Error.isError(Object.create(Error.prototype)),"
                 " Error.isError(new (class E extends Error {})())].join()"),
             std::string("true,false,false,true"));
    // The sum as if nothing were rounded on the way.
    CHECK_EQ(run("[Math.sumPrecise([1e20, 0.1, -1e20]), Math.sumPrecise([0.1, 0.2, 0.3]), Object.is(Math.sumPrecise([]), -0),"
                 " Math.sumPrecise([1e308, 1e308, -1e308]), Math.sumPrecise([Infinity, -Infinity]), Math.sumPrecise([1, Infinity])].join()"),
             std::string("0.1,0.6,true,1e+308,NaN,Infinity"));
    CHECK_EQ(run("try { Math.sumPrecise([1, '2']); } catch (e) { e instanceof TypeError }"), std::string("true"));
    js::Context ctx;
    ctx.eval("var out = []; async function* gen() { yield 1; yield 2; }"
             "Array.fromAsync(gen(), (x) => x * 2).then((v) => out.push('a' + v));"
             "Array.fromAsync([Promise.resolve(3), 4]).then((v) => out.push('b' + v));"
             "Array.fromAsync({ length: 2, 0: 'x', 1: Promise.resolve('y') }).then((v) => out.push('c' + v));"
             "Array.fromAsync(null).catch((e) => out.push('d' + e.constructor.name));"
             "Array.fromAsync([1], 5).catch((e) => out.push('e' + e.constructor.name));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("out.sort().join() + String(Array.fromAsync)").toString(),
             std::string("a2,4,b3,4,cx,y,dTypeError,eTypeError" "function fromAsync() { [native code] }"));
}

TEST(setFromBase64StaysInsideItsTarget)
{
    // A last chunk that decodes to more bytes than there is room for is left unread (it was written past the end).
    CHECK_EQ(run("var t = new Uint8Array([255, 255, 255, 255]); var r = t.setFromBase64('Zm9vYmE='); [r.read, r.written, t].join()"),
             std::string("4,3,102,111,111,255"));
    CHECK_EQ(run("var t = new Uint8Array([255, 255, 255, 255, 255]); var r = t.setFromBase64('Zm9vYmE='); [r.read, r.written, t].join()"),
             std::string("8,5,102,111,111,98,97"));
    CHECK_EQ(run("var t = new Uint8Array([255, 255, 255, 255, 255]); var r = t.setFromBase64('Zm9vYmFy'); [r.read, r.written, t].join()"),
             std::string("4,3,102,111,111,255,255"));
    CHECK_EQ(run("var a = new Uint8Array(2); a.buffer.transfer(); var n = 0;"
                 "for (const f of [() => a.toHex(), () => a.toBase64(), () => a.setFromHex('00'), () => a.setFromBase64('AA==')])"
                 "  try { f(); } catch (e) { n += e instanceof TypeError; } n"),
             std::string("4"));
}

TEST(getOrInsertUsesTheTableItself)
{
    CHECK_EQ(run("const m = new Map(); m.has = m.get = m.set = null;"
                 "[m.getOrInsert('a', 1), m.getOrInsert('a', 2), m.getOrInsertComputed(-0, (k) => Object.is(k, 0)), m.size].join()"),
             std::string("1,1,true,2"));
    CHECK_EQ(run("const w = new WeakMap(), o = {}; var called = 0, errors = 0;"
                 "try { w.getOrInsertComputed(1, () => called++); } catch (e) { errors += e instanceof TypeError; }"
                 "try { WeakMap.prototype.getOrInsert.call(new Map(), o, 1); } catch (e) { errors += e instanceof TypeError; }"
                 "[w.getOrInsertComputed(o, () => 5), w.getOrInsert(o, 6), called, errors].join()"),
             std::string("5,5,0,2"));
    CHECK_EQ(run("const p = Promise.resolve(1); Promise.try(() => p) === p"), std::string("true"));
}

TEST(iteratorChunksWindowsZipIncludesAndJoin)
{
#define G "function* g(n) { for (let i = 0; i < n; i++) yield i; } "
    CHECK_EQ(run(G "JSON.stringify([[...g(5).chunks(2)], [...g(4).windows(3)], [...g(2).windows(3)], [...g(2).windows(3, 'allow-partial')]])"),
             std::string("[[[0,1],[2,3],[4]],[[0,1,2],[1,2,3]],[],[[0,1]]]"));
    CHECK_EQ(run(G "[g(5).includes(3), g(5).includes(0, 1), [NaN].values().includes(NaN), g(3).join('-'), [1, null, 2].values().join()].join(' ')"),
             std::string("true false true 0-1-2 1,,2"));
    CHECK_EQ(run(G "JSON.stringify([[...Iterator.zip([g(2), 'ab'[Symbol.iterator](), [7, 8, 9]])],"
                     " [...Iterator.zip([g(1), [7, 8]], { mode: 'longest', padding: ['x'] })],"
                     " [...Iterator.zipKeyed({ a: g(2), b: [5, 6] })]])"),
             std::string("[[[0,\"a\",7],[1,\"b\",8]],[[0,7],[\"x\",8]],[{\"a\":0,\"b\":5},{\"a\":1,\"b\":6}]]"));
    // A strict zip of iterators of different lengths is a TypeError, and the ones still open are closed.
    CHECK_EQ(run("var closed = 0; const long = { __proto__: Iterator.prototype, next() { return { done: false, value: 1 }; }, return() { closed++; return {}; } };"
                 "var threw = false; try { [...Iterator.zip([[1], long], { mode: 'strict' })]; } catch (e) { threw = e instanceof TypeError; } [threw, closed].join()"),
             std::string("true,1"));
    CHECK_EQ(run(G "var n = 0; for (const f of [() => g(1).chunks(0), () => g(1).windows(2 ** 32), () => g(1).take(2 ** 53), () => g(1).includes(0, -1)])"
                     "  try { f(); } catch (e) { n += e instanceof RangeError; } n"),
             std::string("4"));
#undef G
}

TEST(promiseAllKeyed)
{
    js::Context ctx;
    ctx.eval("var out = [];"
             "Promise.allKeyed({ a: 1, b: Promise.resolve(2) }).then((v) => out.push(JSON.stringify(v) + Object.getPrototypeOf(v)));"
             "Promise.allSettledKeyed({ a: 1, b: Promise.reject(2) }).then((v) => out.push(JSON.stringify(v)));"
             "Promise.allKeyed({ a: Promise.reject(7) }).catch((e) => out.push('rejected ' + e));"
             "Promise.allKeyed(5).catch((e) => out.push(e.constructor.name));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("out.sort().join(' ')").toString(),
             std::string("TypeError rejected 7 {\"a\":1,\"b\":2}null {\"a\":{\"status\":\"fulfilled\",\"value\":1},\"b\":{\"status\":\"rejected\",\"reason\":2}}"));
}

TEST(jsonSourceTextAndRawJson)
{
    // A reviver gets the source text of a primitive value, as long as the value is the one the text had.
    CHECK_EQ(run("JSON.stringify(JSON.parse('[1.0, \"a\", {\"x\": 10000000000000000000, \"x\": 2.50}, [], true]',"
                 " (k, v, c) => typeof v === 'object' ? (c.source === undefined ? v : 'bad') : c.source))"),
             std::string("[\"1.0\",\"\\\"a\\\"\",{\"x\":\"2.50\"},[],\"true\"]"));
    CHECK_EQ(run("var log = []; JSON.parse('[1, []]', function (k, v, { source }) { log.push(k + '=' + source); if (v === 1) this[1].push(7); return this[k]; });"
                 "log.join()"),
             std::string("0=1,0=undefined,1=undefined,=undefined"));
    CHECK_EQ(run("[JSON.parse('1.50', function (k, v) { return arguments[2].source; }), JSON.parse('1.50', (k, v, ...rest) => rest[0].source),"
                 " JSON.parse('1.50', (k, v) => v)].join()"),
             std::string("1.50,1.50,1.5"));
    CHECK_EQ(run("const raw = JSON.rawJSON('12345678901234567890');"
                 "[JSON.stringify({ big: raw, list: [JSON.rawJSON('\"x\"')] }), JSON.isRawJSON(raw), JSON.isRawJSON({ rawJSON: '1' }),"
                 " Object.isFrozen(raw), Object.getPrototypeOf(raw) === null, raw.rawJSON].join(' ')"),
             std::string("{\"big\":12345678901234567890,\"list\":[\"x\"]} true false true true 12345678901234567890"));
    CHECK_EQ(run("var n = 0; for (const text of ['{}', '[1]', ' 1', '1\\n', '', 'x']) try { JSON.rawJSON(text); } catch (e) { n += e instanceof SyntaxError; } n"),
             std::string("6"));
    // The names of a replacer array and the indent can be String and Number objects; a Proxy for an array is an array.
    CHECK_EQ(run("[JSON.stringify({ a: 1, b: 2, 1: 3 }, [new String('a'), new Number(1), {}]), JSON.stringify({ a: 1, b: 2 }, new Proxy(['b'], {})),"
                 " JSON.stringify([1], null, new Number(1)) === JSON.stringify([1], null, ' '), JSON.stringify([1], null, new String('-')) === JSON.stringify([1], null, '-')].join(' ')"),
             std::string("{\"a\":1,\"1\":3} {\"b\":2} true true"));
    // What a Proxy throws when the reviver's value is put on it is thrown.
    CHECK_EQ(run("var threw = false; const bad = new Proxy([null], { defineProperty() { throw new RangeError('no'); } });"
                 "try { JSON.parse('[\"first\", null]', function (k, v) { if (v === 'first') this[1] = bad; return v; }); } catch (e) { threw = e instanceof RangeError; } threw"),
             std::string("true"));
}

TEST(errorStackIsAnAccessorOfErrorPrototype)
{
    CHECK_EQ(run("function f() { return new RangeError('x'); } const e = f(); const d = Object.getOwnPropertyDescriptor(Error.prototype, 'stack');"
                 "[e.stack.split('\\n')[0], /at f /.test(e.stack), Object.hasOwn(e, 'stack'), Reflect.ownKeys(e).join(), typeof d.get, typeof d.set, d.enumerable, d.configurable,"
                 " d.get.call({}), d.get.call({ __proto__: e }), typeof d.get.call(Reflect.construct(Error, [], Object))].join(' ')"),
             std::string("RangeError: x true false message function function false true   string"));
    // Assignment makes a property of the error's own; Error.prototype itself takes none, and a value must be a string.
    CHECK_EQ(run("const e = new Error('x'); e.stack = 'mine'; const d = Object.getOwnPropertyDescriptor(e, 'stack'); var n = 0;"
                 "for (const f of [() => { Error.prototype.stack = ''; }, () => { new Error().stack = 1; }, () => { Object.freeze(new Error()).stack = ''; }])"
                 "  try { f(); } catch (t) { n += t instanceof TypeError; }"
                 "[d.value, d.writable, d.enumerable, d.configurable, n].join(' ')"),
             std::string("mine true true true 3"));
    CHECK_EQ(run("const o = {}; Error.captureStackTrace(o); try { null.x; } catch (t) { var thrown = t; } [typeof o.stack, Object.hasOwn(o, 'stack'), typeof thrown.stack].join(' ')"),
             std::string("string true string"));
}

TEST(aHostGivesDatesTheLongNameOfTheZoneFromIcu)
{
    // `script::icuZoneName` as a `LocalZone::name`: Date's text has the zone's long name with ICU on the system, and
    // the C library's short one without. The offset stays the C library's.
    const std::string before = run("new Date(0).toString()");
    script::LocalZone zone;
    zone.name = script::icuZoneName;
    script::setLocalZone(zone);
    const std::string named = run("new Date(0).toString()");
    const std::string offset = run("String(new Date(0).getTimezoneOffset())");
    script::setLocalZone(script::LocalZone{});
    CHECK_EQ(named.substr(0, named.find('(')), before.substr(0, before.find('(')));
    CHECK_EQ(offset, run("String(new Date(0).getTimezoneOffset())"));
    const std::string name = script::icuZoneName(0, nullptr);
    if (!name.empty())
        CHECK(named.find("(" + name + ")") != std::string::npos);
    if (script::icuLoaded() && run("typeof Intl") == "object")
        CHECK(name.size() > 3);
}

TEST(aHostGivesTheEngineTheImagesOfItsIntlAndTemporalText)
{
    // `Context::builtinImage` and `script::setBuiltinImage`: Intl and Temporal from their images give what they give
    // from their text. Bytes that are no image of this build are not used.
    const char* const number = "typeof Intl === 'object' ? new Intl.NumberFormat('de').format(1234.5) + (1.5).toLocaleString('fr') : 'no ICU'";
    const char* const date = "typeof Temporal === 'object' ? Temporal.PlainDate.from('2026-12-15').add({ days: 20 }).toString() : 'no Temporal'";
    const std::string numberBefore = run(number), dateBefore = run(date);
    static std::vector<std::uint8_t> intl, temporal, bad;  // (the bytes stay for the rest of the process)
    {
        js::Context context;
        intl = context.builtinImage("intl");
        temporal = context.builtinImage("temporal");
        CHECK(context.builtinImage("other").empty());
    }
    if (numberBefore != "no ICU")
        CHECK(intl.size() > 1000);
    if (dateBefore != "no Temporal")
        CHECK(temporal.size() > 1000);
    script::setBuiltinImage("intl", intl.data(), intl.size());
    script::setBuiltinImage("temporal", temporal.data(), temporal.size());
    CHECK_EQ(run(number), numberBefore);
    CHECK_EQ(run(date), dateBefore);
    CHECK_EQ(run("typeof Temporal === 'object' && typeof Intl === 'object' ? new Temporal.PlainDate(2026, 12, 15).toLocaleString('en-US') : '12/15/2026'"),
             std::string("12/15/2026"));
    bad = intl;
    if (bad.size() > 16) {
        bad.resize(bad.size() / 2);
        bad[9] ^= 0xff;
    }
    script::setBuiltinImage("intl", bad.data(), bad.size());
    CHECK_EQ(run(number), numberBefore);
    script::setBuiltinImage("intl", nullptr, 0);
    script::setBuiltinImage("temporal", nullptr, 0);
    CHECK_EQ(run(number), numberBefore);
}

TEST(aHostCanPrepareTheStacksOfErrors)
{
    script::Context::Options options;
    options.ownErrorStack = true;
    script::Context context(options);
    int calls = 0;
    context.setPrepareStackHandler([&](const script::Value& error) {
        ++calls;
        if (error.get("message").toString() == "bad")
            throw script::Error(script::ErrorCode::TypeError, "from the handler");
        script::Value(error).set("stack", context.str("prepared"));
    });
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK(js("new Error('x').stack") != "prepared");
    CHECK_EQ(calls, 0);
    CHECK_EQ(js("Error.prepareStackTrace = () => {}; [new Error('x').stack, RangeError('y').stack, new AggregateError([]).stack,"
                " new (class E extends Error {})('z').stack].join()"),
             "prepared,prepared,prepared,prepared");
    CHECK_EQ(js("let r; try { new Error('bad').stack; } catch (e) { r = e.name + ' ' + e.message; } r"), "TypeError from the handler");
    CHECK_EQ(js("delete Error.prepareStackTrace; new Error('x').stack === 'prepared'"), "false");
    CHECK_EQ(calls, 5);
    // A handler that holds a value of the context goes with it.
    context.setPrepareStackHandler([kept = context.eval("({})", "<test>.js", script::Language::JavaScript)](const script::Value&) {});
}

TEST(theFirstLineOfAStackIsMadeAtItsFirstRead)
{
    script::Context::Options options;
    options.ownErrorStack = true;
    script::Context own(options), other;
    int calls = 0;
    own.setPrepareStackHandler([&](const script::Value& error) {
        ++calls;
        if (error.get("message").toString() == "bad")
            throw script::Error(script::ErrorCode::TypeError, "from the handler");
        script::Value(error).set("stack", own.str("P " + error.get("name").toString()));
    });
    const auto in = [](script::Context& context, const char* source) {
        return context.eval(std::string("{ const head = s => typeof s === 'string' ? s.split('\\n')[0] : typeof s;"
                                        "const late = (n, m = 'm') => { const e = new Error(m); e.name = n; return e; };"
                                        "class H extends Error { constructor(m) { super(m); this.name = 'HttpError'; } }") +
                                source + "}",
                            "<test>.js", script::Language::JavaScript)
            .toString();
    };
    const auto js = [&](const char* source) { return in(own, source); };
    // Both forms of `stack`.
    for (script::Context* context : {&own, &other}) {
        CHECK_EQ(in(*context, "class F extends Error { name = 'Field'; } class P extends Error {} P.prototype.name = 'Proto';"
                              "class T extends Error { toString() { throw 1; } } let engine; try { null.x; } catch (e) { engine = e; e.name = 'E'; e.message = 'w'; }"
                              "[new H('m'), new F('m'), new P('m'), new T('m'), late('X'), engine].map(e => head(e.stack)).join()"),
                 "HttpError: m,Field: m,Proto: m,Error: m,X: m,E: w");
        CHECK_EQ(in(*context, "const e = late('X'); const s = e.stack; e.name = 'Y'; e.message = 'n'; [head(e.stack), s === e.stack, / at late /.test(s)].join()"),
                 "X: m,true,true");
        CHECK_EQ(in(*context, "const e = late(''); e.message = '\\n'; const s = e.stack; e.name = 'Y'; e.stack === s"), "true");
        CHECK_EQ(in(*context, "const e = new Error('m'); Object.defineProperty(e, 'name', { get() { throw 1; } }); head(e.stack)"), "Error");
        // (Hot, with errors that were read, were written, and were not.)
        CHECK_EQ(in(*context, "const all = []; for (let i = 0; i < 60; i++) { const e = new H(i); if (i % 3) e.stack; if (i % 5 === 0) e.stack = 'w'; all.push(e); }"
                              "const read = e => e.stack; let bad = 0;"
                              "for (let k = 0; k < 200; k++) for (let i = 0; i < 60; i++) if (head(read(all[i])) !== (i % 5 ? 'HttpError: ' + i : 'w')) bad++; bad"),
                 "0");
    }
    // To the program it is a value all the time.
    const std::string d = "const desc = o => { const d = Object.getOwnPropertyDescriptor(o, 'stack'); return d ? [head(d.value), d.writable, d.enumerable, d.configurable].join(' ') : 'none'; };";
    const auto with = [&](const char* source) { return js((d + source).c_str()); };
    CHECK_EQ(with("[desc(late('X')), Reflect.ownKeys(late('X')), Object.keys(late('X')), Object.keys({ ...late('X') })].join('; ')"), "X: m true false true; message,stack,name; name; name");
    CHECK_EQ(with("const e = late('X'); [delete e.stack, typeof e.stack, desc(e), 'stack' in e].join()"), "true,undefined,none,false");
    CHECK_EQ(with("const e = late('X'); e.stack = 5; const o = Object.create(late('Y')); o.stack = 6; [desc(e), e.stack, desc(o), o.stack].join()"),
             "number true false true,5,number true true true,6");
    CHECK_EQ(with("const e = Object.freeze(late('X')); let w; try { (() => { 'use strict'; e.stack = 1; })(); } catch (x) { w = x.name; } [desc(e), Object.isFrozen(e), w, e.stack === e.stack].join()"),
             "X: m false false false,true,TypeError,true");
    CHECK_EQ(with("const s = Object.seal(late('X')), n = Object.preventExtensions(late('Y')); [desc(s), Object.isSealed(s), desc(n), head(n.stack)].join()"),
             "X: m true false false,true,Y: m true false true,Y: m");
    CHECK_EQ(with("const a = late('X'), b = late('Y'), c = late('Z'); Object.defineProperty(a, 'stack', { enumerable: true }); Object.defineProperty(b, 'stack', { get: () => 7 });"
                  "Object.defineProperty(c, 'stack', { value: 1, writable: false }); [desc(a), b.stack, desc(c)].join()"),
             "X: m true true true,7,number false false true");
    CHECK_EQ(with("const e = late('X'), o = Object.create(e), p = new Proxy(late('Y'), {}); o.name = 'O'; [head(o.stack), Object.hasOwn(o, 'stack'), desc(e), head(p.stack), head(Reflect.get(late('Z'), 'stack', 1))].join()"),
             "X: m,false,X: m true false true,Y: m,Z: m");
    CHECK_EQ(with("const o = [1, 2, 3].map(() => Object.freeze(Object.create(late('X')))), w = e => { e.stack = 1; }, s = e => { 'use strict'; e.stack = 1; };"
                  "let r = ''; w(o[0]); try { s(o[1]); } catch (x) { r = x.name; } [r, Reflect.set(o[2], 'stack', 1), desc(o[0]), head(o[0].stack)].join()"),
             "TypeError,false,none,X: m");
    // (To ask whether it is there reads nothing, in new code and in hot code.)
    CHECK_EQ(with("const has = e => Object.hasOwn(e, 'stack') && e.hasOwnProperty('stack') && 'stack' in e, seen = new Set();"
                  "for (let i = 0; i < 4000; i++) { const e = new Error('m'); const h = has(e); e.name = 'X'; seen.add(h + head(e.stack)); } [...seen].join()"),
             "trueX: m");
    // `captureStackTrace` and `stackTraceLimit`: the frames are those of the call.
    CHECK_EQ(with("class C extends Error { constructor(m) { super(m); Error.captureStackTrace(this, C); this.name = 'Cap'; } } function maker() { return new C('m'); }"
                  "const e = maker(); [desc(e), / at (new )?C /.test(e.stack), / at maker /.test(e.stack)].join()"),
             "Cap: m true false true,false,true");
    CHECK_EQ(with("const l = Error.stackTraceLimit; Error.stackTraceLimit = 1; const e = late('X'); Error.stackTraceLimit = 0; const n = e.stack.split('\\n').length; Error.stackTraceLimit = l; n"), "2");
    // `prepareStackTrace`: the one that is there at the first read, once.
    CHECK_EQ(calls, 0);
    CHECK_EQ(js("const e = new H('m'); Error.prepareStackTrace = 1; e.name = 'N'; let engine; try { null.x; } catch (x) { engine = x; } [e.stack, e.stack, engine.stack].join()"), "P N,P N,P TypeError");
    CHECK_EQ(calls, 2);
    CHECK_EQ(js("const e = new Error('bad'); let r; try { e.stack; } catch (x) { r = x.message; } const f = Object.freeze(new Error('bad')); [r, head(e.stack), head(f.stack)].join()"),
             "from the handler,Error: bad,Error: bad");
    CHECK_EQ(js("const e = new Error('m'); delete Error.prepareStackTrace; head(e.stack)"), "Error: m");
    own.setPrepareStackHandler([thrower = own.eval("(e => { throw new RangeError('thrown ' + e.message); })", "<test>.js", script::Language::JavaScript)](const script::Value& error) {
        thrower.call({error});
    });
    CHECK_EQ(js("Error.prepareStackTrace = 1; const e = new Error('m'); let r; try { e.stack; } catch (x) { r = head(x.stack); } delete Error.prepareStackTrace; r"),
             "RangeError: thrown m");
    CHECK_EQ(calls, 4);
}

TEST(aStackLeavesOutTheConstructorsOfTheErrorAndNoOtherCall)
{
    // The first calls of the stack, in code that is new and in code that is hot: there the calls run in place of their callers' code.
    script::Context context;
    CHECK_EQ(context.eval(R"JS(
        class E extends Error { constructor(m) { super(m); this.x = 1; } }
        class I extends E {}
        class C extends E { constructor(m) { super(m); Error.captureStackTrace(this, C); this.y = 1; } }
        class K { constructor(m) { const e = new I(m); this.e = e; } }
        class Bad { constructor() { null.x; } }
        class U extends SuppressedError { constructor(m) { super(1, 2, m); this.x = 1; } }
        function check(ok) { if (!ok) { const e = {}; Error.captureStackTrace(e, check); return e; } }
        function bare() { const e = {}; Error.captureStackTrace(e); return e; }
        function other() { const e = {}; Error.captureStackTrace(e, C); return e; }
        const all = {
            made() { const e = new E('m'); return e; }, implicit() { const e = new I('m'); return e; }, captured() { const e = new C('m'); return e; },
            inside() { const k = new K('m'); return k.e; }, thrown() { try { new Bad; } catch (e) { return e; } }, suppressed() { const e = new U('m'); return e; },
            checked() { const e = check(false); return e; }, plain() { const e = bare(); return e; }, absent() { const e = other(); return e; },
        };
        const out = [];
        for (const k in all) {
            const seen = new Set();
            const call = () => { const e = all[k](); return e; };
            for (let i = 0; i < 4000; i++) seen.add((call().stack.match(/ at \S+/g) ?? []).slice(0, 3).join('').replaceAll(' at ', ' '));
            out.push(k + ':' + [...seen].join(' /'));
        }
        out.join('\n');
    )JS", "<test>.js", script::Language::JavaScript).toString(),
             "made: made call <program>\nimplicit: implicit call <program>\ncaptured: captured call <program>\ninside: K inside call\nthrown: Bad thrown call\n"
             "suppressed: suppressed call <program>\nchecked: checked call <program>\nplain: bare plain call\nabsent:");
    // (And no more than `stackTraceLimit`, the innermost first.)
    CHECK_EQ(context.eval("Error.stackTraceLimit = 1; const one = new Set(); for (let i = 0; i < 4000; i++) one.add(all.plain().stack.split('\\n').length + ' ' + /at bare/.test(all.plain().stack)); [...one].join()",
                          "<test>.js", script::Language::JavaScript).toString(), "2 true");
}

TEST(aContextCanGiveEachErrorAStackOfItsOwn)
{
    // `Context::Options::ownErrorStack`: the form of JavaScriptCore and V8. The property is the error's own, is not
    // enumerable and takes any value; `Error.prototype` has none.
    script::Context::Options options;
    options.ownErrorStack = true;
    script::Context context(options);
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK_EQ(js("function f() { return new RangeError('x'); } const e = f(); const d = Object.getOwnPropertyDescriptor(e, 'stack');"
                "try { null.x; } catch (t) { var thrown = t; }"
                "[e.stack.split('\\n')[0], /at f /.test(e.stack), Object.getOwnPropertyNames(e).sort().join('|'), d.writable, d.enumerable, d.configurable,"
                " 'stack' in Error.prototype, Object.hasOwn(thrown, 'stack'), JSON.stringify(e), /RangeError: x/.test(JSON.stringify(e, Object.getOwnPropertyNames(e)))].join()"),
             std::string("RangeError: x,true,message|stack,true,false,true,false,true,{},true"));
    CHECK_EQ(js("const g = new Error('m'); g.stack = undefined; const h = new Error('m'); h.stack = 5; delete h.stack;"
                "[g.stack, Object.getOwnPropertyDescriptor(g, 'stack').enumerable, h.stack].join()"),
             std::string(",false,"));
}

TEST(atomicsNegativeOperandsAndFunctionHasInstance)
{
    // A negative operand is taken modulo 2**64. (It was -1 on arm64, whatever the number.)
    CHECK_EQ(run("const v = new Int32Array(new SharedArrayBuffer(16)); v[0] = 10; Atomics.add(v, 0, -5); Atomics.sub(v, 1, -7); Atomics.store(v, 2, -3);"
                 "const u = new Uint8Array(4); Atomics.add(u, 0, -1); [v[0], v[1], v[2], u[0], Atomics.exchange(v, 2, -(2 ** 40) - 9), v[2]].join()"),
             std::string("5,7,-3,255,-3,-9"));
    CHECK_EQ(run("function F() {} const o = new F(); const h = Function.prototype[Symbol.hasInstance]; const d = Object.getOwnPropertyDescriptor(Function.prototype, Symbol.hasInstance);"
                 "class E { static [Symbol.hasInstance](v) { return v === 1; } }"
                 "[h.call(F, o), h.call({}, o), h.call(F.bind(null), o), F[Symbol.hasInstance](1), h.name, h.length, d.writable, d.configurable, 1 instanceof E, o instanceof F].join()"),
             std::string("true,false,true,false,[Symbol.hasInstance],1,false,false,true,true"));
}

TEST(regexpSplitCopiesBeforeItReadsTheLimitAndALegacyGetterShowsAComputedName)
{
    // The limit is read after the copy that splits is made: what its valueOf compiles into the RegExp comes too late.
    CHECK_EQ(run("const re = /a/; const limit = { valueOf() { re.compile('b'); return -1; } };"
                 "JSON.stringify(re[Symbol.split]('abba', limit)) + re.source + 'a1b'.split(/\\d/, 1)"),
             std::string("[\"\",\"bb\",\"\"]ba"));
    // A native function whose name is no identifier has the syntax of one all the same.
    CHECK_EQ(run("const get = n => Object.getOwnPropertyDescriptor(RegExp, n).get; [get('$&'), get('lastMatch'), get('$_'), get('$1').name, get('$&').name].join()"),
             std::string("function get [\"$&\"]() { [native code] },function get lastMatch() { [native code] },"
                         "function get $_() { [native code] },get $1,get $&"));
}

TEST(regexpClassStringsAndPropertiesOfStrings)
{
    // The strings of a `v` class: the longest that matches is taken, then a single character, then nothing at all.
    CHECK_EQ(run("[/[\\q{abc|ab|a|}]/v.exec('abd')[0], /[\\q{abc|ab}]c/v.exec('abc')[0], /[\\q{abc|ab|a|}]/v.exec('zab')[0].length,"
                 " /^[\\q{ABC|ab}x]+$/vi.test('abcABXab'), /^[\\q{abc|abd|xy}--\\q{abd}]$/v.test('abd')].join()"),
             std::string("ab,abc,0,true,false"));
    // A property of strings is a name only under `v`, and it has no complement.
    CHECK_EQ(run("['\\\\p{RGI_Emoji}|u', '\\\\P{RGI_Emoji}|v', '[^\\\\p{Basic_Emoji}]|v', '\\\\p{RGI_Emoji=Y}|v'].map(t => {"
                 "  try { new RegExp(...t.split('|')); return 'ok'; } catch (e) { return e.name; } }).join()"),
             std::string("SyntaxError,SyntaxError,SyntaxError,SyntaxError"));
    // The members come from the engine's own tables (Unicode 17), which a compact build leaves out: the name is a
    // SyntaxError there.
    if (run("try { new RegExp('\\\\p{RGI_Emoji}', 'v'); 'ok' } catch (e) { e.name }") != "ok")
        return;
    CHECK_EQ(run("[/^\\p{Basic_Emoji}$/v.test('\\u{1F6D8}'), /^\\p{RGI_Emoji_Flag_Sequence}$/v.test('\\u{1F1E8}\\u{1F1F6}'),"
                 " /^\\p{RGI_Emoji}$/v.test('\\u{1F46F}\\u{1F3FB}'), /^\\p{RGI_Emoji_Tag_Sequence}$/v.test('\\u{1F3F4}\\u{E0067}\\u{E0062}\\u{E0065}\\u{E006E}\\u{E0067}\\u{E007F}'),"
                 " /^\\p{Basic_Emoji}$/v.test('a')].join()"),
             std::string("true,true,true,true,false"));
    CHECK_EQ(run("const family = '\\u{1F468}\\u200D\\u{1F469}\\u200D\\u{1F467}', key = '1\\uFE0F\\u20E3', flag = '\\u{1F1E9}\\u{1F1EA}';"
                 "[/^\\p{RGI_Emoji}$/v.test(family), /\\p{RGI_Emoji}/v.exec('x' + family + 'y')[0] === family,"
                 " /^\\p{RGI_Emoji}+$/v.test(family + key + flag + '\\u{1F600}'), /^\\p{Emoji_Keycap_Sequence}$/v.test(key),"
                 " /^\\p{Emoji_Keycap_Sequence}$/v.test('1'), /^\\p{RGI_Emoji_Flag_Sequence}$/vi.test(flag),"
                 " /^[\\p{Emoji_Keycap_Sequence}--\\q{1\\uFE0F\\u20E3}]$/v.test(key), /^[\\p{RGI_Emoji}&&\\q{1\\uFE0F\\u20E3|zz}]$/v.test(key),"
                 " /^[\\p{RGI_Emoji_Flag_Sequence}a-c]+$/v.test('a' + flag + 'c'), /^[\\p{RGI_Emoji}--\\p{RGI_Emoji_ZWJ_Sequence}]$/v.test(family)].join()"),
             std::string("true,true,true,true,false,true,false,true,true,false"));
}

#if SCRIPT_INTL
TEST(intlOnTheSystemsIcu)
{
    // `Intl` is a data property of the global object, made at its first read. With no ICU on the system it is undefined
    // and the locale methods give the plain text.
    CHECK_EQ(run("const d = Object.getOwnPropertyDescriptor(globalThis, 'Intl'); [d.writable, d.enumerable, d.configurable, 'get' in d].join()"),
             std::string("true,false,true,false"));
    if (run("typeof Intl") != "object") {
        CHECK_EQ(run("[(1234.5).toLocaleString(), 'a'.localeCompare('B')].join()"), std::string("1234.5,1"));
        return;
    }
    CHECK_EQ(run("[new Intl.NumberFormat('de-DE', { style: 'currency', currency: 'EUR' }).format(1234567.891).replace(/\\s/g, ' '),"
                 " new Intl.DateTimeFormat('en-US', { dateStyle: 'full', timeZone: 'UTC' }).format(new Date(0)),"
                 " new Intl.PluralRules('ru').select(3), new Intl.ListFormat('en').format(['a', 'b', 'c']),"
                 " Intl.getCanonicalLocales('EN-us')[0], new Intl.Locale('zh-Hant-TW').script,"
                 " [...new Intl.Segmenter('en', { granularity: 'word' }).segment('a b')].length].join('|')"),
             std::string("1.234.567,89 \u20ac|Thursday, January 1, 1970|few|a, b, and c|en-US|Hant|3"));
    // A numbering system by the option and by the tag, one that is none, and locales that ICU has and has not.
    CHECK_EQ(run("const system = (l, o) => new Intl.NumberFormat(l, o).resolvedOptions().numberingSystem;"
                 "[system('en', { numberingSystem: 'arab' }), system('en-u-nu-deva'), system('en', { numberingSystem: 'xxxx' }),"
                 " Intl.getCanonicalLocales(['EN-us', 'zh-hans-cn', 'iw']).join(), new Intl.NumberFormat('en-XX').resolvedOptions().locale,"
                 " Intl.NumberFormat.supportedLocalesOf(['zz', 'de-DE', 'zh-CN', 'sr-Latn-RS']).join(),"
                 " Intl.Collator.supportedLocalesOf(['zz', 'de-DE', 'sv']).join()].join('|')"),
             std::string("arab|deva|latn|en-US,zh-Hans-CN,he|en|de-DE,zh-CN,sr-Latn-RS|de-DE,sv"));
    // The locale methods of the built-ins go through it.
    CHECK_EQ(run("[(1234.5).toLocaleString(), (1234.5).toLocaleString('de'), 1234567n.toLocaleString('en'), 'a'.localeCompare('B'),"
                 " 'i'.toLocaleUpperCase('tr') === '\\u0130', new Date(0).toLocaleDateString('de', { timeZone: 'UTC' }),"
                 " [1234.5, 2].toLocaleString('de')].join('|')"),
             std::string("1,234.5|1.234,5|1,234,567|-1|true|1.1.1970|1.234,5,2"));
    // The functions of Intl are the engine's: no source text, no frames in a stack.
    CHECK_EQ(run("let stack = ''; try { new Intl.NumberFormat('x') } catch (e) { stack = e.stack; }"
                 "[Intl.NumberFormat.toString(), stack.includes('<intl>')].join('|')"),
             std::string("function NumberFormat() { [native code] }|false"));
}
#endif

TEST(intlCanonicalLanguageTags)
{
    if (run("typeof Intl") != "object")
        return;
    // The form of UTS 35: the case and the order of the subtags, then CLDR's aliases from ICU. An alias of a language can
    // give a script or a region, a region that became many gives the likely one of the language, and an alias of more
    // subtags goes first.
    CHECK_EQ(run("Intl.getCanonicalLocales(['IW', 'cmn-hans-cn', 'sh', 'sh-Cyrl', 'ru-SU', 'hy-SU', 'de-DD', 'art-lojban', 'zh-hakka',"
                 " 'sgn-GR', 'sl-rozaj-biske-1994', 'en-a-bb-x-CC']).join()"),
             std::string("he,zh-Hans-CN,sr-Latn,sr-Cyrl,ru-RU,hy-AM,de-DE,jbo,hak,gss,sl-1994-biske-rozaj,en-a-bb-x-cc"));
    // The extensions go in the order of their letters, and their keys in order. A -u- type has its canonical name, and
    // \"true\" is left out; the -t- extension has its own language tag.
    CHECK_EQ(run("Intl.getCanonicalLocales(['en-u-nu-latn-t-iw-m0-names-k0-qwertz', 'und-u-foo-attr-kb-yes-ka-yes', 'en-u-ca-islamicc-kn-true',"
                 " 'da-u-ca-gregory-ca-buddhist', 'und-u-rg-no23', 'en-u-fw-yes']).join()"),
             std::string("en-t-he-k0-qwertz-m0-prprname-u-nu-latn,und-u-attr-foo-ka-yes-kb,en-u-ca-islamic-civil-kn,da-u-ca-gregory,"
                         "und-u-rg-no50,en-u-fw-yes"));
    CHECK_EQ(run("const l = new Intl.Locale('und-Armn-SU', { language: 'ru' }); [l, new Intl.Locale('en', { region: '554' }),"
                 " new Intl.Locale('cel-gaulish').language, new Intl.Locale('en-u-fw-yes').firstDayOfWeek].map(String).toString()"),
             std::string("ru-Armn-AM,en-NZ,xtg,yes"));
    // A program that changed the methods of Array.prototype changes nothing here.
    CHECK_EQ(run("for (const m of ['sort', 'join', 'slice', 'push', 'indexOf']) Array.prototype[m] = () => { throw 1; };"
                 "String(Intl.getCanonicalLocales('sl-rozaj-biske-u-nu-latn-ca-gregory')[0])"),
             std::string("sl-biske-rozaj-u-ca-gregory-nu-latn"));
}

TEST(intlLocaleInfoByScriptAndRegion)
{
    if (run("typeof Intl") != "object")
        return;
    // The direction is that of the script, the tag's or the likely one. A script with no known direction gives undefined.
    CHECK_EQ(run("['en', 'ar', 'pa-PK', 'abcdefgh', 'abcdefgh-Arab', 'ar-Latn', 'und-Zyyy', 'en-Brai', 'en-Qaaq']"
                 ".map(t => String(new Intl.Locale(t).getTextInfo().direction)).join()"),
             std::string("ltr,rtl,rtl,undefined,rtl,ltr,undefined,undefined,undefined"));
    // The hour cycles are those of the region: the -u-rg- key, then the region subtag, then the -u-sd- key.
    CHECK_EQ(run("['en-US-u-sd-gbeng-rg-gbzzzz', 'en-US-u-sd-gbeng', 'en-u-sd-gbeng', 'en'].map(t => new Intl.Locale(t).getHourCycles()[0]).join()"),
             std::string("h23,h12,h23,h12"));
    // Each currency that Intl lists has a name.
    CHECK_EQ(run("const names = new Intl.DisplayNames('en', { type: 'currency', fallback: 'none' });"
                 "Intl.supportedValuesOf('currency').filter(c => names.of(c) === undefined).length"),
             std::string("0"));
}

TEST(immutableArrayBuffer)
{
    // The bytes move to a buffer that nothing changes: every store is refused, every read works.
    CHECK_EQ(run("const b = new ArrayBuffer(4); new Uint8Array(b).set([1, 2, 3, 4]); const ib = b.transferToImmutable();"
                 "const u = new Uint8Array(ib); const r = [b.detached, ib.immutable, b.immutable, ib.byteLength];"
                 "function w(a, i, v) { a[i] = v; return a[i]; } const m = new Uint8Array(4);"
                 "for (let i = 0; i < 3000; i++) w(m, i & 3, i); for (let i = 0; i < 3000; i++) w(u, i & 3, i);"
                 "const t = f => { try { f(); r.push('ok'); } catch (e) { r.push(e.constructor.name); } };"
                 "t(() => { 'use strict'; u[0] = 9; }); t(() => u.fill(1)); t(() => u.set([1])); t(() => u.reverse()); t(() => u.sort());"
                 "t(() => u.copyWithin(0, 1)); t(() => new DataView(ib).setInt8(0, 1)); t(() => ib.transfer()); t(() => ib.resize(1));"
                 "t(() => Atomics.store(u, 0, 1)); t(() => u.setFromHex('ff')); t(() => Object.defineProperty(u, '0', { value: 7 }));"
                 "t(() => Object.defineProperty(u, '0', { value: 1 }));"
                 "r.push(u.join(''), u.subarray(1, 3).buffer === ib, u.slice(1, 3).join(''), new DataView(ib).getInt8(3), Atomics.load(u, 2),"
                 "  Reflect.set(u, '9', 1), Object.getOwnPropertyDescriptor(u, '0').writable, Object.prototype.hasOwnProperty.call(u, '0'),"
                 "  new Uint8Array(ib.sliceToImmutable(1, 3)).join(''), ib.sliceToImmutable().immutable);"
                 "r.join()"),
             std::string("true,true,false,4,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,"
                         "TypeError,TypeError,TypeError,ok,1234,true,23,4,3,false,false,true,23,true"));
}

TEST(arrayWithALengthThatIsNotWritable)
{
    // Only `length` is fixed: the elements stay writable and configurable, and nothing can add or remove one at the end.
    CHECK_EQ(run("'use strict'; const a = [1, 2, 3]; Object.defineProperty(a, 'length', { writable: false }); const r = [];"
                 "const t = f => { try { f(); r.push('ok'); } catch (e) { r.push(e.constructor.name); } };"
                 "a[0] = 9; delete a[1]; t(() => a.push(4)); t(() => a.pop()); t(() => { a[3] = 1; }); t(() => { a.length = 3; });"
                 "t(() => Object.defineProperty(a, 'length', { value: 3 })); t(() => Object.defineProperty(a, 'length', { value: 2 }));"
                 "t(() => Object.defineProperty(a, 'length', { value: -1 })); t(() => a.reverse());"
                 "r.push(a.length, 1 in a, Object.getOwnPropertyDescriptor(a, 'length').writable, Object.getOwnPropertyDescriptor(a, '2').writable,"
                 " Object.isFrozen(a), Object.isExtensible(a)); a.x = 1; r.push(a.x); r.join()"),
             std::string("TypeError,TypeError,TypeError,TypeError,ok,TypeError,RangeError,ok,3,false,false,true,false,true,1"));
    // A frozen array refuses a store to `length` of the value it has; a sealed array is sealed.
    CHECK_EQ(run("'use strict'; const f = Object.freeze([]); let threw = false; try { f.pop(); } catch (e) { threw = e instanceof TypeError; }"
                 "const s = Object.seal([0, 1]); s[0] = 5; [threw, Object.isSealed(s), s[0], Reflect.deleteProperty(Object.seal([1]), 0)].join()"),
             std::string("true,true,5,false"));
    // `join` takes the length before it converts the separator.
    CHECK_EQ(run("const a = [0, 0, 0, 0]; a.join({ toString() { a.length = 0; return '.'; } })"), std::string("..."));
}

TEST(temporalOnTheIsoCalendar)
{
    // `Temporal` is a data property of the global object, made at its first read. A build without it has none.
    if (run("typeof Temporal") != "object")
        return;
    CHECK_EQ(run("const d = Object.getOwnPropertyDescriptor(globalThis, 'Temporal'); [d.writable, d.enumerable, d.configurable, 'get' in d, String(Temporal), String(Temporal.Now)].join()"),
             std::string("true,false,true,false,[object Temporal],[object Temporal.Now]"));
    // The ISO 8601 calendar, UTC and the offset time zones need no ICU.
    CHECK_EQ(run("[new Temporal.PlainDate(2020, 1, 31).add({ months: 1 }), Temporal.PlainDate.from('2019-01-31').until('2020-03-01', { largestUnit: 'year' }),"
                 " Temporal.PlainDateTime.from('2020-02-29T23:59:59.5').round('second'), Temporal.PlainTime.from('T1214').toString({ smallestUnit: 'minute' }),"
                 " Temporal.PlainYearMonth.from('2020-02').daysInMonth, Temporal.PlainMonthDay.from({ monthCode: 'M02', day: 30 }),"
                 " Temporal.PlainDate.from('2021-01-03').weekOfYear, Temporal.PlainDate.from('+275760-09-13').dayOfWeek].join('|')"),
             std::string("2020-02-29|P1Y1M1D|2020-03-01T00:00:00|12:14|29|02-29|53|6"));
    CHECK_EQ(run("const z = Temporal.ZonedDateTime.from('2020-01-01T12:00+05:30[+05:30]');"
                 "[Temporal.Instant.from('1970-01-01T00:00:00.000000001Z').epochNanoseconds, Temporal.Instant.fromEpochMilliseconds(-1).toString(),"
                 " z.toInstant(), z.add({ hours: 20 }), z.withTimeZone('UTC').hour, z.offset, new Date(86400000).toTemporalInstant(),"
                 " Temporal.Instant.from('2020-01-01T00:00Z').until('2020-01-02T00:00:00.5Z', { largestUnit: 'hour', smallestUnit: 'second', roundingMode: 'halfEven' })].join('|')"),
             std::string("1|1969-12-31T23:59:59.999Z|2020-01-01T06:30:00Z|2020-01-02T08:00:00+05:30[+05:30]|6|+05:30|1970-01-02T00:00:00Z|PT24H"));
    CHECK_EQ(run("const d = Temporal.Duration.from('P1Y2M3DT4H5.5S');"
                 "[d.total({ unit: 'hours', relativeTo: '2020-01-01' }), d.round({ smallestUnit: 'month', relativeTo: '2020-01-01' }), d.negated(), Temporal.Duration.from({ hours: 25 }).round({ largestUnit: 'day' }),"
                 " Temporal.Duration.compare('PT24H', 'P1D'), new Temporal.Duration(0, 1, 0, 0, 10).total({ unit: 'months', relativeTo: '2020-01-31' }),"
                 " Temporal.Duration.from('PT1.5H').minutes, new Temporal.Duration(0, 0, 0, 0, 0, 0, 0, 0, 0, 1).toString({ fractionalSecondDigits: 3 })].join('|')"),
             std::string("10276.001527777778|P1Y2M|-P1Y2M3DT4H5.5S|P1DT1H|0|1.0134408602150538|30|PT0.000S"));
    // The errors: a RangeError for a value out of range, a TypeError for a wrong type or a missing `new`.
    CHECK_EQ(run("var s = ''; for (const f of [() => Temporal.PlainDate.from('2021-02-29'), () => Temporal.PlainDate.from({ year: 2021 }), () => Temporal.Instant(0n),"
                 " () => new Temporal.Instant(0), () => Temporal.PlainTime.from('1214'), () => new Temporal.Duration(1, -1), () => Temporal.PlainDate.from('2020-01-01').valueOf(),"
                 " () => new Temporal.Duration(1).total('day'), () => Temporal.PlainDate.from('2020-01-01[u-ca=martian]')])"
                 "  try { f(); s += '-'; } catch (e) { s += e.constructor.name[0]; } s"),
             std::string("RTTTRRTRR"));
    // The functions of Temporal are the engine's: no source text. Temporal calls no function of Math or Number, which
    // the program can change before the first read of Temporal.
    CHECK_EQ(run("Math.floor = Math.trunc = Math.sign = Number.isFinite = Number.isInteger = () => { throw new Error('changed'); };"
                 "[Temporal.PlainDate.toString(), Temporal.PlainDate.from({ year: 2020, monthCode: 'M02', day: 40 }).toString(), new Temporal.Duration(0, 0, 0, 0, 0, 0, 1.0).seconds].join('|')"),
             std::string("function PlainDate() { [native code] }|2020-02-29|1"));
    // These calendars need no ICU: the eras, a leap month of the Hebrew calendar, and a year of the Indian calendar.
    CHECK_EQ(run("[Temporal.PlainDate.from('2019-05-01[u-ca=japanese]').era, Temporal.PlainDate.from({ calendar: 'gregory', era: 'bce', eraYear: 1, month: 1, day: 1 }),"
                 " Temporal.PlainDate.from({ calendar: 'hebrew', year: 5784, monthCode: 'M05L', day: 30 }).add({ years: 1 }),"
                 " Temporal.PlainDate.from({ calendar: 'indian', year: 1926, month: 1, day: 1 }), Temporal.PlainDate.from('2024-01-01[u-ca=roc]').year].join('|')"),
             std::string("reiwa|0000-01-01[u-ca=gregory]|2025-03-29[u-ca=hebrew]|2004-03-21[u-ca=indian]|113"));
    // The named time zones come from the system's ICU. With no ICU there, a name other than UTC is a RangeError.
    if (run("typeof Intl") != "object") {
        CHECK_EQ(run("try { Temporal.ZonedDateTime.from('2020-01-01T00:00[Europe/Berlin]'); } catch (e) { e.constructor.name }"), std::string("RangeError"));
        CHECK_EQ(run("[Temporal.Now.timeZoneId(), Temporal.ZonedDateTime.from('2020-01-01T00:00[utc]').timeZoneId].join()"), std::string("UTC,UTC"));
        CHECK_EQ(run("try { Temporal.PlainDate.from('2025-01-29[u-ca=chinese]'); } catch (e) { e.constructor.name }"), std::string("RangeError"));
        return;
    }
    // Intl formats the Temporal objects: a kind without a time zone shows its wall time in every zone.
    CHECK_EQ(run("const f = new Intl.DateTimeFormat('en', { dateStyle: 'long', timeStyle: 'short', timeZone: 'Asia/Tokyo' }), day = new Temporal.PlainDate(2024, 12, 26);"
                 "[f.format(day), f.format(new Temporal.PlainTime(1, 2)), f.format(new Temporal.Instant(0n)), f.formatRange(day, day.add({ days: 40 })),"
                 " day.toLocaleString('de', { dateStyle: 'full' }), new Temporal.ZonedDateTime(0n, 'Europe/Vienna').toLocaleString('en'),"
                 " new Temporal.Duration(1, 2, 0, 4, 5).toLocaleString('en'), new Intl.DurationFormat('en').format(new Temporal.Duration(0, 0, 0, 0, 5))].join('|')"),
             std::string("December 26, 2024|1:02 AM|January 1, 1970 at 9:00 AM|December 26, 2024 \u2013 February 4, 2025|Donnerstag, 26. Dezember 2024|"
                         "1/1/1970, 1:00:00 AM GMT+1|1 yr, 2 mths, 4 days, 5 hr|5 hr"));
    CHECK_EQ(run("try { new Intl.DateTimeFormat('en').format(new Temporal.ZonedDateTime(0n, 'UTC')); } catch (e) { e.constructor.name }"), std::string("TypeError"));
    // So do the calendars that follow the moon.
    CHECK_EQ(run("[Temporal.PlainDate.from('2025-01-29[u-ca=chinese]').monthCode, Temporal.PlainDate.from('2024-03-11').withCalendar('islamic-umalqura').year].join()"), std::string("M01,1445"));
    CHECK_EQ(run("const z = Temporal.ZonedDateTime.from('2020-03-08T02:30[america/los_angeles]');"
                 "[z, z.hoursInDay, z.getTimeZoneTransition('next').toInstant(), z.getTimeZoneTransition('previous').offset,"
                 " Temporal.ZonedDateTime.from('2020-11-01T01:30[America/Los_Angeles]', { disambiguation: 'later' }).offset,"
                 " Temporal.ZonedDateTime.from('2020-01-01T00:00[Asia/Calcutta]').equals('2020-01-01T00:00[Asia/Kolkata]'),"
                 " Temporal.ZonedDateTime.from('2020-01-01T00:00[Europe/Berlin]').until('2021-03-28T03:00[Europe/Berlin]', { largestUnit: 'year' })].join('|')"),
             std::string("2020-03-08T03:30:00-07:00[America/Los_Angeles]|23|2020-11-01T09:00:00Z|-07:00|-08:00|true|P1Y2M27DT2H"));
}

TEST(proxiesBoundFunctionsAndDates)
{
    // A revoke function revokes a proxy of a function too. A bound function passes on a new target that is not itself.
    // The `length` and the characters of a String object cannot be redefined. A bound function's `length` can be past
    // an int32. A native function whose name is no identifier prints it as a computed name. setFullYear of an invalid
    // date starts from +0, not from its local time. Date arithmetic rounds each step (no fused multiply-add).
    CHECK_EQ(run(
             "var r = [];"
             "function name(f) { try { f(); return 'none'; } catch (e) { return e.name; } }"
             "var p = Proxy.revocable(function () { return 5; }, {});"
             "r.push(p.proxy()); p.revoke();"
             "r.push(name(() => p.proxy()), name(() => new p.proxy()));"
             "var h = Proxy.revocable(function () {}, { get() { h.revoke(); } });"
             "r.push(name(() => new h.proxy()));"
             "class Foo { constructor(a, b) { this.sum = a + b; } }"
             "class Bar extends Foo {}"
             "var bound = Foo.bind(null, 1), viaProxy = new Proxy(new Proxy(bound, {}), { construct: undefined });"
             "var bar = Reflect.construct(viaProxy, [3], Bar);"
             "r.push(bar instanceof Bar, bar.sum, new bound(2) instanceof Foo, Reflect.construct(bound, [1], Bar) instanceof Bar);"
             "var s = new String('str'), sp = new Proxy(new Proxy(s, {}), {});"
             "r.push(Reflect.defineProperty(s, '0', { value: 'x' }), Reflect.defineProperty(s, '0', { value: 's' }), Reflect.defineProperty(s, 'length', { value: 5 }), s.length);"
             "r.push(Reflect.defineProperty(sp, '4', { value: 4 }), s[4], name(() => Object.defineProperty(sp, '0', { value: 'x' })));"
             "function f() {}"
             "Object.defineProperty(f, 'length', { value: 2147483648 }); r.push(f.bind().length);"
             "Object.defineProperty(f, 'length', { value: Infinity }); r.push(f.bind(0, 0).length);"
             "Object.defineProperty(f, 'length', { value: -Infinity }); r.push(f.bind().length);"
             "r.push(String(Object.getOwnPropertyDescriptor(RegExp, '$&').get), String(Math.max), String([][Symbol.iterator]));"
             "r.push(new Date(NaN).setFullYear(2016) === new Date(2016, 0).getTime(), new Date(NaN).setFullYear(2016, 6, 7) === new Date(2016, 6, 7).getTime());"
             "r.push(Date.UTC(1970, 0, 1, 80063993375, 29, 1, -288230376151711740), Date.UTC(1970, 0, 213503982336, 0, 0, 0, -18446744073709552000));"
             "r.join('|')"),
             std::string("5|TypeError|TypeError|TypeError|true|4|true|true|false|true|false|3|true|4|TypeError|2147483648|Infinity|0|function get [\"$&\"]() { [native code] }|function max() { [native code] }|function values() { [native code] }|true|true|29312|34447360"));
}

TEST(asyncGeneratorReturnAwaitsItsValue)
{
    // `return(value)` of an async generator awaits the value in every state: a rejection is thrown into a generator
    // suspended at a `yield`, and rejects the request of one not started or completed. The `throw` of an async-from-sync
    // iterator closes the sync iterator when the value of the result rejects.
    js::Context ctx;
    ctx.eval(
             "var log = [];"
             "async function* g() { try { yield 1; } catch (e) { log.push('caught ' + e.message); return 2; } }"
             "var broken = Promise.resolve(42); Object.defineProperty(broken, 'constructor', { get() { throw new Error('broken'); } });"
             "var a = g(); a.next().then(() => a.return(broken)).then(r => log.push('a ' + r.value + ':' + r.done));"
             "var b = g(); b.return(Promise.resolve('unwrapped')).then(r => log.push('b ' + r.value + ':' + r.done));"
             "var c = g(); c.return(broken).then(null, e => log.push('c rejected ' + e.message));"
             "var d = g(); d.next().then(() => d.return(Promise.resolve('late'))).then(r => log.push('d ' + r.value + ':' + r.done));"
             "var e = g(); e.next().then(() => e.return({ get then() { log.push('get then'); } }));"
             "var sync = { [Symbol.iterator]() { return this; }, next() { return { value: 1, done: false }; }, throw() { return { value: Promise.reject(new Error('no')), done: false }; }, return() { log.push('closed'); return {}; } };"
             "async function* over() { yield* sync; }"
             "var o = over(); o.next().then(() => o.throw(1)).then(null, x => log.push('o ' + x.message));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join('|')").toString(),
             std::string("c rejected broken|caught broken|b unwrapped:true|get then|closed|a 2:true|d late:true|o no"));
}

TEST(restKeysPrivateMethodsAndSuperClasses)
{
    // A rest element of an object pattern leaves out a symbol and a computed key too, and asks a proxy only for the
    // descriptors of the keys it takes. A private getter or setter cannot be defined twice on one object. A class
    // cannot extend a function that is no constructor, and its `prototype` is not read; Symbol is a constructor that
    // throws, so a class can extend it. `super(...)` with a prototype
    // that is no constructor evaluates its arguments before the TypeError.
    CHECK_EQ(run(
             "var r = [];"
             "function name(f) { try { f(); return 'none'; } catch (e) { return e.name; } }"
             "var sym = Symbol('s'), asked = [];"
             "var { [sym]: s0, 0: z, [1 + 1]: two, ...rest } = { [sym]: 1, a: 2, 0: 5, 1: 6, 2: 7 };"
             "r.push(Reflect.ownKeys(rest).join());"
             "var proxy = new Proxy({}, { ownKeys() { return [sym, 'x', 'y']; }, getOwnPropertyDescriptor(t, k) { asked.push(String(k)); } });"
             "var { [sym]: s1, x, ...others } = proxy;"
             "r.push(asked.join());"
             "class Base { constructor(o) { return o; } }"
             "class Getter extends Base { get #p() {} }"
             "class Both extends Base { get #p() {} set #p(v) {} static ok(o) { return #p in o; } }"
             "var obj = {};"
             "new Getter(obj); new Both(obj);"
             "r.push(name(() => new Getter(obj)), name(() => new Both(obj)), Both.ok(obj));"
             "var arrow = () => {};"
             "Object.defineProperty(arrow, 'prototype', { get() { throw new EvalError('read'); } });"
             "r.push(name(() => { class A extends arrow {} }), name(() => { class A extends function* () {} {} }), name(() => { class A extends (async () => {}) {} }));"
             "class Sym extends Symbol {}"
             "r.push(name(() => new Sym()), name(() => new Symbol()), name(() => Reflect.construct(function () {}, [], Symbol)));"
             "var evaluated = false, caught;"
             "class C extends Object { constructor() { try { super(evaluated = true); } catch (e) { caught = e; } } }"
             "Object.setPrototypeOf(C, parseInt);"
             "try { new C(); } catch (e) {}"
             "r.push(caught.name, evaluated);"
             "r.join('|')"),
             std::string("1,a|y|TypeError|TypeError|true|TypeError|TypeError|TypeError|TypeError|TypeError|none|TypeError|true"));
}

TEST(orderOfReadsInArrayMethods)
{
    // The length is read first, then the arguments are converted: an argument that shortens the array changes what is
    // read, not how far. A hole that the comparison makes a property that cannot go is a TypeError of sort. An array
    // iterator reads its index before the length.
    CHECK_EQ(run(
             "var r = [];"
             "function name(f) { try { f(); return 'none'; } catch (e) { return e.name; } }"
             "var poisoned = { length: 2 ** 53 - 1, get 0() { throw new EvalError('read'); }, [Symbol.isConcatSpreadable]: true };"
             "r.push(name(() => [].concat(poisoned)));"
             "var a = [0, 1, 2, 3, 4, 5, 6, 7];"
             "a.copyWithin(6, { valueOf() { a.length = 3; return 1; } });"
             "r.push(a.join(), a.length, 5 in a);"
             "var b = [1, 2, 3, 4];"
             "r.push(b.join({ toString() { b.length = 2; return '.'; } }));"
             "var rab = new ArrayBuffer(4, { maxByteLength: 8 });"
             "r.push(Array.prototype.join.call(new Uint8Array(rab), { toString() { rab.resize(2); return '.'; } }));"
             "var s = new Array(3); s[0] = 2; s[1] = 1;"
             "r.push(name(() => s.sort((x, y) => { Object.defineProperty(s, '2', { value: -1, configurable: false, writable: true }); return x - y; })), s.join());"
             "var it, nested = false, inner;"
             "it = Array.prototype.keys.call({ get length() { if (!nested) { nested = true; inner = it.next().value; } return 2; } });"
             "r.push(it.next().value, inner, it.next().value);"
             "r.join('|')"),
             std::string("EvalError|0,1,2,,,,1,2|8|false|1.2..|0.0..|TypeError|1,2,-1|0|0|1"));
}

TEST(constructorsCheckBeforeThePrototypeOfTheNewTarget)
{
    // A constructor checks its arguments before it reads the `prototype` of a new target that is not itself
    // (`JSFunction::kLateThis`). A new target without a usable `prototype` gives the constructor's own. DataView looks
    // at its buffer again after the read.
    CHECK_EQ(run(
             "var r = [];"
             "function name(f) { try { f(); return 'none'; } catch (e) { return e.name; } }"
             "var target = Object.defineProperty(function () {}.bind(null), 'prototype', { get() { throw new EvalError('proto'); } });"
             "r.push(name(() => Reflect.construct(ArrayBuffer, [10, { maxByteLength: 0 }], target)));"
             "r.push(name(() => Reflect.construct(SharedArrayBuffer, [10, { maxByteLength: 0 }], target)));"
             "r.push(name(() => Reflect.construct(DataView, [new ArrayBuffer(0), 10], target)));"
             "r.push(name(() => Reflect.construct(Promise, [], target)));"
             "r.push(name(() => Reflect.construct(Uint8Array, [Symbol()], target)));"
             "r.push(name(() => Reflect.construct(ArrayBuffer, [1], target)), name(() => Reflect.construct(Promise, [function () {}], target)));"
             "function F() {} F.prototype = { tag: 'F' };"
             "r.push(Reflect.construct(ArrayBuffer, [1], F).tag, Reflect.construct(DataView, [new ArrayBuffer(1)], F).tag,"
             "       Reflect.construct(Promise, [function () {}], F).tag, Reflect.construct(Uint8Array, [2], F.bind()).length);"
             "var shrunk = new ArrayBuffer(3, { maxByteLength: 3 });"
             "var shrinks = Object.defineProperty(function () {}.bind(null), 'prototype', { get() { shrunk.resize(2); } });"
             "r.push(name(() => Reflect.construct(DataView, [shrunk, 1, 2], shrinks)));"
             "function G() {} G.prototype = 1;"
             "r.push(Object.getPrototypeOf(Reflect.construct(DataView, [new ArrayBuffer(1)], G)) === DataView.prototype,"
             "       Object.getPrototypeOf(Reflect.construct(Int8Array, [1], G.bind())) === Int8Array.prototype);"
             "r.join('|')"),
             std::string("RangeError|RangeError|RangeError|TypeError|TypeError|EvalError|EvalError|F|F|F|2|RangeError|true|true"));
}

TEST(viewsAndBuffersThatChangeLength)
{
    // A DataView that is out of bounds has the length 0 and the offset 0. Atomics reads the length before it converts
    // the index, and `wait` refuses a buffer that is not shared before that. BigInt is a constructor that throws. A typed
    // array on a resizable buffer cannot be frozen. Object with a new target of its own ignores its argument. A typed
    // array above the receiver ends a store to a numeric key that is no element of it. (The expected text follows
    // test262, which is ahead of node here.)
    CHECK_EQ(run(
             "var r = [];"
             "function name(f) { try { f(); return 'none'; } catch (e) { return e.name; } }"
             "var buf = new ArrayBuffer(4, { maxByteLength: 5 }), dv = new DataView(buf, 1, 2), dt = new DataView(buf, 3);"
             "buf.resize(2);"
             "r.push(dv.byteLength, dv.byteOffset, dt.byteLength, dt.byteOffset);"
             "var gsab = new SharedArrayBuffer(0, { maxByteLength: 4 }), ta = new Int32Array(gsab);"
             "r.push(name(() => Atomics.notify(ta, { valueOf() { gsab.grow(4); return 0; } }, { valueOf() { throw new EvalError('count'); } })));"
             "var poison = { valueOf() { throw new EvalError('index'); } };"
             "r.push(name(() => Atomics.wait(new Int32Array(4), poison, poison, poison)));"
             "var rb = new ArrayBuffer(4, { maxByteLength: 4 }), tb = new Int32Array(rb);"
             "r.push(Atomics.notify(tb, { valueOf() { rb.resize(0); return 0; } }), name(() => Atomics.load(new Int32Array(rb), { valueOf() { rb.resize(0); return 0; } })));"
             "r.push(name(() => Reflect.construct(function () {}, [], BigInt)), name(() => new BigInt(1)));"
             "r.push(name(() => Object.freeze(new Uint8Array(new ArrayBuffer(4, { maxByteLength: 8 }), 0, 0))), name(() => Object.freeze(new Uint8Array(0))));"
             "class O extends Object {}"
             "r.push(new O({ a: 1 }).a, Reflect.construct(Object, [{ b: 2 }], O).b, Object.getPrototypeOf(new O({})) === O.prototype, typeof new Object(1));"
             "var fn = function () {}; fn[Symbol.iterator] = 42;"
             "r.push(name(() => new Uint8Array(fn)));"
             "var rc = new ArrayBuffer(4, { maxByteLength: 8 }), fixed = new Uint8Array(rc, 0, 4); rc.resize(3);"
             "r.push(name(() => new Uint8Array(fixed)));"
             "var calls = 0;"
             "Object.defineProperty(Uint8Array.prototype, '1', { set(v) { calls++; }, configurable: true });"
             "var t1 = new Uint8Array(1), rec = Object.create(t1); rec[1] = 5; rec[0] = 7;"
             "var prox = new Proxy(Object.create(t1), {}); prox[1] = 5;"
             "delete Uint8Array.prototype[1];"
             "var arr = Object.setPrototypeOf([], t1); arr[1] = 5;"
             "r.push(calls, rec.hasOwnProperty(1), rec.hasOwnProperty(0), arr.length);"
             "r.push(name(() => new WeakRef(Symbol.for('registered'))), name(() => new WeakRef(Symbol('local'))));"
             "r.join('|')"),
             std::string("0|0|0|0|RangeError|TypeError|0|RangeError|none|TypeError|TypeError|none|||true|object|TypeError|TypeError|0|false|true|0|TypeError|none"));
}

TEST(readsAndOrderThatTheStagingTestsLookAt)
{
    // Array.from reads Symbol.iterator one time, and join asks no proxy whether an index is there. The construction of
    // a proxy reads the prototype one time. Function parses before it reads the prototype of another new target, takes
    // that prototype, gives its function no binding of the name, and takes the parameters and the body each alone.
    // RegExp reads the source of a pattern before the prototype of another new target; the source of a backslash
    // before a line terminator is the escape; exec reads the pattern after it converts lastIndex; a back reference
    // with the u flag does not end inside a surrogate pair. Object.freeze makes a typed array with elements non-
    // extensible before it throws. DataView and Atomics.store throw a TypeError when the conversion of an argument
    // detached the buffer. Set.prototype.difference asks about the elements the set had at the start. Iterator.from
    // asks a proxy for its prototype.
    script::Context::Options options;
    options.runtimeCode = true;  // Function
    js::Context ctx(options);
    const auto run = [&](const char* source) { return ctx.eval(source, "<test>").toString(); };
    CHECK_EQ(run(
             "var r = [];"
             "function name(f) { try { f(); return 'none'; } catch (e) { return e.name; } }"
             "var log = [];"
             "var logging = (t) => new Proxy(t, { get(t, k, rc) { log.push(typeof k === 'symbol' ? 'iterator' : k); return Reflect.get(t, k, rc); }, has(t, k) { log.push('has ' + k); return k in t; } });"
             "Array.from(logging([3, 4]), (x) => x);"
             "r.push(log.join()); log = [];"
             "Array.prototype.join.call(logging([1, 2]));"
             "r.push(log.join()); log = [];"
             "var C = new Proxy(function () {}, { get(t, k, rc) { log.push(k); return Reflect.get(t, k, rc); } });"
             "new C(); Reflect.construct(C, []);"
             "r.push(log.join());"
             "var seen = false, nt = Object.defineProperty(function () {}.bind(), 'prototype', { get() { seen = true; return null; } });"
             "r.push(name(() => Reflect.construct(Function, ['@'], nt)), seen);"
             "function NT() {} NT.prototype = { __proto__: Function.prototype, z: 1 };"
             "r.push(Reflect.construct(Function, ['return 2'], NT).z, new Function('return typeof anonymous')(), Function('a', 'b', 'return a + b')(1, 2));"
             "r.push(name(() => new Function('/*', '*/) {')), name(() => new Function('//', ') {')), name(() => new Function(') { var x = function (', '} ')));"
             "r.push(name(() => new Function('x = function (', '}) {')), name(() => new Function('', '}), (function () {')), Function('a = function () { return 1 } //', 'return a()')());"
             "var re = /a/;"
             "r.push(Reflect.construct(RegExp, [re], Object.defineProperty(function () {}.bind(), 'prototype', { get() { re.compile('b'); return RegExp.prototype; } })).source);"
             "r.push(RegExp('a' + String.fromCharCode(92, 10) + 'b').source.length, RegExp(String.fromCharCode(92, 0x2028)).source);"
             "var rx = new RegExp('a', 'y'); rx.lastIndex = { valueOf() { rx.compile('b'); return 0; } };"
             "r.push(rx[Symbol.match]('b') !== null);"
             "var hi = String.fromCharCode(0xD834), lo = String.fromCharCode(0xDC00);"
             "r.push(/foo(.+)bar\\1/u.exec('foo' + hi + 'bar' + hi + lo), /foo(.+)bar\\1/u.exec('foo' + hi + 'bar' + hi + 'A').index);"
             "var ta = new Int32Array(1);"
             "r.push(name(() => Object.freeze(ta)), Object.isExtensible(ta), Object.isFrozen(ta));"
             "var ab = new ArrayBuffer(16), detach = { valueOf() { ab.transfer(); return 8; } };"
             "r.push(name(() => new DataView(ab, 8, detach)));"
             "var tb = new Int8Array(1);"
             "r.push(name(() => Atomics.store(tb, 0, { valueOf() { tb.buffer.transfer(); return 0; } })));"
             "var set = new Set([1, 2, 3]), asked = [];"
             "r.push(set.difference({ size: 9, has(v) { asked.push(v); set.clear(); set.add(7); return true; }, keys() {} }).size, asked.join(''));"
             "log = [];"
             "Iterator.from(new Proxy({ next() {} }, { getPrototypeOf(t) { log.push('proto'); return Reflect.getPrototypeOf(t); } }));"
             "r.push(log.join());"
             "r.join('|')"),
             std::string("iterator,length,0,length,1,length|length,0,1|prototype,prototype|SyntaxError|false|1|undefined|3|SyntaxError|SyntaxError|SyntaxError|SyntaxError|SyntaxError|1|a|4|\\u2028|true||0|TypeError|false|false|TypeError|TypeError|0|123|proto"));
}

TEST(bindDeleteSpliceAndLooseDates)
{
    // A bound function has the prototype of its target, which a proxy is asked for first. The length and the
    // characters of a primitive string cannot be deleted: false, and a TypeError in strict code. splice takes the
    // steps of the language on an array with an index among its names or above it: a read-only element is a TypeError,
    // and a setter of Array.prototype is called. Date.parse beyond the date-time format, as SpiderMonkey reads it: one
    // digit for minutes and seconds, a signed year of six digits, a minus after a time as a zone, no number left over;
    // a year below 50 with two digits is of this century, wherever it stands. (A replace whose result is too long for
    // a string is a RangeError: not tested here, as it needs 1 GB.)
    CHECK_EQ(run(
             "var r = [];"
             "function name(f) { try { f(); return 'none'; } catch (e) { return e.name; } }"
             "class Fn extends Function {}"
             "function plain(x) { return this.bar + x; }"
             "Object.setPrototypeOf(plain, Fn.prototype);"
             "var bound = plain.bind({ bar: 3 }, 4);"
             "r.push(bound instanceof Fn, bound());"
             "Object.setPrototypeOf(plain, null);"
             "r.push(Object.getPrototypeOf(Function.prototype.bind.call(plain)), Object.getPrototypeOf(function () {}.bind()) === Function.prototype);"
             "var asked = [], px = new Proxy(function () {}, { getPrototypeOf(t) { asked.push('proto'); return Reflect.getPrototypeOf(t); }, get(t, k, rc) { asked.push(k); return Reflect.get(t, k, rc); } });"
             "Function.prototype.bind.call(px);"
             "r.push(asked[0]);"
             "r.push(delete 'foo'.length, delete 'foo'[0], delete 'foo'[3], delete 'foo'.x);"
             "r.push(name(() => { 'use strict'; delete 'foo'.length; }), name(() => { 'use strict'; delete 'foo'[2]; }), name(() => { 'use strict'; delete 'foo'[3]; }));"
             "var fixed = Object.defineProperty([1, 2, 3], 0, { writable: false });"
             "r.push(name(() => fixed.splice(0, 1)), fixed.join());"
             "var seen = 0;"
             "Object.defineProperty(Array.prototype, 0, { configurable: true, set(v) { seen++; } });"
             "[].splice(0, 0, 'a'); [, 'b'].splice(0, 1);"
             "delete Array.prototype[0];"
             "r.push(seen, [1, 2, 3].splice(1, 1).join(), [1, , 3].splice(0, 2).length);"
             "var t0 = Date.parse('1997-03-08T01:01:01'), t1 = Date.parse('1997-03-08T11:19:20');"
             "r.push(Date.parse('1997-03-08 1:1:1') === t0, Date.parse('1997-3-8 11:19:20') === t1, Date.parse('+001997-3-8 11:19:20') === t1, Date.parse('1997-03-08 11'));"
             "r.push(Date.parse('1997-03-08 11:19:10-07') === Date.parse('1997-03-08T11:19:10-07:00'), Date.parse('1997-3-8T11:19:20'), Date.parse('1997-03-08T1:19'));"
             "r.push(new Date('32/1/1').getFullYear(), new Date('1/1/32').getFullYear(), new Date('1/1/50').getFullYear(), new Date('may 1 7').getFullYear(), new Date('1999 may 1').getFullYear(), Date.parse('13/13/13'), Date.parse('may 1999 1999'));"
             "r.join('|')"),
             std::string("true|7||true|proto|false|false|true|true|TypeError|TypeError|none|TypeError|1,2,3|2|2|2|true|true|true|NaN|true|NaN|NaN|2032|2032|1950|2007|1999|NaN|NaN"));
}

TEST(jsonShortWayAndLongWayAgree)
{
    // JSON.parse and JSON.stringify have a short way and a long one (src/vm/json_fast.inc). Values made at random: what
    // each writes and reads is compared with a replacer's way, with the parser of the language, and with Number().
    script::Context::Options options;
    options.runtimeCode = true;
    js::Context ctx(options);
    CHECK_EQ(ctx.eval(R"js(
let seed = 12345; function rnd(){seed=(seed*1103515245+12345)&0x7fffffff;return seed/0x7fffffff}
function ri(n){return Math.floor(rnd()*n)}
const dv=new DataView(new ArrayBuffer(8));
function num(){switch(ri(9)){case 0:return ri(10);case 1:return -ri(100000);case 2:return rnd();case 3:return rnd()*1e6;case 4:return ri(1000)/100;case 5:return rnd()*Math.pow(10,ri(40)-20);case 6:{for(;;){dv.setUint32(0,(rnd()*4294967296)>>>0);dv.setUint32(4,(rnd()*4294967296)>>>0);const d=dv.getFloat64(0);if(isFinite(d))return d}}case 7:return Math.pow(2,ri(120)-60)*(ri(2)?1:-1);default:return ri(2)?ri(1e9)*ri(1e6):-0+ri(3)}}
const pieces=["a","b","xyz","hello world","\n","\"","\\","\u0001","é","ÿ","\x7f","\t","https://example.com/a/b?c=d&e=f","0","1","  "];
const wide=["€","\u{1F600}","\ud800","\udc00","中"];
function str(w){let s="";const n=ri(6);for(let i=0;i<n;i++)s+= (w&&ri(8)==0)?wide[ri(wide.length)]:pieces[ri(pieces.length)];return s}
const names=["id","name","value","type","lineNumber","columnNumber","averyveryverylongpropertyname","x","y","__proto__x","0","17","a b","é","k\"q","children","url"];
function val(d,w){const k=ri(d>0?9:5);switch(k){case 0:case 1:return num();case 2:case 3:return str(w);case 4:return [true,false,null][ri(3)];case 5:case 6:{const a=[];for(let n=ri(9);n>0;n--)a.push(val(d-1,w));return a}
 default:{const o={};for(let n=ri(12);n>0;n--){let nm=names[ri(names.length)];if(ri(10)==0)nm+=ri(50);if(w&&ri(20)==0)nm+="€";o[nm]=val(d-1,w)}return o}}}
function ws(){return ri(6)?"":[" ","\n","\t","\r\n  ","   "][ri(5)]}
// an independent writer with blanks, repeated names and odd escapes
function text(v,blanks){const W=blanks?ws:()=>"";if(v===null||typeof v==="boolean")return String(v);if(typeof v==="number"){return Object.is(v,-0)?"-0":isFinite(v)?String(v):"null"}
 if(typeof v==="string"){let s='"';for(let i=0;i<v.length;i++){const c=v.charCodeAt(i);if(c<32||c===34||c===92||(blanks&&ri(20)===0)||(c>=55296&&c<57344))s+="\\u"+c.toString(16).padStart(4,"0");else s+=v[i]}return s+'"'}
 if(Array.isArray(v))return "["+W()+v.map(x=>text(x,blanks)+W()).join(","+W())+"]";
 let e=Object.entries(v).map(([k,x])=>text(k,false)+W()+":"+W()+text(x,blanks)+W());if(blanks&&e.length&&ri(5)===0){e.push(e[ri(e.length)])}return "{"+W()+e.join(","+W())+"}"}
function same(a,b,p){if(Object.is(a,b)||p[0]==='z'&&a===0&&b===0)return;if(typeof a!==typeof b||a===null||b===null||typeof a!=="object")throw new Error("differ at "+p+": "+String(a)+" / "+String(b));
 if(Array.isArray(a)!==Array.isArray(b))throw new Error("array at "+p);const x=Object.keys(a),y=Object.keys(b);if(x.length!==y.length||x.some((k,i)=>k!==y[i]))throw new Error("keys at "+p+": "+x+" / "+y);
 if(Object.getPrototypeOf(a)!==Object.getPrototypeOf(b))throw new Error("proto");for(const k of x)same(a[k],b[k],p+"."+k)}
const T = 250;
for(let t=0;t<T;t++){
 const w=ri(4)===0;const v=ri(20)===0?Array.from({length:ri(400)},()=>val(3,w)):val(5,w);
 const s=JSON.stringify(v), long=JSON.stringify(v,(k,x)=>x);
 if(s!==long)throw new Error("stringify "+s.slice(0,300)+"\n"+long.slice(0,300));
 {const z=[v,text(v,true)+' '.repeat(1100),num()];const zs=JSON.stringify(z);same(JSON.parse(zs),z.map(q=>typeof q==='number'&&Object.is(q,-0)?0:q),'z');same(JSON.parse(JSON.parse(JSON.stringify(z[1]))),JSON.parse(z[1]),'zz');}
 for(const b of [false,true]){const src=text(v,b);const ref=new Function("return ("+src+")")();
  let got=JSON.parse(src);same(got,ref,"$");if(b)got=JSON.parse(src+" ");
  if(got&&typeof got==="object"){for(const k of Object.keys(got).slice(0,3)){delete got[k]}got.zz=1;got.yy=2;if(JSON.stringify(got)!==JSON.stringify(got,(k,x)=>x))throw new Error("after")}
  // broken text: the same error by both ways, or the same value
  if(src.length>2){const at=ri(src.length);const bad=src.slice(0,at)+["","x",",","}","]","\"","1","\n"][ri(8)]+src.slice(at+1);let r1,r2,e1=null;try{r1=JSON.parse(bad)}catch(e){e1=e}
   let ok=true;try{r2=JSON.parse(bad,(k,x)=>x)}catch(e){ok=false;if(!e1||e1.message!==e.message)throw new Error("errors "+bad)}if(ok&&e1)throw new Error("no error")}
 }
 const d=num();if(isFinite(d)&&d!==0){const p=JSON.parse("["+String(d)+"]")[0];if(!Object.is(p,d))throw new Error("number "+d+" "+p);if(JSON.stringify([d])!=="["+String(d)+"]")throw new Error("print "+d)}
 {let q=String(ri(1e9))+(ri(2)?"."+String(ri(1e9))+String(ri(1e9)):"")+(ri(3)?"":"e"+(ri(60)-30));const p=JSON.parse("["+q+"]")[0];if(!Object.is(p,Number(q)))throw new Error("read "+q+" "+p+" "+Number(q))}
}
"agree"
)js", "<test>").toString(),
             std::string("agree"));
    // Objects of one shape and then others; blanks around everything; a name written twice; a cycle; a deep text.
    CHECK_EQ(run(R"js(
        const r = [];
        const rows = JSON.parse('[' + '{"a":1,"b":[{"c":2},{"d":3}]} , '.repeat(40) + ' { "b" : 1 , "a" : 2 , "b" : 3 } ]');
        r.push(rows.length, JSON.stringify(rows[39]), JSON.stringify(rows[40]));
        const o = { a: [1] }; o.a.push({ o });
        try { JSON.stringify(o); } catch (e) { r.push(e.name); }
        const deep = '['.repeat(1500) + ']'.repeat(1500);
        let d = JSON.parse(deep), n = 0;
        while (d.length) { d = d[0]; n++; }
        r.push(n);
        for (const bad of ['[', '[1', '[1,', '{"a"', '{"a":', '{"a":1', '{"a":1,}', '[1]]', '[01]', '[1.]', '[-]', '["\\x"]', '[tru]', '[1 2]', '{a:1}', '["\n"]']) {
            try { JSON.parse(bad); r.push('taken ' + bad); } catch (e) { r.push(e.name === 'SyntaxError' ? '' : e.name); }
        }
        // Texts longer than the room there is, as the first thing in an object and in an array; escapes in them.
        for (const n of [47, 48, 49, 200, 5000]) {
            const long = 'x'.repeat(n), quoted = '"' + long + '"', tabs = '\\t'.repeat(n);
            const v = [{ [long]: { a: long } }, [[long]], { a: '\t'.repeat(n), b: [{}, [], {}] }];
            const text = '[{' + quoted + ':{"a":' + quoted + '}},[[' + quoted + ']],{"a":"' + tabs + '","b":[{},[],{}]}]';
            if (JSON.stringify(v) !== text || JSON.stringify(JSON.parse(text)) !== text) r.push('long ' + n);
        }
        r.join('|'))js"),
             std::string("41|{\"a\":1,\"b\":[{\"c\":2},{\"d\":3}]}|{\"b\":3,\"a\":2}|TypeError|1499||||||||||||||||"));
}

TEST(aNumberOfAnySizeIsWrittenWithTheFewestDigits)
{
    // A sum over the texts of each decade, of powers of two and their neighbors, and of any bits; how many did not read back.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"js(
// every decade, the edges of the short ways, random doubles: the text and its reading back
var h = 0, bad = 0, out = []; function mix(s) { for (var i = 0; i < s.length; i++) h = (h * 31 + s.charCodeAt(i)) | 0; }
var seed = 12345; function rnd() { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed / 0x7fffffff; }
var f = new Float64Array(1), u = new Uint32Array(f.buffer);
function one(d) { var s = String(d); mix(s); mix(JSON.stringify([d])); mix('' + -d + '|' + d); if (d === d && Number(s) !== d) bad++; }
for (var e = -330; e < 309; e++) for (var k = 0; k < 6; k++) { one(Number((k ? rnd() * 10 : 1) + 'e' + e)); one(Number((1 + k) + 'e' + e)); one(Number((1 + k / 8) + 'e' + e)); }
for (var e = -70; e < 70; e++) for (var k = -3; k < 4; k++) { var d = Math.pow(2, e); f[0] = d; u[0] += k; one(f[0]); one(d + k); one(d - k / 4); }
for (var i = 0; i < 4000; i++) { u[0] = rnd() * 4294967296; u[1] = rnd() * 4294967296; one(f[0]); one(rnd()); one(rnd() * 1e6); one(Math.floor(rnd() * 1e16) / 1e4); }
for (var x of [1e-6, 9.999999999999999e-7, 1e-7, 9007199254740991, 9007199254740992, 9007199254740993, 1e21, 999999999999999900000, 5e-324, 1.7976931348623157e308, 0.1, 0.000001234, 123456.789, 4503599627370495.5, 0.5]) { one(x); out.push(x); }
[h, bad, out.join()].join(' ');
)js").toString(),
             std::string("-1099336044 0 0.000001,0.000001,1e-7,9007199254740991,9007199254740992,9007199254740992,1e+21,999999999999999900000,5e-324,1.7976931348623157e+308,0.1,0.000001234,123456.789,4503599627370495.5,0.5"));
}

TEST(intlRelativeTimeFormat)
{
    if (run("typeof Intl") != "object")
        return;
    // The first number of a kind goes through ICU and the ones after it do not: each is formatted twice. Plural categories,
    // sizes of groups, digits, rounding, a pattern with no number, words, numbers that only ICU does.
    CHECK_EQ(run(R"js(
        const r = [];
        const f = (locale, value, unit, options) => {
            const g = new Intl.RelativeTimeFormat(locale, options);
            const first = g.format(value, unit), parts = g.formatToParts(value, unit);
            if (g.format(value, unit) !== first || parts.map(p => p.value).join('') !== first) r.push('differs');
            r.push(first);
        };
        f('ru', 1, 'day'); f('ru', 21, 'day'); f('ru', 3, 'day'); f('ru', 5, 'days'); f('ru', 11, 'day'); f('ru', 1.5, 'day');
        f('es', -1234, 'hour'); f('es', 12345, 'hour'); f('hi', 1234567.5, 'second'); f('ar-EG', 2, 'day'); f('ar-EG', -12.25, 'day');
        f('en', -0, 'week'); f('en', 0, 'week'); f('en', 0.0005, 'week'); f('en', 0.0015, 'week'); f('en', 0.9996, 'week'); f('en', -1e17, 'year');
        f('en', -1, 'day', { numeric: 'auto' }); f('en', 0, 'quarter', { numeric: 'auto', style: 'short' }); f('en', 3, 'day', { numeric: 'auto' });
        f('en', 1.004, 'day', { numeric: 'auto' }); f('en', 1.99, 'day', { numeric: 'auto' }); f('en', -0.5, 'day', { numeric: 'auto' });
        f('en', '4', { toString() { return 'months'; } });
        // (A second style of a locale whose numbers are known.)
        f('ru', 3, 'day', { style: 'short' }); f('es', -1234, 'hour', { style: 'short' }); f('hi', 1234567.5, 'second', { style: 'narrow' }); f('ar-EG', -12.25, 'day', { style: 'narrow' });
        const g = new Intl.RelativeTimeFormat('de');
        r.push(JSON.stringify(g.formatToParts(-1234.56, 'days')), JSON.stringify(new Intl.RelativeTimeFormat('de', { numeric: 'auto' }).formatToParts(1, 'day')));
        // (A word that reads as the number does is one part, and there is none for hours.)
        const nb = new Intl.RelativeTimeFormat('nb', { numeric: 'auto', style: 'narrow' });
        r.push([[2, 'day'], [2.004, 'day'], [2.05, 'day'], [2, 'hour'], [-0, 'day']].map(([v, u]) => nb.formatToParts(v, u).map(p => p.value).join('_')).join());
        for (const [v, u] of [[NaN, 'day'], [Infinity, 'day'], [1, 'daily'], [1, 'sday'], [1, '']])
            try { g.format(v, u); r.push('taken'); } catch (e) { r.push(e.name); }
        try { g.format(1, Symbol()); } catch (e) { r.push(e.name); }
        try { g.format.call({}, 1, 'day'); } catch (e) { r.push(e.name); }
        r.join('|').replace(/\s/g, ' '))js"),
             std::string(R"js(через 1 день|через 21 день|через 3 дня|через 5 дней|через 11 дней|через 1,5 дня|hace 1234 horas|dentro de 12.345 horas|12,34,567.5 सेकंड में|خلال يومين|قبل ١٢٫٢٥ يوم|0 weeks ago|in 0 weeks|in 0 weeks|in 0.002 weeks|in 1 week|100,000,000,000,000,000 years ago|yesterday|this qtr.|in 3 days|tomorrow|in 1.99 days|0.5 days ago|in 4 months|через 3 дн.|hace 1234 h|12,34,567.5 से॰ में|قبل ١٢٫٢٥ يوم|[{"type":"literal","value":"vor "},{"type":"integer","value":"1","unit":"day"},{"type":"group","value":".","unit":"day"},{"type":"integer","value":"234","unit":"day"},{"type":"decimal","value":",","unit":"day"},{"type":"fraction","value":"56","unit":"day"},{"type":"literal","value":" Tagen"}]|[{"type":"literal","value":"morgen"}]|+2 d.,+2 d.,+_2_,_05_ d.,+_2_ t,i dag|RangeError|RangeError|RangeError|RangeError|RangeError|TypeError|TypeError)js"));
}

// `transfer` moves the bytes, grows them with zeroes and cuts them, small blocks and large ones.
TEST(transferKeepsTheBytesAndZeroesWhatIsNew)
{
    CHECK_EQ(run(R"JS(
        const bad = [];
        for (const n of [100, 8192, 8193, 300000]) {
            for (const [how, to] of [['transfer', n], ['transfer', n * 2 + 1], ['transfer', n >> 1], ['transfer', 5],
                                     ['transferToFixedLength', n + 7], ['transferToImmutable', n]]) {
                const a = new ArrayBuffer(n), bytes = new Uint8Array(a);
                for (let i = 0; i < n; i++) bytes[i] = 1 + i % 250;
                const b = a[how](to), got = new Uint8Array(b);
                let ok = a.byteLength === 0 && bytes.length === 0 && b.byteLength === to;
                for (let i = 0; i < to; i++) ok = ok && got[i] === (i < n ? 1 + i % 250 : 0);
                if (!ok) bad.push(how + ' ' + n + ' ' + to);
            }
        }
        const r = new ArrayBuffer(10000, {maxByteLength: 20000});
        new Uint8Array(r).fill(9);
        r.resize(9000);
        const s = r.transfer(9500);
        bad.push(new Uint8Array(s)[9400], new Uint8Array(s)[8999], s.resizable, s.maxByteLength);
        bad.join()
    )JS"),
             std::string("0,9,true,20000"));
}
